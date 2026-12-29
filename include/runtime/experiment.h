#pragma once
#include "runtime/runtime_manager.h"

enum class ExperimentScope { PHYSICAL_DEVICES, HOST_PROTOCOL_VALIDATION };

struct ExperimentResources {
    std::map<int,std::shared_ptr<ExecutionBackend>> backends;
    std::function<bool()> prepare_before_epoch;
    std::function<RuntimeEvent(int,uint64_t)> payload_factory;
    bool hardware_qualified{false};
    std::string initialization_evidence;
    std::vector<chapter4::ResidentIdentity> residency_whitelist;
};

struct ExperimentOptions {
    bool single_job{true};
    chapter4::Tick window_end{900001};
    int64_t timeout_ms{180000};
    RuntimeTimingMode timing_mode{RuntimeTimingMode::CONSERVATIVE_COMPATIBLE};
    bool configuration_reuse{false};
    unsigned soft_queue_capacity{3};
    ExperimentScope scope{ExperimentScope::PHYSICAL_DEVICES};
    std::string output_directory;
    std::function<bool()> cancelled;
};

int run_formal_experiment(const chapter4::FrozenDeployment& deployment,
    const std::map<int,std::shared_ptr<const TaskTemplate>>& tasks,
    const RuntimeCpuTopology& topology, ExperimentResources resources,
    const ExperimentOptions& options);
