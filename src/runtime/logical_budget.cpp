#include "runtime/runtime_manager.h"
#include <algorithm>
#include <chrono>
#include <stdexcept>

namespace {
int64_t clock_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

void RuntimeManager::set_timing_mode(RuntimeTimingMode mode) {
    if (running_ || thread_.joinable()) throw std::logic_error("set timing mode before Runtime start");
    timing_mode_ = mode;
}

void RuntimeManager::drain_budget_boundaries() {
    while(!quantized_completions_.empty() && quantized_completions_.begin()->first<=clock_us()) {
        auto event=std::move(quantized_completions_.begin()->second);
        quantized_completions_.erase(quantized_completions_.begin());
        if(event.type==EventType::NODE_COMPLETE)handle_node_complete(event);
        else if(event.type==EventType::CONFIG_COMPLETE)formal_configured(event);
        else if(event.type==EventType::CPU_PROGRESS)formal_progress(event);
    }
}

bool RuntimeManager::hold_execution_result(const RuntimeEvent& event, NodeInstance& node) {
    if (!formal_ || !uses_logical_budgets()) return false;
    const auto& result = *event.execution_result;
    if (event.logical_release) return !physical_execution_seen_.count(result.request_id);
    if (!physical_execution_seen_.insert(result.request_id).second) return true;
    RuntimeTraceRecord physical{"BACKEND_COMPLETE",node.tmpl->task_id,node.job_id,node.node_id,
        result.request_id,node.execution_resource(),clock_us(),node.tmpl->wcet_us,
        result.actual_exec_us,result.processor_service_us,result.error_code,result.error_message};
    physical.start_monotonic_us = result.start_time_us;
    physical.finish_monotonic_us = result.end_time_us;
    physical.actual_cpu_core = result.actual_target.cpu_core;
    physical.tags = {{"backend_status",std::to_string(static_cast<int>(result.status))},
        {"dag_advance_allowed","false"}, {"timing_mode","CONSERVATIVE_COMPATIBLE"}};
    const auto timings=execution_timing_tags(result.timing);
    physical.tags.insert(timings.begin(),timings.end());
    record_trace(std::move(physical));
    if (result.status != ExecutionStatus::SUCCEEDED) return false;
    if (node.tmpl->node_type == NodeType::CPU) {
        if (cpu_budget_ready_.count(result.request_id)) return false;
        physical_completions_[result.request_id] = event;
        return true;
    }
    if (!running_) return false;
    const auto unit = formal_->contract().tick_ns/1000;
    const auto begin = std::max(node.trace.t_dispatch_us,result.start_time_us);
    const auto elapsed = begin-start_time_us_+node.tmpl->wcet_us;
    const auto end_tick = elapsed/unit + (elapsed%unit != 0);
    const auto boundary = start_time_us_+end_tick*unit;
    auto& flight = formal_devices_.at(node.execution_resource());
    flight.end = std::max(flight.end,end_tick);
    if (boundary <= clock_us()) return false;
    auto released = event;
    released.logical_release = true;
    released.timestamp_us = boundary;
    quantized_completions_.emplace(boundary,std::move(released));
    record_trace({"LOGICAL_DEVICE_HOLD",node.tmpl->task_id,node.job_id,node.node_id,result.request_id,
        node.execution_resource(),clock_us(),node.tmpl->wcet_us,0,-1,0,"actual API finished; logical resource remains reserved"});
    return true;
}

bool RuntimeManager::hold_configuration_result(const RuntimeEvent& event, NodeInstance& node) {
    if (!uses_logical_budgets()) return false;
    const auto& result = *event.configuration_result;
    if (event.logical_release) return !physical_configuration_seen_.count(result.configuration_request_id);
    if (!physical_configuration_seen_.insert(result.configuration_request_id).second) return true;
    if (result.status != ReconfigurationStatus::SUCCEEDED || !running_) return false;
    RuntimeTraceRecord physical{"CONFIG_COMPLETE",node.tmpl->task_id,node.job_id,node.node_id,
        result.configuration_request_id,result.resource_id,result.end_time_us,
        node.tmpl->conservative_reconfiguration_us,result.actual_config_us};
    physical.start_monotonic_us = result.start_time_us;
    physical.finish_monotonic_us = result.end_time_us;
    physical.tags = {{"rp_id",std::to_string(result.rp_id)}, {"function_id",std::to_string(result.function_id)},
        {"bitstream_id",std::to_string(result.bitstream_id)}, {"dag_advance_allowed","false"},
        {"experimental_npu_dpr",result.experimental_npu_dpr?"true":"false"},
        {"npu_session_at_submit",result.npu_session_at_submit?"true":"false"},
        {"npu_call_active_at_submit",result.npu_call_active_at_submit?"true":"false"},
        {"physical_compute_configuration_overlap","NOT_ESTABLISHED"}};
    const auto ref = *formal_ref(node);
    const auto& demand = formal_->contract().tasks.at(ref.task).nodes.at(ref.node);
    const auto unit = formal_->contract().tick_ns/1000;
    formal_->record_overrun(ref,(result.actual_config_us+unit-1)/unit,demand.reconfiguration);
    const auto elapsed = std::max(node.trace.configuration_submit_us,result.start_time_us)-start_time_us_+
                         node.tmpl->conservative_reconfiguration_us;
    const auto end_tick = elapsed/unit + (elapsed%unit != 0);
    auto& flight = formal_devices_.at(node.execution_resource());
    flight.rec_end = std::max(flight.rec_end,end_tick);
    flight.end = std::max(flight.end,end_tick+demand.execution);
    const auto boundary = start_time_us_+end_tick*unit;
    if (boundary <= clock_us()) return false;
    physical.tags["logical_budget_held"] = "true";
    record_trace(std::move(physical));
    auto released = event;
    released.logical_release = true;
    released.timestamp_us = boundary;
    quantized_completions_.emplace(boundary,std::move(released));
    return true;
}
