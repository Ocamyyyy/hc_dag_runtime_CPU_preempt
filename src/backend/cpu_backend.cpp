#include "backend/backend.h"
#include "backend/execution_registry.h"
#include "runtime/cpu_worker.h"
#include <chrono>
#include <condition_variable>
#include <set>
#include <stdexcept>
#include <sched.h>
#include <time.h>

namespace {
int64_t time_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
int64_t service_us() {
    timespec value{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value)) return -1;
    return int64_t(value.tv_sec) * 1000000 + value.tv_nsec / 1000;
}
}

class CpuBackend::Impl {
public:
    Impl(std::shared_ptr<CpuWorker> configured_worker,
         std::shared_ptr<const ExecutionRegistry> configured_registry)
        : worker(std::move(configured_worker)), registry(std::move(configured_registry)) {}

    bool initialize() {
        std::lock_guard<std::mutex> lock(mutex);
        if (closed || !worker || !registry) return false;
        worker->start();
        initialized = worker->accepting() && worker->get_affinity_error() == 0;
        return initialized;
    }

    SubmitStatus submit(ExecutionRequest request, CompletionCallback callback) {
        if (!callback || request.target.node_type != NodeType::CPU ||
            !worker || request.target.cpu_core != worker->get_core())
            return SubmitStatus::INVALID_REQUEST;
        std::lock_guard<std::mutex> lock(mutex);
        if (closed) return SubmitStatus::CLOSED;
        if (closing) return SubmitStatus::SHUTTING_DOWN;
        if (!initialized) return SubmitStatus::NOT_INITIALIZED;
        const auto status = registry->validate(request);
        if (status != SubmitStatus::ACCEPTED) return status;
        if (identities.count(request.request_id)) return SubmitStatus::INVALID_REQUEST;
        if (active) return SubmitStatus::RESOURCE_BUSY;
        const auto implementation = registry->implementation(request.target.function_id, NodeType::CPU);
        if (!implementation || !implementation->execute) return SubmitStatus::UNSUPPORTED_TARGET;
        auto domain = registry->try_acquire_domain(request.target);
        if (!domain) return SubmitStatus::RESOURCE_BUSY;
        auto payload = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        auto lease = std::make_shared<BufferLease>();
        const auto lease_status = lease->acquire(*payload);
        if (lease_status != SubmitStatus::ACCEPTED) return lease_status;
        const auto identity = request.request_id;
        active = true;
        identities.insert(identity);
        const int priority = request.priority;
        bool posted = worker->post(priority, [this, request = std::move(request),
                                  callback = std::move(callback), implementation, payload, lease, domain] () mutable {
            ExecutionResult result;
            const int64_t start = time_us();
            const int64_t service_start = service_us();
            try {
                if (sched_getcpu() != worker->get_core()) {
                    result.error_code = static_cast<int>(ExecutionError::AFFINITY_FAILED);
                    result.error_message = "CPU Worker is not running on its configured core";
                } else if (request.deadline_monotonic_us && start >= request.deadline_monotonic_us) {
                    result.error_code = static_cast<int>(ExecutionError::DEADLINE_EXPIRED);
                    result.error_message = "deadline expired before CPU operation";
                } else {
                    result = implementation->execute(request);
                }
            } catch (const std::exception& error) {
                result.status = ExecutionStatus::FAILED;
                result.error_code = static_cast<int>(ExecutionError::OPERATOR_FAILED);
                result.error_message = error.what();
            } catch (...) {
                result.status = ExecutionStatus::FAILED;
                result.error_code = static_cast<int>(ExecutionError::OPERATOR_FAILED);
                result.error_message = "CPU operator threw an unknown exception";
            }
            result.request_id = request.request_id;
            result.job_id = request.job_id;
            result.node_id = request.node_id;
            result.actual_target = request.target;
            result.actual_target.cpu_core = sched_getcpu();
            if (result.actual_target.cpu_core != worker->get_core()) {
                result.status = ExecutionStatus::FAILED;
                result.error_code = static_cast<int>(ExecutionError::AFFINITY_FAILED);
                result.error_message = "CPU affinity changed during the operator";
            }
            result.start_time_us = start;
            result.end_time_us = time_us();
            result.actual_exec_us = result.end_time_us - start;
            const auto service_end = service_us();
            if (service_start >= 0 && service_end >= service_start)
                result.processor_service_us = service_end - service_start;
            if (result.status == ExecutionStatus::FAILED && !result.error_code)
                result.error_code = static_cast<int>(ExecutionError::OPERATOR_FAILED);
            if (request.deadline_monotonic_us && result.end_time_us > request.deadline_monotonic_us) {
                result.status = ExecutionStatus::FAILED;
                result.error_code = static_cast<int>(ExecutionError::DEADLINE_EXPIRED);
                result.error_message = "CPU deadline expired at collection; no forced preemption";
            }
            if (result.status == ExecutionStatus::SUCCEEDED &&
                result.completed_frames != payload->end - payload->begin) {
                result.status = ExecutionStatus::FAILED;
                result.error_code = static_cast<int>(ExecutionError::INCOMPLETE_BATCH);
                result.error_message = "CPU operator did not complete the entire invocation";
            }
            lease->finish(result.status == ExecutionStatus::SUCCEEDED, result.buffers_quarantined);
            domain.reset();
            try { callback(std::move(result)); } catch (...) {}
            {
                std::lock_guard<std::mutex> state_lock(mutex);
                active = false;
            }
            condition.notify_all();
        });
        if (!posted) {
            active = false;
            identities.erase(identity);
            return SubmitStatus::CLOSED;
        }
        return SubmitStatus::ACCEPTED;
    }

    void shutdown() {
        if (worker && worker->is_current_thread())
            throw std::logic_error("CpuBackend shutdown must run on the owner thread, not its callback");
        std::unique_lock<std::mutex> lock(mutex);
        closing = true;
        condition.wait(lock, [this] { return !active; });
        lock.unlock();
        if (worker) worker->stop();
        lock.lock();
        closed = true;
        initialized = false;
    }

    std::shared_ptr<CpuWorker> worker;
    std::shared_ptr<const ExecutionRegistry> registry;
    std::mutex mutex;
    std::condition_variable condition;
    std::set<uint64_t> identities;
    bool initialized{false};
    bool active{false};
    bool closing{false};
    bool closed{false};
};

CpuBackend::CpuBackend(std::shared_ptr<CpuWorker> worker,
                       std::shared_ptr<const ExecutionRegistry> registry)
    : impl_(std::make_unique<Impl>(std::move(worker), std::move(registry))) {}
CpuBackend::~CpuBackend() { shutdown(); }
bool CpuBackend::initialize() { return impl_->initialize(); }
SubmitStatus CpuBackend::submit(ExecutionRequest request, CompletionCallback callback) {
    return impl_->submit(std::move(request), std::move(callback));
}
void CpuBackend::shutdown() { impl_->shutdown(); }
std::shared_ptr<CpuWorker> CpuBackend::worker() const { return impl_->worker; }
