#include "device/sar_fft_device_driver.h"

#ifdef _GNU_SOURCE
#undef _GNU_SOURCE
#endif
extern "C" {
#include "ffttest.h"
}

#include <chrono>
#include <atomic>
#include <climits>
#include <cstring>
#include <memory>
#include <mutex>
#include <unistd.h>

namespace {

int64_t monotonic_time_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(
               steady_clock::now().time_since_epoch())
        .count();
}

class FfttestHardwareExecutor final : public ISarFftHardwareExecutor {
public:
    explicit FfttestHardwareExecutor(FfttestHardwareOptions configured_options)
        : options(std::move(configured_options)) {
        dma.fd = -1;
        buffer.fd = -1;
        gpio.out = -1;
        gpio.in = -1;
    }

    bool initialize() override {
        std::lock_guard<std::mutex> lock(mutex);
        if (initialized || closed || !options.confirm_fresh_reset ||
            options.contract_path.empty() || options.manifest_path.empty() ||
            options.timeout_ms == 0 || options.timeout_ms > 600000) {
            return initialized;
        }
#ifndef __aarch64__
        return false;
#else
        struct json contract_json;
        struct json manifest_json;
        if (load_json(options.contract_path.c_str(), &contract_json) ||
            load_json(options.manifest_path.c_str(), &manifest_json) ||
            validate_contract(&contract_json, &manifest_json, 2048,
                              &contract)) {
            cleanup(false);
            return false;
        }
        if (ffttest_session_claim()) return false;
        session_claimed = true;
        stopped = 0;
        if (dma_unbound() || ubuf_info(&buffer)) {
            cleanup(false);
            return false;
        }
        const long page = sysconf(_SC_PAGESIZE);
        if (page <= 0 ||
            layout(buffer.phys, buffer.size, static_cast<uint64_t>(page),
                   contract.align, contract.btt, contract.addr_bits,
                   &output_offset) ||
            dma_window_valid(contract.window_base, contract.window_size,
                             buffer.phys, output_offset)) {
            cleanup(false);
            return false;
        }
        const uint64_t length =
            (output_offset + FRAME + static_cast<uint64_t>(page) - 1) /
            static_cast<uint64_t>(page) * static_cast<uint64_t>(page);
        buffer_open = true;
        if (length > SIZE_MAX || length > buffer.size ||
            ubuf_open(&buffer, static_cast<size_t>(length))) {
            cleanup(false);
            return false;
        }
        if (gpio_discover(&gpio) || !gpio.mapping_verified) {
            cleanup(false);
            return false;
        }
        dma_opened = true;
        if (dma_open(&dma, 1)) {
            cleanup(false);
            return false;
        }
        for (unsigned channel = 0; channel <= 0x30; channel += 0x30) {
            const unsigned status = dr(&dma, channel + 4);
            if ((status & 8) || !(status & 3)) {
                cleanup(false);
                return false;
            }
        }
        gpio_acquired = true;
        if (gpio_acquire(&gpio, &contract)) {
            cleanup(false);
            return false;
        }
        dma_touched = true;
        if (dma_reset(&dma, options.timeout_ms) ||
            fft_configure(&gpio, &contract, options.timeout_ms)) {
            cleanup(true);
            return false;
        }
        initialized = true;
        return true;
#endif
    }

    SarFftHardwareResult execute(SarFftTaskContext& context) override {
        SarFftHardwareResult result;
        std::lock_guard<std::mutex> lock(mutex);
        if (!initialized || closed || executed) {
            result.error_message = "FFT hardware session is not executable";
            return result;
        }
        executed = true;

        std::lock_guard<std::mutex> context_lock(context.mutex);
        ubuf_write_frame(buffer.map, context.input.data());
        ubuf_zero_frame(static_cast<char*>(buffer.map) + output_offset);
        device_owned = true;
        if (ubuf_sync(0, FRAME, 1, 0) ||
            ubuf_sync(output_offset, FRAME, 0, 0)) {
            result.error_message = "u-dma-buf sync for device failed";
            cleanup_failed_transfer(result);
            return result;
        }
        result.dma_start_time_us = monotonic_time_us();
        const int transfer_status =
            dma_transfer(&dma, buffer.phys, buffer.phys + output_offset,
                         contract.addr_bits, options.timeout_ms);
        result.dma_complete_time_us = monotonic_time_us();
        if (transfer_status) {
            result.timeout =
                result.dma_complete_time_us - result.dma_start_time_us >=
                static_cast<int64_t>(options.timeout_ms) * 1000;
            result.error_message = result.timeout ? "DMA/FFT transfer timeout"
                                                  : "DMA/FFT transfer failed";
            cleanup_failed_transfer(result);
            return result;
        }
        if (ubuf_sync(0, FRAME, 1, 1) ||
            ubuf_sync(output_offset, FRAME, 0, 1)) {
            result.error_message = "u-dma-buf sync for CPU failed";
            cleanup_failed_transfer(result);
            return result;
        }
        device_owned = false;
        ubuf_read_frame(context.output.data(),
                        static_cast<char*>(buffer.map) + output_offset);
        context.output_ready = true;
        result.success = true;
        return result;
    }

    void request_stop() override { if (session_claimed.load()) stopped = 1; }

    void shutdown() override {
        std::lock_guard<std::mutex> lock(mutex);
        if (closed) return;
        cleanup(false);
        closed = true;
    }

private:
    void cleanup_failed_transfer(SarFftHardwareResult& result) {
        if (dma_opened && dma_touched) {
            const bool safe = dma_abort(&dma, options.timeout_ms) == 0;
            if (device_owned && safe) {
                ubuf_sync(0, FRAME, 1, 1);
                ubuf_sync(output_offset, FRAME, 0, 1);
                device_owned = false;
            } else if (!safe) {
                ffttest_session_quarantine();
                result.error_message += "; DMA buffer must be quarantined";
            }
        }
    }

    void cleanup(bool abort_dma) {
        if (abort_dma && dma_opened && dma_touched) {
            if (dma_abort(&dma, options.timeout_ms)) ffttest_session_quarantine();
        }
        if (gpio_acquired) gpio_release(&gpio);
        if (dma_opened) dma_close(&dma);
        if (buffer_open) ubuf_close(&buffer);
        if (session_claimed) ffttest_session_release();
        session_claimed = false;
        gpio_acquired = false;
        dma_opened = false;
        buffer_open = false;
        initialized = false;
    }

    FfttestHardwareOptions options;
    std::mutex mutex;
    struct contract contract{};
    struct dma dma{};
    struct ubuf buffer{};
    struct gpio gpio{};
    uint64_t output_offset{0};
    bool buffer_open{false};
    std::atomic<bool> session_claimed{false};
    bool gpio_acquired{false};
    bool dma_opened{false};
    bool dma_touched{false};
    bool device_owned{false};
    bool initialized{false};
    bool executed{false};
    bool closed{false};
};

}

std::shared_ptr<ISarFftHardwareExecutor> make_ffttest_hardware_executor(
    FfttestHardwareOptions options) {
    return std::make_shared<FfttestHardwareExecutor>(std::move(options));
}
