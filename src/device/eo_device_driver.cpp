#include "device/eo_device_driver.h"
#include "runtime/cpu_topology.h"
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <sched.h>

namespace {
thread_local const void* current_eo_driver = nullptr;
int64_t clock_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

class EoDeviceDriver::Impl {
public:
    struct Work { ExecutionRequest request; CompletionCallback callback; };
    Impl(std::shared_ptr<EoSession> node_session, std::shared_ptr<const ExecutionRegistry> functions,
         EoMapping fixed_mapping, int core)
        : session(std::move(node_session)), registry(std::move(functions)),
          mapping(std::move(fixed_mapping)), device_core(core) {}
    bool initialize() {
        std::unique_lock<std::mutex> lock(mutex);
        if (closing || !session || !registry) return false;
        if (worker.joinable()) return initialized;
        worker = std::thread([this] { loop(); });
        condition.wait(lock, [this] { return startup; });
        return initialized;
    }
    bool execute_async(ExecutionRequest request, CompletionCallback callback) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!initialized || closing || busy || !callback || identities.count(request.request_id) ||
            registry->validate(request) != SubmitStatus::ACCEPTED ||
            (request.target.node_type != NodeType::FPGA && request.target.node_type != NodeType::NPU)) return false;
        if (request.target.node_type == NodeType::FPGA && !resident(request.target)) return false;
        if (request.target.node_type == NodeType::NPU && (request.target.resource_id != mapping.npu_resource ||
            (request.target.function_id != 330 && request.target.function_id != 322 &&
             !(request.target.function_id==420&&session->supports_soft_model())) || request.target.rp_id != -1 || request.target.configuration_id != -1)) return false;
        busy = true;
        identities.insert(request.request_id);
        pending = Work{std::move(request), std::move(callback)};
        condition.notify_all();
        return true;
    }
    bool resident(const ExecutionTarget& target) const {
        for (const auto& entry : eo_resident_compatibility(mapping))
            if (target.node_type == NodeType::FPGA && target.resource_id == entry.resource_id &&
                target.rp_id == entry.rp_id && target.function_id == entry.function_id &&
                target.configuration_id == entry.bitstream_id) return session->fpga_residency_known();
        return false;
    }
    void loop() {
        current_eo_driver = this;
        const auto binding = bind_current_thread(device_core);
        bool admitted = false;
        try { admitted = !binding.error && session->initialize(); } catch (...) {}
        std::cout << "[EoDevice] target_core=" << device_core << " actual_core=" << binding.actual
                  << " affinity_error=" << binding.error << " initialized=" << admitted << '\n';
        {
            std::lock_guard<std::mutex> lock(mutex);
            initialized = admitted;
            startup = true;
        }
        condition.notify_all();
        if (admitted) while (true) {
            std::optional<Work> work;
            {
                std::unique_lock<std::mutex> lock(mutex);
                condition.wait(lock, [this] { return closing || pending.has_value(); });
                if (!pending && closing) break;
                work = std::move(pending);
                pending.reset();
            }
            FpgaDriverResult completion;
            completion.start_time_us = clock_us();
            try {
                if (work->request.deadline_monotonic_us && completion.start_time_us >= work->request.deadline_monotonic_us) {
                    completion.error_code = static_cast<int>(ExecutionError::DEADLINE_EXPIRED);
                    completion.error_message = "EO device deadline expired before submission";
                } else {
                    const auto result = session->execute(work->request);
                    completion.success = result.status == ExecutionStatus::SUCCEEDED;
                    completion.completed_frames = result.completed_frames;
                    completion.buffers_quarantined = result.buffers_quarantined;
                    completion.error_code = result.error_code;
                    completion.error_message = result.error_message;
                }
            } catch (const std::exception& error) {
                completion.error_message = error.what();
                completion.error_code = static_cast<int>(ExecutionError::OPERATOR_FAILED);
                completion.buffers_quarantined = true;
            } catch (...) {
                completion.error_message = "unexpected EO device exception";
                completion.error_code = static_cast<int>(ExecutionError::OPERATOR_FAILED);
                completion.buffers_quarantined = true;
            }
            completion.end_time_us = clock_us();
            completion.actual_cpu_core = sched_getcpu();
            if (completion.success && work->request.deadline_monotonic_us &&
                completion.end_time_us > work->request.deadline_monotonic_us) {
                completion.success = false;
                completion.error_code = static_cast<int>(ExecutionError::DEADLINE_EXPIRED);
                completion.error_message = "EO deadline expired after bounded native completion";
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                busy = false;
            }
            try { work->callback(std::move(completion)); } catch (...) {}
        }
        session->shutdown();
        current_eo_driver = nullptr;
    }
    void shutdown() {
        if (current_eo_driver == this) throw std::logic_error("EO Driver shutdown requires a control thread");
        std::lock_guard<std::mutex> join(join_mutex);
        {
            std::lock_guard<std::mutex> lock(mutex);
            closing = true;
        }
        condition.notify_all();
        if (worker.joinable()) worker.join();
        std::lock_guard<std::mutex> lock(mutex);
        initialized = false;
    }
    std::shared_ptr<EoSession> session;
    std::shared_ptr<const ExecutionRegistry> registry;
    EoMapping mapping;
    int device_core;
    std::mutex mutex, join_mutex;
    std::condition_variable condition;
    std::thread worker;
    std::optional<Work> pending;
    std::set<uint64_t> identities;
    bool startup{false}, initialized{false}, closing{false}, busy{false};
};

EoDeviceDriver::EoDeviceDriver(std::shared_ptr<EoSession> session,
    std::shared_ptr<const ExecutionRegistry> registry, EoMapping mapping, int core)
    : impl_(std::make_unique<Impl>(std::move(session), std::move(registry), std::move(mapping), core)) {}
EoDeviceDriver::~EoDeviceDriver() { shutdown(); }
bool EoDeviceDriver::initialize() { return impl_->initialize(); }
bool EoDeviceDriver::execute_async(ExecutionRequest request, CompletionCallback callback) {
    return impl_->execute_async(std::move(request), std::move(callback));
}
bool EoDeviceDriver::resident_configuration(const ExecutionTarget& target) const { return impl_->resident(target); }
bool EoDeviceDriver::is_callback_thread() const { return current_eo_driver == impl_.get(); }
void EoDeviceDriver::shutdown() { impl_->shutdown(); }
