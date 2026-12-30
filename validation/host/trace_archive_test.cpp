#include "runtime/dispatcher.h"
#include "scheduling/scheduler.h"
#include "icraft-xir/utils/json.hpp"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>
#include <set>

namespace {
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
template<class Predicate> void until(Predicate predicate) {
    const auto limit = std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= limit) throw std::runtime_error("event convergence timeout");
        std::this_thread::yield();
    }
}
std::shared_ptr<TaskTemplate> prototype(const std::string& name) {
    auto task = std::make_shared<TaskTemplate>();
    task->task_id=name; task->task_priority=1; task->criticality=Criticality::LO;
    task->period_us=1000000; task->deadline_us=0;
    task->max_active_jobs=1; task->drop_incoming_when_full=true;
    NodeTemplate node{};
    node.task_id=name; node.node_id="node"; node.node_type=NodeType::FPGA;
    node.assigned_resource_id=10; node.function_id=900;
    task->nodes.push_back(node);
    return task;
}
void archive_case(const std::filesystem::path& root) {
    const auto writer_core=available_cpu_cores().back();
    TraceArchive archive((root/"parallel.jsonl").string(),4,32768,writer_core);
    std::vector<std::thread> producers;
    for (unsigned producer=0; producer<4; ++producer) producers.emplace_back([&,producer] {
        for (unsigned index=0; index<100; ++index)
            archive.append(nlohmann::json{{"producer",producer},{"index",index}}.dump());
    });
    for (auto& producer:producers) producer.join();
    archive.close(); archive.close();
    const auto stats=archive.stats();
    require(stats.accepted+stats.lost==400 && stats.written==stats.accepted && stats.closed,"concurrent enqueue and close accounting");
    require(stats.peak_pending<=4 && stats.peak_bytes<=32768,"bounded queue");
    require(stats.writer_actual_core==writer_core && !stats.affinity_error,"explicit archive housekeeping affinity");
    std::ifstream input(root/"parallel.jsonl"); std::string line; uint64_t count=0;
    while (std::getline(input,line)) { const auto row=nlohmann::json::parse(line); require(row.size()==2,"atomic whole rows"); ++count; }
    require(count==stats.written,"drained archive row count");
    bool rejected=false;
    try { TraceArchive duplicate((root/"parallel.jsonl").string()); } catch(const std::exception&) { rejected=true; }
    require(rejected,"existing experiment trace must not be overwritten");
    TraceArchive invalid((root/"invalid.jsonl").string(),2,64);
    require(!invalid.append(std::string(65,'x')) && invalid.append("{}"),"oversize row rejected explicitly");
    invalid.close();
    require(!invalid.stats().complete() && invalid.stats().lost==1,"loss never marked complete");
    std::ifstream receipt(root/"invalid.jsonl.status.json");
    require(nlohmann::json::parse(receipt).at("complete")==false,"persistent incomplete receipt");
    TraceArchive burst((root/"burst.jsonl").string(),16384,16*1024*1024,writer_core);
    std::vector<std::thread> burst_producers;
    for(unsigned producer=0;producer<4;++producer)burst_producers.emplace_back([&,producer]{
        for(unsigned sequence=0;sequence<2000;++sequence)
            require(burst.append(nlohmann::json{{"producer",producer},{"sequence",sequence}}.dump()),"bounded burst fits without dropping ledger records");
    });
    for(auto& producer:burst_producers)producer.join();burst.close();
    require(burst.stats().complete()&&burst.stats().written==8000,"batched writer drains all accepted rows exactly once");
    std::ifstream burst_input(root/"burst.jsonl");std::set<std::pair<unsigned,unsigned>> identities;
    while(std::getline(burst_input,line)){const auto row=nlohmann::json::parse(line);require(identities.emplace(row.at("producer").get<unsigned>(),row.at("sequence").get<unsigned>()).second,"no duplicate archive rows");}
    require(identities.size()==8000,"burst archive complete identities");
}

void runtime_case(const std::filesystem::path& root) {
    RuntimeManager manager(available_cpu_cores().front());
    manager.set_history_limits(16,3);
    auto archive=std::make_shared<TraceArchive>((root/"runtime.jsonl").string());
    manager.set_trace_archive(archive);
    auto dispatcher=std::make_shared<Dispatcher>(&manager);
    std::atomic<bool> open{false},started{false};
    auto backend=std::make_shared<MockBackend>([&](const ExecutionRequest&) {
        started=true;
        until([&] { return open.load(); });
        return 0;
    });
    require(backend->initialize(),"Mock init");
    dispatcher->register_execution_backend(10,backend);
    manager.set_dispatcher(dispatcher); manager.set_scheduler(std::make_shared<BaselineScheduler>());
    auto first=prototype("soft_eo_1"),second=prototype("soft_eo_2");
    auto input=std::make_shared<ExecutionPayload>();
    manager.start();
    const auto first_id=manager.submit_soft_job(first,{},input);
    until([&] { return started.load(); });
    const auto second_id=manager.submit_soft_job(second,{},std::make_shared<ExecutionPayload>());
    const auto dropped_first=manager.submit_soft_job(first,{},input);
    const auto dropped_second=manager.submit_soft_job(second,{},input);
    require(first_id && second_id && dropped_first && dropped_second,"independent request identities");
    until([&] { return manager.get_job_outcome(*dropped_first).has_value() && manager.get_job_outcome(*dropped_second).has_value(); });
    require(manager.get_job_outcome(*dropped_first)->state==JobState::DROPPED &&
            manager.get_job_outcome(*dropped_second)->state==JobState::DROPPED,"incoming overload drops per stream");
    open=true;
    until([&] { return manager.get_job_outcome(*second_id).has_value(); });
    std::string last;
    for(unsigned index=0; index<10; ++index) {
        last=*manager.submit_soft_job(first,{},std::make_shared<ExecutionPayload>());
        until([&] { return manager.get_job_outcome(last).has_value(); });
        require(manager.get_job_outcome(last)->state==JobState::COMPLETED,"sequential job completion");
    }
    manager.stop();
    const auto usage=manager.usage_after_stop();
    require(usage.live_jobs==0 && usage.live_requests==0 && usage.retired_outcomes<=3 && usage.peak_active_jobs==2,
            "settled runtime state released and peak counts recorded");
    require(archive->stats().complete(),"all runtime records archived on shutdown");
    require(manager.trace_snapshot().size()<=16 && manager.trace_history_evictions()>0,"runtime ring bounded");
    require(!manager.get_job_outcome(*first_id) && manager.get_job_outcome(last).has_value(),"retired outcome history bounded");
    std::ifstream input_file(root/"runtime.jsonl"); std::string line;
    unsigned completed=0,dropped=0,retired=0;
    while(std::getline(input_file,line)) {
        const auto row=nlohmann::json::parse(line);
        require(row.at("time_us").get<int64_t>()>=0,"relative monotonic experiment timestamp");
        if(row.at("event")=="JOB_COMPLETE") ++completed;
        if(row.at("event")=="JOB_DROPPED") ++dropped;
        if(row.at("event")=="JOB_RETIRED") ++retired;
    }
    require(completed==12 && dropped==2 && retired==12,"complete disk history survives ring eviction; no fake dropped-node completion");
}
}

int main() {
    const auto scratch=std::filesystem::temp_directory_path()/("hc-trace-test-"+std::to_string(getpid()));
    try {
        require(std::filesystem::create_directory(scratch),"exclusive trace scratch");
        archive_case(scratch); runtime_case(scratch);
        std::filesystem::remove_all(scratch);
        std::cout<<"TRACE_ARCHIVE_PASS bounded async history, dual-stream drop-incoming, drain, loss receipt; host protocol only\n";
        return 0;
    } catch(const std::exception& error) {
        std::filesystem::remove_all(scratch);
        std::cerr<<error.what()<<'\n';return 1;
    }
}
