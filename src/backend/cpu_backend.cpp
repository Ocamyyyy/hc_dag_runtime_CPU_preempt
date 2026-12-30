#include "backend/backend.h"
#include "backend/execution_registry.h"
#include "runtime/cpu_worker.h"
#include <chrono>
#include <condition_variable>
#include <set>
#include <stdexcept>
#include <sched.h>
#include <time.h>
#include <algorithm>

namespace {
int64_t time_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

class CpuBackend::Impl {
public:
    Impl(std::shared_ptr<CpuWorker> configured_worker,
         std::shared_ptr<const ExecutionRegistry> configured_registry, bool preempt)
        : worker(std::move(configured_worker)), registry(std::move(configured_registry)), cooperative(preempt) {}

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
        if (active && !cooperative) return SubmitStatus::RESOURCE_BUSY;
        const auto implementation = registry->implementation(request.target.function_id, NodeType::CPU);
        if (!implementation || !implementation->execute) return SubmitStatus::UNSUPPORTED_TARGET;
        const bool resumable = cooperative && implementation->cooperative_cpu &&
                               registry->is_private_cpu_domain(request.target);
        if (request.logical_cpu_budget_us < 0 || (request.logical_cpu_budget_us && !request.on_progress))
            return SubmitStatus::INVALID_REQUEST;
        if (request.logical_cpu_budget_us && !resumable) return SubmitStatus::UNSUPPORTED_TARGET;
        if (cooperative && !resumable) return SubmitStatus::UNSUPPORTED_TARGET;
        auto domain = resumable ? std::shared_ptr<void>{} : registry->try_acquire_domain(request.target);
        if (!resumable && !domain) return SubmitStatus::RESOURCE_BUSY;
        auto payload = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        auto lease = std::make_shared<BufferLease>();
        const auto lease_status = lease->acquire(*payload);
        if (lease_status != SubmitStatus::ACCEPTED) return lease_status;
        const auto identity = request.request_id;
        ++active;
        identities.insert(identity);
        const int priority = request.priority;
        const auto enqueued = time_us();
        const auto service_origin = std::make_shared<int64_t>(0);
        const auto progress = [notify=request.on_progress,identity,job=request.job_id,node=request.node_id,
                               resource=request.target.resource_id,service_origin](bool resumed,int64_t service) {
            if (!notify) return;
            try { notify({resumed ? ExecutionProgressKind::RESUME : ExecutionProgressKind::PREEMPT,
                          identity,job,node,resource,time_us(),std::max<int64_t>(0,service-*service_origin)}); } catch (...) {}
        };
        auto operation = [this, request = std::move(request),
                                  callback = std::move(callback), implementation, payload, lease, domain,service_origin,enqueued] () mutable {
            ExecutionResult result;
            const int64_t start = time_us();
            const int64_t service_start = CpuWorker::processor_service_us();
            *service_origin = service_start;
            try {
                if (request.on_progress) CpuWorker::set_service_observer(
                    [notify=request.on_progress,identity=request.request_id,job=request.job_id,node=request.node_id,
                     resource=request.target.resource_id,service_origin](int64_t service) {
                        try { notify({ExecutionProgressKind::SERVICE,identity,job,node,resource,time_us(),
                                      std::max<int64_t>(0,service-*service_origin)}); } catch (...) {}
                    });
                if (request.on_progress)
                    request.on_progress({ExecutionProgressKind::START,request.request_id,request.job_id,
                        request.node_id,request.target.resource_id,start,0});
                if (CpuWorker::context_error()) {
                    result.error_code = static_cast<int>(ExecutionError::OPERATOR_FAILED);
                    result.error_message = "CPU execution context initialization failed";
                } else if (sched_getcpu() != worker->get_core()) {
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
            result.timing.components_us["cpu_max_checkpoint_service_gap"]=CpuWorker::max_checkpoint_service_gap_us();
            result.timing.components_us["cpu_max_checkpoint_wall_gap"]=CpuWorker::max_checkpoint_wall_gap_us();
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
            result.timing.enqueued_us=enqueued;result.timing.worker_start_us=start;
            result.timing.api_start_us=start;result.timing.api_end_us=result.end_time_us;
            result.timing.shared_wait_us=0;
            result.timing.shared_domain=domain ? "CPU_SERIALIZATION_DOMAIN" : "PRIVATE_CPU_CONTEXT";
            const auto service_end = CpuWorker::processor_service_us();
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
            if (request.logical_cpu_budget_us && result.status == ExecutionStatus::SUCCEEDED) {
                try {
                    CpuWorker::reserve_logical_budget(request.logical_cpu_budget_us,result.processor_service_us,
                        [notify=request.on_progress,identity=request.request_id,job=request.job_id,node=request.node_id,
                         resource=request.target.resource_id,actual=result.processor_service_us,lease](ExecutionProgressKind kind,int64_t logical) {
                            if (kind == ExecutionProgressKind::LOGICAL_COMPLETE || kind == ExecutionProgressKind::LOGICAL_CANCELLED)
                                lease->release();
                            notify({kind,identity,job,node,resource,time_us(),actual,logical});
                        });
                } catch (const std::exception& error) {
                    result.status = ExecutionStatus::FAILED;
                    result.error_code = static_cast<int>(ExecutionError::OPERATOR_FAILED);
                    result.error_message = error.what();
                }
            }
            lease->finish(result.status == ExecutionStatus::SUCCEEDED, result.buffers_quarantined,
                          !request.logical_cpu_budget_us || result.status != ExecutionStatus::SUCCEEDED);
            domain.reset();
            try { callback(std::move(result)); } catch (...) {}
            {
                std::lock_guard<std::mutex> state_lock(mutex);
                --active;
            }
            condition.notify_all();
        };
        bool posted = false;
        try {
            posted = resumable ? worker->post_cooperative(priority,std::move(operation),progress)
                               : worker->post(priority,std::move(operation));
        } catch (...) {}
        if (!posted) {
            --active;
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
        lock.unlock();
        if (worker) worker->stop();
        lock.lock();
        condition.wait(lock, [this] { return !active; });
        closed = true;
        initialized = false;
    }

    std::shared_ptr<CpuWorker> worker;
    std::shared_ptr<const ExecutionRegistry> registry;
    std::mutex mutex;
    std::condition_variable condition;
    std::set<uint64_t> identities;
    bool initialized{false};
    std::size_t active{0};
    bool cooperative{false};
    bool closing{false};
    bool closed{false};
};

CpuBackend::CpuBackend(std::shared_ptr<CpuWorker> worker,
                       std::shared_ptr<const ExecutionRegistry> registry, bool cooperative)
    : impl_(std::make_unique<Impl>(std::move(worker), std::move(registry),cooperative)) {}
CpuBackend::~CpuBackend() { shutdown(); }
bool CpuBackend::initialize() { return impl_->initialize(); }
SubmitStatus CpuBackend::submit(ExecutionRequest request, CompletionCallback callback) {
    return impl_->submit(std::move(request), std::move(callback));
}
void CpuBackend::shutdown() { impl_->shutdown(); }
std::shared_ptr<CpuWorker> CpuBackend::worker() const { return impl_->worker; }
bool CpuBackend::is_preemptable() const { return impl_->cooperative; }
bool CpuBackend::supports_preemption(int function_id) const {
    const auto implementation = impl_->registry->implementation(function_id,NodeType::CPU);
    return impl_->cooperative && implementation && implementation->cooperative_cpu;
}
