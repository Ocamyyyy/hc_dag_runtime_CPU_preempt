#pragma once

#include "fpga_types.h"

#include <functional>
#include <memory>

struct FpgaDriverResult {
    bool success{false};
    int64_t start_time_us{0};
    int64_t end_time_us{0};
    int error_code{0};
    std::string error_message;
    uint64_t completed_frames{0};
    bool buffers_quarantined{false};
    bool cancelled{false};
    int actual_cpu_core{-1};
    bool experimental_npu_dpr{false};
    bool npu_session_at_config_submit{false};
    bool npu_call_active_at_config_submit{false};
    ExecutionTiming timing;
};

class IFpgaDeviceDriver {
public:
    using CompletionCallback = std::function<void(FpgaDriverResult)>;

    virtual ~IFpgaDeviceDriver() = default;
    virtual bool initialize() = 0;
    /**
     * A true return accepts the operation and requires exactly one callback.
     * A false return rejects it and must not invoke the callback. Accepted
     * callbacks must be asynchronous and must not run inline in this call.
     */
    virtual bool configure_async(ReconfigurationRequest request,
                                 CompletionCallback callback) = 0;
    virtual bool execute_async(ExecutionRequest request,
                               CompletionCallback callback) = 0;
    virtual bool reset_rp(int resource_id, int rp_id) = 0;
    virtual void shutdown() = 0;
    virtual bool cancel(uint64_t request_id) { (void)request_id; return false; }
    virtual bool is_callback_thread() const { return false; }
    virtual bool resident_configuration(const ExecutionTarget&) const { return false; }
    virtual bool verify_residency_async(ReconfigurationRequest, CompletionCallback) { return false; }
};

class FakeFpgaDeviceDriver final : public IFpgaDeviceDriver {
public:
    using ConfigurationFailureInjector =
        std::function<int(const ReconfigurationRequest&)>;
    using ExecutionFailureInjector =
        std::function<int(const ExecutionRequest&)>;

    explicit FakeFpgaDeviceDriver(
        ConfigurationFailureInjector configuration_failure = {},
        ExecutionFailureInjector execution_failure = {});
    ~FakeFpgaDeviceDriver() override;

    FakeFpgaDeviceDriver(const FakeFpgaDeviceDriver&) = delete;
    FakeFpgaDeviceDriver& operator=(const FakeFpgaDeviceDriver&) = delete;

    bool initialize() override;
    bool configure_async(ReconfigurationRequest request,
                         CompletionCallback callback) override;
    bool execute_async(ExecutionRequest request,
                       CompletionCallback callback) override;
    bool reset_rp(int resource_id, int rp_id) override;
    void shutdown() override;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
