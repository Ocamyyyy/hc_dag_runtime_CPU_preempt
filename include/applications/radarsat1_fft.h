#pragma once

#include "applications/sar_fft_payload.h"
#include "task_model.h"

#include <cstdint>
#include <memory>
#include <string>

struct Radarsat1FftApplicationConfig {
    std::string application_id{"radarsat1_fft"};
    std::string task_id{"RADARSAT1_AZIMUTH_FFT"};
    std::string prepare_node_id{"A_PREPARE"};
    std::string fft_node_id{"B_FFT"};
    std::string process_node_id{"C_PROCESS"};
    int cpu_core{1};
    int fpga_resource_id{30};
    int function_id{2048};
    int64_t deadline_us{10000000};
    unsigned timeout_ms{2000};
    std::string input_path;
    std::string reference_output_path;
    std::string output_path;
    std::string contract_path;
    std::string manifest_path;
    double minimum_snr_db{40.0};
    double minimum_correlation{0.99};
};

struct Radarsat1FftStatistics {
    uint64_t energy{0};
    uint32_t peak_magnitude_squared{0};
    double snr_db{0.0};
    double correlation{0.0};
    bool reference_checked{false};
    bool reference_passed{false};
};

bool load_radarsat1_fft_config(const std::string& path,
                               Radarsat1FftApplicationConfig& config,
                               std::string& error_message);
TaskTemplate build_radarsat1_fft_task(
    const Radarsat1FftApplicationConfig& config);
bool execute_radarsat1_cpu_node(
    NodeInstance& node, const Radarsat1FftApplicationConfig& config,
    const std::shared_ptr<SarFftTaskContext>& context,
    Radarsat1FftStatistics& statistics, std::string& error_message);
