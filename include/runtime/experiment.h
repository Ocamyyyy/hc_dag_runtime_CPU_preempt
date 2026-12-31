#pragma once
#include "runtime/runtime_manager.h"

enum class ExperimentScope { PHYSICAL_DEVICES, HOST_PROTOCOL_VALIDATION, MIXED_TIMED_NPU };

struct ExperimentResources {
    std::map<int,std::shared_ptr<ExecutionBackend>> backends;
    std::function<bool()> prepare_before_epoch;
    std::function<RuntimeEvent(int,uint64_t)> payload_factory;
    std::function<bool()> archive_health;
    std::function<bool()> data_archive_health;
    std::function<bool()> data_output_complete;
    std::function<bool()> finish_data_archive;
    bool hardware_qualified{false};
    std::string initialization_evidence;
    std::vector<chapter4::ResidentIdentity> residency_whitelist;
    bool serial_device_domain{false};
    bool fft_npu_window{false};
    bool rp_phase_handoff{false};
    bool npu_timing{false};
};

struct ExperimentOptions {
    bool single_job{true};
    std::optional<int64_t> duration_ms;
    bool functional_window{false};
    std::optional<chapter4::FiniteReleasePlan> finite_release_plan;
    bool initialize_only{false};
    bool first_submission_only{false};
    chapter4::Tick window_end{900001};
    int64_t timeout_ms{180000};
    RuntimeTimingMode timing_mode{RuntimeTimingMode::ACTUAL_FEEDBACK};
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
