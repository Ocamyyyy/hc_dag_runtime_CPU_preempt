#include "device/linux_fpga_manager_driver.h"
#include "device/fpga_session_guard.h"
#include "runtime/cpu_topology.h"

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_set>
#include <utility>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace {
thread_local const void* current_configuration_driver = nullptr;

int64_t monotonic_time_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(
               steady_clock::now().time_since_epoch())
        .count();
}

bool valid_basename(const std::string& name) {
    if (name.empty() || name == "." || name == "..") return false;
    if (std::filesystem::path(name).filename().string() != name) return false;
    for (unsigned char character : name) {
        if (!std::isalnum(character) && character != '.' && character != '_' &&
            character != '-') {
            return false;
        }
    }
    return true;
}

std::string mapping_key(int resource_id, int rp_id, int function_id,
                        int bitstream_id) {
    return std::to_string(resource_id) + ":" + std::to_string(rp_id) + ":" +
           std::to_string(function_id) + ":" + std::to_string(bitstream_id);
}

bool write_attribute(const std::filesystem::path& path,
                     const std::string& value) {
    int descriptor = ::open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (descriptor < 0) return false;

    const std::string content = value + "\n";
    std::size_t written = 0;
    while (written < content.size()) {
        const ssize_t result =
            ::write(descriptor, content.data() + written,
                    content.size() - written);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) {
            ::close(descriptor);
            return false;
        }
        written += static_cast<std::size_t>(result);
    }
    return ::close(descriptor) == 0;
}

std::optional<std::string> read_attribute(
    const std::filesystem::path& path) {
    std::ifstream input(path);
    if (!input) return std::nullopt;
    std::string value;
    std::getline(input, value);
    if (!input && !input.eof()) return std::nullopt;
    while (!value.empty() &&
           std::isspace(static_cast<unsigned char>(value.back()))) {
        value.pop_back();
    }
    return value;
}

}

class LinuxFpgaManagerDriver::Impl {
public:
    Impl(std::vector<FpgaFirmwareMapping> mappings,
         LinuxFpgaManagerPaths configured_paths)
        : firmware_mappings(std::move(mappings)),
          paths(std::move(configured_paths)) {}

    bool initialize() {
        std::unique_lock<std::mutex> lock(mutex);
        if (closed) return false;
        if (initialized) return true;
        if (!validate_configuration()) return false;

        try {
            worker = std::thread([this] { worker_loop(); });
        } catch (...) {
            return false;
        }
        condition.wait(lock, [this] { return worker_ready; });
        if (affinity_error || startup_error) {
            closed = true;
            lock.unlock();
            worker.join();
            return false;
        }
        initialized = true;
        return true;
    }

    bool configure_async(ReconfigurationRequest request,
                         CompletionCallback callback) {
        if (!callback || request.configuration_request_id == 0 ||
            request.resource_id < 0 || request.rp_id < 0 ||
            request.function_id < 0 || request.bitstream_id < 0 ||
            request.expected_config_us < 0) {
            return false;
        }

        std::lock_guard<std::mutex> lock(mutex);
        if (!initialized || closing || closed) return false;
        const FpgaFirmwareMapping* mapping = find_mapping(request);
        int npu_context = 0;
        if (!mapping || identities.count(request.configuration_request_id) ||
            hc_fpga_configuration_claim(paths.experimental_npu_dpr,&npu_context)) return false;
        auto session_lease = std::shared_ptr<void>(this, [](void*) { hc_fpga_configuration_release(); });
        identities.insert(request.configuration_request_id);
        pending.push_back(
            {std::move(request), mapping->firmware_basename,
             std::move(callback), std::move(session_lease), npu_context});
        condition.notify_one();
        return true;
    }

    bool execute_async(ExecutionRequest, CompletionCallback) {
        return false;
    }

    bool reset_rp(int, int) { return false; }

    void shutdown() {
        if (current_configuration_driver == this)
            throw std::logic_error("FPGA Manager shutdown requires a control thread");
        std::lock_guard<std::mutex> join(join_mutex);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closed) return;
            closing = true;
        }
        condition.notify_all();
        if (worker.joinable()) worker.join();

        std::lock_guard<std::mutex> lock(mutex);
        initialized = false;
        closing = false;
        closed = true;
    }

private:
    struct PendingConfiguration {
        ReconfigurationRequest request;
        std::string firmware_basename;
        CompletionCallback callback;
        std::shared_ptr<void> session_lease;
        int npu_context{0};
    };

    bool validate_configuration() const {
        if (paths.experimental_npu_dpr != paths.acknowledge_unverified_dpr ||
            firmware_mappings.empty() || paths.manager_root.empty() ||
            paths.firmware_root.empty()) {
            return false;
        }

        std::unordered_set<std::string> keys;
        for (const auto& mapping : firmware_mappings) {
            if (mapping.resource_id < 0 || mapping.rp_id < 0 ||
                mapping.function_id < 0 || mapping.bitstream_id < 0 ||
                !valid_basename(mapping.firmware_basename) ||
                !keys.insert(mapping_key(mapping.resource_id, mapping.rp_id,
                                         mapping.function_id,
                                         mapping.bitstream_id))
                     .second) {
                return false;
            }
        }

        const std::filesystem::path manager_root(paths.manager_root);
        const std::filesystem::path firmware_root(paths.firmware_root);
        const auto flags = manager_root / "flags";
        const auto firmware = manager_root / "firmware";
        const auto state = manager_root / "state";
        return std::filesystem::is_directory(manager_root) &&
               std::filesystem::is_directory(firmware_root) &&
               std::filesystem::exists(flags) &&
               std::filesystem::exists(firmware) &&
               std::filesystem::exists(state) &&
               ::access(flags.c_str(), W_OK) == 0 &&
               ::access(firmware.c_str(), W_OK) == 0 &&
               ::access(state.c_str(), R_OK) == 0 &&
               ::access(firmware_root.c_str(), R_OK | X_OK) == 0;
    }

    const FpgaFirmwareMapping* find_mapping(
        const ReconfigurationRequest& request) const {
        for (const auto& mapping : firmware_mappings) {
            if (mapping.resource_id == request.resource_id &&
                mapping.rp_id == request.rp_id &&
                mapping.function_id == request.function_id &&
                mapping.bitstream_id == request.bitstream_id) {
                return &mapping;
            }
        }
        return nullptr;
    }

    FpgaDriverResult perform_configuration(
        const PendingConfiguration& operation) const {
        FpgaDriverResult result;
        result.start_time_us = monotonic_time_us();
        const std::filesystem::path manager_root(paths.manager_root);
        const std::filesystem::path firmware_path =
            std::filesystem::path(paths.firmware_root) /
            operation.firmware_basename;

        if (ffttest_session_is_quarantined()) {
            result.error_code = static_cast<int>(LinuxFpgaManagerErrorCode::SESSION_QUARANTINED);
            result.error_message = "device quarantined before CONFIG; no firmware write attempted";
        } else if (!std::filesystem::is_regular_file(firmware_path) ||
            ::access(firmware_path.c_str(), R_OK) != 0) {
            result.error_code = static_cast<int>(
                LinuxFpgaManagerErrorCode::FIRMWARE_NOT_FOUND);
            result.error_message = "registered FPGA firmware is unavailable";
        } else if (paths.prepare_flags_once && read_attribute(manager_root / "flags") != std::optional<std::string>("1")) {
            result.error_code = static_cast<int>(LinuxFpgaManagerErrorCode::FLAGS_STATE_CHANGED);
            result.error_message = "prepared partial-reconfiguration flags changed; explicit reinitialization required";
        } else if (!paths.prepare_flags_once && !write_attribute(manager_root / "flags", "1")) {
            result.error_code = static_cast<int>(
                LinuxFpgaManagerErrorCode::FLAGS_WRITE_FAILED);
            result.error_message = "failed to write FPGA manager flags";
        } else if (!write_attribute(manager_root / "firmware",
                                    operation.firmware_basename)) {
            result.error_code = static_cast<int>(
                LinuxFpgaManagerErrorCode::FIRMWARE_WRITE_FAILED);
            result.error_message = "failed to write FPGA manager firmware";
        } else {
            const auto state = read_attribute(manager_root / "state");
            if (!state) {
                result.error_code = static_cast<int>(
                    LinuxFpgaManagerErrorCode::STATE_READ_FAILED);
                result.error_message = "failed to read FPGA manager state";
            } else if (*state != "operating") {
                result.error_code = static_cast<int>(
                    LinuxFpgaManagerErrorCode::STATE_NOT_OPERATING);
                result.error_message = "FPGA manager state is " + *state;
            } else {
                result.success = true;
            }
        }
        result.end_time_us = monotonic_time_us();
        return result;
    }

    void worker_loop() {
        current_configuration_driver = this;
        CpuBinding binding;
        if (paths.device_cpu_core >= 0) binding = bind_current_thread(paths.device_cpu_core);
        int preparation_error = 0;
        if (!binding.error && paths.prepare_flags_once) {
            if (hc_fpga_configuration_claim(0,nullptr)) preparation_error = static_cast<int>(LinuxFpgaManagerErrorCode::PREPARATION_RESOURCE_BUSY);
            else {
                auto reservation=std::shared_ptr<void>(this,[](void*){hc_fpga_configuration_release();});
                const auto flags = std::filesystem::path(paths.manager_root)/"flags";
                if (!write_attribute(flags,"1")) preparation_error = static_cast<int>(LinuxFpgaManagerErrorCode::FLAGS_WRITE_FAILED);
                else if (read_attribute(flags) != std::optional<std::string>("1")) preparation_error = static_cast<int>(LinuxFpgaManagerErrorCode::FLAGS_STATE_CHANGED);
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            affinity_error = binding.error;
            startup_error = preparation_error;
            worker_ready = true;
        }
        condition.notify_all();
        if (paths.device_cpu_core >= 0)
            std::cout << "[FpgaManager] target_core=" << binding.target << " actual_core=" << binding.actual
                      << " affinity_error=" << binding.error << '\n';
        if (paths.experimental_npu_dpr)
            std::cerr << "[FpgaManager] EXPERIMENTAL_UNVERIFIED_NPU_DPR enabled; API-window admission only, no compute/PCAP overlap or numerical safety guarantee\n";
        if (binding.error || preparation_error) {
            if (preparation_error) std::cerr << "[FpgaManager] flags preparation failed error=" << preparation_error << '\n';
            current_configuration_driver = nullptr; return;
        }
        for (;;) {
            PendingConfiguration operation;
            {
                std::unique_lock<std::mutex> lock(mutex);
                condition.wait(lock,
                               [&] { return closing || !pending.empty(); });
                if (pending.empty()) {
                    if (closing) { current_configuration_driver = nullptr; return; }
                    continue;
                }
                operation = std::move(pending.front());
                pending.pop_front();
            }

            FpgaDriverResult result;
            const auto started = monotonic_time_us();
            try { result = perform_configuration(operation); }
            catch (const std::exception& error) {
                result.error_code = static_cast<int>(LinuxFpgaManagerErrorCode::IO_EXCEPTION);
                result.error_message = error.what();
                result.start_time_us = started;
                result.end_time_us = monotonic_time_us();
            } catch (...) {
                result.error_code = static_cast<int>(LinuxFpgaManagerErrorCode::IO_EXCEPTION);
                result.error_message = "unexpected FPGA Manager I/O exception";
                result.start_time_us = started;
                result.end_time_us = monotonic_time_us();
            }
            if (result.success && hc_fpga_configuration_completed()) {
                result.success = false;
                result.error_code = static_cast<int>(LinuxFpgaManagerErrorCode::SESSION_QUARANTINED);
                result.error_message = "shared device failure observed at CONFIG completion; identity not reusable";
            }
            if (!result.success && (paths.experimental_npu_dpr ||
                result.error_code != static_cast<int>(LinuxFpgaManagerErrorCode::FIRMWARE_NOT_FOUND)))
                ffttest_session_quarantine();
            result.experimental_npu_dpr = paths.experimental_npu_dpr;
            result.npu_session_at_config_submit = (operation.npu_context & 1) != 0;
            result.npu_call_active_at_config_submit = (operation.npu_context & 2) != 0;
            operation.session_lease.reset();
            try {
                operation.callback(std::move(result));
            } catch (...) {
            }
        }
    }

    std::vector<FpgaFirmwareMapping> firmware_mappings;
    LinuxFpgaManagerPaths paths;
    mutable std::mutex mutex;
    std::mutex join_mutex;
    std::condition_variable condition;
    std::deque<PendingConfiguration> pending;
    std::thread worker;
    std::unordered_set<uint64_t> identities;
    bool worker_ready{false};
    int affinity_error{0};
    int startup_error{0};
    bool initialized{false};
    bool closing{false};
    bool closed{false};
};

LinuxFpgaManagerDriver::LinuxFpgaManagerDriver(
    std::vector<FpgaFirmwareMapping> firmware_mappings,
    LinuxFpgaManagerPaths paths)
    : impl_(std::make_unique<Impl>(std::move(firmware_mappings),
                                  std::move(paths))) {}

LinuxFpgaManagerDriver::~LinuxFpgaManagerDriver() { shutdown(); }

bool LinuxFpgaManagerDriver::initialize() { return impl_->initialize(); }

bool LinuxFpgaManagerDriver::configure_async(
    ReconfigurationRequest request, CompletionCallback callback) {
    return impl_->configure_async(std::move(request), std::move(callback));
}

bool LinuxFpgaManagerDriver::execute_async(ExecutionRequest request,
                                           CompletionCallback callback) {
    return impl_->execute_async(std::move(request), std::move(callback));
}

bool LinuxFpgaManagerDriver::reset_rp(int resource_id, int rp_id) {
    return impl_->reset_rp(resource_id, rp_id);
}

void LinuxFpgaManagerDriver::shutdown() { impl_->shutdown(); }
bool LinuxFpgaManagerDriver::is_callback_thread() const { return current_configuration_driver == impl_.get(); }
