#include "runtime/runtime_manager.h"
#include "backend/execution_payload.h"
#include "scheduling/scheduler.h"
#include "runtime/dispatcher.h"
#include "runtime/runtime_diagnostics.h"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <pthread.h>
#include <sched.h>
#include <sstream>
#include <stdexcept>
#include <limits>

namespace {
int64_t time_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
void invocation_metadata(std::map<std::string,std::string>& tags,const std::shared_ptr<const ExecutionPayload>& payload){
    const auto data=std::dynamic_pointer_cast<const InvocationPayload>(payload);if(!data)return;
    tags["buffer_batch_begin"]=std::to_string(data->begin);tags["buffer_batch_end"]=std::to_string(data->end);
    for(const auto& group:std::vector<std::pair<std::string,const std::vector<BufferView>*>>{{"buffer_input_ranges",&data->inputs},{"buffer_output_ranges",&data->outputs}}){
        std::string intervals;
        for(const auto& view:*group.second)intervals+=view.buffer_id+"@"+std::to_string(view.offset)+"+"+std::to_string(view.length)+":"+view.format+";";
        tags[group.first]=std::move(intervals);
    }
    std::string parameters;for(const auto& entry:data->parameters)parameters+=entry.first+"="+std::to_string(entry.second)+";";
    tags["compute_parameters"]=std::move(parameters);
}
}

RuntimeManager::RuntimeManager(int core) : core_(core), start_time_us_(time_us()) {}
RuntimeManager::~RuntimeManager() { stop(); }
int64_t RuntimeManager::now_us() const { return time_us() - start_time_us_; }
void RuntimeManager::set_scheduler(std::shared_ptr<BaselineScheduler> scheduler) {
    scheduler_ = std::move(scheduler);
}
void RuntimeManager::set_dispatcher(std::shared_ptr<Dispatcher> dispatcher) {
    dispatcher_ = std::move(dispatcher);
}

void RuntimeManager::set_soft_queue_capacity(unsigned capacity) {
    if (running_ || thread_.joinable() || !capacity) throw std::invalid_argument("positive Soft capacity required before start");
    soft_queue_capacity_ = capacity;
}

std::map<std::string,SoftStreamStatistics> RuntimeManager::soft_statistics() const {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    return soft_statistics_;
}

std::optional<RuntimeJobOutcome> RuntimeManager::get_job_outcome(const std::string& id) const {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    const auto outcome = job_outcomes_.find(id);
    return outcome == job_outcomes_.end() ? std::nullopt
                                         : std::optional<RuntimeJobOutcome>(outcome->second);
}

void RuntimeManager::post_event(RuntimeEvent event) {
    const bool diagnostic_release=event.type==EventType::JOB_RELEASE;
    std::string diagnostic_identity;
    if(event.type==EventType::JOB_RELEASE)hc_runtime_diagnostic("RELEASE_ENQUEUE_BEGIN",event.job_id.c_str());
    if (event.type == EventType::JOB_RELEASE && event.timestamp_us == 0) event.timestamp_us = time_us();
    if(event.type==EventType::JOB_RELEASE){
        event.actual_release_us=time_us();
        const auto end=release_window_end_us_.load();
        if(end&&(event.timestamp_us>=end||event.actual_release_us>=end)){
            record_trace({"RELEASE_WINDOW_MISSED",{},event.job_id,{},0,-1,event.actual_release_us,0,0,-1,0,
                "release not enqueued after window closure; expected-vs-released mismatch fails experiment"});return;
        }
    }
    if (event.type == EventType::JOB_RELEASE && event.task_tmpl && !event.task_template) {
        event.task_template = std::make_shared<TaskTemplate>(*event.task_tmpl);
        event.task_tmpl = event.task_template.get();
    }
    {
        std::lock_guard<std::mutex> lock(eq_mutex_);
        if(event.type==EventType::JOB_RELEASE){
            event.actual_release_us=time_us();const auto end=release_window_end_us_.load();
            if(end&&event.actual_release_us>=end){
                record_trace({"RELEASE_WINDOW_MISSED",{},event.job_id,{},0,-1,event.actual_release_us,0,0,-1,0,
                    "release queue admission crossed the window boundary"});return;
            }
        }
        if (event.type == EventType::JOB_RELEASE && event.job_id.empty()) {
            if (!event.task_template || event.task_template->task_id.empty()) return;
            auto& sequence = periodic_sequences_[event.task_template->task_id];
            do { event.job_id = event.task_template->task_id + "_job" + std::to_string(++sequence); }
            while (seen_release_ids_.count(event.job_id));
        }
        if(event.type==EventType::JOB_RELEASE){
            if(event.job_id.empty())return;
            auto prefix=event.task_template?event.task_template->task_id+"_job":std::string();
            if(event.task_template&&event.job_id.find(event.task_template->task_id+":external:")==0)
                prefix=event.task_template->task_id+":external:";
            bool sequential=false;
            if(!prefix.empty()&&event.job_id.compare(0,prefix.size(),prefix)==0){
                const auto number=event.job_id.substr(prefix.size());
                if(!number.empty()&&number.find_first_not_of("0123456789")==std::string::npos){
                    uint64_t sequence=0;try{sequence=std::stoull(number);}catch(...){return;}
                    auto& accepted=accepted_periodic_sequences_[prefix];
                    if(sequence<=accepted)return;accepted=sequence;sequential=true;
                    if(prefix==event.task_template->task_id+"_job")periodic_sequences_[event.task_template->task_id]=std::max(periodic_sequences_[event.task_template->task_id],sequence);
                }
            }
            if(!sequential){
                if(seen_release_ids_.size()>=8192||!seen_release_ids_.insert(event.job_id).second)return;
            }
            RuntimeTraceRecord release{"RELEASE_TIMING",event.task_template?event.task_template->task_id:"",event.job_id,{},0,-1,event.actual_release_us};
            release.tags={{"planned_release_monotonic_us",std::to_string(event.timestamp_us)},
                {"actual_release_monotonic_us",std::to_string(event.actual_release_us)},
                {"release_lateness_us",std::to_string(event.actual_release_us-event.timestamp_us)}};
            record_trace(std::move(release));
        }
        if(diagnostic_release)diagnostic_identity=event.job_id;
        eq_.push(std::move(event));
    }
    eq_cv_.notify_one();
    if(diagnostic_release)hc_runtime_diagnostic("RELEASE_ENQUEUE_END",diagnostic_identity.c_str());
}

void RuntimeManager::start() {
    if (running_.exchange(true)) return;
    std::unique_lock<std::mutex> startup(startup_mutex_);
    startup_ready_ = false;
    start_time_us_ = time_us();
    thread_ = std::thread([this] { event_loop(); });
    while(!startup_cv_.wait_for(startup,std::chrono::seconds(10),[this] { return startup_ready_; }))
        hc_runtime_diagnostic("RUNTIME_START_HANDSHAKE_WAIT_OVER_10S","still waiting; thread cannot safely be detached");
    if (control_binding_.error) {
        running_ = false;
        startup.unlock();
        thread_.join();
        throw std::runtime_error("Runtime control CPU binding failed: " + std::to_string(control_binding_.error));
    }
}

CpuBinding RuntimeManager::control_binding() const {
    std::lock_guard<std::mutex> lock(startup_mutex_);
    return control_binding_;
}

void RuntimeManager::stop() {
    if (!running_.exchange(false)) return;
    hc_runtime_diagnostic("RUNTIME_STOP_BEGIN","drain backends before joining event thread");
    if (dispatcher_) dispatcher_->shutdown();
    hc_runtime_diagnostic("BACKENDS_SHUTDOWN_END","");
    RuntimeEvent event;
    event.type = EventType::SHUTDOWN;
    post_event(std::move(event));
    hc_runtime_diagnostic("EVENT_THREAD_JOIN_BEGIN","");
    if (thread_.joinable()) thread_.join();
    hc_runtime_diagnostic("EVENT_THREAD_JOIN_END","");
    if (in_flight_executions_.empty() && formal_configurations_.empty()) {
        formal_batches_.clear();
        formal_devices_.clear();
        retire_terminal_jobs();
    }
    if (scheduler_) scheduler_->clear();
    pending_backend_.clear();
    usage_.live_jobs = active_jobs_.size();
    usage_.live_requests = in_flight_executions_.size();
    usage_.live_hard_predictions = formal_jobs_.size();
    usage_.retired_outcomes = job_outcomes_.size();
    RuntimeTraceRecord final{"RUNTIME_STATE",{},{},{},0,-1,time_us()};
    uint64_t histogram_count=0,p95=0;
    for(size_t index=0;index<decision_histogram_.size();++index){histogram_count+=decision_histogram_[index];if(histogram_count*100>=scheduler_calls_*95){p95=index==1023?scheduler_max_us_:(index+1)*25;break;}}
    final.tags = {{"peak_active_jobs",std::to_string(usage_.peak_active_jobs)},
        {"peak_live_nodes",std::to_string(usage_.peak_live_nodes)},
        {"peak_inflight_requests",std::to_string(usage_.peak_inflight_requests)},
        {"peak_hard_predictions",std::to_string(usage_.peak_hard_predictions)},
        {"live_jobs",std::to_string(usage_.live_jobs)}, {"live_requests",std::to_string(usage_.live_requests)},
        {"live_hard_predictions",std::to_string(usage_.live_hard_predictions)},
        {"retired_outcomes",std::to_string(usage_.retired_outcomes)},
        {"scheduler_calls",std::to_string(scheduler_calls_)},{"scheduler_total_us",std::to_string(scheduler_total_us_)},
        {"scheduler_max_us",std::to_string(scheduler_max_us_)},
        {"runtime_history_evictions",std::to_string(trace_history_evictions())}};
    record_trace(std::move(final));
    RuntimeTraceRecord metrics{"SCHEDULER_METRICS",{},{},{},0,-1,time_us()};
    metrics.tags={{"event_loop_wakeups",std::to_string(event_wakeups_)},{"decision_calls",std::to_string(scheduler_calls_)},
        {"prediction_replans",std::to_string(prediction_calls_)},{"admission_calls",std::to_string(formal_?formal_->admission_calls():0)},
        {"utility_calls",std::to_string(formal_?formal_->utility_calls():0)},{"wall_total_us",std::to_string(scheduler_total_us_)},
        {"thread_service_total_us",std::to_string(scheduler_service_us_)},{"wall_mean_us",std::to_string(scheduler_calls_?double(scheduler_total_us_)/scheduler_calls_:0)},
        {"wall_p95_upper_us",std::to_string(p95)},{"p95_histogram_bucket_us","25"},{"wall_max_us",std::to_string(scheduler_max_us_)}};
    record_trace(std::move(metrics));
    hc_runtime_diagnostic("TRACE_CLOSE_BEGIN","");
    if (trace_archive_) trace_archive_->close();
    hc_runtime_diagnostic("TRACE_CLOSE_END","");
}

RuntimeUsage RuntimeManager::usage_after_stop() const {
    if (running_ || thread_.joinable()) throw std::logic_error("stop Runtime before reading usage counters");
    return usage_;
}

RuntimeTotals RuntimeManager::totals() const {
    return {static_cast<uint64_t>(jobs_released_.load()),static_cast<uint64_t>(jobs_completed_.load()),
        static_cast<uint64_t>(jobs_failed_.load()),jobs_dropped_.load(),successful_nodes_.load(),hard_deadline_misses_.load()};
}

void RuntimeManager::close_release_window(int64_t end){
    if(end<=start_time_us_)throw std::invalid_argument("invalid release window boundary");
    release_window_end_us_=end;
    RuntimeEvent event;event.type=EventType::WINDOW_END;event.timestamp_us=end;post_event(std::move(event));
}

std::vector<RuntimeTraceRecord> RuntimeManager::window_snapshot()const{
    std::lock_guard<std::mutex> guard(jobs_mutex_);return window_snapshot_;
}

void RuntimeManager::event_loop() {
    const auto binding = bind_current_thread(core_);
    {
        std::lock_guard<std::mutex> startup(startup_mutex_);
        control_binding_ = binding;
        startup_ready_ = true;
    }
    startup_cv_.notify_all();
    std::cout << "[RTMgr] target_core=" << binding.target << " actual_core=" << binding.actual
              << " affinity_error=" << binding.error << '\n';
    if (binding.error) return;
    record_trace({"EXPERIMENT_BEGIN",{},{},{},0,-1,start_time_us_});
    while (true) {
        std::vector<RuntimeEvent> events;
        int64_t wait_us=1000;
        if(formal_&&!uses_logical_budgets()){
            int64_t boundary=next_decision_us_;
            if(!quantized_completions_.empty()&&(!boundary||quantized_completions_.begin()->first<boundary))boundary=quantized_completions_.begin()->first;
            wait_us=formal_dirty_?0:boundary?std::max<int64_t>(0,boundary-time_us()):-1;
        }
        {
            std::unique_lock<std::mutex> lock(eq_mutex_);
            if(wait_us<0)eq_cv_.wait(lock,[this]{return !eq_.empty();});
            else eq_cv_.wait_for(lock, std::chrono::microseconds(wait_us), [this] { return !eq_.empty(); });
            ++event_wakeups_;
            while (!eq_.empty() && events.size() < 4096) {
                events.push_back(std::move(eq_.front()));
                eq_.pop();
            }
        }
        if(formal_&&next_decision_us_&&time_us()>=next_decision_us_){formal_dirty_=true;next_decision_us_=0;}
        if (formal_) {
            const auto now = time_us();
            const auto unit = formal_->contract().tick_ns/1000;
            for (auto iterator = events.begin(); iterator != events.end();) {
                const auto end = iterator->logical_release ? iterator->timestamp_us :
                    iterator->execution_result ? iterator->execution_result->end_time_us :
                    iterator->configuration_result ? iterator->configuration_result->end_time_us :
                    iterator->progress && iterator->progress->kind == ExecutionProgressKind::LOGICAL_COMPLETE ? iterator->progress->monotonic_us : 0;
                const auto elapsed = end > start_time_us_ && end <= now ? end-start_time_us_ : 0;
                const auto boundary = start_time_us_ + elapsed + (unit-elapsed%unit)%unit;
                if (running_ && elapsed && boundary > now) {
                    quantized_completions_.emplace(boundary,std::move(*iterator));
                    iterator = events.erase(iterator);
                } else ++iterator;
            }
            while (!quantized_completions_.empty() &&
                   (!running_ || quantized_completions_.begin()->first <= now)) {
                if (!running_ && quantized_completions_.begin()->first > now && quantized_completions_.begin()->second.logical_release)
                    quantized_completions_.begin()->second.logical_cancelled = true;
                events.push_back(std::move(quantized_completions_.begin()->second));
                quantized_completions_.erase(quantized_completions_.begin());
            }
        }
        const auto order = [](EventType type) {
            if (type == EventType::SHUTDOWN) return 3;
            if (type == EventType::RESOURCE_IDLE) return 2;
            if (type == EventType::JOB_RELEASE) return 1;
            return 0;
        };
        const auto observation = time_us();
        const auto event_tick = [&](const RuntimeEvent& event) {
            if (event.type == EventType::SHUTDOWN) return std::numeric_limits<int64_t>::max();
            const auto timestamp = event.logical_release ? event.timestamp_us :
                event.execution_result ? event.execution_result->end_time_us :
                event.configuration_result ? event.configuration_result->end_time_us :
                event.progress ? event.progress->monotonic_us : event.timestamp_us ? event.timestamp_us : observation;
            if (!formal_) return timestamp;
            const auto elapsed = std::max<int64_t>(0,timestamp-start_time_us_);
            const auto unit = formal_->contract().tick_ns/1000;
            const bool complete = event.execution_result || event.configuration_result || event.logical_release ||
                (event.progress && event.progress->kind == ExecutionProgressKind::LOGICAL_COMPLETE);
            return elapsed/unit + (complete && elapsed%unit ? 1 : 0);
        };
        std::stable_sort(events.begin(),events.end(),[&](const auto& first,const auto& second) {
            return std::make_pair(event_tick(first),order(first.type)) < std::make_pair(event_tick(second),order(second.type));
        });
        for (const auto& queued : events) {
            const auto* event = &queued;
            if (event->type == EventType::SHUTDOWN) {
                std::lock_guard<std::mutex> lock(jobs_mutex_);
                waiting_contexts_.clear();
                admitted_jobs_.clear();
                for (auto& entry : active_jobs_) {
                    auto& job = *entry.second;
                    if (job.state.load() != JobState::ACTIVE) continue;
                    job.state.store(JobState::FAILED);
                    for (auto& node : job.node_instances) {
                        const auto state = node.second.state.load();
                        if (state == NodeState::PENDING || state == NodeState::READY) {
                            node.second.state.store(NodeState::FAILED);
                            node.second.trace.final_state = NodeState::FAILED;
                            node.second.trace.error_code = static_cast<int>(ExecutionError::CANCELLED);
                            node.second.trace.error_message = "runtime stopped before node admission";
                            node.second.trace.t_finish_us = time_us();
                        }
                    }
                    save_job_outcome(job, JobState::FAILED);
                }
                return;
            }
            if(event->type!=EventType::CPU_PROGRESS)formal_dirty_=true;
            if(event->type!=EventType::CPU_PROGRESS || (event->progress&&event->progress->kind!=ExecutionProgressKind::SERVICE&&event->progress->kind!=ExecutionProgressKind::LOGICAL_SERVICE))control_trace_dirty_=true;
            if (event->type == EventType::JOB_RELEASE) handle_job_release(*event);
            if (event->type == EventType::NODE_COMPLETE) handle_node_complete(*event);
            if (event->type == EventType::RESOURCE_IDLE) handle_resource_idle(*event);
            if (event->type == EventType::CPU_PROGRESS) formal_progress(*event);
            if (event->type == EventType::CONFIG_COMPLETE) formal_configured(*event);
            if (event->type == EventType::RESIDENCY_COMPLETE) formal_verified(*event);
            if(event->type==EventType::WINDOW_END){
                std::lock_guard<std::mutex> guard(jobs_mutex_);
                RuntimeTraceRecord boundary{"WINDOW_END",{},{},{},0,-1,time_us()};
                boundary.tags={{"planned_end_monotonic_us",std::to_string(event->timestamp_us)},
                    {"snapshot_delay_us",std::to_string(time_us()-event->timestamp_us)},
                    {"active_jobs",std::to_string(active_jobs_.size())},
                    {"inflight_requests",std::to_string(in_flight_executions_.size())}};
                window_snapshot_.push_back(boundary);record_trace(std::move(boundary));
                for(const auto& entry:active_jobs_){const auto& job=*entry.second;
                    RuntimeTraceRecord row{"WINDOW_JOB_STATE",job.task_id,job.job_id,{},0,-1,time_us()};
                    unsigned queued=0,executing=0;
                    for(const auto& node:job.node_instances){const auto state=node.second.state.load();
                        queued+=state==NodeState::PENDING||state==NodeState::READY;
                        executing+=state==NodeState::DISPATCHED;}
                    row.tags={{"queued_nodes",std::to_string(queued)},{"inflight_nodes",std::to_string(executing)},
                        {"absolute_deadline_us",std::to_string(job.absolute_deadline_us)},
                        {"hard",job.tmpl->criticality==Criticality::HI?"true":"false"},
                        {"deadline_result","NOT_INFERRED_FROM_WINDOW_END"}};
                    window_snapshot_.push_back(row);record_trace(std::move(row));
                }
            }
        }
        bool backlog;
        { std::lock_guard<std::mutex> lock(eq_mutex_); backlog = !eq_.empty(); }
        if (running_ && !backlog && (!formal_||uses_logical_budgets()||formal_dirty_)) {
            try_dispatch();
            if(formal_&&!uses_logical_budgets())next_decision_us_=next_formal_boundary_us();
        }
        retire_terminal_jobs();
        if (running_) admit_waiting_contexts();
    }
}

void RuntimeManager::enqueue_node(NodeInstance* node) {
    if (!running_) return;
    if (formal_) return;
    if (node->tmpl->node_type == NodeType::CPU) scheduler_->enqueue(node);
    else if (node->tmpl->node_type == NodeType::FPGA || node->tmpl->node_type == NodeType::NPU)
        pending_backend_.push_back(node);
    else fail_job_submission(node, SubmitStatus::UNSUPPORTED_TARGET);
}

void RuntimeManager::submit_node(NodeInstance* node) {
    const bool diagnose=!first_submission_diagnosed_;
    first_submission_diagnosed_=true;
    if(diagnose)hc_runtime_diagnostic("NODE_SUBMIT_BEGIN",node->node_id.c_str());
    const auto submission_start = time_us();
    BufferLease::clear_rejection();
    const auto submission = dispatcher_->submit_execution(node);
    const auto accepted_return = time_us();
    const auto submission_us = accepted_return-submission_start;
    if(diagnose)hc_runtime_diagnostic("NODE_SUBMIT_RETURNED",
        (node->node_id+" status="+std::to_string(static_cast<int>(submission.status))).c_str());
    if (submission.status == SubmitStatus::RESOURCE_BUSY) {
        if(formal_)formal_wait(*node,BufferLease::last_rejection().empty()?"BACKEND_RESOURCE_BUSY":BufferLease::last_rejection());
        return;
    }
    if (submission.status != SubmitStatus::ACCEPTED) {
        fail_job_submission(node, submission.status);
        return;
    }
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    node->state.store(NodeState::DISPATCHED);
    node->trace.t_dispatch_us = node->trace.t_queue_enter_us = submission_start;
    node->trace.accepted_return_us = accepted_return;
    node->trace.request_id = submission.request_id;
    node->trace.backend_name = submission.backend_name;
    node->trace.resource_id = node->execution_resource();
    in_flight_executions_.emplace(submission.request_id,
                                 InFlightExecution{node->job_id, node->node_id});
    usage_.peak_inflight_requests = std::max(usage_.peak_inflight_requests,in_flight_executions_.size());
    RuntimeTraceRecord submitted{"SUBMIT", node->tmpl->task_id, node->job_id, node->node_id,
                  submission.request_id, node->execution_resource(), submission_start,
                  node->tmpl->wcet_us};
    if (node->execution_payload) submitted.tags = node->execution_payload->trace_tags;
    invocation_metadata(submitted.tags,node->execution_payload);
    submitted.tags["backend_name"] = submission.backend_name;
    submitted.tags["submit_call_us"] = std::to_string(submission_us);
    submitted.tags["submit_begin_us"] = std::to_string(submission_start-start_time_us_);
    submitted.tags["accepted_return_us"] = std::to_string(accepted_return-start_time_us_);
    record_trace(std::move(submitted));
    if (formal_) formal_submitted(*node);
}

void RuntimeManager::fail_job_submission(NodeInstance* node, SubmitStatus status) {
    if (formal_) formal_->suspend_soft("node submission failed; preserve committed budgets and isolate failure");
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    auto& job = *active_jobs_.at(node->job_id);
    node->state.store(NodeState::FAILED);
    node->trace.final_state = NodeState::FAILED;
    node->trace.t_finish_us = time_us();
    node->trace.error_code = status == SubmitStatus::DEADLINE_EXPIRED
        ? static_cast<int>(ExecutionError::DEADLINE_EXPIRED)
        : static_cast<int>(status);
    job.state.store(JobState::FAILED);
    record_trace({"FAIL", job.task_id, node->job_id, node->node_id, node->trace.request_id,
                  node->tmpl->assigned_resource_id, time_us(), node->tmpl->wcet_us, 0, -1,
                  node->trace.error_code, "submission rejected"});
    save_job_outcome(job, JobState::FAILED);
    std::cerr << "[RTMgr] submission failed node=" << node->node_id
              << " status=" << static_cast<int>(status) << '\n';
}

void RuntimeManager::save_job_outcome(const JobInstance& job, JobState state) {
    RuntimeJobOutcome outcome;
    outcome.job_id = job.job_id;
    outcome.state = state;
    outcome.completed_nodes = job.completed_nodes.load();
    outcome.total_nodes = job.total_nodes;
    outcome.release_monotonic_us = start_time_us_ + job.release_time_us;
    outcome.deadline_monotonic_us = job.tmpl->deadline_us > 0 ? start_time_us_ + job.absolute_deadline_us : 0;
    for (const auto& configuration : formal_configurations_)
        if (configuration.second.first == job.job_id) ++outcome.unsettled_nodes;
    for (const auto& entry : job.node_instances) {
        outcome.node_traces.emplace(entry.first, entry.second.trace);
        outcome.actual_last_backend_end_us = std::max(outcome.actual_last_backend_end_us,entry.second.trace.t_finish_us);
        const auto finish = uses_logical_budgets() ? std::max(entry.second.trace.t_finish_us,entry.second.trace.logical_release_monotonic_us) :
                                                   entry.second.trace.t_finish_us;
        outcome.finish_monotonic_us = std::max(outcome.finish_monotonic_us,finish);
        if (entry.second.state.load() == NodeState::DISPATCHED) ++outcome.unsettled_nodes;
    }
    const auto previous = job_outcomes_.find(job.job_id);
    const bool first = previous == job_outcomes_.end();
    if (first) {
        if (state == JobState::COMPLETED) ++jobs_completed_;
        else ++jobs_failed_;
        if (job.tmpl->criticality == Criticality::LO) {
            auto& statistics = soft_statistics_[job.task_id];
            if (state == JobState::COMPLETED) {
                ++statistics.completed;
                const auto response = static_cast<uint64_t>(std::max<int64_t>(0,outcome.finish_monotonic_us-outcome.release_monotonic_us));
                statistics.response_total_us += response;
                statistics.response_max_us = std::max(statistics.response_max_us,response);
            } else ++statistics.failed;
        }
        if (job.tmpl->criticality == Criticality::HI && outcome.deadline_monotonic_us &&
            outcome.finish_monotonic_us > outcome.deadline_monotonic_us) ++hard_deadline_misses_;
    }
    if (first || (previous->second.unsettled_nodes && !outcome.unsettled_nodes)) {
        RuntimeTraceRecord summary{first ? (state == JobState::COMPLETED ? "JOB_COMPLETE" : "JOB_FAIL") : "JOB_SETTLED",
                                  job.task_id, job.job_id, {}, 0, -1, time_us()};
        summary.start_monotonic_us = outcome.release_monotonic_us;
        summary.finish_monotonic_us = outcome.finish_monotonic_us;
        summary.tags = {{"completed_nodes",std::to_string(outcome.completed_nodes)},
            {"total_nodes",std::to_string(outcome.total_nodes)},
            {"unsettled_nodes",std::to_string(outcome.unsettled_nodes)},
            {"actual_last_backend_end_us",std::to_string(outcome.actual_last_backend_end_us ? outcome.actual_last_backend_end_us-start_time_us_ : -1)},
            {"job_completion_scope",uses_logical_budgets() ? "LOGICAL_BUDGET_RELEASE" : "ACTUAL_API_COMPLETION"},
            {"deadline_us",std::to_string(outcome.deadline_monotonic_us ? outcome.deadline_monotonic_us-start_time_us_ : -1)},
            {"deadline_miss",outcome.deadline_monotonic_us && outcome.finish_monotonic_us>outcome.deadline_monotonic_us ? "true" : "false"}};
        record_trace(std::move(summary));
        if (first) outcome_order_.push_back(job.job_id);
    }
    job_outcomes_[job.job_id] = std::move(outcome);
    trim_job_outcomes();
}

void RuntimeManager::trim_job_outcomes() {
    size_t remaining = outcome_order_.size();
    while (job_outcomes_.size() > outcome_capacity_ && remaining--) {
        auto identity = std::move(outcome_order_.front());
        outcome_order_.pop_front();
        if (job_outcomes_.at(identity).unsettled_nodes) outcome_order_.push_back(std::move(identity));
        else job_outcomes_.erase(identity);
    }
}

void RuntimeManager::handle_job_release(const RuntimeEvent& event) {
    hc_runtime_diagnostic("HANDLE_JOB_RELEASE_BEGIN",event.job_id.c_str());
    if ((!event.task_tmpl && !event.task_template) || (!scheduler_ && !formal_) || !dispatcher_) return;
    std::vector<NodeInstance*> ready;
    bool admitted = true;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        hc_runtime_diagnostic("JOB_LOCK_ACQUIRED",event.job_id.c_str());
        if (active_jobs_.count(event.job_id) || job_outcomes_.count(event.job_id)) return;
        std::shared_ptr<const TaskTemplate> prototype = event.task_template
            ? event.task_template : std::make_shared<TaskTemplate>(*event.task_tmpl);
        if (prototype->criticality == Criticality::LO) {
            ++soft_statistics_[prototype->task_id].requested;
            auto bounded = std::make_shared<TaskTemplate>(*prototype);
            if (soft_queue_capacity_) bounded->max_active_jobs = soft_queue_capacity_;
            if (bounded->max_active_jobs) bounded->drop_incoming_when_full = true;
            prototype = std::move(bounded);
        }
        if (prototype->max_active_jobs) {
            unsigned owners = 0;
            for (const auto& entry : active_jobs_)
                if (entry.second->task_id == prototype->task_id && admitted_jobs_.count(entry.first)) ++owners;
            if (owners >= prototype->max_active_jobs) {
                if (prototype->criticality == Criticality::LO && prototype->drop_incoming_when_full) {
                    RuntimeJobOutcome dropped;
                    dropped.job_id = event.job_id;
                    dropped.state = JobState::DROPPED;
                    dropped.release_monotonic_us = event.timestamp_us;
                    dropped.finish_monotonic_us = time_us();
                    dropped.total_nodes = static_cast<int>(prototype->nodes.size());
                    job_outcomes_[event.job_id] = std::move(dropped);
                    outcome_order_.push_back(event.job_id);
                    trim_job_outcomes();
                    ++jobs_released_;
                    ++jobs_dropped_;
                    auto& statistics = soft_statistics_[prototype->task_id];
                    ++statistics.rejected_full;
                    record_trace({"JOB_DROPPED",prototype->task_id,event.job_id,{},0,-1,event.actual_release_us?event.actual_release_us:time_us(),
                                  0,0,-1,0,"incoming Soft job dropped at per-stream active limit; no node submitted"});
                    RuntimeTraceRecord queue{"SOFT_QUEUE",prototype->task_id,event.job_id,{},0,-1,time_us()};
                    queue.tags = {{"active",std::to_string(statistics.active)},{"capacity",std::to_string(prototype->max_active_jobs)},
                        {"requested",std::to_string(statistics.requested)},{"admitted",std::to_string(statistics.admitted)},
                        {"rejected_full",std::to_string(statistics.rejected_full)}};
                    record_trace(std::move(queue));
                    return;
                }
                waiting_contexts_.push_back(event.job_id);
                admitted = false;
            }
        }
        templates_[event.job_id] = prototype;
        auto job = std::make_unique<JobInstance>(event.job_id, prototype.get(),
                                                std::max<int64_t>(0,event.timestamp_us-start_time_us_),
                                                prototype->deadline_us);
        hc_runtime_diagnostic("JOB_CONTEXT_CREATED",event.job_id.c_str());
        ready = get_initial_ready_nodes(*job);
        for (auto& entry : job->node_instances) {
            auto payload = event.node_payloads.find(entry.first);
            entry.second.execution_payload = payload == event.node_payloads.end()
                ? event.execution_payload : payload->second;
            entry.second.deadline_monotonic_us = prototype->deadline_us > 0 ? start_time_us_ + job->absolute_deadline_us : 0;
        }
        active_jobs_[event.job_id] = std::move(job);
        usage_.peak_active_jobs = std::max(usage_.peak_active_jobs,active_jobs_.size());
        size_t live_nodes = 0;
        for (const auto& active : active_jobs_) live_nodes += active.second->node_instances.size();
        usage_.peak_live_nodes = std::max(usage_.peak_live_nodes,live_nodes);
        if (formal_ && !formal_release(*active_jobs_.at(event.job_id))) {
            active_jobs_.at(event.job_id)->state.store(JobState::FAILED);
            save_job_outcome(*active_jobs_.at(event.job_id),JobState::FAILED);
            admitted = false;
        }
        if (admitted) admitted_jobs_.insert(event.job_id);
        if (admitted && prototype->criticality == Criticality::LO) {
            auto& statistics = soft_statistics_[prototype->task_id];
            ++statistics.admitted;
            ++statistics.active;
            statistics.peak_active = std::max(statistics.peak_active,statistics.active);
            RuntimeTraceRecord queue{"SOFT_QUEUE",prototype->task_id,event.job_id,{},0,-1,time_us()};
            queue.tags = {{"active",std::to_string(statistics.active)},{"capacity",std::to_string(prototype->max_active_jobs)},
                {"requested",std::to_string(statistics.requested)},{"admitted",std::to_string(statistics.admitted)},
                {"rejected_full",std::to_string(statistics.rejected_full)}};
            record_trace(std::move(queue));
        }
        ++jobs_released_;
        hc_runtime_diagnostic("JOB_RELEASE_COMMITTED",event.job_id.c_str());
        record_trace({"JOB_RELEASE", prototype->task_id, event.job_id, {}, 0, -1, event.timestamp_us});
        if (!admitted) record_trace({"CONTEXT_WAIT", prototype->task_id, event.job_id, {}, 0, -1, time_us()});
        if (!event.release_error.empty()) {
            auto& failed = *active_jobs_.at(event.job_id);
            failed.state.store(JobState::FAILED);
            for (auto& entry : failed.node_instances) {
                entry.second.state.store(NodeState::FAILED);
                entry.second.trace.final_state = NodeState::FAILED;
                entry.second.trace.error_code = static_cast<int>(ExecutionError::INVALID_PAYLOAD);
                entry.second.trace.error_message = event.release_error;
                entry.second.trace.t_finish_us = time_us();
            }
            save_job_outcome(failed, JobState::FAILED);
            admitted = false;
        }
    }
    for (auto* node : ready) {
        if (node->state.load() != NodeState::READY) continue;
        node->trace.t_ready_us = time_us();
        record_trace({"NODE_READY", node->tmpl->task_id, node->job_id, node->node_id,
                      0, node->tmpl->assigned_resource_id, node->trace.t_ready_us});
        if (admitted) enqueue_node(node);
    }
}

void RuntimeManager::handle_node_complete(const RuntimeEvent& event) {
    const auto handler_entered=time_us();
    std::vector<NodeInstance*> ready;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        auto found = active_jobs_.find(event.job_id);
        if (found == active_jobs_.end()) return;
        auto& job = *found->second;
        auto node_entry = job.node_instances.find(event.node_id);
        if (node_entry == job.node_instances.end()) return;
        auto& node = node_entry->second;
        bool success = event.node_succeeded;
        if (event.execution_result) {
            const auto& result = *event.execution_result;
            const auto flight = in_flight_executions_.find(result.request_id);
            if (flight == in_flight_executions_.end() || flight->second.job_id != event.job_id ||
                flight->second.node_id != event.node_id || result.job_id != event.job_id ||
                result.node_id != event.node_id ||
                result.actual_target.node_type != node.tmpl->node_type ||
                result.actual_target.resource_id != node.execution_resource() ||
                result.actual_target.function_id != node.tmpl->function_id ||
                result.actual_target.rp_id != node.tmpl->assigned_region_id ||
                result.actual_target.configuration_id != node.tmpl->configuration_id) return;
            if (hold_execution_result(event,node)) return;
            const bool cancelled = event.logical_cancelled || (cpu_budget_ready_.count(result.request_id) && cpu_budget_ready_.at(result.request_id)) ||
                (uses_logical_budgets() && !running_ && node.tmpl->node_type != NodeType::CPU);
            in_flight_executions_.erase(flight);
            cpu_budget_ready_.erase(result.request_id);
            physical_completions_.erase(result.request_id);
            physical_execution_seen_.erase(result.request_id);
            last_service_trace_us_.erase(result.request_id);
            if (result.output_ownership) result.output_ownership->release();
            success = result.status == ExecutionStatus::SUCCEEDED && !cancelled;
            node.trace.error_code = result.error_code;
            node.trace.error_message = result.error_message;
            if (cancelled) {
                node.trace.error_code = static_cast<int>(ExecutionError::CANCELLED);
                node.trace.error_message = "logical reservation cancelled; actual Backend result preserved in BACKEND_COMPLETE";
            }
            if (uses_logical_budgets()) node.trace.logical_release_monotonic_us = time_us();
            node.trace.completed_frames = result.completed_frames;
            node.trace.buffers_quarantined = result.buffers_quarantined;
            node.trace.driver_cpu_core = result.driver_cpu_core;
            node.trace.processor_service_us = result.processor_service_us;
            node.trace.actual_cpu_core = node.tmpl->node_type == NodeType::CPU
                ? result.actual_target.cpu_core : -1;
            node.trace.t_finish_us = result.end_time_us;
            node.trace.total_node_us = result.actual_exec_us;
            if(result.timing.api_end_us>=result.timing.api_start_us && result.timing.api_start_us>0)
                node.trace.device_api_us=result.timing.api_end_us-result.timing.api_start_us;
            node.trace.device_wait_us=std::max<int64_t>(0,result.timing.shared_wait_us)+
                std::max<int64_t>(0,result.timing.worker_start_us-result.timing.enqueued_us);
            if (node.tmpl->node_type == NodeType::CPU) {
                node.trace.t_pre_start_us = result.start_time_us;
                node.trace.t_pre_end_us = result.end_time_us;
            } else {
                node.trace.t_accel_start_us = result.start_time_us;
                node.trace.t_accel_end_us = result.end_time_us;
                node.trace.accel_exec_us = result.actual_exec_us;
            }
        } else {
            if (dispatcher_->has_backend(node.tmpl->assigned_resource_id) ||
                node.tmpl->node_type != NodeType::CPU ||
                node.state.load() != NodeState::DISPATCHED) return;
            node.trace.t_pre_start_us = event.execution_start_us;
            node.trace.error_code = event.node_error_code;
            node.trace.t_pre_end_us = node.trace.t_finish_us = event.execution_end_us;
        }
        node.state.store(success ? NodeState::COMPLETED : NodeState::FAILED);
        node.trace.final_state = node.state.load();
        RuntimeTraceRecord completion{success ? "NODE_COMPLETE" : "FAIL", job.task_id, node.job_id, node.node_id,
                      node.trace.request_id, node.execution_resource(), time_us(), node.tmpl->wcet_us,
                      node.trace.total_node_us, node.trace.processor_service_us, node.trace.error_code,
                      node.trace.error_message};
        completion.start_monotonic_us = node.tmpl->node_type == NodeType::CPU ? node.trace.t_pre_start_us : node.trace.t_accel_start_us;
        completion.finish_monotonic_us = node.trace.t_finish_us;
        completion.actual_cpu_core = node.trace.actual_cpu_core;
        completion.driver_cpu_core = node.trace.driver_cpu_core;
        if (node.execution_payload) completion.tags = node.execution_payload->trace_tags;
        invocation_metadata(completion.tags,node.execution_payload);
        completion.tags["backend_name"] = node.trace.backend_name;
        if(event.execution_result){
            completion.tags["timing_simulated"]=event.execution_result->timing_simulated?"true":"false";
            if(event.execution_result->timing_simulated){
                completion.tags["execution_mode"]="NPU_TIMING_SIMULATION";
                completion.tags["hardware_inference"]="false";
            }
        }
        if (event.execution_result) {
            const auto timings=execution_timing_tags(event.execution_result->timing);
            completion.tags.insert(timings.begin(),timings.end());
            const auto emitted=event.execution_result->timing.callback_emit_us;
            completion.tags["callback_to_handler_us"]=std::to_string(emitted&&handler_entered>=emitted?handler_entered-emitted:-1);
            completion.tags["completion_handler_monotonic_us"]=std::to_string(handler_entered);
            completion.tags["submit_begin_us"]=std::to_string(node.trace.t_dispatch_us-start_time_us_);
            completion.tags["accepted_return_us"]=std::to_string(node.trace.accepted_return_us-start_time_us_);
            if(formal_){
                const auto ref=formal_ref(node);
                if(ref){completion.tags["formal_task_id"]=std::to_string(ref->task);completion.tags["formal_job_id"]=std::to_string(ref->job);completion.tags["formal_node_id"]=std::to_string(ref->node);}
            }
        }
        completion.tags["device_type"] = node.tmpl->node_type == NodeType::CPU ? "CPU" :
            node.tmpl->node_type == NodeType::NPU ? "NPU" : "FPGA";
        completion.tags["dependency_advance_source"] = uses_logical_budgets() ?
            "actual_completion_and_logical_budget_release" : "actual_execution_completion";
        completion.tags["dag_advance_allowed"] = success && job.state.load() == JobState::ACTIVE ? "true" : "false";
        completion.tags["function_id"] = std::to_string(node.tmpl->function_id);
        completion.tags["rp_id"] = std::to_string(node.tmpl->assigned_region_id);
        completion.tags["configuration_id"] = std::to_string(node.tmpl->configuration_id);
        completion.tags["compute_complete_monotonic_us"]=std::to_string(compute_completed_us_.count(node.trace.request_id)?compute_completed_us_.at(node.trace.request_id):node.trace.t_finish_us);
        completion.tags["runtime_completion_handled_monotonic_us"]=std::to_string(handler_entered);
        completion.tags["physical_resource_release_monotonic_us"]=std::to_string(event.execution_result?event.execution_result->timing.resource_release_us:0);
        completion.tags["reference_dependencies_advanced_early"]=reference_dependencies_released_.count(node.trace.request_id)?"true":"false";
        completion.tags["initial_planned_start_us"] = std::to_string(node.trace.initial_planned_start_us);
        completion.tags["initial_planned_end_us"] = std::to_string(node.trace.initial_planned_end_us);
        completion.tags["submitted_planned_start_us"] = std::to_string(node.trace.submitted_planned_start_us);
        completion.tags["submitted_planned_end_us"] = std::to_string(node.trace.submitted_planned_end_us);
        completion.tags["initial_schedule_revision"] = std::to_string(node.trace.initial_schedule_revision);
        completion.tags["submitted_schedule_revision"] = std::to_string(node.trace.submitted_schedule_revision);
        completion.tags["planned_configuration_us"] = std::to_string(node.trace.planned_configuration_us);
        completion.tags["actual_configuration_us"] = std::to_string(node.trace.actual_configuration_us);
        completion.tags["timing_mode"] = uses_logical_budgets() ? "CONSERVATIVE_COMPATIBLE" : "ACTUAL_FEEDBACK";
        completion.tags["logical_service_us"] = std::to_string(node.trace.logical_service_us);
        completion.tags["logical_release_us"] = std::to_string(node.trace.logical_release_monotonic_us ? node.trace.logical_release_monotonic_us-start_time_us_ : -1);
        completion.tags["logical_budget_us"] = std::to_string(uses_logical_budgets() ? node.tmpl->wcet_us : 0);
        completion.tags["logical_start_us"] = std::to_string(node.trace.t_dispatch_us-start_time_us_);
        if (formal_) completion.tags["logical_feedback_tick"] = std::to_string(formal_tick());
        if(node.tmpl->node_type==NodeType::CPU&&node.trace.processor_service_us>=0){
            RuntimeTraceRecord service{"CPU_SERVICE",job.task_id,node.job_id,node.node_id,node.trace.request_id,node.execution_resource(),time_us(),node.tmpl->wcet_us,0,node.trace.processor_service_us};
            service.tags["final_processor_service_snapshot"]="true";record_trace(std::move(service));
        }
        record_trace(std::move(completion));
        const bool dependencies_released=reference_dependencies_released_.erase(node.trace.request_id)>0;
        compute_completed_us_.erase(node.trace.request_id);
        if (formal_) formal_completed(node,success);
        const auto measured = node.tmpl->node_type == NodeType::CPU ? node.trace.processor_service_us : node.trace.total_node_us;
        if (node.tmpl->wcet_us > 0 && measured > node.tmpl->wcet_us)
            record_trace({"BUDGET_OVERRUN_OBSERVED", job.task_id, node.job_id, node.node_id,
                          node.trace.request_id, node.tmpl->assigned_resource_id, time_us(), node.tmpl->wcet_us,
                          measured, node.trace.processor_service_us, 0, formal_?"actual demand observation; FormalScheduler feedback settles budget separately":"observed only; BaselineScheduler is not Hard-Safe"});
        if (job.state.load() != JobState::ACTIVE) {
            save_job_outcome(job, job.state.load());
            return;
        }
        if (!success) {
            job.state.store(JobState::FAILED);
            save_job_outcome(job, JobState::FAILED);
            return;
        }
        ready = advance_dag(job, node.node_id, time_us(),true,!dependencies_released);
        ++successful_nodes_;
        if (job.is_complete()) {
            job.state.store(JobState::COMPLETED);
            save_job_outcome(job, JobState::COMPLETED);
        }
    }
    for (auto* node : ready) {
        record_trace({"NODE_READY", node->tmpl->task_id, node->job_id, node->node_id,
                      0, node->tmpl->assigned_resource_id, node->trace.t_ready_us});
        enqueue_node(node);
    }
}

void RuntimeManager::handle_resource_idle(const RuntimeEvent&) {}

void RuntimeManager::retire_terminal_jobs() {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    for (auto iterator = active_jobs_.begin(); iterator != active_jobs_.end();) {
        auto& job = *iterator->second;
        const bool outstanding = std::any_of(job.node_instances.begin(), job.node_instances.end(),
            [](const auto& entry) { return entry.second.state.load() == NodeState::DISPATCHED; });
        const bool configuring = std::any_of(formal_configurations_.begin(),formal_configurations_.end(),
            [&](const auto& entry) { return entry.second.first == job.job_id; });
        bool batch_member = false;
        for (const auto& batch : formal_batches_) for (const auto& member : batch.second.members) {
            const auto owner = formal_owners_.find(member);
            if (owner != formal_owners_.end() && owner->second.first == job.job_id) batch_member = true;
        }
        if (job.state.load() == JobState::ACTIVE || outstanding || configuring || batch_member) { ++iterator; continue; }
        const auto ref = formal_refs_.find(job.job_id);
        if (formal_ && ref != formal_refs_.end()) {
            const chapter4::JobKey identity{ref->second.task,ref->second.job};
            if (formal_jobs_.count(identity)) {
                const bool aborted = job.state.load() != JobState::COMPLETED;
                if (aborted) formal_->suspend_soft("settled failed Hard job retired; no budget refunds");
                formal_->update(formal_jobs_,formal_tick());
                pending_savings_.erase(std::remove_if(pending_savings_.begin(),pending_savings_.end(),[&](const auto& saving) {
                    return saving.node.task == identity.first && saving.node.job == identity.second;
                }),pending_savings_.end());
                formal_->retire_settled_job(identity,aborted);
                formal_jobs_.erase(identity);
            }
            for (auto owner = formal_owners_.begin(); owner != formal_owners_.end();) {
                if (owner->second.first == job.job_id) {
                    formal_budgeted_.erase(owner->first);
                    formal_wait_reasons_.erase(owner->first);
                    verified_reuse_.erase(owner->first);
                    formal_service_.erase(owner->first);
                    owner = formal_owners_.erase(owner);
                } else ++owner;
            }
            formal_refs_.erase(ref);
        }
        record_trace({"JOB_RETIRED",job.task_id,job.job_id,{},0,-1,time_us(),0,0,-1,0,
                      "accepted callbacks settled; buffers and live prediction state released"});
        if (scheduler_) scheduler_->discard_job(job.job_id);
        pending_backend_.erase(std::remove_if(pending_backend_.begin(), pending_backend_.end(),
            [&](auto* node) { return node->job_id == job.job_id; }), pending_backend_.end());
        if (job.tmpl->criticality == Criticality::LO && admitted_jobs_.count(job.job_id)) {
            auto& statistics = soft_statistics_[job.task_id];
            if (statistics.active) --statistics.active;
            RuntimeTraceRecord queue{"SOFT_QUEUE",job.task_id,job.job_id,{},0,-1,time_us()};
            queue.tags = {{"active",std::to_string(statistics.active)},
                {"completed",std::to_string(statistics.completed)},{"failed",std::to_string(statistics.failed)},
                {"response_total_us",std::to_string(statistics.response_total_us)},
                {"response_max_us",std::to_string(statistics.response_max_us)}};
            record_trace(std::move(queue));
        }
        templates_.erase(job.job_id);
        admitted_jobs_.erase(job.job_id);
        waiting_contexts_.erase(std::remove(waiting_contexts_.begin(), waiting_contexts_.end(), job.job_id), waiting_contexts_.end());
        iterator = active_jobs_.erase(iterator);
    }
}

void RuntimeManager::admit_waiting_contexts() {
    std::vector<NodeInstance*> ready;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        for (auto iterator = waiting_contexts_.begin(); iterator != waiting_contexts_.end();) {
            auto& job = *active_jobs_.at(*iterator);
            unsigned owners = 0;
            for (const auto& entry : active_jobs_)
                if (entry.second->task_id == job.task_id && admitted_jobs_.count(entry.first)) ++owners;
            if (job.tmpl->max_active_jobs && owners >= job.tmpl->max_active_jobs) { ++iterator; continue; }
            admitted_jobs_.insert(job.job_id);
            record_trace({"CONTEXT_ADMIT", job.task_id, job.job_id, {}, 0, -1, time_us()});
            for (auto& node : job.node_instances)
                if (node.second.state.load() == NodeState::READY) ready.push_back(&node.second);
            iterator = waiting_contexts_.erase(iterator);
        }
    }
    for (auto* node : ready) enqueue_node(node);
}

void RuntimeManager::try_dispatch() {
    if (trace_archive_ && !trace_failure_reported_) {
        const auto status = trace_archive_->stats();
        if (status.failed || status.lost) {
            trace_failure_reported_ = true;
            if (formal_) formal_->suspend_soft("experiment trace incomplete; archive capacity or I/O failure");
            record_trace({"TRACE_INCOMPLETE",{},{},{},0,-1,time_us(),0,0,-1,0,
                          "experiment record incomplete; Soft admission suspended"});
        }
    }
    if (formal_) {
        const auto begin = time_us();
        timespec service_before{};clock_gettime(CLOCK_THREAD_CPUTIME_ID,&service_before);
        const bool state_changed=formal_dirty_;
        try { formal_dispatch(); }
        catch (const std::exception& error) {
            formal_->suspend_soft(error.what());
            record_trace({"FORMAL_RUNTIME_BLOCKED",{},{},{},0,-1,time_us(),0,0,-1,0,error.what()});
        }
        const auto ended=time_us();const auto elapsed=std::max<int64_t>(0,ended-begin);
        timespec service_after{};clock_gettime(CLOCK_THREAD_CPUTIME_ID,&service_after);
        scheduler_service_us_+=std::max<int64_t>(0,(service_after.tv_sec-service_before.tv_sec)*1000000+(service_after.tv_nsec-service_before.tv_nsec)/1000);
        ++decision_histogram_[std::min<size_t>(1023,elapsed/25)];
        ++scheduler_calls_;scheduler_total_us_+=elapsed;scheduler_max_us_=std::max(scheduler_max_us_,static_cast<uint64_t>(elapsed));
        if((state_changed&&control_trace_dirty_)||ended-scheduler_last_report_us_>=1000000){
            RuntimeTraceRecord record{"SCHEDULER_DECISION",{},{},{},0,-1,ended,0,elapsed};
            record.tags={{"calls",std::to_string(scheduler_calls_)},{"total_us",std::to_string(scheduler_total_us_)},
                {"max_us",std::to_string(scheduler_max_us_)},{"aggregate_counters","true"}};
            record_trace(std::move(record));scheduler_last_report_us_=ended;
            control_trace_dirty_=false;
        }
        return;
    }
    if (!running_ || !scheduler_ || !dispatcher_) return;
    for (const auto& entry : dispatcher_->get_cpu_workers()) {
        const int resource = entry.first;
        if (!entry.second->is_idle()) continue;
        NodeInstance* node = scheduler_->peek_top(resource);
        if (!node) continue;
        if (active_jobs_.at(node->job_id)->state.load() != JobState::ACTIVE) {
            scheduler_->pop_top(resource);
            continue;
        }
        if (dispatcher_->has_backend(resource)) {
            if (node->deadline_monotonic_us && time_us() >= node->deadline_monotonic_us) {
                scheduler_->pop_top(resource);
                fail_job_submission(node, SubmitStatus::DEADLINE_EXPIRED);
                continue;
            }
            submit_node(node);
            if (node->state.load() != NodeState::READY) scheduler_->pop_top(resource);
        } else {
            scheduler_->pop_top(resource);
            node->state.store(NodeState::DISPATCHED);
            entry.second->submit(node);
        }
    }
    std::stable_sort(pending_backend_.begin(), pending_backend_.end(), [](auto* first, auto* second) {
        if (first->trace.task_priority != second->trace.task_priority)
            return first->trace.task_priority < second->trace.task_priority;
        return first->trace.t_ready_us < second->trace.t_ready_us;
    });
    for (auto iterator = pending_backend_.begin(); iterator != pending_backend_.end();) {
        auto* node = *iterator;
        if (active_jobs_.at(node->job_id)->state.load() != JobState::ACTIVE) {
            iterator = pending_backend_.erase(iterator);
            continue;
        }
        if (node->deadline_monotonic_us && time_us() >= node->deadline_monotonic_us) {
            fail_job_submission(node, SubmitStatus::DEADLINE_EXPIRED);
            iterator = pending_backend_.erase(iterator);
            continue;
        }
        submit_node(node);
        if (node->state.load() != NodeState::READY) iterator = pending_backend_.erase(iterator);
        else ++iterator;
    }
}

ReleaseTimer::ReleaseTimer(RuntimeManager* manager, const TaskTemplate* task, int periods,
                           PayloadFactory factory,int64_t window_end_us)
    : mgr_(manager), tmpl_(nullptr), payload_factory_(std::move(factory)), num_periods_(periods),window_end_us_(window_end_us) {
    if (!manager || !task || task->period_us <= 0 || task->offset_us < 0 || periods < 0)
        throw std::invalid_argument("invalid periodic release configuration");
    if(task->offset_us>INT64_MAX-manager->release_epoch_us()||
        (periods>0&&uint64_t(periods-1)>uint64_t(INT64_MAX-task->offset_us-manager->release_epoch_us())/task->period_us))
        throw std::invalid_argument("absolute periodic release time overflow");
    owned_template_ = std::make_shared<TaskTemplate>(*task);
    tmpl_ = owned_template_.get();
}
ReleaseTimer::~ReleaseTimer() { stop(); }
void ReleaseTimer::start() {
    if (running_.exchange(true)) return;
    if (thread_.joinable()) thread_.join();
    std::unique_lock<std::mutex> lock(wait_mutex_);
    startup_ready_ = false;
    thread_ = std::thread([this] { run(); });
    while(!wait_condition_.wait_for(lock,std::chrono::seconds(10),[this] { return startup_ready_; }))
        hc_runtime_diagnostic("RELEASE_START_HANDSHAKE_WAIT_OVER_10S",tmpl_->task_id.c_str());
    if (release_binding_.error) {
        running_ = false;
        lock.unlock();
        thread_.join();
        throw std::runtime_error("periodic release control affinity failed");
    }
}
void ReleaseTimer::stop() {
    if (thread_.joinable() && thread_.get_id() == std::this_thread::get_id())
        throw std::logic_error("ReleaseTimer cannot join its release thread");
    {
        std::lock_guard<std::mutex> lock(wait_mutex_);
        running_ = false;
    }
    wait_condition_.notify_all();
    if (thread_.joinable()) thread_.join();
}
void ReleaseTimer::run() {
    const auto binding = bind_current_thread(mgr_->control_binding().target);
    {
        std::lock_guard<std::mutex> lock(wait_mutex_);
        release_binding_ = binding;
        startup_ready_ = true;
    }
    wait_condition_.notify_all();
    std::cout << "[ReleaseTimer] target_core=" << binding.target << " actual_core=" << binding.actual
              << " affinity_error=" << binding.error << '\n';
    if (binding.error) return;
    const auto origin = std::chrono::steady_clock::time_point(
        std::chrono::microseconds(mgr_->release_epoch_us() + tmpl_->offset_us));
    for (int index = 0; running_ && index < num_periods_; ++index) {
        const auto release = origin + std::chrono::microseconds(index * tmpl_->period_us);
        if(window_end_us_&&std::chrono::duration_cast<std::chrono::microseconds>(release.time_since_epoch()).count()>=window_end_us_)break;
        {
            std::unique_lock<std::mutex> lock(wait_mutex_);
            if (wait_condition_.wait_until(lock, release, [this] { return !running_; })) break;
        }
        RuntimeEvent event;
        hc_runtime_diagnostic("RELEASE_PAYLOAD_BEGIN",tmpl_->task_id.c_str());
        if (payload_factory_) {
            try { event = payload_factory_(static_cast<uint64_t>(index + 1)); }
            catch (const std::exception& error) {
                std::cerr << "[ReleaseTimer] payload factory failed task=" << tmpl_->task_id << " error=" << error.what() << '\n';
                event.release_error = error.what();
            } catch (...) {
                std::cerr << "[ReleaseTimer] payload factory failed task=" << tmpl_->task_id << '\n';
                event.release_error = "payload factory threw an unknown exception";
            }
        }
        event.type = EventType::JOB_RELEASE;
        hc_runtime_diagnostic("RELEASE_PAYLOAD_END",tmpl_->task_id.c_str());
        event.job_id.clear();
        event.task_template = owned_template_;
        event.task_tmpl = nullptr;
        event.timestamp_us = std::chrono::duration_cast<std::chrono::microseconds>(release.time_since_epoch()).count();
        mgr_->post_event(std::move(event));
    }
}
