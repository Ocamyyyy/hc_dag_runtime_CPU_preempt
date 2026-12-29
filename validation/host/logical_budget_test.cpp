#include "runtime/dispatcher.h"
#include "backend/execution_registry.h"
#include "backend/fpga_backend.h"
#include "backend/npu_backend.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <stdexcept>

namespace {
void check(bool value,const char* message) { if (!value) throw std::runtime_error(message); }
int64_t now() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
template<class Predicate> void until(Predicate predicate) {
    const auto limit=now()+3000000;
    while(!predicate()) { if(now()>limit)throw std::runtime_error("logical budget convergence timeout");std::this_thread::yield(); }
}
std::shared_ptr<InvocationPayload> payload() {
    auto value=std::make_shared<InvocationPayload>();value->contract_version="budget-unit";
    value->outputs.push_back({"word","u64",std::make_shared<BufferStorage>(8),0,8,BufferAccess::WRITE});
    return value;
}
std::shared_ptr<TaskTemplate> prototype(const chapter4::Contract& contract,int identity,int core,int function=901) {
    std::map<std::string,chapter4::ExecutionBinding> bindings;
    for(const auto& node:contract.tasks.at(identity).nodes) bindings[node.second.external_id]={function,core,0,-1,-1};
    return std::make_shared<TaskTemplate>(chapter4::instantiate_template(contract,identity,bindings));
}
chapter4::Contract cpu_contract(bool stopping) {
    chapter4::Contract contract;contract.tick_ns=1000000;contract.cpus={0};contract.rps={10};contract.npus={20};contract.rec=99;
    for(int identity:{0,1}) {
        chapter4::Task task;task.id=identity;task.name=identity?"soft":"hard";task.hard=identity==0;
        task.priority=identity;task.period=10000;task.offset=identity?0:10;task.deadline=2000;
        chapter4::Node node;node.id=0;node.external_id="work";node.type=NodeType::CPU;node.resource=0;
        node.execution=identity?(stopping?1000:60):25;node.minimum_execution=node.execution;task.nodes[0]=node;
        if(identity && !stopping) {node.id=1;node.external_id="after";node.execution=1;node.minimum_execution=1;node.predecessors={0};task.nodes[1]=node;}
        task.analyze();for(const auto& path:task.paths)task.initial_slack[path.first]=1000;
        contract.tasks[identity]=task;
    }
    return contract;
}

void cpu_case(bool stopping) {
    const auto cores=available_cpu_cores();check(cores.size()>=3,"three available cores");
    auto registry=std::make_shared<ExecutionRegistry>();std::atomic<unsigned> computations{0};
    check(registry->add_function({901,"real-arithmetic","budget-unit",{},{},{"u64"}}),"CPU definition");
    check(registry->add_implementation({901,NodeType::CPU,"actual-checkpointed-arithmetic",[&](const ExecutionRequest& request) {
        uint64_t result=1;
        for(unsigned block=0;block<8;++block) {for(unsigned index=0;index<2000;++index)result=result*1664525+1013904223;CpuWorker::checkpoint();}
        const auto data=std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        check(data->outputs[0].storage->write(0,&result,8),"actual output write");++computations;
        ExecutionResult completion;completion.status=ExecutionStatus::SUCCEEDED;completion.completed_frames=1;return completion;
    },true}),"CPU implementation");
    check(registry->add_capability({0,ResourceKind::CPU,cores[0],-1,901,-1,"cpu:"+std::to_string(cores[0]),{}})&&registry->freeze(),"CPU registry");
    auto contract=cpu_contract(stopping);
    auto scheduler=std::make_shared<chapter4::FormalScheduler>(contract);
    RuntimeManager manager(cores[2]);manager.set_timing_mode(RuntimeTimingMode::CONSERVATIVE_COMPATIBLE);
    auto dispatcher=std::make_shared<Dispatcher>(&manager);
    auto cpu=std::make_shared<CpuBackend>(std::make_shared<CpuWorker>(cores[0]),registry,true);
    check(cpu->initialize(),"CPU init");dispatcher->register_execution_backend(0,cpu);
    manager.set_dispatcher(dispatcher);manager.set_formal_scheduler(scheduler);manager.start();
    auto first=payload(),after=payload();auto soft=prototype(contract,1,cores[0]);
    const auto identity=manager.submit_soft_job(soft,{{"work",first},{"after",after}});
    check(bool(identity),"Soft accepted");
    until([&] {for(const auto& row:manager.trace_snapshot())if(row.event=="CPU_LOGICAL_BEGIN"&&row.job_id==*identity)return true;return false;});
    check(computations==1&&!manager.get_job_outcome(*identity),"actual math completed once; logical dependency still held");
    ExecutionRequest conflicting;conflicting.request_id=9999;conflicting.job_id="conflict";conflicting.node_id="work";
    conflicting.target={NodeType::CPU,0,cores[0],-1,901,-1};conflicting.payload=first;
    std::atomic<unsigned> rejected_callbacks{0};
    check(cpu->submit(conflicting,[&](ExecutionResult){++rejected_callbacks;})==SubmitStatus::RESOURCE_BUSY,
          "post-compute output remains owned during logical reservation");
    if(stopping) {
        auto queued=conflicting;queued.request_id=9998;queued.job_id="queued-stop";queued.payload=payload();queued.priority=2000000;
        std::atomic<unsigned> drained{0};
        check(cpu->submit(queued,[&](ExecutionResult result){if(result.status==ExecutionStatus::SUCCEEDED)++drained;})==SubmitStatus::ACCEPTED,
              "accepted lower-priority real calculation queued behind virtual reservation");
        const auto begin=now();manager.stop();
        check(now()-begin<200000,"shutdown cancels virtual reservation without waiting one-second budget");
        check(drained==1,"shutdown drains accepted physical work rather than waiting behind a virtual hold");
        const auto outcome=manager.get_job_outcome(*identity);
        check(outcome&&outcome->state==JobState::FAILED&&outcome->completed_nodes==0,"cancelled logical reservation cannot report successful DAG completion");
        check(!first->outputs[0].storage->leased&&manager.usage_after_stop().live_requests==0,"logical cancel releases buffer and in-flight identity");
        return;
    }
    auto hard=prototype(contract,0,cores[0]);
    ReleaseTimer release(&manager,hard.get(),1,[&](uint64_t){RuntimeEvent event;event.node_payloads={{"work",payload()}};return event;});
    release.start();until([&]{return manager.get_job_outcome(*identity)&&manager.get_job_outcome("hard_job1");});
    release.stop();manager.stop();
    const auto low=manager.get_job_outcome(*identity),high=manager.get_job_outcome("hard_job1");
    check(low->state==JobState::COMPLETED&&high->state==JobState::COMPLETED&&scheduler->soft_enabled(),
          "early actual completion does not suspend Soft in conservative-compatible mode");
    const auto& low_first=low->node_traces.at("work");const auto& high_first=high->node_traces.at("work");
    check(low_first.t_finish_us<high_first.t_pre_start_us,"low actual compute finished before higher-priority arrival");
    check(low_first.logical_service_us>=60000&&high_first.logical_service_us>=25000,"logical CPU service budgets spent independently");
    check(low_first.logical_release_monotonic_us-low_first.t_pre_start_us>=83000,
          "low reservation excludes higher-priority logical service; not start plus wall budget");
    check(low->node_traces.at("after").t_pre_start_us>=low_first.logical_release_monotonic_us,"successor waits for logical dependency release");
    bool preempt=false,resume=false;
    for(const auto& row:manager.trace_snapshot())if(row.job_id==*identity) {
        if(row.event=="CPU_LOGICAL_PREEMPT")preempt=true;
        if(row.event=="CPU_LOGICAL_RESUME")resume=true;
    }
    check(preempt&&resume&&computations==3&&!rejected_callbacks,"preemptible model reservation uses original queue; no duplicate compute/callback");
    check(high_first.processor_service_us<5000&&high_first.total_node_us<10000,"logical wait not reported as actual CPU computation");
}

class ManualDevice final:public IFpgaDeviceDriver {
public:
    bool initialize()override{return true;}
    bool configure_async(ReconfigurationRequest request,CompletionCallback callback)override {
        if(!request.configuration_request_id||!callback)return false;
        std::lock_guard<std::mutex> lock(mutex);if(closed||pending)return false;
        pending=std::move(callback);configuration=true;++configurations;return request.configuration_request_id!=0;
    }
    bool execute_async(ExecutionRequest request,CompletionCallback callback)override {
        if(!request.request_id||!callback)return false;
        std::lock_guard<std::mutex> lock(mutex);if(closed||pending)return false;
        pending=std::move(callback);configuration=false;++executions;return request.request_id!=0;
    }
    bool reset_rp(int,int)override{return false;}
    bool waiting(bool config) {std::lock_guard<std::mutex> lock(mutex);return bool(pending)&&configuration==config;}
    void complete(bool success=true) {
        CompletionCallback callback;{std::lock_guard<std::mutex> lock(mutex);callback=std::move(pending);}
        if(callback) {FpgaDriverResult result;result.success=success;result.start_time_us=result.end_time_us=now();result.completed_frames=1;callback(result);}
    }
    void shutdown()override{{std::lock_guard<std::mutex> lock(mutex);closed=true;}complete(false);}
    std::atomic<unsigned> configurations{0},executions{0};
private:
    std::mutex mutex;CompletionCallback pending;bool configuration{false},closed{false};
};

void device_case() {
    chapter4::Contract contract;contract.tick_ns=1000000;contract.cpus={0,1};contract.rps={10};contract.npus={20};contract.rec=99;
    chapter4::Task task;task.id=0;task.name="device-hard";task.hard=true;task.priority=0;task.period=10000;task.deadline=1000;
    chapter4::Node node;node.id=0;node.external_id="fpga";node.type=NodeType::FPGA;node.resource=10;
    node.execution=12;node.reconfiguration=6;node.minimum_execution=12;node.minimum_reconfiguration=6;node.rm="unit-rm";task.nodes[0]=node;
    node.id=1;node.external_id="npu";node.type=NodeType::NPU;node.resource=20;node.reconfiguration=0;node.minimum_reconfiguration=0;
    node.rm.clear();node.predecessors={0};task.nodes[1]=node;task.analyze();task.initial_slack[0]=900;contract.tasks[0]=task;
    auto registry=std::make_shared<ExecutionRegistry>();
    for(int function:{902,903}) {
        const bool fpga=function==902;
        check(registry->add_function({function,"HOST_DEVICE_PROTOCOL_ONLY","budget-unit",{},{},{"u64"}})&&
              registry->add_implementation({function,fpga?NodeType::FPGA:NodeType::NPU,"controlled-protocol",{}}),"protocol functions");
        check(registry->add_capability({fpga?10:20,fpga?ResourceKind::DFX_RP:ResourceKind::STATIC_NPU,-1,
              fpga?0:-1,function,fpga?1:-1,"unit-"+std::to_string(function),{}}),"protocol resource");
    }
    check(registry->freeze(),"device registry");
    auto fpga_driver=std::make_shared<ManualDevice>(),npu_driver=std::make_shared<ManualDevice>();
    auto fpga=std::make_shared<FpgaBackend>(fpga_driver,std::vector<RpCompatibilityEntry>{{10,0,902,1}},FpgaBackend::EventCallback{},
        FpgaBackendResourceMode::DYNAMIC_RECONFIGURABLE,registry);
    auto npu=std::make_shared<NpuBackend>(npu_driver,registry);check(fpga->initialize()&&npu->initialize(),"device init");
    RuntimeManager manager(available_cpu_cores().back());manager.set_timing_mode(RuntimeTimingMode::CONSERVATIVE_COMPATIBLE);
    auto dispatcher=std::make_shared<Dispatcher>(&manager);dispatcher->register_execution_backend(10,fpga);dispatcher->register_execution_backend(20,npu);
    manager.set_dispatcher(dispatcher);auto scheduler=std::make_shared<chapter4::FormalScheduler>(contract);manager.set_formal_scheduler(scheduler);
    auto graph=std::make_shared<TaskTemplate>(chapter4::instantiate_template(contract,0,{{"fpga",{902,-1,-1,0,1}},{"npu",{903,-1,-1,-1,-1}}}));
    auto fpga_data=payload(),npu_data=payload();manager.start();
    RuntimeEvent event;event.type=EventType::JOB_RELEASE;event.job_id="device-job";event.task_template=graph;
    event.timestamp_us=manager.release_epoch_us();event.node_payloads={{"fpga",fpga_data},{"npu",npu_data}};manager.post_event(event);
    until([&]{return fpga_driver->waiting(true);});const auto configured=now();fpga_driver->complete();
    until([&]{return fpga_driver->waiting(false);});check(now()-configured>=6000,"actual CONFIG completes early but Rec remains logically occupied");
    const auto fpga_finished=now();fpga_driver->complete();
    until([&]{return npu_driver->waiting(false);});check(now()-fpga_finished>=12000,"NPU successor cannot start at early FPGA completion");
    npu_driver->complete();until([&]{return manager.get_job_outcome("device-job").has_value();});manager.stop();
    const auto outcome=manager.get_job_outcome("device-job");
    check(outcome->state==JobState::COMPLETED&&outcome->completed_nodes==2&&scheduler->soft_enabled(),"FPGA/NPU logical completion, no lower-bound false alarm");
    check(outcome->node_traces.at("fpga").total_node_us==0&&outcome->node_traces.at("npu").total_node_us==0,
          "controlled protocol actual time remains zero; budgets are not fabricated execution times");
    check(!fpga_data->outputs[0].storage->leased&&!npu_data->outputs[0].storage->leased,"device output ownership released only at logical completion");
    check(fpga_driver->configurations==1&&fpga_driver->executions==1&&npu_driver->executions==1,"CONFIG distinct from execution; no repeated submissions");
}
}

int main() {
    try {cpu_case(false);cpu_case(true);device_case();std::cout<<"LOGICAL_BUDGET_PASS real CPU arithmetic; preemptible virtual reservations; controlled FPGA/NPU protocol only\n";return 0;}
    catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
