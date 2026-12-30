#include "backend/npu_timing_backend.h"
#include <atomic>
#include <future>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>

namespace {
void check(bool value,const char* message){if(!value)throw std::runtime_error(message);}
ExecutionRequest request(uint64_t identity,int64_t duration=20000){
    ExecutionRequest result;result.request_id=identity;result.job_id=identity%2?"hard-job":"soft-job";result.node_id="inference";
    result.target={NodeType::NPU,20,-1,-1,420,-1};result.expected_exec_us=duration;
    auto payload=std::make_shared<InvocationPayload>();payload->contract_version="timing-test";
    payload->outputs.push_back({"head","word",std::make_shared<BufferStorage>(8),0,8,BufferAccess::WRITE});result.payload=payload;return result;
}
std::shared_ptr<ExecutionRegistry> registry(){
    auto result=std::make_shared<ExecutionRegistry>();
    check(result->add_function({420,"timing-test","timing-test",{},{},{"word"}}),"definition");
    check(result->add_implementation({420,NodeType::NPU,"timer",{}}),"implementation");
    check(result->add_capability({20,ResourceKind::STATIC_NPU,-1,-1,420,-1,"npu.timer",{}}),"capability");
    check(result->freeze(),"freeze");return result;
}
ExecutionResult deliver(const ExecutionRequest& request){
    const auto data=std::dynamic_pointer_cast<const InvocationPayload>(request.payload);const uint64_t value=request.request_id;
    check(data->outputs[0].storage->write(0,&value,8),"reference output write");
    ExecutionResult result;result.status=ExecutionStatus::SUCCEEDED;result.completed_frames=1;return result;
}
}
int main(){try{
    auto functions=registry();std::atomic<unsigned> accepted{0},rejected{0};
    NpuTimingBackend timer(functions,deliver);auto initial=request(1);
    check(timer.submit(initial,[&](ExecutionResult){++rejected;})==SubmitStatus::NOT_INITIALIZED,"uninitialized rejection");
    check(timer.initialize()&&timer.initialize(),"initialize idempotent");
    std::promise<ExecutionResult> first;auto result=first.get_future();const auto caller=std::this_thread::get_id();
    check(timer.submit(initial,[&](ExecutionResult value){check(std::this_thread::get_id()!=caller,"asynchronous callback");++accepted;first.set_value(value);})==SubmitStatus::ACCEPTED,"hard accepted");
    check(result.wait_for(std::chrono::milliseconds(1))==std::future_status::timeout,"not immediate");
    check(timer.submit(request(2),[&](ExecutionResult){++rejected;})==SubmitStatus::RESOURCE_BUSY,"soft nonpreemptive contention");
    const auto finished=result.get();check(finished.status==ExecutionStatus::SUCCEEDED&&finished.timing_simulated&&finished.request_id==1&&
        finished.job_id==initial.job_id&&finished.node_id==initial.node_id&&finished.actual_target.resource_id==20&&
        finished.end_time_us-finished.start_time_us>=20000,"identity monotonic timer duration");
    const auto storage=std::dynamic_pointer_cast<const InvocationPayload>(initial.payload)->outputs[0].storage;
    uint64_t output=0;check(storage->read(0,&output,8)&&output==1&&storage->validity==BufferValidity::VALID,"output visible before completion");
    check(timer.submit(initial,[&](ExecutionResult){++rejected;})==SubmitStatus::INVALID_REQUEST,"duplicate rejected");
    auto huge=request(5,std::numeric_limits<int64_t>::max());
    check(timer.submit(huge,[&](ExecutionResult){++rejected;})==SubmitStatus::INVALID_REQUEST,"overflow rejection");
    std::promise<ExecutionResult> second;auto next=second.get_future();
    check(timer.submit(request(2,30000),[&](ExecutionResult value){++accepted;second.set_value(value);})==SubmitStatus::ACCEPTED,"soft retry accepted");
    timer.shutdown();const auto second_result=next.get();
    check(second_result.actual_exec_us>=30000&&second_result.start_time_us>=finished.end_time_us&&accepted==2&&rejected==0,"shutdown drains exactly once without overlapping Hard/Soft timers");
    check(timer.submit(request(3),[&](ExecutionResult){++rejected;})==SubmitStatus::CLOSED,"closed rejection");timer.shutdown();
    NpuTimingBackend failure(functions,[](const ExecutionRequest&)->ExecutionResult{throw std::runtime_error("delivery failure");});
    check(failure.initialize(),"failure initialization");std::promise<ExecutionResult> failed;auto failure_result=failed.get_future();
    check(failure.submit(request(4,1000),[&](ExecutionResult value){failed.set_value(value);})==SubmitStatus::ACCEPTED,"delivery accepted");
    check(failure_result.get().status==ExecutionStatus::FAILED,"delivery failure is not success");failure.shutdown();
    NpuTimingBackend reentrant(functions,deliver);check(reentrant.initialize(),"reentrant init");
    std::promise<ExecutionResult> chained;auto chain=chained.get_future();std::atomic<bool> callback_shutdown_rejected{false};
    check(reentrant.submit(request(7,1000),[&](ExecutionResult){
        check(!reentrant.initialize(),"callback initialize is nonblocking and rejected");
        try{reentrant.shutdown();}catch(const std::logic_error&){callback_shutdown_rejected=true;}
        check(reentrant.submit(request(8,1000),[&](ExecutionResult value){chained.set_value(value);})==SubmitStatus::ACCEPTED,"callback submit");
    })==SubmitStatus::ACCEPTED,"chained request");
    check(chain.get().status==ExecutionStatus::SUCCEEDED&&callback_shutdown_rejected,"no callback lifecycle deadlock");reentrant.shutdown();
    NpuTimingBackend deadline(functions,deliver);check(deadline.initialize(),"deadline init");
    auto expiring=request(9,10000);
    expiring.deadline_monotonic_us=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()+2000;
    std::promise<ExecutionResult> timed_out;auto timeout=timed_out.get_future();
    check(deadline.submit(expiring,[&](ExecutionResult value){timed_out.set_value(value);})==SubmitStatus::ACCEPTED,"future deadline accepted");
    check(timeout.get().status==ExecutionStatus::FAILED,"deadline does not fake successful reference output");deadline.shutdown();
    NpuTimingBackend lifetime(functions,deliver);check(lifetime.initialize(),"lifetime init");
    auto owned=request(10,1000);std::weak_ptr<const ExecutionPayload> weak=owned.payload;std::atomic<unsigned> released_callback{0};
    check(lifetime.submit(std::move(owned),[&](ExecutionResult){++released_callback;})==SubmitStatus::ACCEPTED,"ownership accepted");
    lifetime.shutdown();check(released_callback==1&&weak.expired(),"payload remains owned until drain then releases");
    std::cout<<"NPU_TIMER_PASS no SDK, no hardware inference; async exclusivity and draining verified\n";return 0;
}catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}}
