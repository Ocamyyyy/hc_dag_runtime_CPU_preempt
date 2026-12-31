#include "runtime/dispatcher.h"
#include <chrono>
#include <iostream>
#include "backend/fpga_backend.h"

namespace {
int64_t time_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

bool Dispatcher::supports_npu_compute_window(const NodeInstance& node) const {
    const auto backend=backends_.find(node.execution_resource());
    if(backend==backends_.end())return false;
    const auto& model=*node.tmpl;
    return backend->second->supports_npu_compute_window({model.node_type,node.execution_resource(),
        model.assigned_cpu_core,model.assigned_region_id,model.function_id,model.configuration_id});
}

RpHandoffRole Dispatcher::rp_handoff_role(const NodeInstance& node) const {
    const auto backend=backends_.find(node.execution_resource());
    if(backend==backends_.end())return RpHandoffRole::NONE;
    const auto& model=*node.tmpl;
    return backend->second->rp_handoff_role({model.node_type,node.execution_resource(),model.assigned_cpu_core,
        model.assigned_region_id,model.function_id,model.configuration_id});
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

bool Dispatcher::supports_preemption(int resource, int function) const {
    const auto backend = backends_.find(resource);
    return backend != backends_.end() && backend->second->supports_preemption(function);
}

int Dispatcher::cpu_core(int resource) const {
    const auto worker = cpu_workers_.find(resource);
    return worker == cpu_workers_.end() ? -1 : worker->second->get_core();
}

std::optional<RpStateSnapshot> Dispatcher::rp_state(int resource, int rp) const {
    const auto backend = backends_.find(resource);
    if (backend == backends_.end()) return {};
    const auto fpga = std::dynamic_pointer_cast<FpgaBackend>(backend->second);
    return fpga ? fpga->get_rp_state(resource,rp) : std::nullopt;
}

bool Dispatcher::verify_residency(NodeInstance* node,uint64_t identity){
    const auto backend=backends_.find(node->execution_resource());
    const auto fpga=backend==backends_.end()?nullptr:std::dynamic_pointer_cast<FpgaBackend>(backend->second);
    if(!fpga)return false;
    ReconfigurationRequest request{identity,node->execution_resource(),node->tmpl->assigned_region_id,node->tmpl->function_id,node->tmpl->configuration_id,0};
    return fpga->verify_residency_async(request,[manager=mgr_,job=node->job_id,name=node->node_id,identity](FpgaDriverResult result){
        RuntimeEvent event;event.type=EventType::RESIDENCY_COMPLETE;event.job_id=job;event.node_id=name;
        event.residency_request_id=identity;event.residency_result=std::move(result);manager->post_event(std::move(event));
    });
}

ReconfigurationSubmitStatus Dispatcher::configure(NodeInstance* node, uint64_t identity) {
    const auto backend = backends_.find(node->tmpl->assigned_resource_id);
    const auto fpga = backend == backends_.end() ? nullptr : std::dynamic_pointer_cast<FpgaBackend>(backend->second);
    if (!fpga) return ReconfigurationSubmitStatus::INVALID_REQUEST;
    ReconfigurationRequest request;
    request.configuration_request_id = identity;
    request.resource_id = node->tmpl->assigned_resource_id;
    request.rp_id = node->tmpl->assigned_region_id;
    request.function_id = node->tmpl->function_id;
    request.bitstream_id = node->tmpl->configuration_id;
    request.expected_config_us = node->tmpl->conservative_reconfiguration_us;
    return fpga->configure(std::move(request),[manager=mgr_,job=node->job_id,name=node->node_id](ReconfigurationResult result) {
        RuntimeEvent event;
        event.type = EventType::CONFIG_COMPLETE;
        event.job_id = job; event.node_id = name;
        event.configuration_result = std::move(result);
        manager->post_event(std::move(event));
    });
}

BackendSubmission Dispatcher::submit_fpga(NodeInstance* node) {
    return submit_execution(node);
}

BackendSubmission Dispatcher::submit_execution(NodeInstance* node) {
    const auto backend = backends_.find(node->execution_resource());
    if (backend == backends_.end() || !backend->second)
        return {SubmitStatus::NOT_INITIALIZED, 0};
    ExecutionRequest request;
    request.request_id = next_request_id_.fetch_add(1);
    request.retain_output_ownership = mgr_->uses_logical_budgets();
    if (node->tmpl->node_type == NodeType::CPU && mgr_->uses_logical_budgets())
        request.logical_cpu_budget_us = node->tmpl->wcet_us;
    request.job_id = node->job_id;
    request.node_id = node->node_id;
    request.target = {node->tmpl->node_type, node->execution_resource(),
                      node->execution_cpu(), node->tmpl->assigned_region_id,
                      node->tmpl->function_id, node->tmpl->configuration_id};
    request.expected_exec_us = std::max(0, node->tmpl->accel_exec_us);
    request.payload = node->execution_payload;
    request.priority = node->trace.task_priority;
    request.rp_transfer_granted=node->trace.rp_transfer_granted;
    request.on_progress = [manager=mgr_](ExecutionProgress progress) {
        RuntimeEvent event;
        event.type = EventType::CPU_PROGRESS;
        event.job_id = progress.job_id; event.node_id = progress.node_id;
        event.progress = std::move(progress);
        manager->post_event(std::move(event));
    };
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
