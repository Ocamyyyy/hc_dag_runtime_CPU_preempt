#pragma once

#include "model/task_model.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <map>

enum class ExecutionStatus {
    SUCCEEDED,
    FAILED,
    CANCELLED
};

enum class RpHandoffRole { NONE, FRAME_SOURCE, PARKABLE_SOURCE, INDEPENDENT_WRITER };

inline bool rp_handoff_compatible(RpHandoffRole first,RpHandoffRole second) {
    const auto source=[](RpHandoffRole role){return role==RpHandoffRole::FRAME_SOURCE||role==RpHandoffRole::PARKABLE_SOURCE;};
    return (source(first)&&second==RpHandoffRole::INDEPENDENT_WRITER)||
           (source(second)&&first==RpHandoffRole::INDEPENDENT_WRITER);
}

enum class ExecutionError {
    NONE = 0, INVALID_PAYLOAD = 2000, AFFINITY_FAILED,
    DEADLINE_EXPIRED, OPERATOR_FAILED, BUFFER_QUARANTINED,
    INCOMPLETE_BATCH, CANCELLED
};

enum class SubmitStatus {
    ACCEPTED,
    NOT_INITIALIZED,
    INVALID_REQUEST,
    SHUTTING_DOWN,
    CLOSED,
    RESOURCE_BUSY,
    UNSUPPORTED_TARGET,
    CONFIGURATION_MISMATCH,
    RP_ERROR,
    DRIVER_REJECTED,
    DEADLINE_EXPIRED
};

struct ExecutionTarget {
    NodeType node_type{NodeType::UNKNOWN};
    int resource_id{-1};
    int cpu_core{-1};
    int rp_id{-1};
    int function_id{-1};
    int configuration_id{-1};
};

struct ExecutionPayload {
    virtual ~ExecutionPayload() = default;
    std::map<std::string,std::string> trace_tags;
};

enum class ExecutionProgressKind {
    START, PREEMPT, RESUME, SERVICE, LOGICAL_BEGIN, LOGICAL_SERVICE,
    LOGICAL_PREEMPT, LOGICAL_RESUME, LOGICAL_COMPLETE, LOGICAL_CANCELLED, COMPUTE_COMPLETE, DEVICE_API_START,
    TRANSFER_BOUNDARY, TRANSFER_ACQUIRED, TRANSFER_RELEASED, RP_PARKED, RP_RESUMED, WRITER_COMPLETE
};
struct ExecutionProgress {
    ExecutionProgressKind kind{ExecutionProgressKind::START};
    uint64_t request_id{0};
    std::string job_id;
    std::string node_id;
    int resource_id{-1};
    int64_t monotonic_us{0};
    int64_t processor_service_us{0};
    int64_t logical_service_us{-1};
    std::string phase_detail;
};

struct ExecutionRequest {
    uint64_t request_id{0};
    std::string job_id;
    std::string node_id;
    ExecutionTarget target;
    int64_t expected_exec_us{0};
    std::shared_ptr<const ExecutionPayload> payload;
    int64_t deadline_monotonic_us{0};
    int priority{0};
    std::function<void(ExecutionProgress)> on_progress;
    int64_t logical_cpu_budget_us{0};
    bool retain_output_ownership{false};
    bool rp_transfer_granted{false};
};

struct ExecutionOwnership {
    virtual ~ExecutionOwnership() = default;
    virtual void release() = 0;
};

struct ExecutionTiming {
    int64_t enqueued_us{0}, worker_start_us{0}, api_start_us{0}, api_end_us{0};
    int64_t shared_wait_us{-1}, transfer_us{-1}, hardware_active_us{-1};
    int64_t configuration_prepare_us{-1}, configuration_load_call_us{-1}, configuration_restore_us{-1};
    int64_t model_select_us{-1};
    int64_t reference_read_us{-1};
    int64_t callback_emit_us{0};
    int64_t resource_release_us{0};
    std::map<std::string,int64_t> components_us;
    std::string shared_domain;
};

inline std::map<std::string,std::string> execution_timing_tags(const ExecutionTiming& timing) {
    std::map<std::string,std::string> tags{{"worker_queue_wait_us",std::to_string(timing.enqueued_us && timing.worker_start_us>=timing.enqueued_us ? timing.worker_start_us-timing.enqueued_us : -1)},
        {"shared_resource_wait_us",std::to_string(timing.shared_wait_us)},
        {"device_api_us",std::to_string(timing.api_start_us && timing.api_end_us>=timing.api_start_us ? timing.api_end_us-timing.api_start_us : -1)},
        {"data_transfer_us",std::to_string(timing.transfer_us)},{"hardware_active_us",std::to_string(timing.hardware_active_us)},
        {"configuration_prepare_us",std::to_string(timing.configuration_prepare_us)},
        {"configuration_load_call_us",std::to_string(timing.configuration_load_call_us)},
        {"configuration_restore_us",std::to_string(timing.configuration_restore_us)},
        {"model_select_us",std::to_string(timing.model_select_us)},
        {"reference_read_us",std::to_string(timing.reference_read_us)},
        {"callback_emit_monotonic_us",std::to_string(timing.callback_emit_us)},
        {"backend_resource_release_monotonic_us",std::to_string(timing.resource_release_us)},
        {"shared_resource_domain",timing.shared_domain}};
    for(const auto& component:timing.components_us)tags["component_"+component.first+"_us"]=std::to_string(component.second);
    return tags;
}

struct ExecutionResult {
    uint64_t request_id{0};
    std::string job_id;
    std::string node_id;
    ExecutionTarget actual_target;
    ExecutionStatus status{ExecutionStatus::FAILED};
    int64_t start_time_us{0};
    int64_t end_time_us{0};
    int64_t actual_exec_us{0};
    int error_code{0};
    std::string error_message;
    uint64_t completed_frames{0};
    bool buffers_quarantined{false};
    int driver_cpu_core{-1};
    int64_t processor_service_us{-1};
    std::shared_ptr<ExecutionOwnership> output_ownership;
    ExecutionTiming timing;
    bool timing_simulated{false};
};

class ExecutionBackend {
public:
    using CompletionCallback = std::function<void(ExecutionResult)>;

    virtual ~ExecutionBackend() = default;

    virtual bool initialize() = 0;
    virtual SubmitStatus submit(ExecutionRequest request,
                                CompletionCallback on_complete) = 0;
    virtual void shutdown() = 0;

    virtual std::string backend_name() const = 0;
    virtual bool is_preemptable() const = 0;
    virtual bool supports_preemption(int) const { return false; }
    virtual bool supports_npu_compute_window(const ExecutionTarget&) const { return false; }
    virtual RpHandoffRole rp_handoff_role(const ExecutionTarget&) const { return RpHandoffRole::NONE; }
};

using Backend = ExecutionBackend;

class MockBackend final : public ExecutionBackend {
public:
    using FailureInjector = std::function<int(const ExecutionRequest&)>;

    explicit MockBackend(FailureInjector failure_injector = {});
    ~MockBackend() override;

    MockBackend(const MockBackend&) = delete;
    MockBackend& operator=(const MockBackend&) = delete;

    bool initialize() override;
    SubmitStatus submit(ExecutionRequest request,
                        CompletionCallback on_complete) override;
    void shutdown() override;

    std::string backend_name() const override { return "MockBackend"; }
    bool is_preemptable() const override { return false; }

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

using MockGpuBackend = MockBackend;

class CpuWorker;
class ExecutionRegistry;

class CpuBackend final : public ExecutionBackend {
public:
    CpuBackend(std::shared_ptr<CpuWorker> worker,
               std::shared_ptr<const ExecutionRegistry> registry, bool cooperative_preemption = false);
    ~CpuBackend() override;
    CpuBackend(const CpuBackend&) = delete;
    CpuBackend& operator=(const CpuBackend&) = delete;
    bool initialize() override;
    SubmitStatus submit(ExecutionRequest request,
                        CompletionCallback on_complete) override;
    void shutdown() override;
    std::string backend_name() const override { return "CpuBackend"; }
    bool is_preemptable() const override;
    bool supports_preemption(int function_id) const override;
    std::shared_ptr<CpuWorker> worker() const;
private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

class OpenClGpuBackend : public ExecutionBackend {
public:
    explicit OpenClGpuBackend(int platform_index = 0, int device_index = 0);
    ~OpenClGpuBackend() override;

    bool initialize() override;
    SubmitStatus submit(ExecutionRequest request,
                        CompletionCallback on_complete) override;
    void shutdown() override;
    std::string backend_name() const override { return "OpenClGpuBackend"; }
    bool is_preemptable() const override { return false; }

    std::string get_platform_info() const;
    std::string get_device_info() const;

private:
    void* cl_platform_{nullptr};
    void* cl_device_{nullptr};
    void* cl_context_{nullptr};
    void* cl_queue_{nullptr};
    void* cl_program_{nullptr};
    int platform_index_;
    int device_index_;
    bool initialized_{false};
};

class FpgaBackend;

class BackendFactory {
public:
    enum class BackendType { CPU, MOCK_GPU, OPENCL_GPU, FPGA };

    static std::unique_ptr<ExecutionBackend> create(BackendType type);
};
