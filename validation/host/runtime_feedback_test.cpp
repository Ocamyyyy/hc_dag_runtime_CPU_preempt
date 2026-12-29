#include "runtime/dispatcher.h"
#include "backend/fpga_backend.h"
#include "backend/execution_registry.h"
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
}

class ManualDriver final : public IFpgaDeviceDriver {
public:
    bool initialize() override { return true; }
    bool configure_async(ReconfigurationRequest,CompletionCallback callback) override { return accept(true,std::move(callback)); }
    bool execute_async(ExecutionRequest,CompletionCallback callback) override { return accept(false,std::move(callback)); }
    bool reset_rp(int,int) override { return false; }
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
        {std::lock_guard<std::mutex> lock(mutex_);closed_=true;callback=std::move(callback_);}
        if (callback) {FpgaDriverResult result;result.error_code=7;result.start_time_us=result.end_time_us=stamp();callback(std::move(result));}
    }
private:
    bool accept(bool configuration,CompletionCallback callback) {
        std::lock_guard<std::mutex> lock(mutex_);if(closed_ || callback_)return false;
        configuration_=configuration;if(configuration)++configurations_;callback_=std::move(callback);return true;
    }
    std::mutex mutex_;CompletionCallback callback_;bool closed_{false},configuration_{false};unsigned configurations_{0};
};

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
    for(const auto& row:manager.trace_snapshot())if(row.event=="CONFIG_REUSE")++reuse;
    check(reuse>=2,"cross Job/cross criticality reuse Trace");
    check(scheduler->soft_enabled(),"early execution and zero configuration are not lower-bound errors");
}
}

int main() {
    try {ledger_cases();residency_and_queue_cases();std::cout<<"RUNTIME_FEEDBACK_PASS software protocol and conservative envelope only; no FPGA/NPU board execution\n";return 0;}
    catch(const std::exception& error) {std::cerr<<error.what()<<'\n';return 1;}
}
