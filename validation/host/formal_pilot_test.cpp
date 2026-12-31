#include "applications/formal_pilot.h"
#include "runtime/experiment.h"
#include "runtime/cpu_worker.h"
#include "backend/execution_registry.h"
#include "backend/fpga_backend.h"
#include "backend/npu_backend.h"
#include "backend/npu_timing_backend.h"
#include <filesystem>
#include <iostream>
#include <set>
#include <fstream>
#include "icraft-xir/utils/json.hpp"
#include <stdexcept>
#include <unistd.h>
#include <mutex>

namespace {
void check(bool value,const char* message){if(!value)throw std::runtime_error(message);}
class ImmediateProtocolDriver final:public IFpgaDeviceDriver {
public:
    bool initialize()override{return driver.initialize();}
    bool configure_async(ReconfigurationRequest request,CompletionCallback callback)override{
        request.expected_config_us=0;return driver.configure_async(std::move(request),std::move(callback));
    }
    bool execute_async(ExecutionRequest request,CompletionCallback callback)override{
        request.expected_exec_us=0;return driver.execute_async(std::move(request),std::move(callback));
    }
    bool reset_rp(int resource,int rp)override{return driver.reset_rp(resource,rp);}
    void shutdown()override{driver.shutdown();}
private:
    FakeFpgaDeviceDriver driver;
};
}

int main(int argc,char** argv) {
    char pattern[]="/tmp/hc-single-job-XXXXXX";
    const auto directory=mkdtemp(pattern);
    const auto scratch=std::filesystem::path(directory?directory:"");
    try {
        check(directory!=nullptr,"exclusive fixture output parent");
        check(argc==2||argc==3,"source directory required");const auto source=std::filesystem::path(argv[1]);
        const std::string mode=argc==3?argv[2]:"legacy";
        const bool four_rm=mode!="legacy";
        const bool timer_mode=mode=="--timer";
        const bool early_failure=mode=="--qha93608-early-fail";
        const bool frozen_r22=mode=="--qha93608"||early_failure;
        const bool window_mode=mode=="--window"||frozen_r22;
        const bool three_rm=mode=="--three-rm";
        const bool two_jobs=mode=="--two-jobs"||three_rm;
        const bool initialize_only=mode=="--initialize";
        const bool first_submit=mode=="--first-submit";
        auto deployment=chapter4::FrozenDeployment::load((source/(frozen_r22?
            "references/chapter4/r22_qha93608_board_candidate_20261231":four_rm?
            "references/chapter4/calibrated_r4_four_rm_single_job_20261230":
            "references/chapter4/formal_dual_soft_20261229_v2")).string());
        if(four_rm&&!frozen_r22)check(deployment.mapping_id=="2a7ede9ec8ea6e45"&&deployment.manifest_sha256==
            "bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480","actual four-RM manifest identity");
        if(four_rm&&!frozen_r22){
            auto directed=deployment;
            apply_formal_pilot_phases(directed,{{0,42000},{1,0},{2,44000},{3,46000}});
            check(directed.contract.tasks.at(0).offset==42000&&directed.contract.tasks.at(1).offset==0,
                  "separate directed phases permit FFT-first runtime handoff");
            check(directed.contract.tasks.at(1).nodes.size()==31&&directed.contract.tasks.at(2).nodes.size()==6&&
                  directed.manifest_sha256==deployment.manifest_sha256&&!directed.serial_deadline_certified,
                  "directed phases preserve source lineage/nodes but do not inherit a deadline certificate");
            bool rejected=false;try{apply_formal_pilot_phases(directed,{{0,1}});}catch(const std::invalid_argument&){rejected=true;}
            check(rejected&&deployment.contract.tasks.at(0).offset==0,"incomplete phases rejected and original freeze unchanged");
        }
        const auto cores=available_cpu_cores();check(cores.size()>=4,"two compute, control and housekeeping cores required");
        const RuntimeCpuTopology topology{cores[2],{{cores[0],cores[1]}},cores[2],cores[3]};
        const PilotRmBindings rm{{{10,"FFT"},{0,100}},{{10,"NMS"},{0,101}},{{11,"M2"},{1,200}},{{11,"ImageMake"},{1,201}}};
        const auto original=build_formal_pilot_tasks(deployment,topology,rm);
        size_t nodes=0;for(const auto& task:original)nodes+=task.second->nodes.size();
        check(original.size()==4&&nodes==51,"four real application bindings; 8+31+6+6 nodes");
        check(original.at(2)->task_id!=original.at(3)->task_id&&original.at(2)->offset_us==7300000&&original.at(3)->offset_us==14800000,
              "dual Soft identities and frozen offsets");
        const auto counts=formal_pilot_release_counts(deployment,true,deployment.window_end);
        for(const auto& entry:counts)check(entry.second==1,"single-job never repeats periodic release");
        if(!four_rm) {
            const auto periodic=formal_pilot_release_counts(deployment,false,deployment.window_end);
            check(periodic.at(0)==60&&periodic.at(1)==10&&periodic.at(2)==60&&periodic.at(3)==60,"periodic parameters preserved, not shortened for single-job mode");
        }
        if(three_rm){
            apply_formal_functional_profile(deployment,(source/"config/experiments/three_rm_profile.json").string(),
                (source/"config/calibration/parameters_for_reanalysis.json").string());
            check(!deployment.functional_profile_sha256.empty()&&!deployment.serial_deadline_certified,
                  "derived functional profile has independent identity, not an inherited RTA certificate");
            for(const auto& entry:deployment.contract.tasks)for(const auto& path:entry.second.initial_slack)
                check(path.second==0,"old mapping path slack never inherited");
        }
        std::optional<chapter4::FiniteReleasePlan> finite;
        if(two_jobs){
            finite=chapter4::FiniteReleasePlan::load((source/(three_rm?"config/experiments/three_rm_two_jobs.json":"config/experiments/four_rm_two_jobs.json")).string(),deployment);
            const auto repeated=formal_pilot_release_counts(deployment,false,deployment.window_end,&*finite);
            check(repeated.size()==4&&repeated.at(1)==2&&finite->last_hard_deadline(deployment.contract)==360001,
                "two periodic releases per task; unchanged 180001/180000 SAR period/deadline");
            check(finite->minimum_timeout_ms(deployment.contract)==420001&&deployment.single_job_only&&deployment.release_limits.at(1)==1,
                "independent finite plan does not mutate the frozen single-Job contract");
            auto invalid=*finite;invalid.counts[0]=3;
            bool rejected=false;try{invalid.validate(deployment);}catch(const std::invalid_argument&){rejected=true;}
            check(rejected,"invalid finite range rejected");
        }
        if(frozen_r22){
            const auto releases=chapter4::experiment_release_counts(deployment,false,300001);
            check(releases.at(0)==5&&releases.at(1)==4&&releases.at(2)==20&&releases.at(3)==5,"frozen 34 Job periodic plan");
            check(deployment.mapping_id=="4c31c2b7d7e6b532"&&deployment.contract.frozen_wait_window_feedback,"frozen mapping and feedback policy");
            check(deployment.contract.tasks.at(0).nodes.at(1).type==NodeType::CPU,"Hard EO ImageMake uses selected CPU mapping, not old FPGA override");
        }else if(window_mode){
            const auto existing=chapter4::experiment_release_counts(deployment,false,300001,nullptr,true);
            check(existing.at(0)==5&&existing.at(1)==2&&existing.at(2)==5&&existing.at(3)==5,
                "existing frozen contract has 17 releases, not an invented 34");
            check(chapter4::window_drain_timeout_ms(deployment,300001,existing)==420001,"window timeout covers last Hard deadline plus drain grace");
            auto final_contract=deployment;final_contract.single_job_only=false;final_contract.release_limits.clear();
            check(chapter4::experiment_release_counts(final_contract,false,300001)==existing,"periodic final-contract path needs no functional override");
            std::ifstream fixture(source/"validation/host/fixtures/window_34_plan.json");
            const auto plan=nlohmann::json::parse(fixture);
            for(auto& entry:deployment.contract.tasks)entry.second.period=plan.at("period_ticks").at(std::to_string(entry.first));
            const auto development=chapter4::experiment_release_counts(deployment,false,300001,nullptr,true);
            std::set<std::pair<int,unsigned>> identities;
            for(const auto& entry:development)for(unsigned sequence=1;sequence<=entry.second;++sequence){
                const auto& task=deployment.contract.tasks.at(entry.first);
                check(task.offset+(sequence-1)*task.period<300001,"half-open window");identities.insert({entry.first,sequence});}
            check(identities.size()==34,"explicit host-only development periods produce 34 distinct releases");
            auto boundary=deployment;boundary.contract.tasks.at(2).offset=300001;
            check(chapter4::experiment_release_counts(boundary,false,300001,nullptr,true).at(2)==0,"release at L is excluded");
        }
        deployment.contract.tick_ns=(two_jobs||window_mode)?10000:100000;
        const auto tasks=build_formal_pilot_tasks(deployment,topology,rm);
        if(four_rm) {
            std::set<std::pair<int,int>> configured;
            for(const auto& task:tasks)for(const auto& node:task.second->nodes)
                if(node.node_type==NodeType::FPGA)configured.insert({node.assigned_resource_id,node.configuration_id});
            const std::set<std::pair<int,int>> expected=three_rm||frozen_r22?std::set<std::pair<int,int>>{{10,100},{10,101},{11,201}}:
                std::set<std::pair<int,int>>{{10,100},{10,101},{11,200},{11,201}};
            check(configured==expected,"mapping RM identities covered by protocol fixture");
            if(three_rm){
                for(const auto& node:tasks.at(1)->nodes)if(node.function_id==110||node.function_id==130||node.function_id==150)
                    check(node.node_type==NodeType::CPU,"every SAR M2 invocation uses CPU");
                for(int identity:{2,3})for(const auto& node:tasks.at(identity)->nodes)if(node.function_id==410)
                    check(node.assigned_resource_id==11&&node.node_type==NodeType::FPGA,"both Soft streams use real RP1 binding");
            }
        }
        auto registry=std::make_shared<ExecutionRegistry>();
        std::set<int> definitions;std::set<std::pair<int,NodeType>> implementations;
        std::set<std::tuple<int,int,int,int>> capabilities;std::set<std::tuple<int,int,int,int>> compatibility;
        std::atomic<unsigned> actual_cpu_computations{0};
        for(const auto& task:tasks)for(const auto& node:task.second->nodes) {
            if(definitions.insert(node.function_id).second)check(registry->add_function({node.function_id,"HOST_PROTOCOL_FIXTURE_NOT_APPLICATION","fixture",{},{},{"u64"}}),"fixture definition");
            if(implementations.insert({node.function_id,node.node_type}).second) {
                FunctionExecutor execute;
                if(node.node_type==NodeType::CPU)execute=[&](const ExecutionRequest& request){
                    if(early_failure&&request.node_id=="ImageMake_0")return ExecutionResult{};
                    uint64_t value=1;for(unsigned index=0;index<200;++index)value=value*1664525+1013904223;
                    CpuWorker::checkpoint();const auto data=std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
                    check(data->outputs[0].storage->write(0,&value,8),"fixture arithmetic output");++actual_cpu_computations;
                    ExecutionResult result;result.status=ExecutionStatus::SUCCEEDED;result.completed_frames=1;return result;
                };
                check(registry->add_implementation({node.function_id,node.node_type,"HOST_PROTOCOL_FIXTURE",execute,node.node_type==NodeType::CPU}),"fixture implementation");
            }
            const std::vector<int> resources=node.node_type==NodeType::CPU?std::vector<int>{0,1}:std::vector<int>{node.assigned_resource_id};
            for(int resource:resources)if(capabilities.insert({resource,node.function_id,node.assigned_region_id,node.configuration_id}).second)
                check(registry->add_capability({resource,node.node_type==NodeType::CPU?ResourceKind::CPU:node.node_type==NodeType::NPU?ResourceKind::STATIC_NPU:ResourceKind::DFX_RP,
                    node.node_type==NodeType::CPU?topology.compute_cores[resource]:-1,node.assigned_region_id,node.function_id,node.configuration_id,
                    node.node_type==NodeType::CPU?"cpu:"+std::to_string(topology.compute_cores[resource]):"fixture-resource:"+std::to_string(resource),{}}),"fixture capability");
            if(node.node_type==NodeType::FPGA)compatibility.insert({node.assigned_resource_id,node.assigned_region_id,node.function_id,node.configuration_id});
        }
        check(registry->freeze(),"fixture registry frozen");
        std::vector<RpCompatibilityEntry> whitelist;
        for(const auto& item:compatibility)whitelist.push_back({std::get<0>(item),std::get<1>(item),std::get<2>(item),std::get<3>(item)});
        auto fpga=std::make_shared<FpgaBackend>(std::make_shared<ImmediateProtocolDriver>(),whitelist,FpgaBackend::EventCallback{},FpgaBackendResourceMode::DYNAMIC_RECONFIGURABLE,registry);
        auto npu=std::make_shared<NpuBackend>(std::make_shared<ImmediateProtocolDriver>(),registry);
        ExperimentResources devices;
        for(unsigned index=0;index<2;++index)devices.backends[index]=std::make_shared<CpuBackend>(std::make_shared<CpuWorker>(topology.compute_cores[index]),registry,true);
        devices.backends[10]=devices.backends[11]=fpga;devices.backends[20]=npu;
        if(two_jobs||window_mode){devices.serial_device_domain=true;devices.rp_phase_handoff=true;}
        std::atomic<unsigned> timed_completions{0};
        if(timer_mode){
            devices.npu_timing=true;devices.serial_device_domain=true;
            devices.backends[20]=std::make_shared<NpuTimingBackend>(registry,[&](const ExecutionRequest& request){
                const auto payload=std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
                const uint64_t reference=42;check(payload->outputs[0].storage->write(0,&reference,8),"timer fixture output");
                ++timed_completions;ExecutionResult result;result.status=ExecutionStatus::SUCCEEDED;result.completed_frames=1;return result;
            },topology.device_core);
        }
        unsigned preparations=0;devices.prepare_before_epoch=[&]{++preparations;return true;};
        devices.initialization_evidence="HOST_PROTOCOL_ONLY; no Bypass loaded; no NPU model switched";
        if(early_failure){devices.data_output_complete=[] {return false;};devices.finish_data_archive=[] {return true;};}
        std::vector<std::weak_ptr<BufferStorage>> storage;
        std::mutex factory_mutex;
        std::set<const BufferStorage*> identities;std::map<int,unsigned> factories;
        devices.payload_factory=[&](int identity,uint64_t sequence){
            std::lock_guard<std::mutex> guard(factory_mutex);
            check(sequence>=1&&sequence<=(frozen_r22?20u:window_mode?10u:two_jobs?2u:1u),"bounded periodic identities");++factories[identity];RuntimeEvent event;
            for(const auto& node:tasks.at(identity)->nodes) {
                auto payload=std::make_shared<InvocationPayload>();payload->contract_version="fixture";
                auto output=std::make_shared<BufferStorage>(8);
                for(const auto& alive:storage)check(alive.lock()!=output,"each live node/job has independent writable buffer");
                storage.push_back(output);
                payload->outputs.push_back({"word","u64",output,0,8,BufferAccess::WRITE});
                payload->trace_tags={{"execution_scope","HOST_PROTOCOL_VALIDATION"},{"clock_scale","1/10; not board timing"}};
                event.node_payloads[node.node_id]=payload;
            }
            return event;
        };
        ExperimentOptions options;options.single_job=true;options.window_end=deployment.window_end;options.timeout_ms=20000;
        if(two_jobs){options.single_job=false;options.finite_release_plan=finite;options.timeout_ms=70000;}
        if(window_mode){options.single_job=false;options.duration_ms=3000;options.functional_window=!frozen_r22;options.timeout_ms=20000;}
        options.initialize_only=initialize_only;options.first_submission_only=first_submit;
        options.scope=ExperimentScope::HOST_PROTOCOL_VALIDATION;options.output_directory=(scratch/"run").string();
        const int result=run_formal_experiment(deployment,tasks,topology,devices,options);
        if(early_failure){
            check(result!=0,"injected real-protocol task failure must fail experiment");
            std::ifstream summary(scratch/"run/summary.json"),window(scratch/"run/window_summary.json");
            const auto report=nlohmann::json::parse(summary),partial=nlohmann::json::parse(window);
            check(report.at("trace_healthy")==true&&report.at("trace_failed")==false,"partial computation does not imply lost Trace");
            check(report.at("data_archive_healthy")==true&&report.at("compute_outputs_complete")==false,"archive IO and output completeness are independent");
            check(report.at("task_failed")==true&&report.at("real_npu_completed_nodes")==0&&report.at("npu_hardware_inference")==false,"real inference requires actual completed nodes");
            check(report.at("unreleased_jobs").get<unsigned>()>0&&!partial.at("window_closed").get<bool>(),"early stop does not claim closed window");
            for(const auto& stream:partial.at("task_streams"))check(stream.at("throughput_jobs_per_second").is_null(),"no full-window throughput from partial observation");
            std::filesystem::remove_all(scratch);std::cout<<"FORMAL_EARLY_FAILURE_SEMANTICS_PASS\n";return 0;
        }
        if(result)std::cerr<<"fixture trace retained at "<<scratch<<'\n';
        check(result==0,"51-node generic Runtime protocol completion; not real SAR/EO devices");
        if(window_mode){
            std::ifstream summary(scratch/"run/summary.json");const auto report=nlohmann::json::parse(summary);
            check(report.at("released_jobs")==34&&report.at("completed_nodes")== (frozen_r22?314:324),"34 Jobs and independent full DAG instances complete");
            check(report.at("live_jobs")==0&&report.at("live_requests")==0&&report.at("live_hard_predictions")==0,"window drains and retires live state");
            std::ifstream drain(scratch/"run/drain_summary.json");const auto drained=nlohmann::json::parse(drain);
            check(drained.at("window_closed").get<bool>()&&drained.at("resources_settled").get<bool>(),"separate boundary and drain reports");
            const auto check_command="python3 \""+(source/"tools/check_formal_joint_results.py").string()+"\" \""+(scratch/"run").string()+"\" > \""+(scratch/"window-check.json").string()+"\"";
            check(std::system(check_command.c_str())==0,"periodic result checker covers all 34 identities");
            const auto export_command="python3 \""+(source/"tools/export_runtime_trace.py").string()+"\" \""+(scratch/"run/events.jsonl").string()+"\" \""+(scratch/"export").string()+"\"";
            check(std::system(export_command.c_str())==0,"periodic Trace and memory exports");
            for(const auto* name:{"jobs.csv","nodes.csv","resources.csv","ledger.csv","soft_admission_statistics.csv","memory_statistics.csv","window_summary.json","drain_summary.json"})
                check(std::filesystem::is_regular_file(scratch/"export"/name),"complete periodic export file set");
        }
        if(timer_mode){
            check(timed_completions==4,"Hard upload and inference plus two independent Soft timers");
            std::ifstream stream(scratch/"run/summary.json");nlohmann::json report;stream>>report;
            check(report.at("execution_scope")=="HOST_PROTOCOL_VALIDATION"&&report.at("timed_npu_completed_nodes")==4&&
                  !report.at("npu_hardware_inference").get<bool>(),"host protocol is never relabelled real hardware execution");
        }
        check(preparations==1&&factories.size()==4&&storage.size()==(frozen_r22?314u:window_mode?324u:two_jobs?102u:51u),"one initialization; independent finite contexts");
        if(two_jobs){
            std::ifstream stream(scratch/"run/summary.json");nlohmann::json report;stream>>report;
            check(report.at("completed_jobs")==8&&report.at("completed_nodes")==102&&report.at("jobs").size()==8,
                "eight unique Jobs and 102 completions; no third release");
            check(report.at("resources_settled").get<bool>()&&report.at("functional_execution_completed").get<bool>(),"all accepted work settled");
            for(const auto& entry:factories)check(entry.second==2,"two private payload factories per task stream");
            std::ifstream events(scratch/"run/events.jsonl");std::string row;
            std::set<std::pair<std::string,std::string>> completed,initial;
            std::set<std::string> initial_jobs;
            std::set<std::string> releases;
            while(std::getline(events,row)){
                const auto event=nlohmann::json::parse(row);
                const auto kind=event.value("event","");
                if(kind=="NODE_COMPLETE")check(completed.emplace(event.at("job_id").get<std::string>(),event.at("node_id").get<std::string>()).second,"no stale or duplicate cross-Job completion");
                if(kind=="NODE_COMPLETE"){
                    const auto& tags=event.at("tags");
                    const auto begin=std::stoll(tags.at("submit_begin_us").get<std::string>());
                    const auto accepted=std::stoll(tags.at("accepted_return_us").get<std::string>());
                    check(begin>=0&&accepted>=begin,"submit entry and Backend acceptance return are distinct monotonic boundaries");
                }
                if(kind=="INITIAL_PREDICTION")check(initial.emplace(event.at("job_id").get<std::string>(),event.at("node_id").get<std::string>()).second,"initial prediction is private per Job/node");
                if(kind=="INITIAL_JOB_PREDICTION")check(initial_jobs.insert(event.at("job_id").get<std::string>()).second,"initial Job finish prediction immutable and emitted once");
                if(kind=="JOB_RELEASE")check(releases.insert(event.at("job_id").get<std::string>()).second,"no duplicate release");
            }
            check(completed.size()==102&&initial.size()==78&&releases.size()==8,"complete actual/initial-prediction traces for both releases");
            check(initial_jobs.size()==4,"four Hard Jobs have complete initial prediction snapshots");
        }
        if(!initialize_only&&!first_submit)check(actual_cpu_computations>0,"real CPU fixture arithmetic");
        if(initialize_only||first_submit) {
            std::ifstream summary(scratch/"run/summary.json");nlohmann::json stage;summary>>stage;
            check(stage.at("stage_passed").get<bool>()&&!stage.at("passed").get<bool>(),"diagnostic stage must not claim 51-node completion");
            if(initialize_only)check(stage.at("released_jobs")==0&&actual_cpu_computations==0,"initialize stage never releases work");
            else check(stage.at("first_submission_seen").get<bool>(),"actual accepted submission required");
        }
        for(const auto& item:storage)check(item.expired(),"all per-job buffers released after accepted work settles");
        if(timer_mode){
            std::ifstream stream(scratch/"run/events.jsonl");std::string line;bool metrics=false;
            while(std::getline(stream,line)){const auto row=nlohmann::json::parse(line);if(row.value("event","")=="SCHEDULER_METRICS"){
                const auto& tags=row.at("tags");check(std::stoull(tags.at("decision_calls").get<std::string>())<1000,"event-driven fixture must not poll complete scheduler every millisecond");
                check(tags.contains("thread_service_total_us")&&tags.contains("wall_p95_upper_us"),"service/wall cost and bounded percentile metrics");metrics=true;
            }}check(metrics,"final scheduling metrics archived");
        }
        std::ifstream diagnostic(scratch/"run.diagnostics.jsonl");std::string line;std::set<std::string> checkpoints;
        while(std::getline(diagnostic,line)) {
            const auto row=nlohmann::json::parse(line);check(row.contains("meminfo")&&row.contains("process_status"),"independent memory evidence");
            checkpoints.insert(row.at("stage").get<std::string>());
        }
        for(const char* stage:{"PROCESS_BEGIN","PAYLOAD_CREATE_END"})check(checkpoints.count(stage),stage);
        if(!initialize_only)for(const char* stage:{"RELEASE_ENQUEUE_BEGIN","HANDLE_JOB_RELEASE_BEGIN",
            "FORMAL_RELEASE_BEGIN","PATH_SLACK_MATERIALIZED","HARD_PREDICTION_END","NODE_SUBMIT_RETURNED","EVENT_THREAD_JOIN_END"})
                check(checkpoints.count(stage),stage);
        check(available_cpu_cores().size()==cores.size(),"caller affinity restored after experiment");
        std::filesystem::remove_all(scratch);
        std::cout<<(initialize_only||first_submit?"FORMAL_PILOT_DIAGNOSTIC_STAGE_PASS":"FORMAL_PILOT_51_NODES_PASS")
            <<" HOST PROTOCOL ONLY, scaled clock, frozen task identities; no FPGA/NPU hardware\n";
        return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
