#include "device/sar_fft_device_driver.h"

#include <chrono>
#include <mutex>
#include <thread>
#include <utility>

namespace {

int64_t monotonic_time_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(
               steady_clock::now().time_since_epoch())
        .count();
}

}

class SarFftDeviceDriver::Impl {
public:
    explicit Impl(std::shared_ptr<ISarFftHardwareExecutor> value)
        : executor(std::move(value)) {}

    bool initialize() {
        std::lock_guard<std::mutex> lock(mutex);
        if (closed || !executor) return false;
        if (initialized) return true;
        initialized = executor->initialize();
        return initialized;
    }

    bool execute_async(ExecutionRequest request,
                       CompletionCallback callback) {
        if (!callback) return false;
        auto payload =
            std::dynamic_pointer_cast<const SarFftExecutionPayload>(
                request.payload);
        if (!payload || !payload->context) return false;
        {
            std::lock_guard<std::mutex> context_lock(payload->context->mutex);
            if (!payload->context->input_ready) return false;
        }

        std::lock_guard<std::mutex> lock(mutex);
        if (!initialized || closing || closed || busy || execution_consumed) {
            return false;
        }
        busy = true;
        execution_consumed = true;
        payload->context->submit_time_us = monotonic_time_us();
        try {
            worker = std::thread(
                [this, context = payload->context,
                 callback = std::move(callback)]() mutable {
                    FpgaDriverResult driver_result;
                    driver_result.start_time_us = monotonic_time_us();
                    SarFftHardwareResult hardware_result =
                        executor->execute(*context);
                    driver_result.end_time_us = monotonic_time_us();
                    driver_result.success = hardware_result.success;
                    driver_result.error_code = hardware_result.error_code;
                    driver_result.error_message =
                        std::move(hardware_result.error_message);
                    if (!driver_result.success &&
                        driver_result.error_code == 0) {
                        driver_result.error_code = static_cast<int>(
                            hardware_result.timeout
                                ? SarFftDriverErrorCode::HARDWARE_TIMEOUT
                                : SarFftDriverErrorCode::
                                      HARDWARE_EXECUTION_FAILED);
                    }
                    {
                        std::lock_guard<std::mutex> context_lock(
                            context->mutex);
                        context->dma_start_time_us =
                            hardware_result.dma_start_time_us;
                        context->dma_complete_time_us =
                            hardware_result.dma_complete_time_us;
                        context->callback_time_us = monotonic_time_us();
                        context->error_code = driver_result.error_code;
                        context->error_message = driver_result.error_message;
                    }
                    {
                        std::lock_guard<std::mutex> state_lock(mutex);
                        busy = false;
                    }
                    try {
                        callback(std::move(driver_result));
                    } catch (...) {
                    }
                });
        } catch (...) {
            busy = false;
            execution_consumed = false;
            return false;
        }
        return true;
    }

    void shutdown() {
        std::lock_guard<std::mutex> shutdown_lock(shutdown_mutex);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closed) return;
            closing = true;
        }
        if (executor) executor->request_stop();
        if (worker.joinable()) worker.join();
        if (executor) executor->shutdown();
        std::lock_guard<std::mutex> lock(mutex);
        initialized = false;
        busy = false;
        closing = false;
        closed = true;
    }

private:
    std::shared_ptr<ISarFftHardwareExecutor> executor;
    std::mutex mutex;
    std::mutex shutdown_mutex;
    std::thread worker;
    bool initialized{false};
    bool busy{false};
    bool execution_consumed{false};
    bool closing{false};
    bool closed{false};
};

SarFftDeviceDriver::SarFftDeviceDriver(
    std::shared_ptr<ISarFftHardwareExecutor> executor)
    : impl_(std::make_unique<Impl>(std::move(executor))) {}

SarFftDeviceDriver::~SarFftDeviceDriver() { shutdown(); }

bool SarFftDeviceDriver::initialize() { return impl_->initialize(); }

bool SarFftDeviceDriver::configure_async(ReconfigurationRequest,
                                         CompletionCallback) {
    return false;
}

bool SarFftDeviceDriver::execute_async(ExecutionRequest request,
                                       CompletionCallback callback) {
    return impl_->execute_async(std::move(request), std::move(callback));
}

bool SarFftDeviceDriver::reset_rp(int, int) { return false; }

void SarFftDeviceDriver::shutdown() { impl_->shutdown(); }
