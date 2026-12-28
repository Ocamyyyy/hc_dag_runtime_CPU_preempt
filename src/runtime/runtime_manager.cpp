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
                for (const auto& deferred : deferred_releases_) {
                    auto job = std::make_unique<JobInstance>(deferred.job_id,deferred.task_template.get(),
                        std::max<int64_t>(0,deferred.timestamp_us-start_time_us_),deferred.task_template->deadline_us);
                    job->state.store(JobState::FAILED);
                    for (auto& node : job->node_instances) {
                        node.second.trace.final_state = NodeState::FAILED;
                        node.second.trace.error_code = static_cast<int>(ExecutionError::CANCELLED);
                        node.second.trace.error_message = "runtime stopped while waiting for a Job context";
                        node.second.trace.t_finish_us = time_us();
                    }
                    save_job_outcome(*job,JobState::FAILED);
                }
                deferred_releases_.clear();
                deferred_release_ids_.clear();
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
            if (event->type == EventType::JOB_RELEASE && running_) handle_job_release(*event);
            if (event->type == EventType::NODE_COMPLETE) handle_node_complete(*event);
            if (event->type == EventType::RESOURCE_IDLE) handle_resource_idle(*event);
        }
        if (running_) try_dispatch();
        retire_terminal_jobs();
        if (running_ && !deferred_releases_.empty()) {
            auto releases = std::move(deferred_releases_);
            deferred_releases_.clear();
            for (const auto& release : releases) {
                deferred_release_ids_.erase(release.job_id);
                handle_job_release(release);
            }
        }
    }
}

void RuntimeManager::enqueue_node(NodeInstance* node) {
    if (!running_) return;
    if (node->tmpl->node_type == NodeType::CPU) scheduler_->enqueue(node);
    else if (node->tmpl->node_type == NodeType::FPGA || node->tmpl->node_type == NodeType::NPU)
        pending_backend_.push_back(node);
    else fail_job_submission(node, SubmitStatus::UNSUPPORTED_TARGET);
}

void RuntimeManager::submit_node(NodeInstance* node) {
    const auto submission = dispatcher_->submit_execution(node);
    if (submission.status == SubmitStatus::RESOURCE_BUSY) return;
    if (submission.status != SubmitStatus::ACCEPTED) {
        fail_job_submission(node, submission.status);
        return;
    }
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    node->state.store(NodeState::DISPATCHED);
    node->trace.t_dispatch_us = node->trace.t_queue_enter_us = time_us();
    node->trace.request_id = submission.request_id;
    in_flight_executions_.emplace(submission.request_id,
                                 InFlightExecution{node->job_id, node->node_id});
}

void RuntimeManager::fail_job_submission(NodeInstance* node, SubmitStatus status) {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    auto& job = *active_jobs_.at(node->job_id);
    node->state.store(NodeState::FAILED);
    node->trace.final_state = NodeState::FAILED;
    node->trace.t_finish_us = time_us();
    node->trace.error_code = status == SubmitStatus::DEADLINE_EXPIRED
        ? static_cast<int>(ExecutionError::DEADLINE_EXPIRED)
        : static_cast<int>(status);
    job.state.store(JobState::FAILED);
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
    outcome.deadline_monotonic_us = start_time_us_ + job.absolute_deadline_us;
    for (const auto& entry : job.node_instances) {
        outcome.node_traces.emplace(entry.first, entry.second.trace);
        outcome.finish_monotonic_us = std::max(outcome.finish_monotonic_us, entry.second.trace.t_finish_us);
        if (entry.second.state.load() == NodeState::DISPATCHED) ++outcome.unsettled_nodes;
    }
    job_outcomes_[job.job_id] = std::move(outcome);
}

void RuntimeManager::handle_job_release(const RuntimeEvent& event) {
    if ((!event.task_tmpl && !event.task_template) || !scheduler_ || !dispatcher_) return;
    std::vector<NodeInstance*> ready;
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        if (active_jobs_.count(event.job_id) || job_outcomes_.count(event.job_id) ||
            deferred_release_ids_.count(event.job_id)) return;
        std::shared_ptr<const TaskTemplate> prototype = event.task_template
            ? event.task_template : std::make_shared<TaskTemplate>(*event.task_tmpl);
        if (prototype->max_active_jobs) {
            unsigned owners = 0;
            for (const auto& entry : active_jobs_)
                if (entry.second->task_id == prototype->task_id) ++owners;
            if (owners >= prototype->max_active_jobs) {
                auto deferred = event;
                deferred.task_template = prototype;
                deferred.task_tmpl = nullptr;
                deferred_releases_.push_back(std::move(deferred));
                deferred_release_ids_.insert(event.job_id);
                return;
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
            entry.second.deadline_monotonic_us = start_time_us_ + job->absolute_deadline_us;
        }
        active_jobs_[event.job_id] = std::move(job);
    }
    for (auto* node : ready) {
        node->trace.t_ready_us = time_us();
        enqueue_node(node);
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
                result.actual_target.resource_id != node.tmpl->assigned_resource_id ||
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
    for (auto* node : ready) enqueue_node(node);
}

void RuntimeManager::handle_resource_idle(const RuntimeEvent&) { try_dispatch(); }

void RuntimeManager::retire_terminal_jobs() {
    std::lock_guard<std::mutex> lock(jobs_mutex_);
    for (auto iterator = active_jobs_.begin(); iterator != active_jobs_.end();) {
        auto& job = *iterator->second;
        const bool outstanding = std::any_of(job.node_instances.begin(), job.node_instances.end(),
            [](const auto& entry) { return entry.second.state.load() == NodeState::DISPATCHED; });
        if (job.state.load() == JobState::ACTIVE || outstanding) { ++iterator; continue; }
        if (scheduler_) scheduler_->discard_job(job.job_id);
        pending_backend_.erase(std::remove_if(pending_backend_.begin(), pending_backend_.end(),
            [&](auto* node) { return node->job_id == job.job_id; }), pending_backend_.end());
        templates_.erase(job.job_id);
        iterator = active_jobs_.erase(iterator);
    }
}

void RuntimeManager::try_dispatch() {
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

ReleaseTimer::ReleaseTimer(RuntimeManager* manager, const TaskTemplate* task, int periods)
    : mgr_(manager), tmpl_(task), num_periods_(periods) {}
void ReleaseTimer::start() { running_ = true; thread_ = std::thread([this] { run(); }); }
void ReleaseTimer::stop() { running_ = false; if (thread_.joinable()) thread_.join(); }
void ReleaseTimer::run() {
    const auto origin = std::chrono::steady_clock::now() + std::chrono::microseconds(tmpl_->offset_us);
    for (int index = 0; running_ && index < num_periods_; ++index) {
        std::this_thread::sleep_until(origin + std::chrono::microseconds(index * tmpl_->period_us));
        if (!running_) break;
        RuntimeEvent event;
        event.type = EventType::JOB_RELEASE;
        event.job_id = tmpl_->task_id + "_job" + std::to_string(++counter_);
        event.task_tmpl = tmpl_;
        mgr_->post_event(std::move(event));
    }
}
