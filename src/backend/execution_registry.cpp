#include "backend/execution_registry.h"
#include <algorithm>

namespace {
bool parameters_match(const std::vector<ParameterConstraint>& constraints,
                      const InvocationPayload& payload) {
    for (const auto& constraint : constraints) {
        const auto value = payload.parameters.find(constraint.name);
        if (value == payload.parameters.end() || value->second < constraint.minimum ||
            value->second > constraint.maximum) return false;
    }
    return true;
}

bool buffers_match(const std::vector<std::string>& formats,
                   const std::vector<BufferView>& buffers, BufferAccess access) {
    if (formats.size() != buffers.size()) return false;
    for (std::size_t index = 0; index < formats.size(); ++index) {
        const auto& view = buffers[index];
        if (view.format != formats[index] || view.buffer_id.empty() ||
            view.access != access || !view.storage || !view.length ||
            view.offset > view.storage->capacity() ||
            view.length > view.storage->capacity() - view.offset) return false;
    }
    return true;
}
}

std::vector<ResourceCapability> ExecutionRegistry::capabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return capabilities_;
}

bool ExecutionRegistry::add_function(FunctionDefinition definition) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (frozen_ || definition.function_id < 0 || definition.symbol.empty() ||
        definition.contract_version.empty()) return false;
    for (const auto& entry : functions_)
        if (entry.function_id == definition.function_id) return false;
    for (const auto& constraint : definition.parameters)
        if (constraint.minimum > constraint.maximum) return false;
    functions_.push_back(std::move(definition));
    return true;
}

bool ExecutionRegistry::add_implementation(FunctionImplementation implementation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (frozen_ || implementation.implementation_id.empty() ||
        (implementation.device != NodeType::CPU && implementation.device != NodeType::FPGA &&
         implementation.device != NodeType::NPU) ||
        (implementation.device == NodeType::CPU && !implementation.execute)||
        (implementation.independent_npu_compute&&implementation.device!=NodeType::FPGA)||
        (implementation.rp_handoff_role!=RpHandoffRole::NONE&&implementation.device!=NodeType::FPGA)) return false;
    for (const auto& entry : implementations_)
        if (entry.function_id == implementation.function_id &&
            entry.device == implementation.device) return false;
    implementations_.push_back(std::move(implementation));
    return true;
}

bool ExecutionRegistry::add_capability(ResourceCapability capability) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (frozen_ || capability.resource_id < 0 || capability.function_id < 0 ||
        capability.serialization_domain.empty()) return false;
    for (const auto& constraint : capability.parameters)
        if (constraint.minimum > constraint.maximum) return false;
    for (const auto& entry : capabilities_)
        if (entry.resource_id == capability.resource_id && entry.kind != capability.kind) return false;
    if (capability.kind == ResourceKind::CPU && (capability.cpu_core < 0 ||
        capability.rp_id != -1 || capability.configuration_id != -1)) return false;
    if ((capability.kind == ResourceKind::STATIC_FPGA || capability.kind == ResourceKind::STATIC_NPU) &&
        (capability.rp_id != -1 || capability.configuration_id != -1)) return false;
    if (capability.kind == ResourceKind::DFX_RP &&
        (capability.rp_id < 0 || capability.configuration_id < 0)) return false;
    for (const auto& entry : capabilities_)
        if (entry.resource_id == capability.resource_id && entry.rp_id == capability.rp_id &&
            entry.function_id == capability.function_id &&
            entry.configuration_id == capability.configuration_id) return false;
    capabilities_.push_back(std::move(capability));
    return true;
}

bool ExecutionRegistry::freeze() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& implementation : implementations_) {
        if (std::none_of(functions_.begin(), functions_.end(), [&](const auto& entry) {
                return entry.function_id == implementation.function_id;
            })) return false;
    }
    for (const auto& capability : capabilities_) {
        const NodeType type = capability.kind == ResourceKind::CPU ? NodeType::CPU :
            capability.kind == ResourceKind::STATIC_NPU ? NodeType::NPU : NodeType::FPGA;
        if (std::none_of(implementations_.begin(), implementations_.end(), [&](const auto& entry) {
                return entry.function_id == capability.function_id && entry.device == type;
            })) return false;
    }
    for (const auto& capability : capabilities_)
        if (!domains_.count(capability.serialization_domain))
            domains_[capability.serialization_domain] = std::make_shared<std::atomic<bool>>(false);
    frozen_ = true;
    return true;
}

std::shared_ptr<void> ExecutionRegistry::try_acquire_domain(const ExecutionTarget& target) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!frozen_) return {};
    for (const auto& capability : capabilities_) {
        const NodeType type = capability.kind == ResourceKind::CPU ? NodeType::CPU :
            capability.kind == ResourceKind::STATIC_NPU ? NodeType::NPU : NodeType::FPGA;
        if (capability.resource_id != target.resource_id || capability.rp_id != target.rp_id ||
            capability.function_id != target.function_id ||
            capability.configuration_id != target.configuration_id || type != target.node_type) continue;
        auto flag = domains_.at(capability.serialization_domain);
        bool expected = false;
        if (!flag->compare_exchange_strong(expected, true)) return {};
        return std::shared_ptr<void>(flag.get(), [flag](void*) { flag->store(false); });
    }
    return {};
}

bool ExecutionRegistry::is_private_cpu_domain(const ExecutionTarget& target) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& capability : capabilities_)
        if (capability.kind == ResourceKind::CPU && capability.resource_id == target.resource_id &&
            capability.cpu_core == target.cpu_core && capability.function_id == target.function_id &&
            capability.serialization_domain == "cpu:" + std::to_string(target.cpu_core)) return frozen_;
    return false;
}

SubmitStatus ExecutionRegistry::validate(const ExecutionRequest& request) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!frozen_) return SubmitStatus::NOT_INITIALIZED;
    if (!request.request_id || request.job_id.empty() || request.node_id.empty() ||
        request.expected_exec_us < 0 || request.deadline_monotonic_us < 0)
        return SubmitStatus::INVALID_REQUEST;
    auto payload = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
    if (!payload || payload->end <= payload->begin) return SubmitStatus::INVALID_REQUEST;
    const auto function = std::find_if(functions_.begin(), functions_.end(), [&](const auto& entry) {
        return entry.function_id == request.target.function_id;
    });
    if (function == functions_.end()) return SubmitStatus::UNSUPPORTED_TARGET;
    if (payload->contract_version != function->contract_version ||
        !parameters_match(function->parameters, *payload) ||
        !buffers_match(function->input_formats, payload->inputs, BufferAccess::READ) ||
        !buffers_match(function->output_formats, payload->outputs, BufferAccess::WRITE))
        return SubmitStatus::INVALID_REQUEST;
    for (const auto& capability : capabilities_) {
        const NodeType type = capability.kind == ResourceKind::CPU ? NodeType::CPU :
            capability.kind == ResourceKind::STATIC_NPU ? NodeType::NPU : NodeType::FPGA;
        if (capability.resource_id == request.target.resource_id && type == request.target.node_type &&
            capability.function_id == request.target.function_id &&
            capability.rp_id == request.target.rp_id &&
            capability.configuration_id == request.target.configuration_id &&
            (type != NodeType::CPU || capability.cpu_core == request.target.cpu_core) &&
            parameters_match(capability.parameters, *payload)) return SubmitStatus::ACCEPTED;
    }
    return SubmitStatus::UNSUPPORTED_TARGET;
}

std::optional<FunctionImplementation> ExecutionRegistry::implementation(
    int function_id, NodeType device) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!frozen_) return std::nullopt;
    for (const auto& entry : implementations_)
        if (entry.function_id == function_id && entry.device == device) return entry;
    return std::nullopt;
}

std::optional<FunctionDefinition> ExecutionRegistry::definition(int function_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!frozen_) return std::nullopt;
    for (const auto& entry : functions_)
        if (entry.function_id == function_id) return entry;
    return std::nullopt;
}
