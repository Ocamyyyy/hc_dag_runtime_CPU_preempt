#include "fpga_backend.h"
#include "linux_fpga_manager_driver.h"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

constexpr int kResourceId = 20;
constexpr int kRpId = 1;
constexpr int kFastFunctionId = 1;
constexpr int kFastBitstreamId = 101;
constexpr int kSlowFunctionId = 2;
constexpr int kSlowBitstreamId = 102;
constexpr int kDefaultIntervalSeconds = 5;
constexpr int kDefaultCount = 6;

volatile std::sig_atomic_t stop_requested = 0;

struct ConfigurationChoice {
    int function_id;
    int bitstream_id;
    const char* firmware_basename;
};

const ConfigurationChoice kFast = {
    kFastFunctionId, kFastBitstreamId, "rp1_fast_c1.bin"};
const ConfigurationChoice kSlow = {
    kSlowFunctionId, kSlowBitstreamId, "rp1_slow_c2.bin"};

void handle_signal(int) { stop_requested = 1; }

int parse_positive_integer(const char* value) {
    std::size_t consumed = 0;
    const int result = std::stoi(value, &consumed);
    if (value[consumed] != '\0' || result <= 0) {
        throw std::invalid_argument("positive integer");
    }
    return result;
}

std::vector<FpgaFirmwareMapping> firmware_mappings() {
    return {
        {kResourceId, kRpId, kFastFunctionId, kFastBitstreamId,
         kFast.firmware_basename},
        {kResourceId, kRpId, kSlowFunctionId, kSlowBitstreamId,
         kSlow.firmware_basename},
    };
}

const char* rp_state_name(RpState state) {
    switch (state) {
        case RpState::UNCONFIGURED:
            return "UNCONFIGURED";
        case RpState::RECONFIGURING:
            return "RECONFIGURING";
        case RpState::READY:
            return "READY";
        case RpState::EXECUTING:
            return "EXECUTING";
        case RpState::ERROR:
            return "ERROR";
    }
    return "UNKNOWN";
}

std::optional<std::string> read_manager_state(
    const LinuxFpgaManagerPaths& paths) {
    std::ifstream state(std::filesystem::path(paths.manager_root) / "state");
    std::string value;
    if (!state || !std::getline(state, value)) return std::nullopt;
    return value;
}

bool inspect_path(const std::filesystem::path& path, int permission,
                  const char* permission_name) {
    const bool exists = std::filesystem::exists(path);
    const bool accessible = exists && ::access(path.c_str(), permission) == 0;
    std::cout << path << ": exists=" << exists << ' ' << permission_name
              << '=' << accessible << '\n';
    return accessible;
}

bool inspect_environment(const LinuxFpgaManagerPaths& paths) {
    const std::filesystem::path manager(paths.manager_root);
    const std::filesystem::path firmware_root(paths.firmware_root);
    std::cout << "READ-ONLY FPGA Manager inspection\n"
              << "resource_id=" << kResourceId << " rp_id=" << kRpId
              << '\n';

    bool ready = true;
    ready &= inspect_path(manager / "flags", W_OK, "writable");
    ready &= inspect_path(manager / "firmware", W_OK, "writable");
    ready &= inspect_path(manager / "state", R_OK, "readable");
    ready &= inspect_path(firmware_root, R_OK | X_OK, "accessible");

    const auto state = read_manager_state(paths);
    std::cout << "fpga_manager_state="
              << (state ? *state : std::string("<unreadable>")) << '\n';
    ready &= state && *state == "operating";

    for (const auto& mapping : firmware_mappings()) {
        const auto firmware = firmware_root / mapping.firmware_basename;
        const bool available = std::filesystem::is_regular_file(firmware) &&
                               ::access(firmware.c_str(), R_OK) == 0;
        std::cout << "mapping resource=" << mapping.resource_id
                  << " rp=" << mapping.rp_id
                  << " function=" << mapping.function_id
                  << " bitstream=" << mapping.bitstream_id << " firmware="
                  << mapping.firmware_basename << " available=" << available
                  << '\n';
        ready &= available;
    }
    return ready;
}

bool wait_until(const std::chrono::steady_clock::time_point& deadline) {
    while (!stop_requested) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return true;
        const auto remaining = deadline - now;
        const auto maximum_sleep =
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::milliseconds(100));
        std::this_thread::sleep_for(std::min(remaining, maximum_sleep));
    }
    return false;
}

bool configure_once(FpgaBackend& backend,
                    const LinuxFpgaManagerPaths& paths,
                    const ConfigurationChoice& choice, uint64_t request_id,
                    std::chrono::steady_clock::time_point& submission_time) {
    ReconfigurationRequest request;
    request.configuration_request_id = request_id;
    request.resource_id = kResourceId;
    request.rp_id = kRpId;
    request.function_id = choice.function_id;
    request.bitstream_id = choice.bitstream_id;

    std::promise<ReconfigurationResult> promise;
    auto future = promise.get_future();
    const auto invocation_time = std::chrono::steady_clock::now();
    std::cout << "CONFIG_START request_id=" << request_id
              << " firmware=" << choice.firmware_basename
              << " function=" << choice.function_id
              << " bitstream=" << choice.bitstream_id << '\n';

    submission_time = std::chrono::steady_clock::now();
    const auto submit_status = backend.configure(
        request, [&](ReconfigurationResult result) {
            promise.set_value(std::move(result));
        });
    if (submit_status != ReconfigurationSubmitStatus::ACCEPTED) {
        std::cerr << "CONFIG_REJECTED request_id=" << request_id
                  << " status=" << static_cast<int>(submit_status) << '\n';
        return false;
    }

    const ReconfigurationResult result = future.get();
    const auto completion_time = std::chrono::steady_clock::now();
    const auto wall_us = std::chrono::duration_cast<std::chrono::microseconds>(
                             completion_time - invocation_time)
                             .count();
    const auto manager_state = read_manager_state(paths);
    const auto rp_state = backend.get_rp_state(kResourceId, kRpId);
    const bool result_ok = result.status == ReconfigurationStatus::SUCCEEDED;
    const bool manager_ok = manager_state && *manager_state == "operating";
    const bool rp_ok = rp_state && rp_state->state == RpState::READY &&
                       rp_state->current_function_id == choice.function_id &&
                       rp_state->current_bitstream_id == choice.bitstream_id;

    std::cout << "CONFIG_COMPLETE request_id=" << result.configuration_request_id
              << " firmware=" << choice.firmware_basename
              << " start_us=" << result.start_time_us
              << " end_us=" << result.end_time_us
              << " actual_config_us=" << result.actual_config_us
              << " wall_us=" << wall_us
              << " status=" << (result_ok ? "SUCCEEDED" : "FAILED")
              << " error_code=" << result.error_code
              << " fpga_manager_state="
              << (manager_state ? *manager_state : std::string("<unreadable>"))
              << " rp_state="
              << (rp_state ? rp_state_name(rp_state->state) : "UNKNOWN")
              << '\n';
    if (!result.error_message.empty()) {
        std::cout << "CONFIG_MESSAGE request_id=" << request_id
                  << " message=" << result.error_message << '\n';
    }
    return result_ok && manager_ok && rp_ok;
}

int run_switching(const LinuxFpgaManagerPaths& paths, int interval_seconds,
                  int count) {
    auto mappings = firmware_mappings();
    std::vector<RpCompatibilityEntry> compatibility;
    for (const auto& mapping : mappings) {
        compatibility.push_back({mapping.resource_id, mapping.rp_id,
                                 mapping.function_id, mapping.bitstream_id});
    }

    auto driver =
        std::make_shared<LinuxFpgaManagerDriver>(mappings, paths);
    FpgaBackend backend(driver, std::move(compatibility));
    if (!backend.initialize()) {
        std::cerr << "Failed to initialize Linux FPGA Manager driver\n";
        return 1;
    }

    std::optional<std::chrono::steady_clock::time_point> previous_start;
    int completed = 0;
    for (int index = 0; index < count; ++index) {
        if (stop_requested) break;
        if (previous_start) {
            const auto deadline =
                *previous_start + std::chrono::seconds(interval_seconds);
            if (!wait_until(deadline)) break;
        }

        const ConfigurationChoice& choice = index % 2 == 0 ? kFast : kSlow;
        std::chrono::steady_clock::time_point submission_time;
        if (!configure_once(backend, paths, choice,
                            static_cast<uint64_t>(index + 1),
                            submission_time)) {
            backend.shutdown();
            return 1;
        }
        previous_start = submission_time;
        ++completed;
    }

    backend.shutdown();
    if (stop_requested) {
        std::cout << "STOPPED safely after " << completed
                  << " completed configuration(s)\n";
        return 130;
    }
    std::cout << "SWITCH_TEST_COMPLETE configurations=" << completed << '\n';
    return completed == count ? 0 : 1;
}

void usage(const char* program) {
    std::cerr << "Usage: " << program
              << " [--inspect-only] [--run] [--interval SECONDS]"
              << " [--count COUNT] [--sysfs-root PATH]"
              << " [--firmware-root PATH]\n"
              << "Default mode is read-only. --run performs real FPGA"
              << " reconfiguration. Minimum interval is 5 seconds.\n";
}

}

int main(int argc, char** argv) {
    LinuxFpgaManagerPaths paths;
    bool run = false;
    int interval_seconds = kDefaultIntervalSeconds;
    int count = kDefaultCount;

    try {
        for (int index = 1; index < argc; ++index) {
            const std::string argument = argv[index];
            if (argument == "--run") {
                run = true;
            } else if (argument == "--inspect-only") {
                run = false;
            } else if (argument == "--interval" && index + 1 < argc) {
                interval_seconds = parse_positive_integer(argv[++index]);
            } else if (argument == "--count" && index + 1 < argc) {
                count = parse_positive_integer(argv[++index]);
            } else if (argument == "--sysfs-root" && index + 1 < argc) {
                paths.manager_root = argv[++index];
            } else if (argument == "--firmware-root" && index + 1 < argc) {
                paths.firmware_root = argv[++index];
            } else {
                usage(argv[0]);
                return 2;
            }
        }
    } catch (const std::exception&) {
        usage(argv[0]);
        return 2;
    }

    const bool environment_ready = inspect_environment(paths);
    if (!run) return environment_ready ? 0 : 1;
    if (!environment_ready) {
        std::cerr << "FPGA Manager environment is not ready; refusing --run\n";
        return 1;
    }
    if (interval_seconds < kDefaultIntervalSeconds) {
        std::cerr << "--interval must be at least " << kDefaultIntervalSeconds
                  << " seconds\n";
        return 2;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    return run_switching(paths, interval_seconds, count);
}
