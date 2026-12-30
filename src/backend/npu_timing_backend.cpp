#include "backend/npu_timing_backend.h"
#include "runtime/cpu_topology.h"
#include <chrono>
#include <condition_variable>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <sched.h>

namespace {
int64_t timing_us(){return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
thread_local const void* current_timer=nullptr;
}
class NpuTimingBackend::Impl {
public:
    Impl(std::shared_ptr<const ExecutionRegistry> functions,ReferenceDelivery output,int core)
        :registry(std::move(functions)),delivery(std::move(output)),control_core(core){}
    struct Work {ExecutionRequest request;CompletionCallback callback;std::shared_ptr<BufferLease> lease;std::shared_ptr<void> domain;int64_t accepted;};
    bool initialize(){
        if(current_timer==this)return false;
        std::lock_guard<std::mutex> lifecycle(join_mutex);std::unique_lock<std::mutex> lock(mutex);
        if(closing||closed||!registry||!delivery||(startup&&affinity_error))return false;if(initialized)return true;
        try{worker=std::thread([this]{run();});}catch(...){return false;}
        condition.wait(lock,[this]{return startup;});initialized=affinity_error==0;return initialized;
    }
    SubmitStatus submit(ExecutionRequest request,CompletionCallback callback){
        if(!callback||!request.request_id||request.job_id.empty()||request.node_id.empty()||
           request.target.node_type!=NodeType::NPU||request.target.rp_id!=-1||request.target.configuration_id!=-1||request.expected_exec_us<=0)
            return SubmitStatus::INVALID_REQUEST;
        std::lock_guard<std::mutex> lock(mutex);
        if(closed)return SubmitStatus::CLOSED;if(closing)return SubmitStatus::SHUTTING_DOWN;if(!initialized)return SubmitStatus::NOT_INITIALIZED;
        if(identities.count(request.request_id)||identities.size()>=65536)return SubmitStatus::INVALID_REQUEST;
        if(busy)return SubmitStatus::RESOURCE_BUSY;
        const auto status=registry->validate(request);if(status!=SubmitStatus::ACCEPTED)return status;
        const auto accepted=timing_us();
        const auto maximum=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::time_point::max().time_since_epoch()).count();
        if(accepted>maximum||request.expected_exec_us>maximum-accepted)return SubmitStatus::INVALID_REQUEST;
        if(request.deadline_monotonic_us&&accepted>=request.deadline_monotonic_us)return SubmitStatus::DEADLINE_EXPIRED;
        auto domain=registry->try_acquire_domain(request.target);if(!domain)return SubmitStatus::RESOURCE_BUSY;
        auto lease=std::make_shared<BufferLease>();const auto data=std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        const auto leased=lease->acquire(*data);if(leased!=SubmitStatus::ACCEPTED)return leased;
        identities.insert(request.request_id);busy=true;
        pending=Work{std::move(request),std::move(callback),std::move(lease),std::move(domain),accepted};condition.notify_all();return SubmitStatus::ACCEPTED;
    }
    void run(){
        current_timer=this;
        const auto binding=control_core<0?CpuBinding{-1,sched_getcpu(),0}:bind_current_thread(control_core);
        {std::lock_guard<std::mutex> lock(mutex);affinity_error=binding.error;startup=true;}condition.notify_all();
        if(binding.error){current_timer=nullptr;return;}
        for(;;){
            std::optional<Work> work;int64_t worker_start=0;
            {
                std::unique_lock<std::mutex> lock(mutex);condition.wait(lock,[this]{return closing||bool(pending);});
                if(!pending){if(closing)break;continue;}
                work=std::move(pending);pending.reset();worker_start=timing_us();
                const auto due=std::chrono::steady_clock::time_point(std::chrono::microseconds(work->accepted+work->request.expected_exec_us));
                condition.wait_until(lock,due,[]{return false;});
            }
            ExecutionResult result;const auto expired=timing_us();
            try{
                if(work->request.deadline_monotonic_us&&expired>work->request.deadline_monotonic_us){
                    result.error_code=static_cast<int>(ExecutionError::DEADLINE_EXPIRED);result.error_message="NPU timer deadline exceeded";
                }else result=delivery(work->request);
            }catch(const std::exception& error){result.error_code=static_cast<int>(ExecutionError::OPERATOR_FAILED);result.error_message=error.what();}
            catch(...){result.error_code=static_cast<int>(ExecutionError::OPERATOR_FAILED);result.error_message="NPU timer reference delivery exception";}
            if(result.status==ExecutionStatus::SUCCEEDED&&result.error_code)result.status=ExecutionStatus::FAILED;
            if(result.status!=ExecutionStatus::SUCCEEDED&&!result.error_code)result.error_code=static_cast<int>(ExecutionError::OPERATOR_FAILED);
            const auto end=timing_us();
            if(result.status==ExecutionStatus::SUCCEEDED&&result.completed_frames!=std::dynamic_pointer_cast<const InvocationPayload>(work->request.payload)->end-
                std::dynamic_pointer_cast<const InvocationPayload>(work->request.payload)->begin){result.status=ExecutionStatus::FAILED;result.error_code=static_cast<int>(ExecutionError::INCOMPLETE_BATCH);}
            if(work->request.deadline_monotonic_us&&end>work->request.deadline_monotonic_us){result.status=ExecutionStatus::FAILED;result.error_code=static_cast<int>(ExecutionError::DEADLINE_EXPIRED);}
            const bool retain=work->request.retain_output_ownership&&result.status==ExecutionStatus::SUCCEEDED;
            work->lease->finish(result.status==ExecutionStatus::SUCCEEDED,false,!retain);if(retain)result.output_ownership=work->lease;
            work->domain.reset();result.request_id=work->request.request_id;result.job_id=work->request.job_id;result.node_id=work->request.node_id;
            result.actual_target=work->request.target;result.start_time_us=work->accepted;result.end_time_us=end;result.actual_exec_us=end-work->accepted;
            result.timing_simulated=true;result.driver_cpu_core=sched_getcpu();result.timing.api_start_us=work->accepted;result.timing.api_end_us=end;
            result.timing.enqueued_us=work->accepted;result.timing.worker_start_us=worker_start;result.timing.shared_wait_us=0;
            result.timing.shared_domain="LOGICAL_NPU_TIMER_NO_DMA_NO_REC_NO_SDK";
            result.timing.components_us={{"timer_requested",work->request.expected_exec_us},{"timer_expiry_observed",expired-work->accepted},{"reference_output_delivery",end-expired}};
            {std::lock_guard<std::mutex> lock(mutex);busy=false;}
            result.timing.resource_release_us=timing_us();result.timing.callback_emit_us=timing_us();
            try{work->callback(std::move(result));}catch(...){}
        }
        current_timer=nullptr;
    }
    void shutdown(){
        if(current_timer==this)throw std::logic_error("NPU timer shutdown requires a control thread, not its callback");
        std::lock_guard<std::mutex> lifecycle(join_mutex);
        {std::lock_guard<std::mutex> lock(mutex);if(closed)return;closing=true;}condition.notify_all();
        if(worker.joinable())worker.join();
        {std::lock_guard<std::mutex> lock(mutex);initialized=false;closed=true;}
    }
    std::shared_ptr<const ExecutionRegistry> registry;ReferenceDelivery delivery;int control_core;
    std::mutex mutex,join_mutex;std::condition_variable condition;std::thread worker;std::optional<Work> pending;
    std::set<uint64_t> identities;bool initialized{false},startup{false},closing{false},closed{false},busy{false};int affinity_error{0};
};
NpuTimingBackend::NpuTimingBackend(std::shared_ptr<const ExecutionRegistry> registry,ReferenceDelivery delivery,int core)
    :impl_(std::make_unique<Impl>(std::move(registry),std::move(delivery),core)){}
NpuTimingBackend::~NpuTimingBackend(){shutdown();}
bool NpuTimingBackend::initialize(){return impl_->initialize();}
SubmitStatus NpuTimingBackend::submit(ExecutionRequest request,CompletionCallback callback){return impl_->submit(std::move(request),std::move(callback));}
void NpuTimingBackend::shutdown(){impl_->shutdown();}
