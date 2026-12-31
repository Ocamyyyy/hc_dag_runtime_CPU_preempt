#include "runtime/dispatcher.h"
#include "backend/execution_registry.h"
#include "applications/eo.h"
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <filesystem>
#include <fstream>
#include <unistd.h>

namespace {
void check(bool value,const char* message) { if (!value) throw std::runtime_error(message); }
int64_t clock_us() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
std::shared_ptr<InvocationPayload> output_payload() {
    auto payload = std::make_shared<InvocationPayload>(); payload->contract_version = "unit";
    payload->outputs.push_back({"result","u64",std::make_shared<BufferStorage>(8),0,8,BufferAccess::WRITE});
    return payload;
}
}

int main(int argc,char** argv) {
    try {
        if (argc!=1 && (argc!=3 || std::string(argv[1])!="--trace-output"))
            throw std::invalid_argument("usage: online_runtime_test [--trace-output NEW_JSONL_FILE]; host CPU regression only");
        const auto graph = build_eo_formal_task(EoMapping{});
        const auto bindings = bind_eo_formal_payloads(0);
        check(graph.nodes.size()==8 && graph.edges.size()==8 && bindings.size()==8,"formal Hard EO 8/8 binding");
        auto mapped=graph;
        for(auto& node:mapped.nodes)if(node.node_type==NodeType::CPU)
            node.assigned_cpu_core=(node.function_id==300||node.function_id==340)?1:0;
        check(eo_cpu_mapping_errors(mapped).empty(),"node-level EO mapping allows ordered cross-core handoff");
        for(auto& node:mapped.nodes)if(node.node_id=="ImageMake_1")node.assigned_cpu_core=1;
        check(!eo_cpu_mapping_errors(mapped).empty(),"unordered concurrent cross-core DagRuntime access is rejected before run");
        check(graph.find_node("InputUpload")->node_type==NodeType::NPU &&
              graph.find_node("NPU")->predecessors==std::vector<std::string>{"InputUpload"},"upload and inference remain distinct resource operations");
        const auto cores = available_cpu_cores(); check(cores.size() >= 3,"three available cores required");
        std::atomic<bool> low_started{false}, high_finished{false};
        auto registry = std::make_shared<ExecutionRegistry>();
        check(registry->add_function({900,"actual.cpu.checkpointed", "unit",{},{},{"u64"}}),"definition");
        check(registry->add_implementation({900,NodeType::CPU,"unit-real-arithmetic",[&](const ExecutionRequest& request) {
            uint64_t value = 1;
            const bool low = request.job_id.find("soft") == 0;
            const auto deadline = clock_us()+2000000;
            const auto service_start = CpuWorker::processor_service_us();
            if (low) low_started = true;
            do {
                for (unsigned index=0;index<20000;++index) value = value*1664525+1013904223;
                CpuWorker::checkpoint();
                if (clock_us() > deadline) throw std::runtime_error("actual preemption failed: high-priority calculation never ran");
            } while (low ? !high_finished : CpuWorker::processor_service_us()-service_start<5000);
            if (!low) high_finished = true;
            const auto payload = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
            check(payload->outputs[0].storage->write(0,&value,8),"actual output");
            ExecutionResult result; result.status = ExecutionStatus::SUCCEEDED; result.completed_frames = 1; return result;
        },true}),"cooperative implementation");
        check(registry->add_capability({0,ResourceKind::CPU,cores[0],-1,900,-1,"cpu:"+std::to_string(cores[0]),{}}) && registry->freeze(),"CPU domain");
        chapter4::Contract contract;
        contract.tick_ns = 1000000; contract.cpus={0};contract.rps={10};contract.npus={20};contract.rec=99;
        for (int identity : {0,1}) {
            chapter4::Task task;
            task.id=identity; task.name=identity ? "soft" : "hard";task.hard=identity==0;
            task.period=5000;task.deadline=4000;task.priority=identity;
            chapter4::Node node;node.id=0;node.external_id="compute";node.type=NodeType::CPU;
            node.resource=0;node.execution=1000;node.minimum_execution=0;task.nodes[0]=node;
            task.analyze();for(const auto& path:task.paths)task.initial_slack[path.first]=1000;
            contract.tasks[identity]=task;
        }
        RuntimeManager manager(cores[2]);
        const auto archive_path=argc==3 ? std::filesystem::path(argv[2]) :
            std::filesystem::temp_directory_path()/("hc-online-trace-"+std::to_string(getpid())+".jsonl");
        auto archive=std::make_shared<TraceArchive>(archive_path.string());
        manager.set_trace_archive(archive);
        auto dispatcher=std::make_shared<Dispatcher>(&manager);
        auto backend=std::make_shared<CpuBackend>(std::make_shared<CpuWorker>(cores[0]),registry,true);
        check(backend->initialize() && backend->supports_preemption(900),"preemptible backend");
        dispatcher->register_execution_backend(0,backend);manager.set_dispatcher(dispatcher);
        manager.set_formal_scheduler(std::make_shared<chapter4::FormalScheduler>(contract));
        const auto task = [&](int identity) {
            std::map<std::string,chapter4::ExecutionBinding> bindings{{"compute",{900,cores[0],0,-1,-1}}};
            return std::make_shared<TaskTemplate>(chapter4::instantiate_template(contract,identity,bindings));
        };
        auto low=task(1),high=task(0);
        manager.start();
        auto low_payload=output_payload();
        const auto low_job=manager.submit_soft_job(low,{{"compute",low_payload}});
        check(bool(low_job),"external Soft release");
        const auto limit=clock_us()+3000000;
        while(!low_started && clock_us()<limit)std::this_thread::yield();
        check(low_started,"Soft actual execution started");
        std::atomic<unsigned> rejected_callback{0};
        ExecutionRequest conflicting;conflicting.request_id=9999;conflicting.job_id="conflict";conflicting.node_id="compute";
        conflicting.target={NodeType::CPU,0,cores[0],-1,900,-1};conflicting.payload=low_payload;
        check(backend->submit(conflicting,[&](ExecutionResult){++rejected_callback;})==SubmitStatus::RESOURCE_BUSY,"paused output must not be borrowed by a conflicting request");
        ReleaseTimer release(&manager,high.get(),1,[&](uint64_t) {
            RuntimeEvent event;event.node_payloads={{"compute",output_payload()}};return event;
        });
        release.start();
        while((!manager.get_job_outcome(*low_job)||!manager.get_job_outcome("hard_job1")) && clock_us()<limit)
            std::this_thread::yield();
        release.stop();manager.stop();
        check(archive->stats().complete(),"runtime and formal ledger asynchronously archived and drained");
        const auto soft=manager.get_job_outcome(*low_job),hard=manager.get_job_outcome("hard_job1");
        if (!soft || !hard || soft->state!=JobState::COMPLETED || hard->state!=JobState::COMPLETED) {
            manager.write_trace(std::cerr);
            manager.write_formal_trace(std::cerr);
        }
        check(soft && hard && soft->state==JobState::COMPLETED && hard->state==JobState::COMPLETED,"real event-driven jobs completed");
        check(!rejected_callback,"rejected request callback forbidden");
        bool preempt=false,resume=false,service_feedback=false;
        for(const auto& event:manager.trace_snapshot()) {
            if(event.event=="PREEMPT" && event.job_id==*low_job)preempt=true;
            if(event.event=="RESUME" && event.job_id==*low_job)resume=true;
            if(event.event=="CPU_SERVICE" && event.job_id=="hard_job1" && event.processor_service_us>=1000)service_feedback=true;
            if(event.event=="NODE_COMPLETE") {
                const auto elapsed=event.finish_monotonic_us-manager.release_epoch_us();
                check(std::stoll(event.tags.at("logical_feedback_tick"))>=(elapsed+999)/1000,
                      "completion cannot free a logical resource before ceil(actual end/tick)");
            }
        }
        check(preempt&&resume,"actual context switch Trace");
        check(service_feedback,"ongoing safe-point CPU service feedback, not only START/PREEMPT/RESUME");
        const auto& low_trace=soft->node_traces.at("compute");
        const auto& high_trace=hard->node_traces.at("compute");
        check(high_trace.initial_planned_start_us>=0 && high_trace.initial_planned_end_us>high_trace.initial_planned_start_us &&
              high_trace.submitted_planned_start_us>=0 && high_trace.submitted_schedule_revision>=high_trace.initial_schedule_revision,
              "immutable initial and final-submit predictions recorded before completion");
        check(low_trace.t_pre_start_us<=high_trace.t_pre_start_us && high_trace.t_finish_us<=low_trace.t_finish_us,"Hard ran inside suspended Soft wall envelope");
        check(low_trace.processor_service_us>=0,"actual per-context processor service");
        std::ostringstream ledger;manager.write_formal_trace(ledger);
        check(!ledger.str().empty(),"formal ledger exported");
        std::ostringstream events;manager.write_trace(events);
        check(events.str().find("\"formal_scheduler_dispatch\":true")!=std::string::npos,"actual scheduler mode reported in Trace");
        std::ifstream archived_file(archive_path);
        std::string row;bool archived_debit=false,archived_prediction=false;
        while(std::getline(archived_file,row)) {
            if(row.find("chapter4-scheduling-trace-v1")!=std::string::npos)archived_debit=true;
            if(row.find("SUBMISSION_PREDICTION")!=std::string::npos)archived_prediction=true;
        }
        check(archived_debit&&archived_prediction,"one archive includes formal ledger and immutable prediction events");
        if (argc==1) {
            std::filesystem::remove(archive_path);
            std::filesystem::remove(archive_path.string()+".status.json");
        } else std::cout<<"HOST_CPU_TRACE="<<archive_path.string()<<" hardware_fpga_npu=not_executed\n";
        std::cout<<"ONLINE_RUNTIME_PASS real arithmetic; PREEMPT/RESUME on one CpuWorker; periodic Hard + external Soft; no FPGA/NPU hardware\n";
        return 0;
    } catch(const std::exception& error) { std::cerr<<error.what()<<'\n';return 1; }
}
