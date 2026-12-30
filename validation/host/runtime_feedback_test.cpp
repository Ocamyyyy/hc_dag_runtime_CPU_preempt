#include "runtime/dispatcher.h"
#include "backend/fpga_backend.h"
#include "backend/execution_registry.h"
#include "backend/npu_backend.h"
#include <chrono>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>

namespace {
using namespace chapter4;
void check(bool value,const char* message) { if (!value) throw std::runtime_error(message); }
int64_t stamp() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
template<class Predicate> void until(Predicate predicate) {
    const auto end=stamp()+5000000;
    while (!predicate()) { if (stamp()>end) throw std::runtime_error("feedback test timeout"); std::this_thread::yield(); }
}

Contract chain_contract() {
    Contract contract;contract.tick_ns=1000000;contract.cpus={0,1};contract.rps={10};contract.npus={20};contract.rec=99;
    Task task;task.id=0;task.name="hard";task.hard=true;task.priority=0;task.period=1000;task.deadline=200;
    for (int identity=0;identity<4;++identity) {
        Node node;node.id=identity;node.external_id="n"+std::to_string(identity);
        node.type=identity==1?NodeType::FPGA:identity==2?NodeType::NPU:NodeType::CPU;
        node.resource=identity==1?10:identity==2?20:identity==3?1:0;
        node.execution=10;node.minimum_execution=10;node.reconfiguration=identity==1?10:0;
        if (identity==1) node.rm="FFT";
        node.minimum_reconfiguration=node.reconfiguration;
        if (identity==1 || identity==2) node.predecessors={identity-1};
        task.nodes[identity]=node;
    }
    task.analyze();
    for (const auto& path:task.paths) task.initial_slack[path.first]=path.second.front()==0?0:100;
    contract.tasks[0]=task;return contract;
}

void ledger_cases() {
    {
        auto phases=chain_contract();for(auto& path:phases.tasks.at(0).initial_slack)path.second=100;
        Task soft;soft.id=1;soft.name="fixed-soft-cpu";soft.period=1000;
        Node cpu;cpu.id=0;cpu.type=NodeType::CPU;cpu.resource=1;cpu.execution=2;soft.nodes[0]=cpu;soft.analyze();phases.tasks[1]=soft;
        FormalScheduler separated(phases);separated.enable_actual_feedback();
        JobSnapshot job;job.task=0;job.id=1;job.completed={0};
        auto jobs=predict_hard(phases,{{{0,1},job}},10);separated.update(jobs,10);
        separated.record_overrun({0,1,1},12,10,true);
        check(!separated.soft_enabled()&&separated.soft_cpu_enabled(),"DPR overrun gates accelerators but permits qualified preemptible CPU");
        SoftQueues ready{{{1,0},{{{1,1,0},0,2,0,{}}}}};
        const auto selection=separated.select_cpu_fpga(ready,{0,1},{},true,{},true);
        check(selection.cpu.size()==1&&selection.cpu.front().resource==1&&!selection.fpga,"legal fixed CPU filtered before utility selection during accelerator-only overrun");
        check(separated.select_cpu_fpga(ready,{0,1},{},true,{}).cpu.empty(),"frozen default does not silently enable CPU gate extension");
        separated.settle_phase({0,1,1},true,12,10);
        check(separated.soft_enabled(),"completed DPR settles independently of pending FPGA execution");
        const auto reservations=separated.future_reservations();const auto revision=separated.revision();
        separated.settle_phase({0,1,1},true,12,10);
        check(separated.revision()==revision&&separated.future_reservations()==reservations,"duplicate phase settlement keeps commitments and accounting");
        separated.record_overrun({0,1,3},12,10);
        check(!separated.soft_cpu_enabled(),"unbounded Hard CPU service still gates Soft CPU");
        separated.suspend_soft("device failure");check(!separated.soft_cpu_enabled(),"device failure is never bypassed by CPU policy");
    }
    auto contract=chain_contract();
    FormalScheduler scheduler(contract);scheduler.enable_actual_feedback();
    JobSnapshot job;job.task=0;job.id=1;job.release=0;
    Schedule jobs{{{0,1},job}};
    jobs=predict_hard(contract,jobs,0);scheduler.update(jobs,0);
    check(!scheduler.assess({ActionKind::Fpga,10,4,0}).accepted,"zero initial path slack rejects before real saving");
    int affected=-1,unrelated=-1;
    for (const auto& path:contract.tasks.at(0).paths) (path.second.front()==0?affected:unrelated)=path.first;
    const auto untouched=scheduler.remaining({0,0,unrelated});
    jobs.at({0,1}).completed.insert(0);jobs=predict_hard(contract,jobs,2);scheduler.update(jobs,2);
    scheduler.record_saving({{0,1,0},10,2,0,0,true,true,true});
    const auto gained=scheduler.remaining({0,0,affected});
    check(gained==8 && scheduler.remaining({0,0,unrelated})==untouched,"CPU service savings credited only to affected unfinished path");
    scheduler.record_saving({{0,1,0},10,2,0,0,true,true,true});
    check(scheduler.remaining({0,0,affected})==gained,"duplicate completion does not credit twice");
    const auto action=scheduler.assess({ActionKind::Npu,20,4,0});
    check(action.accepted && scheduler.commit(action,"actual-npu"),"reclaimed path credit used by actual admission transaction");
    check(scheduler.remaining({0,0,affected})==4,"NPU and FPGA share one ledger");
    check(!scheduler.assess({ActionKind::Fpga,10,5,0}).accepted,"already committed credit cannot be spent again");
    scheduler.set_soft_occupancies({{20,6,0,{}}});
    jobs.at({0,1}).completed.insert(1);jobs=predict_hard(contract,jobs,4);scheduler.update(jobs,4);
    scheduler.record_saving({{0,1,1},10,2,10,0,true,true,true});
    check(scheduler.remaining({0,0,affected})==22,"FFT execution and skipped CONFIG create distinct bounded credit");
    const auto fpga=scheduler.assess({ActionKind::Fpga,10,12,0});
    check(fpga.accepted && scheduler.commit(fpga,"actual-fpga"),"CONFIG savings can support later admitted FPGA action");
    scheduler.set_soft_occupancies({{20,6,0,{}},{10,16,0,{}}});
    jobs.at({0,1}).completed.insert(2);jobs=predict_hard(contract,jobs,5);scheduler.update(jobs,5);
    scheduler.record_saving({{0,1,2},10,1,0,0,true,true,true});
    check(scheduler.soft_enabled(),"actual duration below frozen fixed minimum does not stop Soft");
    check(!scheduler.assess({ActionKind::Npu,20,300,0}).accepted,"residual safety envelope rejects deadline overflow");
    const auto snapshots=scheduler.future_reservations();scheduler.update(jobs,6);
    check(scheduler.future_reservations()==snapshots,"replan preserves prior commitments");

    contract.tasks.at(0).period=100;contract.tasks.at(0).deadline=1000;
    for (auto& path:contract.tasks.at(0).initial_slack) path.second=500;
    FormalScheduler future(contract);future.enable_actual_feedback();
    JobSnapshot fresh;fresh.task=0;fresh.id=1;
    auto planned=predict_hard(contract,{{{0,1},fresh}},0);future.update(planned,0);
    const auto quoted=future.assess({ActionKind::Npu,20,110,0});
    check(quoted.accepted && future.commit(quoted,"future-reserve"),"future reservation transaction");
    const auto reserved=future.future_reservations();check(!reserved.empty(),"future test non-vacuous");
    planned.at({0,1}).completed.insert(0);future.update(planned,2);
    future.record_saving({{0,1,0},10,1,0,0,true,true,true});
    check(future.future_reservations()==reserved,"recovery does not erase future reservations");
    for (const auto& entry:reserved) {
        future.materialize(std::get<0>(entry.first),std::get<1>(entry.first));
        check(future.remaining(entry.first)==500-entry.second,"future debit inherited unchanged");
    }
    future.record_overrun({0,1,1},21,20);
    check(!future.assess({ActionKind::Fpga,10,1,0}).accepted,"budget overrun still closes admission");

    auto signed_contract=chain_contract();
    for(auto& path:signed_contract.tasks.at(0).initial_slack)path.second=100;
    FormalScheduler signed_ledger(signed_contract);signed_ledger.enable_actual_feedback();
    JobSnapshot signed_job;signed_job.task=0;signed_job.id=1;
    auto signed_jobs=predict_hard(signed_contract,{{{0,1},signed_job}},0);signed_ledger.update(signed_jobs,0);
    signed_ledger.record_overrun({0,1,0},13,10);
    check(signed_ledger.remaining({0,0,affected})==97 && signed_ledger.remaining({0,0,unrelated})==100,"negative feedback is path-local");
    signed_ledger.record_overrun({0,1,0},13,10);
    check(signed_ledger.remaining({0,0,affected})==97,"duplicate running excess is not charged twice");
    signed_ledger.record_overrun({0,1,0},15,10);
    check(signed_ledger.remaining({0,0,affected})==95 && !signed_ledger.soft_enabled(),"incremental running excess charged once and admission paused");
    signed_jobs.at({0,1}).completed.insert(0);signed_jobs=predict_hard(signed_contract,signed_jobs,15);signed_ledger.update(signed_jobs,15);
    signed_ledger.record_saving({{0,1,0},10,15,0,0,true,true,true});
    check(signed_ledger.remaining({0,0,affected})==95 && signed_ledger.soft_enabled(),"final settlement preserves prior debit and allows safe re-evaluation");
    signed_ledger.record_saving({{0,1,0},10,15,0,0,true,true,true});
    check(signed_ledger.remaining({0,0,affected})==95,"duplicate final overrun unchanged");
    signed_ledger.suspend_soft("Hard prediction infeasible; remaining upper demand not certified");
    check(!signed_ledger.soft_enabled(),"infeasible prediction pauses admission");
    signed_ledger.clear_prediction_failure();
    check(signed_ledger.soft_enabled(),"feasible residual analysis may clear only the transient prediction gate");
    signed_ledger.suspend_soft("Soft accelerator exceeded admitted occupancy; remaining nonpreemptive bound unknown");
    check(!signed_ledger.soft_enabled(),"unknown Soft occupancy suspends admission");
    signed_ledger.clear_settled_soft_overrun();
    check(signed_ledger.soft_enabled(),"settled Soft occupancy can recover only after residual checks");
    signed_ledger.suspend_soft("unrecovered hardware failure");signed_ledger.clear_prediction_failure();
    check(!signed_ledger.soft_enabled(),"prediction recovery must not clear a hardware failure gate");

    FormalScheduler finite(contract);finite.set_release_limits({{0,1}});finite.enable_actual_feedback();
    auto finite_jobs=predict_hard(contract,{{{0,1},fresh}},0);finite.update(finite_jobs,0);
    const auto finite_action=finite.assess({ActionKind::Npu,20,110,0});
    check(finite_action.accepted && finite.commit(finite_action,"finite-action") && finite.future_reservations().empty(),"finite release scope does not reserve nonexistent future jobs");
    auto separated=chain_contract();separated.tasks.clear();
    Schedule separated_jobs;
    for(int identity:{0,1}){
        Task task;task.id=identity;task.priority=identity;task.name="separated"+std::to_string(identity);task.hard=true;
        task.period=1000;task.deadline=identity?200:20;
        Node node;node.id=0;node.external_id="work";node.type=NodeType::CPU;node.resource=identity;node.execution=identity?100:2;
        task.nodes[0]=node;task.analyze();for(const auto& path:task.paths)task.initial_slack[path.first]=100;
        separated.tasks[identity]=task;JobSnapshot snapshot;snapshot.task=identity;snapshot.id=1;separated_jobs[{identity,1}]=snapshot;
    }
    FormalScheduler priority_envelope(separated);priority_envelope.enable_actual_feedback();
    priority_envelope.update(predict_hard(separated,separated_jobs,0),0);
    check(priority_envelope.assess({ActionKind::Npu,20,1,0}).accepted,"unrelated lower-priority CPU work is not all serialized into higher-priority response");
}

class ManualDriver final : public IFpgaDeviceDriver {
public:
    bool initialize() override { return true; }
    bool configure_async(ReconfigurationRequest,CompletionCallback callback) override { return accept(true,std::move(callback)); }
    bool execute_async(ExecutionRequest,CompletionCallback callback) override { return accept(false,std::move(callback)); }
    bool reset_rp(int,int) override { return false; }
    bool verify_residency_async(ReconfigurationRequest,CompletionCallback callback)override{
        std::lock_guard<std::mutex> lock(mutex_);if(closed_)return false;
        verification_threads_.emplace_back([callback=std::move(callback)]()mutable{
            FpgaDriverResult result;result.success=true;result.start_time_us=result.end_time_us=stamp();callback(std::move(result));
        });return true;
    }
    bool pending(bool configuration) { std::lock_guard<std::mutex> lock(mutex_);return callback_ && configuration_==configuration; }
    unsigned configurations() { std::lock_guard<std::mutex> lock(mutex_);return configurations_; }
    void finish() {
        CompletionCallback callback;
        {std::lock_guard<std::mutex> lock(mutex_);callback=std::move(callback_);}
        check(bool(callback),"accepted request exists");FpgaDriverResult result;
        result.success=true;result.start_time_us=result.end_time_us=stamp();result.completed_frames=1;callback(std::move(result));
    }
    void shutdown() override {
        CompletionCallback callback;
        std::vector<std::thread> verifications;
        {std::lock_guard<std::mutex> lock(mutex_);closed_=true;callback=std::move(callback_);verifications=std::move(verification_threads_);}
        if (callback) {FpgaDriverResult result;result.error_code=7;result.start_time_us=result.end_time_us=stamp();callback(std::move(result));}
        for(auto& thread:verifications)thread.join();
    }
private:
    bool accept(bool configuration,CompletionCallback callback) {
        std::lock_guard<std::mutex> lock(mutex_);if(closed_ || callback_)return false;
        configuration_=configuration;if(configuration)++configurations_;callback_=std::move(callback);return true;
    }
    std::mutex mutex_;CompletionCallback callback_;bool closed_{false},configuration_{false};unsigned configurations_{0};
    std::vector<std::thread> verification_threads_;
};

void soft_overrun_case() {
    Contract contract;contract.tick_ns=1000000;contract.cpus={0,1};contract.rps={10};contract.npus={20};contract.rec=99;
    for(int identity:{0,1,2}){
        Task task;task.id=identity;task.name="overrun"+std::to_string(identity);task.hard=identity==0;
        task.priority=identity;task.period=10000;task.offset=identity?0:1000;task.deadline=5000;
        Node node;node.id=0;node.external_id="work";node.type=identity==2?NodeType::FPGA:NodeType::NPU;
        node.resource=identity==2?10:20;node.execution=5;node.reconfiguration=identity==2?20:0;
        if(identity==2)node.rm="FFT";
        task.nodes[0]=node;task.analyze();for(const auto& path:task.paths)task.initial_slack[path.first]=1000;
        contract.tasks[identity]=task;
    }
    auto registry=std::make_shared<ExecutionRegistry>();
    for(int identity:{1,2}){
        const auto type=identity==2?NodeType::FPGA:NodeType::NPU;
        check(registry->add_function({5000+identity,"overrun-test","unit",{},{},{}}),"overrun definition");
        check(registry->add_implementation({5000+identity,type,"HOST_PROTOCOL_ONLY",{}}),"overrun implementation");
        check(registry->add_capability({identity==2?10:20,identity==2?ResourceKind::DFX_RP:ResourceKind::STATIC_NPU,
            -1,identity==2?0:-1,5000+identity,identity==2?1:-1,"isolated-"+std::to_string(identity),{}}),"overrun capability");
    }
    check(registry->freeze(),"overrun registry");
    auto npu_driver=std::make_shared<ManualDriver>(),fpga_driver=std::make_shared<ManualDriver>();
    auto npu=std::make_shared<NpuBackend>(npu_driver,registry);
    auto fpga=std::make_shared<FpgaBackend>(fpga_driver,std::vector<RpCompatibilityEntry>{{10,0,5002,1}},
        FpgaBackend::EventCallback{},FpgaBackendResourceMode::DYNAMIC_RECONFIGURABLE,registry);
    check(npu->initialize()&&fpga->initialize(),"overrun Backends");
    RuntimeManager manager(available_cpu_cores().at(2));auto dispatcher=std::make_shared<Dispatcher>(&manager);
    dispatcher->register_execution_backend(20,npu);dispatcher->register_execution_backend(10,fpga);manager.set_dispatcher(dispatcher);
    auto scheduler=std::make_shared<FormalScheduler>(contract);scheduler->enable_actual_feedback();manager.set_formal_scheduler(scheduler);
    auto npu_task=std::make_shared<TaskTemplate>(instantiate_template(contract,1,{{"work",{5001,-1,-1,-1,-1}}}));
    auto fpga_task=std::make_shared<TaskTemplate>(instantiate_template(contract,2,{{"work",{5002,-1,-1,0,1}}}));
    manager.start();
    const auto release=[&](const auto& task,const std::string& identity){
        RuntimeEvent event;event.type=EventType::JOB_RELEASE;event.task_template=task;event.job_id=identity;
        auto payload=std::make_shared<InvocationPayload>();payload->contract_version="unit";event.node_payloads={{"work",payload}};manager.post_event(std::move(event));
    };
    release(npu_task,"held-soft-npu");until([&]{return npu_driver->pending(false);});
    const auto gate_time=manager.now_us()+20000;
    until([&]{for(const auto& row:manager.trace_snapshot())if(row.event=="SCHEDULER_DECISION" && row.monotonic_us-manager.release_epoch_us()>=gate_time)return true;return false;});
    release(fpga_task,"waiting-soft-fpga");
    until([&]{bool ready=false;for(const auto& row:manager.trace_snapshot()){
        if(row.event=="NODE_READY"&&row.job_id=="waiting-soft-fpga")ready=true;
        if(ready&&row.event=="SCHEDULER_DECISION")return true;
    }return false;});
    check(!fpga_driver->pending(true),"overrun NPU must gate new independent Soft FPGA admission");
    npu_driver->finish();until([&]{return fpga_driver->pending(true);});fpga_driver->finish();
    until([&]{return fpga_driver->pending(false);});fpga_driver->finish();
    until([&]{return bool(manager.get_job_outcome("waiting-soft-fpga"));});manager.stop();
    std::ostringstream ledger;scheduler->write_trace(ledger);
    check(ledger.str().find("SOFT_ADMISSION_RESTORED")!=std::string::npos,"settled overrun restores admission after safety checks");
}

void residency_and_queue_cases() {
    const auto cores=available_cpu_cores();check(cores.size()>=3,"three test cores required");
    Contract contract;contract.tick_ns=1000000;contract.cpus={0,1};contract.rps={10};contract.npus={20};contract.rec=99;
    for (int identity=0;identity<4;++identity) {
        Task task;task.id=identity;task.name="stream"+std::to_string(identity);task.hard=identity<2;
        task.priority=identity;task.period=5000;task.deadline=4000;
        Node node;node.id=0;node.external_id="compute";node.type=NodeType::FPGA;node.resource=10;
        node.execution=500;node.reconfiguration=100;node.minimum_execution=500;node.minimum_reconfiguration=100;
        node.rm=identity==1?"NMS":"FFT";task.nodes[0]=node;task.analyze();
        for (const auto& path:task.paths)task.initial_slack[path.first]=3000;
        contract.tasks[identity]=task;
    }
    auto driver=std::make_shared<ManualDriver>();
    auto fpga=std::make_shared<FpgaBackend>(driver,std::vector<RpCompatibilityEntry>{{10,0,1000,1},{10,0,1001,2},{10,0,1002,1}});
    check(fpga->initialize(),"backend initialization");
    RuntimeManager manager(cores[2]);auto dispatcher=std::make_shared<Dispatcher>(&manager);
    dispatcher->register_execution_backend(10,fpga);manager.set_dispatcher(dispatcher);
    auto scheduler=std::make_shared<FormalScheduler>(contract);scheduler->enable_actual_feedback();
    manager.set_formal_scheduler(scheduler);manager.set_soft_queue_capacity(1);
    manager.set_residency_verification(true);
    manager.set_configuration_reuse({{10,0,"test-shell","FFT",std::string(64,'a'),1},{10,0,"test-shell","NMS",std::string(64,'b'),2}});
    std::map<int,std::shared_ptr<TaskTemplate>> tasks;
    for(int identity=0;identity<4;++identity)tasks[identity]=std::make_shared<TaskTemplate>(instantiate_template(contract,identity,
        {{"compute",{identity==1?1001:identity==2?1002:1000,-1,-1,0,identity==1?2:1}}}));
    manager.start();
    const auto release=[&](int task,const std::string& id) {
        RuntimeEvent event;event.type=EventType::JOB_RELEASE;event.job_id=id;event.task_template=tasks.at(task);
        event.timestamp_us=manager.release_epoch_us();manager.post_event(std::move(event));
    };
    release(0,"hard-fft");until([&]{return driver->pending(true);});driver->finish();
    until([&]{return driver->pending(false);});driver->finish();
    until([&]{return bool(manager.get_job_outcome("hard-fft"));});
    check(driver->configurations()==1,"initial CONFIG once");
    release(2,"soft-one");until([&]{return driver->pending(false);});
    release(2,"soft-rejected");until([&]{return bool(manager.get_job_outcome("soft-rejected"));});
    check(manager.get_job_outcome("soft-rejected")->state==JobState::DROPPED,"full Soft queue rejects new Job");
    check(driver->configurations()==1,"Hard FFT and Soft IFFT share RM without DPR");
    driver->finish();until([&]{return bool(manager.get_job_outcome("soft-one"));});
    until([&]{return manager.soft_statistics().at("stream2").active==0;});
    release(2,"soft-next-job");until([&]{return driver->pending(false);});driver->finish();
    until([&]{return bool(manager.get_job_outcome("soft-next-job"));});
    check(driver->configurations()==1,"different Job reuses same resident RM");
    release(1,"hard-nms");until([&]{return driver->pending(true);});driver->finish();
    until([&]{return driver->pending(false);});driver->finish();
    until([&]{return bool(manager.get_job_outcome("hard-nms"));});
    release(3,"other-soft");until([&]{return driver->pending(true);});driver->finish();
    until([&]{return driver->pending(false);});driver->finish();
    until([&]{return bool(manager.get_job_outcome("other-soft"));});
    manager.stop();
    check(driver->configurations()==3,"different RM correctly triggers DPR in both directions");
    const auto statistics=manager.soft_statistics();const auto& stream=statistics.at("stream2");
    check(stream.requested==3 && stream.admitted==2 && stream.rejected_full==1 && stream.completed==2 && stream.active==0,"bounded stream statistics");
    check(manager.get_job_outcome("hard-nms")->state==JobState::COMPLETED,"queue rejection does not affect Hard");
    check(manager.usage_after_stop().live_jobs==0 && manager.usage_after_stop().live_requests==0,"accepted lifetimes settle and retire");
    unsigned reuse=0;
    std::set<std::pair<std::string,std::string>> reused_nodes;
    for(const auto& row:manager.trace_snapshot())if(row.event=="CONFIG_REUSE"){
        ++reuse;check(row.request_id>0&&row.tags.at("accepted_execution")=="true","reuse belongs to an accepted execution identity");
        check(reused_nodes.insert({row.job_id,row.node_id}).second,"busy retries never duplicate configuration reuse");
    }
    check(reuse==2,"exact cross Job/cross criticality reuse count");
    check(scheduler->soft_enabled(),"early execution and zero configuration are not lower-bound errors");
}
}

int main() {
    try {ledger_cases();soft_overrun_case();residency_and_queue_cases();std::cout<<"RUNTIME_FEEDBACK_PASS software protocol and conservative envelope only; no FPGA/NPU board execution\n";return 0;}
    catch(const std::exception& error) {std::cerr<<error.what()<<'\n';return 1;}
}
