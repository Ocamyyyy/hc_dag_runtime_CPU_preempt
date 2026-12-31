#include "runtime/dispatcher.h"
#include "backend/fpga_backend.h"
#include "backend/execution_registry.h"
#include "backend/npu_backend.h"
#include <chrono>
#include <iostream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <sstream>
#include <functional>
#include <fcntl.h>
#include <unistd.h>

namespace {
std::function<void()> protocol_diagnostic;
void check(bool value,const char* message) { if (!value) throw std::runtime_error(message); }
int64_t now() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
template<class Predicate> void until(Predicate predicate) {
    const auto limit=now()+3000000;
    while(!predicate()) { if(now()>limit){if(protocol_diagnostic)protocol_diagnostic();throw std::runtime_error("event protocol timed out");} std::this_thread::yield(); }
}
class ControlledDriver final : public IFpgaDeviceDriver {
public:
    bool initialize() override { return true; }
    bool configure_async(ReconfigurationRequest,CompletionCallback callback) override { return accept(true,std::move(callback)); }
    bool execute_async(ExecutionRequest request,CompletionCallback callback) override {
        std::lock_guard<std::mutex> lock(mutex);
        if(closed||completion)return false;
        configuration=false;execution_ids.push_back(request.job_id);pending_request=request;completion=std::move(callback);return true;
    }
    void compute(bool invalid=false){
        ExecutionRequest request;{std::lock_guard<std::mutex> lock(mutex);request=pending_request;}
        ExecutionProgress progress;progress.kind=ExecutionProgressKind::COMPUTE_COMPLETE;progress.request_id=request.request_id+(invalid?1:0);
        progress.job_id=request.job_id;progress.node_id=request.node_id;progress.resource_id=request.target.resource_id;progress.monotonic_us=now();
        request.on_progress(std::move(progress));
    }
    void api_start(){
        ExecutionRequest request;{std::lock_guard<std::mutex> lock(mutex);request=pending_request;}
        ExecutionProgress progress;progress.kind=ExecutionProgressKind::DEVICE_API_START;
        progress.request_id=request.request_id;progress.job_id=request.job_id;progress.node_id=request.node_id;
        progress.resource_id=request.target.resource_id;progress.monotonic_us=now();request.on_progress(std::move(progress));
    }
    bool reset_rp(int,int) override { return false; }
    bool pending(bool config) { std::lock_guard<std::mutex> lock(mutex);return bool(completion)&&configuration==config; }
    void finish(bool success=true) {
        CompletionCallback callback;
        {std::lock_guard<std::mutex> lock(mutex);callback=std::move(completion);}
        check(bool(callback),"no accepted operation to complete");
        FpgaDriverResult result;result.start_time_us=result.end_time_us=now();
        result.success=success;result.completed_frames=success?1:0;result.error_code=success?0:9009;
        callback(std::move(result));
    }
    void shutdown() override {
        bool active;
        {std::lock_guard<std::mutex> lock(mutex);closed=true;active=bool(completion);}
        if(active)finish(false);
    }
    std::vector<std::string> executions() { std::lock_guard<std::mutex> lock(mutex);return execution_ids; }
    unsigned configurations() { std::lock_guard<std::mutex> lock(mutex);return configuration_count; }
private:
    ExecutionRequest pending_request;
    bool accept(bool config,CompletionCallback callback) {
        std::lock_guard<std::mutex> lock(mutex);
        if(closed||completion)return false;
        configuration=config;++configuration_count;completion=std::move(callback);return true;
    }
    std::mutex mutex;CompletionCallback completion;
    bool configuration=false,closed=false;unsigned configuration_count=0;
    std::vector<std::string> execution_ids;
};

void batch_case(bool fail_middle) {
    const auto cores=available_cpu_cores();check(cores.size()>=3,"three cores");
    chapter4::Contract contract;contract.tick_ns=1000000;contract.cpus={0,1};contract.rps={10};contract.npus={20};contract.rec=99;
    for(int identity:{0,1}) {
        chapter4::Task task;task.id=identity;task.name=identity?"batch-soft":"gate-hard";task.hard=identity==0;
        task.priority=identity;task.period=200;task.deadline=500;
        chapter4::Node node;node.id=0;node.external_id="work";node.type=NodeType::FPGA;node.resource=10;
        node.execution=identity?100:10;node.reconfiguration=50;node.minimum_execution=0;node.minimum_reconfiguration=0;
        node.rm=identity?"soft-rm":"hard-rm";task.nodes[0]=node;task.analyze();
        for(const auto& path:task.paths)task.initial_slack[path.first]=450;
        contract.tasks[identity]=task;
    }
    auto registry=std::make_shared<ExecutionRegistry>();
    for(int function:{1000,1001}) {
        check(registry->add_function({function,"unit-device","unit",{},{},{}}),"function definition");
        check(registry->add_implementation({function,NodeType::FPGA,"HOST_PROTOCOL_ONLY_NOT_APPLICATION",{}}),"device test binding");
        check(registry->add_capability({10,ResourceKind::DFX_RP,-1,0,function,function-999,"unit-rp",{}}),"RP capability");
    }
    check(registry->freeze(),"registry freeze");
    auto driver=std::make_shared<ControlledDriver>();
    auto fpga=std::make_shared<FpgaBackend>(driver,std::vector<RpCompatibilityEntry>{{10,0,1000,1},{10,0,1001,2}},
        FpgaBackend::EventCallback{},FpgaBackendResourceMode::DYNAMIC_RECONFIGURABLE,registry);
    check(fpga->initialize(),"FPGA protocol backend initialization");
    RuntimeManager manager(cores[2]);auto dispatcher=std::make_shared<Dispatcher>(&manager);
    dispatcher->register_execution_backend(10,fpga);manager.set_dispatcher(dispatcher);
    auto scheduler=std::make_shared<chapter4::FormalScheduler>(contract);manager.set_formal_scheduler(scheduler);
    protocol_diagnostic=[&]{
        std::cerr<<"batch failure_injected="<<fail_middle<<" configs="<<driver->configurations()<<" executions="<<driver->executions().size()
                 <<" pending_config="<<driver->pending(true)<<" pending_execute="<<driver->pending(false)<<'\n';
        const auto events=manager.trace_snapshot();
        for(const auto& event:events)if(event.event!="SCHEDULER_DECISION")
            std::cerr<<event.event<<' '<<event.job_id<<' '<<event.node_id<<' '<<event.detail<<'\n';
    };
    const auto prototype=[&](int identity) {
        return std::make_shared<TaskTemplate>(chapter4::instantiate_template(contract,identity,
            {{"work",{1000+identity,-1,-1,0,1+identity}}}));
    };
    auto hard=prototype(0),soft=prototype(1);
    const auto payload=[] {
        auto value=std::make_shared<InvocationPayload>();value->contract_version="unit";return value;
    };
    manager.start();
    ReleaseTimer timer(&manager,hard.get(),fail_middle?1:2,[&](uint64_t) {
        RuntimeEvent event;event.node_payloads={{"work",payload()}};return event;
    });timer.start();
    until([&]{return driver->pending(true);});
    std::vector<std::string> soft_jobs;
    for(unsigned index=0;index<3;++index) {
        const auto identity=manager.submit_soft_job(soft,{{"work",payload()}});
        check(bool(identity),"external Soft accepted into Runtime");soft_jobs.push_back(*identity);
    }
    until([&] {
        unsigned count=0;for(const auto& event:manager.trace_snapshot())if(event.event=="NODE_READY"&&event.task_id=="batch-soft")++count;
        return count==3;
    });
    check(!manager.get_job_outcome("gate-hard_job1"),"CONFIG cannot complete a Job");
    driver->finish();until([&]{return driver->pending(false);});
    check(!manager.get_job_outcome("gate-hard_job1"),"SUBMIT is not completion");
    driver->finish();until([&]{return driver->pending(true);});
    driver->finish();
    until([&]{return driver->pending(false);});driver->finish();
    until([&]{return driver->pending(false);});driver->finish(!fail_middle);
    if(!fail_middle) { until([&]{return driver->pending(false);});driver->finish(); }
    until([&]{for(const auto& identity:soft_jobs)if(!manager.get_job_outcome(identity))return false;return true;});
    if(!fail_middle) {
        until([&]{return driver->pending(true);});driver->finish();
        until([&]{return driver->pending(false);});driver->finish();
        until([&]{return bool(manager.get_job_outcome("gate-hard_job2"));});
    }
    timer.stop();manager.stop();
    protocol_diagnostic={};
    unsigned batches=0,members=0,aborted=0;
    for(const auto& event:manager.trace_snapshot()) {
        if(event.event=="BATCH_COMMIT") { ++batches;check(event.detail.find("members=3")!=std::string::npos,"all three queued Jobs committed once"); }
        if(event.event=="BATCH_MEMBER_COMPLETE")++members;
        if(event.event=="BATCH_ABORT")++aborted;
    }
    check(batches==1 && members==(fail_middle?1u:3u),"one debit transaction and exactly one completion per real member");
    const auto submitted=driver->executions();
    check(submitted.size()==(fail_middle?3u:5u),"no duplicate or fabricated submissions");
    check(submitted[1]==soft_jobs[0]&&submitted[2]==soft_jobs[1],"FIFO batch order");
    check(driver->configurations()==(fail_middle?2u:3u),"one real CONFIG for the batch, not one per member");
    for(unsigned index=0;index<3;++index) {
        const auto outcome=manager.get_job_outcome(soft_jobs[index]);
        check(outcome && outcome->state==(fail_middle&&index>0?JobState::FAILED:JobState::COMPLETED),"batch failure convergence");
    }
    if(fail_middle) {
        check(aborted==1 && !scheduler->soft_enabled(),"device failure suspends Soft and aborts remaining members");
        check(!scheduler->future_reservations().empty(),"failed batch does not refund future reservations");
    } else {
        std::ostringstream ledger;
        scheduler->write_trace(ledger);
        std::istringstream rows(ledger.str()); std::string row; bool inherited=false,retired=false;
        while (std::getline(rows,row)) {
            if (row.find("\"release_tick\":200")==std::string::npos) continue;
            if (row.find("\"event\":\"PATH_MATERIALIZE\"")!=std::string::npos &&
                row.find("future reservation inherited")!=std::string::npos) inherited=true;
            if (row.find("\"event\":\"PATH_RETIRED\"")!=std::string::npos) retired=true;
        }
        check(inherited && retired && scheduler->schedule().empty(),
              "future reservation inherited, archived, and released only after matching Hard completion");
    }
}

void dynamic_cpu_case() {
    const auto cores=available_cpu_cores();check(cores.size()>=3,"three CPU cores");
    auto registry=std::make_shared<ExecutionRegistry>();std::atomic<unsigned> entered{0};
    check(registry->add_function({8001,"unit-dynamic-cpu","unit",{},{},{"u64"}}),"CPU function");
    check(registry->add_implementation({8001,NodeType::CPU,"actual-arithmetic-two-workers",[&](const ExecutionRequest& request) {
        ++entered;uint64_t value=1;const auto limit=now()+1000000;
        while(entered.load()<2) {
            for(unsigned iteration=0;iteration<10000;++iteration)value=value*1664525+1013904223;
            CpuWorker::checkpoint();if(now()>limit)throw std::runtime_error("second CPU Worker never actually executed");
        }
        const auto payload=std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        check(payload->outputs[0].storage->write(0,&value,8),"CPU arithmetic output");
        ExecutionResult result;result.status=ExecutionStatus::SUCCEEDED;result.completed_frames=1;return result;
    },true}),"CPU implementation");
    for(int resource:{0,1})
        check(registry->add_capability({resource,ResourceKind::CPU,cores[resource],-1,8001,-1,
            "cpu:"+std::to_string(cores[resource]),{}}),"two physical CPU capabilities");
    check(registry->freeze(),"CPU registry freeze");
    chapter4::Contract contract;contract.tick_ns=1000000;contract.cpus={0,1};contract.rps={10};contract.npus={20};contract.rec=99;
    chapter4::Task definition;definition.id=0;definition.name="dynamic-soft";definition.period=5000;definition.deadline=1000;
    for(int identity:{0,1}) {
        chapter4::Node node;node.id=identity;node.external_id=identity?"right":"left";
        node.type=NodeType::CPU;node.resource=-1;node.execution=100;node.minimum_execution=0;definition.nodes[identity]=node;
    }
    definition.analyze();contract.tasks[0]=definition;
    auto task=std::make_shared<TaskTemplate>(chapter4::instantiate_template(contract,0,
        {{"left",{8001,cores[0],0,-1,-1}},{"right",{8001,cores[0],0,-1,-1}}}));
    RuntimeManager manager(cores[2]);auto dispatcher=std::make_shared<Dispatcher>(&manager);
    for(int resource:{0,1}) {
        auto backend=std::make_shared<CpuBackend>(std::make_shared<CpuWorker>(cores[resource]),registry,true);
        check(backend->initialize(),"real CPU Worker initialization");dispatcher->register_execution_backend(resource,backend);
    }
    manager.set_dispatcher(dispatcher);manager.set_formal_scheduler(std::make_shared<chapter4::FormalScheduler>(contract));manager.start();
    std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>> payloads;
    for(const auto& name:{"left","right"}) {
        auto payload=std::make_shared<InvocationPayload>();payload->contract_version="unit";
        payload->outputs.push_back({"result","u64",std::make_shared<BufferStorage>(8),0,8,BufferAccess::WRITE});payloads[name]=payload;
    }
    const auto identity=manager.submit_soft_job(task,std::move(payloads));check(bool(identity),"dynamic CPU Job release");
    until([&]{return bool(manager.get_job_outcome(*identity));});manager.stop();
    const auto outcome=manager.get_job_outcome(*identity);
    check(outcome->state==JobState::COMPLETED && outcome->completed_nodes==2,"both CPU branches completed");
    check(outcome->node_traces.at("left").resource_id==0 && outcome->node_traces.at("right").resource_id==1,"Scheduler selection reaches actual Backend");
    check(outcome->node_traces.at("right").actual_cpu_core==cores[1],"actual selected physical core");
    check(task->find_node("right")->assigned_resource_id==0,"static template not rewritten");
}

void compute_window_dispatch_case() {
    chapter4::Contract contract;contract.tick_ns=1000000;contract.cpus={0,1};contract.rps={10};contract.npus={20};contract.rec=99;
    for(int identity:{0,1}){
        chapter4::Task task;task.id=identity;task.name=identity?"window-npu":"window-fpga";task.hard=false;
        task.priority=identity;task.period=100000;task.deadline=100000;
        chapter4::Node node;node.id=0;node.external_id="work";node.type=identity?NodeType::NPU:NodeType::FPGA;
        node.resource=identity?20:10;node.execution=10000;node.minimum_execution=0;
        node.reconfiguration=identity?0:1;node.minimum_reconfiguration=0;if(!identity)node.rm="FFT";
        task.nodes[0]=node;task.analyze();contract.tasks[identity]=task;
    }
    auto registry=std::make_shared<ExecutionRegistry>();
    for(int identity:{0,1}){
        const auto type=identity?NodeType::NPU:NodeType::FPGA;
        check(registry->add_function({7000+identity,"window-unit","unit",{},{},{}})&&
            registry->add_implementation({7000+identity,type,"HOST_PROTOCOL_ONLY",{},false,!identity})&&
            registry->add_capability({identity?20:10,identity?ResourceKind::STATIC_NPU:ResourceKind::DFX_RP,
                -1,identity?-1:0,7000+identity,identity?-1:1,identity?"unit-npu":"unit-fpga",{}}),"window registry traits");
    }
    check(registry->freeze(),"window registry frozen");
    auto fpga_driver=std::make_shared<ControlledDriver>(),npu_driver=std::make_shared<ControlledDriver>();
    auto fpga=std::make_shared<FpgaBackend>(fpga_driver,std::vector<RpCompatibilityEntry>{{10,0,7000,1}},
        FpgaBackend::EventCallback{},FpgaBackendResourceMode::DYNAMIC_RECONFIGURABLE,registry);
    auto npu=std::make_shared<NpuBackend>(npu_driver,registry);
    check(fpga->initialize()&&npu->initialize(),"window test backends");
    check(fpga->supports_npu_compute_window({NodeType::FPGA,10,-1,0,7000,1})&&
        !fpga->supports_npu_compute_window({NodeType::FPGA,11,-1,1,7000,1}),"eligibility is target-qualified");
    RuntimeManager manager(available_cpu_cores().at(2));auto dispatcher=std::make_shared<Dispatcher>(&manager);
    dispatcher->register_execution_backend(10,fpga);dispatcher->register_execution_backend(20,npu);manager.set_dispatcher(dispatcher);
    auto scheduler=std::make_shared<chapter4::FormalScheduler>(contract);scheduler->enable_actual_feedback();
    manager.set_formal_scheduler(scheduler);manager.set_fft_npu_window(true);
    manager.set_residency_verification(true);
    manager.set_configuration_reuse({{10,0,"test-shell","FFT",std::string(64,'a'),1}});manager.start();
    const auto release=[&](int identity,const std::string& name){
        RuntimeEvent event;event.type=EventType::JOB_RELEASE;event.job_id=name;
        event.task_template=std::make_shared<TaskTemplate>(chapter4::instantiate_template(contract,identity,
            {{"work",{7000+identity,-1,-1,identity?-1:0,identity?-1:1}}}));
        auto payload=std::make_shared<InvocationPayload>();payload->contract_version="unit";event.node_payloads={{"work",payload}};
        manager.post_event(std::move(event));
    };
    release(0,"configured-first");until([&]{return fpga_driver->pending(true);});fpga_driver->finish();
    until([&]{return fpga_driver->pending(false);});fpga_driver->finish();
    until([&]{return bool(manager.get_job_outcome("configured-first"));});
    release(1,"held-npu");until([&]{return npu_driver->pending(false);});
    release(0,"concurrent-fpga");until([&]{return fpga_driver->pending(false);});
    check(npu_driver->pending(false)&&fpga_driver->configurations()==1,"eligible requests coexist without duplicate CONFIG or global Job exclusion");
    npu_driver->finish();fpga_driver->finish();
    until([&]{return bool(manager.get_job_outcome("held-npu"))&&bool(manager.get_job_outcome("concurrent-fpga"));});
    release(0,"held-fpga");until([&]{return fpga_driver->pending(false);});
    release(1,"later-npu");until([&]{return npu_driver->pending(false);});
    check(fpga_driver->pending(false),"reverse NPU admission while eligible FPGA Batch remains accepted");
    npu_driver->finish();fpga_driver->finish();
    until([&]{return bool(manager.get_job_outcome("held-fpga"))&&bool(manager.get_job_outcome("later-npu"));});manager.stop();
    check(manager.totals().completed==5&&manager.usage_after_stop().live_requests==0,"bidirectional window identities complete once and retire");
}

void reference_tail_case(bool replay,bool tail_failure){
    const auto cores=available_cpu_cores();
    chapter4::Contract contract;contract.tick_ns=1000000;contract.cpus={0,1};contract.npus={20};contract.rec=99;
    chapter4::Task definition;definition.id=0;definition.name="reference-tail";definition.hard=true;definition.priority=0;
    definition.period=100000;definition.deadline=90000;
    chapter4::Node producer;producer.id=0;producer.external_id="npu";producer.type=NodeType::NPU;producer.resource=20;producer.execution=10000;producer.minimum_execution=0;
    chapter4::Node consumer;consumer.id=1;consumer.external_id="cpu";consumer.type=NodeType::CPU;consumer.resource=0;consumer.execution=10000;consumer.minimum_execution=0;consumer.predecessors={0};
    definition.nodes={{0,producer},{1,consumer}};definition.analyze();
    for(const auto& path:definition.paths)definition.initial_slack[path.first]=0;
    contract.tasks[0]=definition;
    auto registry=std::make_shared<ExecutionRegistry>();std::atomic<unsigned> cpu_calls{0};
    check(registry->add_function({8000,"npu","unit",{},{},{}})&&registry->add_function({8001,"cpu","unit",{},{"u32"},{"u32"}}),"reference protocol functions");
    check(registry->add_implementation({8000,NodeType::NPU,"HOST_PROTOCOL",{}})&&registry->add_implementation({8001,NodeType::CPU,"HOST_REAL_ARITHMETIC",[&](const ExecutionRequest& request){
        const auto data=std::dynamic_pointer_cast<const InvocationPayload>(request.payload);uint32_t value=0;
        check(data->inputs[0].storage->read(0,&value,4)&&value==42,"immutable reference consumed only after real completion observation");++value;
        check(data->outputs[0].storage->write(0,&value,4),"real CPU arithmetic output");++cpu_calls;
        ExecutionResult result;result.status=ExecutionStatus::SUCCEEDED;result.completed_frames=1;return result;
    },true}),"reference protocol implementations");
    check(registry->add_capability({20,ResourceKind::STATIC_NPU,-1,-1,8000,-1,"npu",{}})&&registry->add_capability({0,ResourceKind::CPU,cores[0],-1,8001,-1,"cpu:"+std::to_string(cores[0]),{}})&&registry->freeze(),"reference protocol capabilities");
    auto driver=std::make_shared<ControlledDriver>();auto npu=std::make_shared<NpuBackend>(driver,registry);
    auto worker=std::make_shared<CpuWorker>(cores[0]);auto cpu=std::make_shared<CpuBackend>(worker,registry,true);
    check(npu->initialize()&&cpu->initialize(),"reference protocol backend initialization");
    RuntimeManager manager(cores[2]);auto dispatcher=std::make_shared<Dispatcher>(&manager);
    dispatcher->register_execution_backend(20,npu);dispatcher->register_execution_backend(0,cpu);manager.set_dispatcher(dispatcher);
    auto scheduler=std::make_shared<chapter4::FormalScheduler>(contract);scheduler->enable_actual_feedback();manager.set_formal_scheduler(scheduler);
    char name[]="/tmp/hc-reference-XXXXXX";int descriptor=mkstemp(name);uint32_t value=42;check(descriptor>=0&&write(descriptor,&value,4)==4,"reference fixture");close(descriptor);
    descriptor=open(name,O_RDONLY|O_CLOEXEC);unlink(name);auto reference=BufferStorage::from_read_only_file(descriptor);close(descriptor);check(bool(reference),"reference readonly storage");reference->validity=BufferValidity::VALID;
    auto first=std::make_shared<InvocationPayload>();first->contract_version="unit";first->reference_driven=replay;
    auto next=std::make_shared<InvocationPayload>();next->contract_version="unit";next->reference_driven=replay;
    next->inputs={{"in","u32",reference,0,4,BufferAccess::READ}};next->outputs={{"out","u32",std::make_shared<BufferStorage>(4),0,4,BufferAccess::WRITE}};
    std::string phase="NPU submission";
    protocol_diagnostic=[&]{
        std::cerr<<"REFERENCE_DIAGNOSTIC replay="<<replay<<" tail_failure="<<tail_failure<<" phase="<<phase<<" calls="<<cpu_calls<<" pending="<<driver->pending(false)<<'\n';
        for(const auto& row:manager.trace_snapshot())if(row.event!="SCHEDULER_DECISION"&&row.event!="PREDICTION_REPLAN")
            std::cerr<<row.event<<' '<<row.node_id<<' '<<row.detail<<'\n';
    };
    BufferLease one,two;check(one.acquire(*next)==SubmitStatus::ACCEPTED,"first immutable reference reader");
    InvocationPayload other=*next;other.outputs.clear();check(two.acquire(other)==SubmitStatus::ACCEPTED,"shared immutable reference reader is not exclusive");one.abandon();two.abandon();
    manager.start();RuntimeEvent event;event.type=EventType::JOB_RELEASE;event.job_id="reference-job";event.timestamp_us=manager.release_epoch_us();
    event.task_template=std::make_shared<TaskTemplate>(chapter4::instantiate_template(contract,0,{{"npu",{8000,-1,-1,-1,-1}},{"cpu",{8001,cores[0],0,-1,-1}}}));
    first->trace_tags["reports_device_api_start"]="true";
    event.node_payloads={{"npu",first},{"cpu",next}};manager.post_event(std::move(event));until([&]{return driver->pending(false);});
    driver->api_start();driver->api_start();
    until([&]{unsigned count=0;for(const auto& row:manager.trace_snapshot())count+=row.event=="DEVICE_API_START";return count==1;});
    phase="compute observation";
    driver->compute(true);driver->compute();driver->compute();
    until([&]{for(const auto& row:manager.trace_snapshot())if(row.event=="COMPUTE_COMPLETE")return true;return false;});
    phase="reference CPU completion";
    if(replay)until([&]{for(const auto& row:manager.trace_snapshot())if(row.event=="NODE_COMPLETE"&&row.node_id=="cpu")return cpu_calls.load()==1;return false;});
    else check(cpu_calls==0,"normal mode does not advance before physical API completion");
    check(!manager.get_job_outcome("reference-job")&&driver->pending(false),"early dependencies do not finish Job or release physical request");
    ExecutionRequest conflicting;conflicting.request_id=99999;conflicting.job_id="second-job";conflicting.node_id="npu";
    conflicting.target={NodeType::NPU,20,-1,-1,8000,-1};conflicting.payload=first;
    std::atomic<bool> rejected_callback{false};
    check(npu->submit(conflicting,[&](ExecutionResult){rejected_callback=true;})==SubmitStatus::RESOURCE_BUSY&&!rejected_callback,
          "physical NPU and Buffer ownership remain held until the final callback");
    if(replay)for(const auto& row:manager.trace_snapshot())check(row.event!="PATH_RECLAIM","reference tail cannot certify time savings before physical settlement");
    phase="physical tail outcome";driver->finish(!tail_failure);until([&]{return bool(manager.get_job_outcome("reference-job"));});manager.stop();
    protocol_diagnostic={};
    check(manager.totals().completed==(tail_failure?0u:1u)&&manager.usage_after_stop().live_requests==0,"tail failure propagates and accepted requests settle");
    unsigned observations=0,releases=0;for(const auto& row:manager.trace_snapshot()){observations+=row.event=="COMPUTE_COMPLETE";releases+=row.event=="REFERENCE_DEPENDENCIES_RELEASED";}
    check(observations==1&&releases==(replay?1u:0u),"identity and duplicate progress do not advance DAG twice");
}

void unified_budget_case() {
    const auto cores=available_cpu_cores();check(cores.size()>=3,"three cores");
    chapter4::Contract contract;contract.tick_ns=1000000;contract.cpus={0,1};contract.rps={10};contract.npus={20};contract.rec=99;
    for(int identity:{0,1,2}) {
        chapter4::Task task;task.id=identity;task.name="unified-"+std::to_string(identity);task.hard=identity==0;
        task.period=10000;task.offset=identity?0:1000;task.deadline=4000;task.priority=identity;
        chapter4::Node node;node.id=0;node.external_id="work";
        node.type=identity==2?NodeType::NPU:NodeType::FPGA;node.resource=identity==2?20:10;
        node.execution=identity?1100:10;node.reconfiguration=identity==2?0:1;
        node.minimum_execution=0;node.minimum_reconfiguration=0;node.rm=identity==2?"":"unit-rm";task.nodes[0]=node;
        if(identity==0) {
            node.id=1;node.external_id="npu";node.type=NodeType::NPU;node.resource=20;
            node.reconfiguration=0;node.rm.clear();node.predecessors={0};task.nodes[1]=node;
        }
        task.analyze();for(const auto& path:task.paths)task.initial_slack[path.first]=150;contract.tasks[identity]=task;
    }
    auto registry=std::make_shared<ExecutionRegistry>();
    for(int function:{3001,3002}) {
        const auto type=function==3001?NodeType::FPGA:NodeType::NPU;
        check(registry->add_function({function,"budget-unit","unit",{},{},{}}) &&
            registry->add_implementation({function,type,"HOST_PROTOCOL_ONLY_NOT_APPLICATION",{}}),"unified functions");
        check(registry->add_capability({function==3001?10:20,function==3001?ResourceKind::DFX_RP:ResourceKind::STATIC_NPU,
            -1,function==3001?0:-1,function,function==3001?1:-1,"unit-"+std::to_string(function),{}}),"unified capabilities");
    }
    check(registry->freeze(),"unified registry");
    auto fpga_driver=std::make_shared<ControlledDriver>(),npu_driver=std::make_shared<ControlledDriver>();
    auto fpga=std::make_shared<FpgaBackend>(fpga_driver,std::vector<RpCompatibilityEntry>{{10,0,3001,1}},
        FpgaBackend::EventCallback{},FpgaBackendResourceMode::DYNAMIC_RECONFIGURABLE,registry);
    auto npu=std::make_shared<NpuBackend>(npu_driver,registry);
    check(fpga->initialize()&&npu->initialize(),"two device protocol backends");
    RuntimeManager manager(cores[2]);auto dispatcher=std::make_shared<Dispatcher>(&manager);
    dispatcher->register_execution_backend(10,fpga);dispatcher->register_execution_backend(20,npu);manager.set_dispatcher(dispatcher);
    auto scheduler=std::make_shared<chapter4::FormalScheduler>(contract);manager.set_formal_scheduler(scheduler);manager.start();
    const auto release=[&](int identity) {
        auto task=std::make_shared<TaskTemplate>(chapter4::instantiate_template(contract,identity,
            {{"work",{3000+identity,-1,-1,identity==1?0:-1,identity==1?1:-1}}}));
        auto payload=std::make_shared<InvocationPayload>();payload->contract_version="unit";
        check(bool(manager.submit_soft_job(task,{{"work",payload}})),"unified external release");
    };
    release(1);until([&]{return fpga_driver->pending(true);});release(2);
    until([&] {
        bool ready=false;unsigned decisions=0;
        for(const auto& event:manager.trace_snapshot()) {
            if(event.event=="NODE_READY"&&event.task_id=="unified-2")ready=true;
            if(ready&&event.event=="SCHEDULER_DECISION")++decisions;
        }
        return decisions>=1;
    });
    check(now()-manager.release_epoch_us()<1000000,"future Hard release not skipped by test");
    manager.stop();
    check(npu_driver->executions().empty(),"NPU must not spend the already committed FPGA path budget again");
    double reserved=0;for(const auto& entry:scheduler->future_reservations())reserved+=entry.second;
    check(reserved>0&&reserved<=150,"one shared future-path ledger, no duplicate consumption or refund");
}
}

int main() {
    try {dynamic_cpu_case();batch_case(false);batch_case(true);unified_budget_case();compute_window_dispatch_case();reference_tail_case(true,false);reference_tail_case(true,true);reference_tail_case(false,false);std::cout<<"FORMAL_BATCH_PASS host protocol only; real two-CPU selection, FIFO, CONFIG separation, shared FPGA/NPU future budget, failure isolation\n";return 0;}
    catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
