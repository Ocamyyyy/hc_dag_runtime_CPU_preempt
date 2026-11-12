#pragma once

#include "fpga_device_driver.h"
#include "applications/sar_fft_payload.h"

#include <memory>
#include <string>

enum class SarFftDriverErrorCode {
    INVALID_PAYLOAD = 1300,
    INPUT_NOT_READY = 1301,
    DEVICE_BUSY = 1302,
    HARDWARE_INITIALIZATION_FAILED = 1303,
    HARDWARE_EXECUTION_FAILED = 1304,
    HARDWARE_TIMEOUT = 1305
};

struct SarFftHardwareResult {
    bool success{false};
    bool timeout{false};
    int error_code{0};
    int64_t dma_start_time_us{0};
    int64_t dma_complete_time_us{0};
    std::string error_message;
};

class ISarFftHardwareExecutor {
public:
    virtual ~ISarFftHardwareExecutor() = default;
    virtual bool initialize() = 0;
    virtual SarFftHardwareResult execute(SarFftTaskContext& context) = 0;
    virtual void request_stop() = 0;
    virtual void shutdown() = 0;
};

struct FfttestHardwareOptions {
    std::string contract_path;
    std::string manifest_path;
    unsigned timeout_ms{2000};
    bool confirm_fresh_reset{false};
};

std::shared_ptr<ISarFftHardwareExecutor> make_ffttest_hardware_executor(
    FfttestHardwareOptions options);

class SarFftDeviceDriver final : public IFpgaDeviceDriver {
public:
    explicit SarFftDeviceDriver(
        std::shared_ptr<ISarFftHardwareExecutor> executor);
    ~SarFftDeviceDriver() override;

    SarFftDeviceDriver(const SarFftDeviceDriver&) = delete;
    SarFftDeviceDriver& operator=(const SarFftDeviceDriver&) = delete;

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
