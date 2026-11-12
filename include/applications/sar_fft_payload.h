#pragma once

#include "backend.h"

#include <array>
#include <cstdint>
#include <mutex>
#include <string>

constexpr std::size_t kSarFftFrameBytes = 8192;

struct SarFftTaskContext {
    mutable std::mutex mutex;
    std::array<uint8_t, kSarFftFrameBytes> input{};
    std::array<uint8_t, kSarFftFrameBytes> output{};
    bool input_ready{false};
    bool output_ready{false};
    int cpu_prepare_actual_core{-1};
    int cpu_process_actual_core{-1};
    int64_t cpu_prepare_start_time_us{0};
    int64_t cpu_prepare_complete_time_us{0};
    int64_t submit_time_us{0};
    int64_t dma_start_time_us{0};
    int64_t dma_complete_time_us{0};
    int64_t callback_time_us{0};
    int64_t cpu_process_start_time_us{0};
    int64_t cpu_process_complete_time_us{0};
    int error_code{0};
    std::string error_message;
};

struct SarFftExecutionPayload final : ExecutionPayload {
    explicit SarFftExecutionPayload(std::shared_ptr<SarFftTaskContext> value)
        : context(std::move(value)) {}

    std::shared_ptr<SarFftTaskContext> context;
};
