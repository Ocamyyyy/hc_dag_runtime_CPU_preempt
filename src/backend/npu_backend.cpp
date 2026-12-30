#include "backend/npu_backend.h"
#include <atomic>
#include <condition_variable>
#include <set>
#include <stdexcept>
#include <chrono>

class NpuBackend::Impl {
public:
    Impl(std::shared_ptr<IFpgaDeviceDriver> configured_driver,
         std::shared_ptr<const ExecutionRegistry> configured_registry)
        : driver(std::move(configured_driver)), registry(std::move(configured_registry)) {}

    bool initialize() {
        std::lock_guard<std::mutex> lock(mutex);
        if (closing || !driver || !registry) return false;
        if (!initialized) initialized = driver->initialize();
        return initialized;
    }

    SubmitStatus submit(ExecutionRequest request, CompletionCallback callback) {
        if (!callback || request.target.node_type != NodeType::NPU || request.target.rp_id != -1 ||
            request.target.configuration_id != -1) return SubmitStatus::INVALID_REQUEST;
        std::unique_lock<std::mutex> lock(mutex);
        if (closed) return SubmitStatus::CLOSED;
        if (closing) return SubmitStatus::SHUTTING_DOWN;
        if (!initialized) return SubmitStatus::NOT_INITIALIZED;
        const auto status = registry->validate(request);
        if (status != SubmitStatus::ACCEPTED) return status;
        if (identities.count(request.request_id)) return SubmitStatus::INVALID_REQUEST;
        if (busy) return SubmitStatus::RESOURCE_BUSY;
        auto domain = registry->try_acquire_domain(request.target);
        if (!domain) return SubmitStatus::RESOURCE_BUSY;
        auto lease = std::make_shared<BufferLease>();
        const auto payload = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        const auto leased = lease->acquire(*payload);
        if (leased != SubmitStatus::ACCEPTED) return leased;
        busy = true;
        ++driver_calls;
        const auto identity = request.request_id;
        identities.insert(identity);
        lock.unlock();
        const auto delivered = std::make_shared<std::atomic<bool>>(false);
        bool accepted = false;
        try {
            accepted = driver->execute_async(request,
                [this, request, payload, lease, domain, delivered, callback = std::move(callback)]
                (FpgaDriverResult completion) mutable {
                    if (delivered->exchange(true)) return;
                    if (completion.success && completion.completed_frames != payload->end - payload->begin) {
                        completion.success = false;
                        completion.error_code = static_cast<int>(ExecutionError::INCOMPLETE_BATCH);
                        completion.error_message = "NPU invocation incomplete";
                    }
                    const bool retain = request.retain_output_ownership && completion.success;
                    lease->finish(completion.success, completion.buffers_quarantined,!retain);
                    domain.reset();
                    ExecutionResult result;
                    if (retain) result.output_ownership = lease;
                    result.request_id = request.request_id;
                    result.job_id = request.job_id;
                    result.node_id = request.node_id;
                    result.actual_target = request.target;
                    result.status = completion.cancelled ? ExecutionStatus::CANCELLED :
                        completion.success ? ExecutionStatus::SUCCEEDED : ExecutionStatus::FAILED;
                    result.start_time_us = completion.start_time_us;
                    result.end_time_us = completion.end_time_us;
                    result.actual_exec_us = completion.end_time_us - completion.start_time_us;
                    result.completed_frames = completion.completed_frames;
                    result.buffers_quarantined = completion.buffers_quarantined;
                    result.driver_cpu_core = completion.actual_cpu_core;
                    result.timing = completion.timing;
                    result.error_code = completion.error_code;
                    if (!completion.success && !result.error_code)
                        result.error_code = static_cast<int>(ExecutionError::OPERATOR_FAILED);
                    result.error_message = completion.error_message;
                    {
                        std::lock_guard<std::mutex> state(mutex);
                        busy = false;
                    }
                    result.timing.resource_release_us=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                    try { callback(std::move(result)); } catch (...) {}
                });
        } catch (...) { accepted = false; }
        lock.lock();
        --driver_calls;
        if (!accepted) { busy = false; identities.erase(identity); }
        condition.notify_all();
        return accepted ? SubmitStatus::ACCEPTED : SubmitStatus::DRIVER_REJECTED;
    }

    void shutdown() {
        if (driver && driver->is_callback_thread())
            throw std::logic_error("NpuBackend shutdown requires a control thread");
        std::lock_guard<std::mutex> join(join_mutex);
        std::unique_lock<std::mutex> lock(mutex);
        if (closed) return;
        closing = true;
        condition.wait(lock, [this] { return driver_calls == 0; });
        lock.unlock();
        if (driver) driver->shutdown();
        lock.lock();
        closed = true;
        initialized = false;
    }

    std::shared_ptr<IFpgaDeviceDriver> driver;
    std::shared_ptr<const ExecutionRegistry> registry;
    std::mutex mutex, join_mutex;
    std::condition_variable condition;
    std::set<uint64_t> identities;
    unsigned driver_calls{0};
    bool initialized{false}, busy{false}, closing{false}, closed{false};
};

NpuBackend::NpuBackend(std::shared_ptr<IFpgaDeviceDriver> driver,
                       std::shared_ptr<const ExecutionRegistry> registry)
    : impl_(std::make_unique<Impl>(std::move(driver), std::move(registry))) {}
NpuBackend::~NpuBackend() { shutdown(); }
bool NpuBackend::initialize() { return impl_->initialize(); }
SubmitStatus NpuBackend::submit(ExecutionRequest request, CompletionCallback callback) {
    return impl_->submit(std::move(request), std::move(callback));
}
void NpuBackend::shutdown() { impl_->shutdown(); }
