#include "applications/radarsat1_fft.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <sched.h>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace {

constexpr std::size_t kValidInputBytes = 1536 * 4;

int64_t monotonic_time_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(
               steady_clock::now().time_since_epoch())
        .count();
}

std::string trim(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    value = value.substr(first, last - first + 1);
    if (value.size() >= 2 &&
        ((value.front() == '"' && value.back() == '"') ||
         (value.front() == '\'' && value.back() == '\''))) {
        value = value.substr(1, value.size() - 2);
    }
    return value;
}

std::string expand_environment(std::string value) {
    std::size_t position = 0;
    while ((position = value.find("${", position)) != std::string::npos) {
        const auto end = value.find('}', position + 2);
        if (end == std::string::npos) break;
        const std::string name = value.substr(position + 2, end - position - 2);
        const char* replacement = std::getenv(name.c_str());
        if (!replacement) {
            position = end + 1;
            continue;
        }
        value.replace(position, end - position + 1, replacement);
        position += std::char_traits<char>::length(replacement);
    }
    return value;
}

bool read_binary(const std::string& path, std::vector<uint8_t>& data) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) return false;
    const auto size = input.tellg();
    if (size < 0) return false;
    data.resize(static_cast<std::size_t>(size));
    input.seekg(0);
    return static_cast<bool>(input.read(
        reinterpret_cast<char*>(data.data()),
        static_cast<std::streamsize>(data.size())));
}

bool write_binary(const std::string& path,
                  const std::array<uint8_t, kSarFftFrameBytes>& data) {
    if (path.empty()) return true;
    if (std::filesystem::exists(path)) return false;
    std::ofstream output(path, std::ios::binary | std::ios::out);
    output.write(reinterpret_cast<const char*>(data.data()), data.size());
    output.flush();
    return static_cast<bool>(output);
}

int16_t component(const uint8_t* data) {
    return static_cast<int16_t>(static_cast<uint16_t>(data[0]) |
                                static_cast<uint16_t>(data[1]) << 8U);
}

bool calculate_statistics(
    const std::array<uint8_t, kSarFftFrameBytes>& output,
    const Radarsat1FftApplicationConfig& config,
    Radarsat1FftStatistics& statistics, std::string& error_message) {
    long double output_power = 0.0L;
    for (std::size_t index = 0; index < 2048; ++index) {
        const auto* sample = output.data() + index * 4;
        const int64_t real = component(sample);
        const int64_t imaginary = component(sample + 2);
        const uint32_t magnitude = static_cast<uint32_t>(
            real * real + imaginary * imaginary);
        statistics.energy += magnitude;
        statistics.peak_magnitude_squared =
            std::max(statistics.peak_magnitude_squared, magnitude);
        output_power += static_cast<long double>(magnitude);
    }
    if (config.reference_output_path.empty()) return true;

    std::vector<uint8_t> reference;
    if (!read_binary(config.reference_output_path, reference) ||
        reference.size() != kSarFftFrameBytes) {
        error_message = "reference FFT output must be exactly 8192 bytes";
        return false;
    }
    long double reference_power = 0.0L;
    long double error_power = 0.0L;
    long double dot_real = 0.0L;
    long double dot_imaginary = 0.0L;
    for (std::size_t index = 0; index < 2048; ++index) {
        const auto* actual = output.data() + index * 4;
        const auto* expected = reference.data() + index * 4;
        const long double actual_real = component(actual);
        const long double actual_imaginary = component(actual + 2);
        const long double expected_real = component(expected);
        const long double expected_imaginary = component(expected + 2);
        const long double error_real = actual_real - expected_real;
        const long double error_imaginary = actual_imaginary - expected_imaginary;
        reference_power += expected_real * expected_real +
                           expected_imaginary * expected_imaginary;
        error_power += error_real * error_real + error_imaginary * error_imaginary;
        dot_real += actual_real * expected_real +
                    actual_imaginary * expected_imaginary;
        dot_imaginary += actual_imaginary * expected_real -
                         actual_real * expected_imaginary;
    }
    statistics.reference_checked = true;
    statistics.snr_db = error_power == 0.0L
                            ? std::numeric_limits<double>::infinity()
                            : static_cast<double>(10.0L * std::log10(
                                  reference_power / error_power));
    statistics.correlation =
        output_power == 0.0L || reference_power == 0.0L
            ? 0.0
            : static_cast<double>(
                  std::sqrt(dot_real * dot_real +
                            dot_imaginary * dot_imaginary) /
                  std::sqrt(output_power * reference_power));
    statistics.reference_passed =
        statistics.snr_db >= config.minimum_snr_db &&
        statistics.correlation >= config.minimum_correlation;
    if (!statistics.reference_passed) {
        error_message = "FFT output failed configured SNR/correlation thresholds";
    }
    return statistics.reference_passed;
}

}

bool load_radarsat1_fft_config(const std::string& path,
                               Radarsat1FftApplicationConfig& config,
                               std::string& error_message) {
    std::ifstream input(path);
    if (!input) {
        error_message = "cannot open application configuration";
        return false;
    }
    std::unordered_map<std::string, std::string> values;
    std::string line;
    while (std::getline(input, line)) {
        const auto comment = line.find('#');
        if (comment != std::string::npos) line.erase(comment);
        const auto separator = line.find(':');
        if (separator == std::string::npos) continue;
        const std::string key = trim(line.substr(0, separator));
        if (key.empty()) continue;
        values[key] = expand_environment(trim(line.substr(separator + 1)));
    }
    try {
        if (values.count("cpu_core")) config.cpu_core = std::stoi(values.at("cpu_core"));
        if (values.count("fpga_resource_id")) config.fpga_resource_id = std::stoi(values.at("fpga_resource_id"));
        if (values.count("function_id")) config.function_id = std::stoi(values.at("function_id"));
        if (values.count("deadline_us")) config.deadline_us = std::stoll(values.at("deadline_us"));
        if (values.count("timeout_ms")) config.timeout_ms = static_cast<unsigned>(std::stoul(values.at("timeout_ms")));
        if (values.count("minimum_snr_db")) config.minimum_snr_db = std::stod(values.at("minimum_snr_db"));
        if (values.count("minimum_correlation")) config.minimum_correlation = std::stod(values.at("minimum_correlation"));
    } catch (const std::exception&) {
        error_message = "invalid numeric application configuration value";
        return false;
    }
    const auto assign = [&](const char* key, std::string& target) {
        auto it = values.find(key);
        if (it != values.end()) target = it->second;
    };
    assign("application_id", config.application_id);
    assign("task_id", config.task_id);
    assign("prepare_node_id", config.prepare_node_id);
    assign("fft_node_id", config.fft_node_id);
    assign("process_node_id", config.process_node_id);
    assign("input_path", config.input_path);
    assign("reference_output_path", config.reference_output_path);
    assign("output_path", config.output_path);
    assign("contract_path", config.contract_path);
    assign("manifest_path", config.manifest_path);
    if (config.application_id.empty() || config.task_id.empty() ||
        config.prepare_node_id.empty() || config.fft_node_id.empty() ||
        config.process_node_id.empty() ||
        config.prepare_node_id == config.fft_node_id ||
        config.prepare_node_id == config.process_node_id ||
        config.fft_node_id == config.process_node_id ||
        config.cpu_core < 0 || config.fpga_resource_id < 0 ||
        config.function_id < 0 || config.deadline_us <= 0 ||
        config.timeout_ms == 0 || config.timeout_ms > 600000 ||
        config.input_path.empty() || config.contract_path.empty() ||
        config.manifest_path.empty()) {
        error_message = "incomplete or invalid RADARSAT-1 FFT configuration";
        return false;
    }
    return true;
}

TaskTemplate build_radarsat1_fft_task(
    const Radarsat1FftApplicationConfig& config) {
    TaskTemplate task;
    task.task_id = config.task_id;
    task.task_priority = 1;
    task.criticality = Criticality::HI;
    task.period_us = config.deadline_us;
    task.deadline_us = config.deadline_us;

    NodeTemplate prepare{};
    prepare.node_id = config.prepare_node_id;
    prepare.task_id = task.task_id;
    prepare.node_type = NodeType::CPU;
    prepare.assigned_cpu_core = config.cpu_core;
    prepare.assigned_resource_id = config.cpu_core;
    prepare.wcet_us = 0;
    prepare.successors = {config.fft_node_id};

    NodeTemplate fft{};
    fft.node_id = config.fft_node_id;
    fft.task_id = task.task_id;
    fft.node_type = NodeType::FPGA;
    fft.assigned_cpu_core = config.cpu_core;
    fft.assigned_resource_id = config.fpga_resource_id;
    fft.assigned_region_id = -1;
    fft.function_id = config.function_id;
    fft.configuration_id = -1;
    fft.wcet_us = 0;
    fft.predecessors = {config.prepare_node_id};
    fft.successors = {config.process_node_id};

    NodeTemplate process{};
    process.node_id = config.process_node_id;
    process.task_id = task.task_id;
    process.node_type = NodeType::CPU;
    process.assigned_cpu_core = config.cpu_core;
    process.assigned_resource_id = config.cpu_core;
    process.wcet_us = 0;
    process.predecessors = {config.fft_node_id};
    task.nodes = {prepare, fft, process};
    task.edges = {{config.prepare_node_id, config.fft_node_id},
                  {config.fft_node_id, config.process_node_id}};
    return task;
}

bool execute_radarsat1_cpu_node(
    NodeInstance& node, const Radarsat1FftApplicationConfig& config,
    const std::shared_ptr<SarFftTaskContext>& context,
    Radarsat1FftStatistics& statistics, std::string& error_message) {
    if (!context) return false;
    if (node.node_id == config.prepare_node_id) {
        const int64_t start = monotonic_time_us();
        const int actual_core = sched_getcpu();
        const int getcpu_error = errno;
        {
            std::lock_guard<std::mutex> lock(context->mutex);
            context->cpu_prepare_start_time_us = start;
            context->cpu_prepare_actual_core = actual_core;
        }
        if (actual_core < 0 || actual_core != config.cpu_core) {
            error_message = actual_core < 0
                                ? std::string("sched_getcpu failed: ") +
                                      std::strerror(getcpu_error)
                                : "CPU A executed on an unexpected core";
            std::lock_guard<std::mutex> lock(context->mutex);
            context->cpu_prepare_complete_time_us = monotonic_time_us();
            context->error_message = error_message;
            return false;
        }
        std::vector<uint8_t> input;
        if (!read_binary(config.input_path, input) ||
            (input.size() != kValidInputBytes &&
             input.size() != kSarFftFrameBytes)) {
            error_message = "RADARSAT-1 input must contain 1536 or 2048 complex int16 samples";
            std::lock_guard<std::mutex> lock(context->mutex);
            context->cpu_prepare_complete_time_us = monotonic_time_us();
            context->error_message = error_message;
            return false;
        }
        std::lock_guard<std::mutex> lock(context->mutex);
        std::copy(input.begin(), input.end(), context->input.begin());
        if (input.size() == kValidInputBytes) {
            std::fill(context->input.begin() + kValidInputBytes,
                      context->input.end(), 0);
        }
        context->input_ready = true;
        context->cpu_prepare_complete_time_us = monotonic_time_us();
        return true;
    }
    if (node.node_id == config.process_node_id) {
        const int64_t start = monotonic_time_us();
        const int actual_core = sched_getcpu();
        const int getcpu_error = errno;
        std::lock_guard<std::mutex> lock(context->mutex);
        context->cpu_process_start_time_us = start;
        context->cpu_process_actual_core = actual_core;
        if (actual_core < 0 || actual_core != config.cpu_core) {
            error_message = actual_core < 0
                                ? std::string("sched_getcpu failed: ") +
                                      std::strerror(getcpu_error)
                                : "CPU C executed on an unexpected core";
            context->cpu_process_complete_time_us = monotonic_time_us();
            context->error_message = error_message;
            return false;
        }
        if (!context->output_ready) {
            error_message = "FFT output is not ready";
            context->cpu_process_complete_time_us = monotonic_time_us();
            context->error_message = error_message;
            return false;
        }
        statistics = {};
        if (!calculate_statistics(context->output, config, statistics,
                                  error_message) ||
            !write_binary(config.output_path, context->output)) {
            if (error_message.empty()) error_message = "cannot save FFT output";
            context->cpu_process_complete_time_us = monotonic_time_us();
            context->error_message = error_message;
            return false;
        }
        context->cpu_process_complete_time_us = monotonic_time_us();
        return true;
    }
    error_message = "unknown RADARSAT-1 task node";
    return false;
}
