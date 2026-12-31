#pragma once

#include "backend/execution_payload.h"
#include <functional>
#include <optional>
#include <atomic>
#include <unordered_map>

enum class ResourceKind { CPU, STATIC_FPGA, DFX_RP, STATIC_NPU };

struct ParameterConstraint {
    std::string name;
    int64_t minimum{0};
    int64_t maximum{0};
};

struct FunctionDefinition {
    int function_id{-1};
    std::string symbol;
    std::string contract_version;
    std::vector<ParameterConstraint> parameters;
    std::vector<std::string> input_formats;
    std::vector<std::string> output_formats;
};

struct ResourceCapability {
    int resource_id{-1};
    ResourceKind kind{ResourceKind::CPU};
    int cpu_core{-1};
    int rp_id{-1};
    int function_id{-1};
    int configuration_id{-1};
    std::string serialization_domain;
    std::vector<ParameterConstraint> parameters;
};

using FunctionExecutor = std::function<ExecutionResult(const ExecutionRequest&)>;

struct FunctionImplementation {
    int function_id{-1};
    NodeType device{NodeType::UNKNOWN};
    std::string implementation_id;
    FunctionExecutor execute;
    bool cooperative_cpu{false};
    bool independent_npu_compute{false};
    RpHandoffRole rp_handoff_role{RpHandoffRole::NONE};
};

class ExecutionRegistry {
public:
    bool add_function(FunctionDefinition definition);
    bool add_implementation(FunctionImplementation implementation);
    bool add_capability(ResourceCapability capability);
    bool freeze();
    SubmitStatus validate(const ExecutionRequest& request) const;
    std::optional<FunctionImplementation> implementation(int function_id,
                                                         NodeType device) const;
    std::optional<FunctionDefinition> definition(int function_id) const;
    std::shared_ptr<void> try_acquire_domain(const ExecutionTarget& target) const;
    bool is_private_cpu_domain(const ExecutionTarget& target) const;
    std::vector<ResourceCapability> capabilities() const;
private:
    mutable std::mutex mutex_;
    bool frozen_{false};
    std::vector<FunctionDefinition> functions_;
    std::vector<FunctionImplementation> implementations_;
    std::vector<ResourceCapability> capabilities_;
    std::unordered_map<std::string, std::shared_ptr<std::atomic<bool>>> domains_;
};
