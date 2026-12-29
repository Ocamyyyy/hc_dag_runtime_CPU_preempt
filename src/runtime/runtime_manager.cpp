#include "runtime/runtime_manager.h"
#include "scheduling/scheduler.h"
#include "runtime/dispatcher.h"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <pthread.h>
#include <sched.h>
#include <sstream>
#include <stdexcept>

namespace {
int64_t time_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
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

std::optional<RuntimeJobOutcome> RuntimeManager::get_job_outcome(const std::string& id) const {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    const auto outcome = job_outcomes_.find(id);
    return outcome == job_outcomes_.end() ? std::nullopt
                                         : std::optional<RuntimeJobOutcome>(outcome->second);
}

void RuntimeManager::post_event(RuntimeEvent event) {
    if (event.type == EventType::JOB_RELEASE && event.timestamp_us == 0) event.timestamp_us = time_us();
    if (event.type == EventType::JOB_RELEASE && event.task_tmpl && !event.task_template) {
        event.task_template = std::make_shared<TaskTemplate>(*event.task_tmpl);
        event.task_tmpl = event.task_template.get();
    }
    {
        std::lock_guard<std::mutex> lock(eq_mutex_);
        if (event.type == EventType::JOB_RELEASE && event.job_id.empty()) {
            if (!event.task_template || event.task_template->task_id.empty()) return;
            auto& sequence = periodic_sequences_[event.task_template->task_id];
            do { event.job_id = event.task_template->task_id + "_job" + std::to_string(++sequence); }
            while (seen_release_ids_.count(event.job_id));
        }
        if (event.type == EventType::JOB_RELEASE &&
            (event.job_id.empty() || !seen_release_ids_.insert(event.job_id).second)) return;
        eq_.push(std::move(event));
    }
    eq_cv_.notify_one();
}

void RuntimeManager::start() {
    if (running_.exchange(true)) return;
    std::unique_lock<std::mutex> startup(startup_mutex_);
    startup_ready_ = false;
    start_time_us_ = time_us();
    thread_ = std::thread([this] { event_loop(); });
    startup_cv_.wait(startup, [this] { return startup_ready_; });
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
    if (dispatcher_) dispatcher_->shutdown();
    RuntimeEvent event;
    event.type = EventType::SHUTDOWN;
    post_event(std::move(event));
    if (thread_.joinable()) thread_.join();
    if (scheduler_) scheduler_->clear();
    pending_backend_.clear();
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
    while (true) {
        std::optional<RuntimeEvent> event;
        {
            std::unique_lock<std::mutex> lock(eq_mutex_);
            eq_cv_.wait_for(lock, std::chrono::milliseconds(1), [this] { return !eq_.empty(); });
            if (!eq_.empty()) {
                event = std::move(eq_.front());
                eq_.pop();
            }
        }
        if (event) {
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
            if (event->type == EventType::JOB_RELEASE) handle_job_release(*event);
            if (event->type == EventType::NODE_COMPLETE) handle_node_complete(*event);
            if (event->type == EventType::RESOURCE_IDLE) handle_resource_idle(*event);
            if (event->type == EventType::CPU_PROGRESS) formal_progress(*event);
            if (event->type == EventType::CONFIG_COMPLETE) formal_configured(*event);
        }
        if (running_) try_dispatch();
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
    const auto submission_start = time_us();
    const auto submission = dispatcher_->submit_execution(node);
    const auto submission_us = time_us()-submission_start;
    if (submission.status == SubmitStatus::RESOURCE_BUSY) return;
    if (submission.status != SubmitStatus::ACCEPTED) {
        fail_job_submission(node, submission.status);
        return;
    }
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    node->state.store(NodeState::DISPATCHED);
    node->trace.t_dispatch_us = node->trace.t_queue_enter_us = time_us();
    node->trace.request_id = submission.request_id;
    node->trace.backend_name = submission.backend_name;
    node->trace.resource_id = node->execution_resource();
    in_flight_executions_.emplace(submission.request_id,
                                 InFlightExecution{node->job_id, node->node_id});
    RuntimeTraceRecord submitted{"SUBMIT", node->tmpl->task_id, node->job_id, node->node_id,
                  submission.request_id, node->execution_resource(), time_us(),
                  node->tmpl->wcet_us};
    if (node->execution_payload) submitted.tags = node->execution_payload->trace_tags;
    submitted.tags["backend_name"] = submission.backend_name;
    submitted.tags["submit_call_us"] = std::to_string(submission_us);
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
        outcome.finish_monotonic_us = std::max(outcome.finish_monotonic_us, entry.second.trace.t_finish_us);
        if (entry.second.state.load() == NodeState::DISPATCHED) ++outcome.unsettled_nodes;
    }
    const auto previous = job_outcomes_.find(job.job_id);
    if (previous == job_outcomes_.end())
        record_trace({state == JobState::COMPLETED ? "JOB_COMPLETE" : "JOB_FAIL",
                      job.task_id, job.job_id, {}, 0, -1, time_us()});
    else if (previous->second.unsettled_nodes && !outcome.unsettled_nodes)
        record_trace({"JOB_SETTLED", job.task_id, job.job_id, {}, 0, -1, time_us()});
    job_outcomes_[job.job_id] = std::move(outcome);
}

void RuntimeManager::handle_job_release(const RuntimeEvent& event) {
    if ((!event.task_tmpl && !event.task_template) || (!scheduler_ && !formal_) || !dispatcher_) return;
    std::vector<NodeInstance*> ready;
    bool admitted = true;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        if (active_jobs_.count(event.job_id) || job_outcomes_.count(event.job_id)) return;
        std::shared_ptr<const TaskTemplate> prototype = event.task_template
            ? event.task_template : std::make_shared<TaskTemplate>(*event.task_tmpl);
        if (prototype->max_active_jobs) {
            unsigned owners = 0;
            for (const auto& entry : active_jobs_)
                if (entry.second->task_id == prototype->task_id && admitted_jobs_.count(entry.first)) ++owners;
            if (owners >= prototype->max_active_jobs) {
                waiting_contexts_.push_back(event.job_id);
                admitted = false;
            }
        }
        templates_[event.job_id] = prototype;
        auto job = std::make_unique<JobInstance>(event.job_id, prototype.get(),
                                                std::max<int64_t>(0,event.timestamp_us-start_time_us_),
                                                prototype->deadline_us);
        ready = get_initial_ready_nodes(*job);
        for (auto& entry : job->node_instances) {
            auto payload = event.node_payloads.find(entry.first);
            entry.second.execution_payload = payload == event.node_payloads.end()
                ? event.execution_payload : payload->second;
            entry.second.deadline_monotonic_us = prototype->deadline_us > 0 ? start_time_us_ + job->absolute_deadline_us : 0;
        }
        active_jobs_[event.job_id] = std::move(job);
        if (formal_ && !formal_release(*active_jobs_.at(event.job_id))) {
            active_jobs_.at(event.job_id)->state.store(JobState::FAILED);
            save_job_outcome(*active_jobs_.at(event.job_id),JobState::FAILED);
            admitted = false;
        }
        if (admitted) admitted_jobs_.insert(event.job_id);
        ++jobs_released_;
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
            in_flight_executions_.erase(flight);
            success = result.status == ExecutionStatus::SUCCEEDED;
            node.trace.error_code = result.error_code;
            node.trace.error_message = result.error_message;
            node.trace.completed_frames = result.completed_frames;
            node.trace.buffers_quarantined = result.buffers_quarantined;
            node.trace.driver_cpu_core = result.driver_cpu_core;
            node.trace.processor_service_us = result.processor_service_us;
            node.trace.actual_cpu_core = node.tmpl->node_type == NodeType::CPU
                ? result.actual_target.cpu_core : -1;
            node.trace.t_finish_us = result.end_time_us;
            node.trace.total_node_us = result.actual_exec_us;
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
        completion.tags["backend_name"] = node.trace.backend_name;
        completion.tags["dependency_advance_source"] = "actual_execution_completion";
        completion.tags["dag_advance_allowed"] = success && job.state.load() == JobState::ACTIVE ? "true" : "false";
        completion.tags["function_id"] = std::to_string(node.tmpl->function_id);
        completion.tags["rp_id"] = std::to_string(node.tmpl->assigned_region_id);
        completion.tags["configuration_id"] = std::to_string(node.tmpl->configuration_id);
        record_trace(std::move(completion));
        if (formal_) formal_completed(node,success);
        const auto measured = node.tmpl->node_type == NodeType::CPU ? node.trace.processor_service_us : node.trace.total_node_us;
        if (node.tmpl->wcet_us > 0 && measured > node.tmpl->wcet_us)
            record_trace({"BUDGET_OVERRUN_OBSERVED", job.task_id, node.job_id, node.node_id,
                          node.trace.request_id, node.tmpl->assigned_resource_id, time_us(), node.tmpl->wcet_us,
                          measured, node.trace.processor_service_us, 0, "observed only; BaselineScheduler is not Hard-Safe"});
        if (job.state.load() != JobState::ACTIVE) {
            save_job_outcome(job, job.state.load());
            return;
        }
        if (!success) {
            job.state.store(JobState::FAILED);
            save_job_outcome(job, JobState::FAILED);
            return;
        }
        ready = advance_dag(job, node.node_id, time_us());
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

void RuntimeManager::handle_resource_idle(const RuntimeEvent&) { try_dispatch(); }

void RuntimeManager::retire_terminal_jobs() {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    for (auto iterator = active_jobs_.begin(); iterator != active_jobs_.end();) {
        auto& job = *iterator->second;
        const bool outstanding = std::any_of(job.node_instances.begin(), job.node_instances.end(),
            [](const auto& entry) { return entry.second.state.load() == NodeState::DISPATCHED; });
        const bool configuring = std::any_of(formal_configurations_.begin(),formal_configurations_.end(),
            [&](const auto& entry) { return entry.second.first == job.job_id; });
        if (job.state.load() == JobState::ACTIVE || outstanding || configuring) { ++iterator; continue; }
        if (scheduler_) scheduler_->discard_job(job.job_id);
        pending_backend_.erase(std::remove_if(pending_backend_.begin(), pending_backend_.end(),
            [&](auto* node) { return node->job_id == job.job_id; }), pending_backend_.end());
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
    if (formal_) {
        try { formal_dispatch(); }
        catch (const std::exception& error) {
            formal_->suspend_soft(error.what());
            record_trace({"FORMAL_RUNTIME_BLOCKED",{},{},{},0,-1,time_us(),0,0,-1,0,error.what()});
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
                           PayloadFactory factory)
    : mgr_(manager), tmpl_(nullptr), payload_factory_(std::move(factory)), num_periods_(periods) {
    if (!manager || !task || task->period_us <= 0 || task->offset_us < 0 || periods < 0)
        throw std::invalid_argument("invalid periodic release configuration");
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
    wait_condition_.wait(lock,[this] { return startup_ready_; });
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
        {
            std::unique_lock<std::mutex> lock(wait_mutex_);
            if (wait_condition_.wait_until(lock, release, [this] { return !running_; })) break;
        }
        RuntimeEvent event;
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
        event.job_id.clear();
        event.task_template = owned_template_;
        event.task_tmpl = nullptr;
        event.timestamp_us = std::chrono::duration_cast<std::chrono::microseconds>(release.time_since_epoch()).count();
        mgr_->post_event(std::move(event));
    }
}
