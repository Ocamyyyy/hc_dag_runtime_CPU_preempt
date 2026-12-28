#include "runtime/dispatcher.h"
#include <chrono>
#include <iostream>

namespace {
int64_t time_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

void CpuWorker::submit(NodeInstance* node) {
    if (!node || !mgr_) return;
    const bool posted = post(node->trace.task_priority, [this, node] {
        const auto start = time_us();
        bool success = false;
        if (executor_ && get_affinity_error() == 0) {
            try { success = executor_(*node); } catch (...) { success = false; }
        }
        RuntimeEvent event;
        event.type = EventType::NODE_COMPLETE;
        event.job_id = node->job_id;
        event.node_id = node->node_id;
        event.node_succeeded = success;
        event.node_error_code = get_affinity_error();
        event.execution_start_us = start;
        event.execution_end_us = time_us();
        mgr_->post_event(std::move(event));
    });
    if (!posted) {
        RuntimeEvent event;
        event.type = EventType::NODE_COMPLETE;
        event.job_id = node->job_id;
        event.node_id = node->node_id;
        event.node_succeeded = false;
        mgr_->post_event(std::move(event));
    }
}

Dispatcher::Dispatcher(RuntimeManager* manager) : mgr_(manager) {}

void Dispatcher::register_cpu_worker(int resource, std::shared_ptr<CpuWorker> worker) {
    cpu_workers_[resource] = std::move(worker);
}

void Dispatcher::register_execution_backend(int resource,
                                           std::shared_ptr<ExecutionBackend> backend) {
    if (auto cpu = std::dynamic_pointer_cast<CpuBackend>(backend))
        cpu_workers_[resource] = cpu->worker();
    backends_[resource] = std::move(backend);
}

bool Dispatcher::has_backend(int resource) const {
    return backends_.count(resource) != 0;
}

BackendSubmission Dispatcher::submit_fpga(NodeInstance* node) {
    return submit_execution(node);
}

BackendSubmission Dispatcher::submit_execution(NodeInstance* node) {
    const auto backend = backends_.find(node->tmpl->assigned_resource_id);
    if (backend == backends_.end() || !backend->second)
        return {SubmitStatus::NOT_INITIALIZED, 0};
    ExecutionRequest request;
    request.request_id = next_request_id_.fetch_add(1);
    request.job_id = node->job_id;
    request.node_id = node->node_id;
    request.target = {node->tmpl->node_type, node->tmpl->assigned_resource_id,
                      node->tmpl->assigned_cpu_core, node->tmpl->assigned_region_id,
                      node->tmpl->function_id, node->tmpl->configuration_id};
    request.expected_exec_us = std::max(0, node->tmpl->accel_exec_us);
    request.payload = node->execution_payload;
    request.priority = node->trace.task_priority;
    request.deadline_monotonic_us = node->deadline_monotonic_us;
    const uint64_t identity = request.request_id;
    const auto status = backend->second->submit(std::move(request), [manager = mgr_](ExecutionResult result) {
        RuntimeEvent event;
        event.type = EventType::NODE_COMPLETE;
        event.job_id = result.job_id;
        event.node_id = result.node_id;
        event.execution_result = std::move(result);
        manager->post_event(std::move(event));
    });
    return {status, identity, backend->second->backend_name()};
}

void Dispatcher::shutdown() {
    for (auto& entry : backends_) if (entry.second) entry.second->shutdown();
    for (auto& entry : cpu_workers_) if (entry.second) entry.second->stop();
}
