#include "runtime/experiment.h"
#include "runtime/dispatcher.h"
#include "runtime/runtime_diagnostics.h"
#include <algorithm>
#include "icraft-xir/utils/json.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <climits>
#include <stdexcept>
#include <pthread.h>
#include <cstdio>

namespace {
using Json=nlohmann::json;
int64_t stamp_us() {return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
struct AffinityRestore {
    cpu_set_t original{};
    AffinityRestore() {if(pthread_getaffinity_np(pthread_self(),sizeof(original),&original))throw std::runtime_error("cannot save caller affinity");}
    ~AffinityRestore() {const auto error=pthread_setaffinity_np(pthread_self(),sizeof(original),&original);if(error)std::cerr<<"caller affinity restore failed: "<<error<<'\n';}
};
struct DiagnosticClose { ~DiagnosticClose() { hc_diagnostics_close(); } };
void write_json(const std::filesystem::path& path,const Json& value) {
    std::ofstream stream(path);stream<<value.dump(2)<<'\n';stream.close();
    if(!stream)throw std::runtime_error("experiment report write failed: "+path.string());
}
}

int run_formal_experiment(const chapter4::FrozenDeployment& deployment,
    const std::map<int,std::shared_ptr<const TaskTemplate>>& tasks,
    const RuntimeCpuTopology& topology,ExperimentResources resources,const ExperimentOptions& options) {
    topology.validate();
    if (options.configuration_reuse && options.timing_mode!=RuntimeTimingMode::ACTUAL_FEEDBACK)
        throw std::invalid_argument("configuration reuse requires actual-feedback safety mode");
    if(options.timeout_ms<=0 || options.window_end<=deployment.window_start || options.output_directory.empty() ||
       !resources.prepare_before_epoch || !resources.payload_factory || tasks.size()!=deployment.contract.tasks.size())
        throw std::invalid_argument("complete experiment configuration and prepared application bindings required");
    const bool physical=options.scope!=ExperimentScope::HOST_PROTOCOL_VALIDATION;
    const std::string execution_scope=!physical?"HOST_PROTOCOL_VALIDATION":resources.npu_timing?"MIXED_REAL_CPU_FPGA_DPR_TIMED_NPU":"PHYSICAL_DEVICES";
    if(physical && resources.npu_timing!=(options.scope==ExperimentScope::MIXED_TIMED_NPU))
        throw std::invalid_argument("timer NPU requires explicitly labelled mixed execution scope");
    if(physical && (!resources.hardware_qualified || deployment.contract.tick_ns!=1000000))
        throw std::runtime_error("physical execution requires qualified real devices and the unscaled frozen clock");
    for(const auto* group:{&deployment.contract.cpus,&deployment.contract.rps,&deployment.contract.npus})for(int resource:*group) {
        const auto backend=resources.backends.find(resource);
        if(backend==resources.backends.end() || !backend->second)throw std::invalid_argument("missing execution backend for resource "+std::to_string(resource));
        if(physical && (backend->second->backend_name().find("Mock")!=std::string::npos || backend->second->backend_name().find("Fake")!=std::string::npos))
            throw std::runtime_error("test backends are forbidden in physical experiments");
        const bool timed=backend->second->backend_name()=="NpuTimingBackend";
        if(physical && timed!=(resources.npu_timing&&std::find(deployment.contract.npus.begin(),deployment.contract.npus.end(),resource)!=deployment.contract.npus.end()))
            throw std::runtime_error("mixed execution requires timer only on NPU resources; real mode forbids timer substitution");
    }
    const auto* finite=options.finite_release_plan?&*options.finite_release_plan:nullptr;
    const bool timed_window=options.duration_ms.has_value();
    if(timed_window&&(options.single_job||finite||*options.duration_ms<=0||*options.duration_ms>INT64_MAX/1000000||
        *options.duration_ms*1000000%deployment.contract.tick_ns||options.timeout_ms<=*options.duration_ms))
        throw std::invalid_argument("duration window requires periodic mode, integral ticks and a separate drain timeout");
    const auto window_end=timed_window?*options.duration_ms*1000000/deployment.contract.tick_ns:options.window_end;
    const auto counts=chapter4::experiment_release_counts(deployment,options.single_job,window_end,finite,options.functional_window);
    if(physical&&timed_window&&options.timeout_ms<chapter4::window_drain_timeout_ms(deployment,window_end,counts))
        throw std::invalid_argument("physical window timeout omits final Hard deadline or shutdown allowance");
    if(finite && (options.timeout_ms<finite->minimum_timeout_ms(deployment.contract) ||
                  !resources.serial_device_domain || resources.fft_npu_window))
        throw std::invalid_argument("finite functional mode requires shared-device protection and timeout covering the last Hard deadline plus shutdown");
    if(physical&&finite&&(!resources.rp_phase_handoff||resources.npu_timing))
        throw std::invalid_argument("finite board validation requires integrated RP phase handoff and real NPU");
    uint64_t expected_jobs=0,expected_nodes=0;
    for(const auto& entry:deployment.contract.tasks) {
        const auto& task=entry.second;const auto& prototype=*tasks.at(entry.first);
        const auto unit=deployment.contract.tick_ns/1000;
        if(prototype.task_id!=task.name || prototype.period_us!=task.period*unit || prototype.offset_us!=task.offset*unit ||
           prototype.nodes.size()!=task.nodes.size())throw std::invalid_argument("release prototype differs from formal contract");
        const auto count=counts.at(entry.first);
        if(count>static_cast<unsigned>(INT_MAX))throw std::invalid_argument("release count exceeds timer identity range");
        expected_jobs+=count;expected_nodes+=count*prototype.nodes.size();
    }
    if(!expected_jobs)throw std::invalid_argument("experiment contains no releases");
    const auto output=std::filesystem::path(options.output_directory);
    if(!std::filesystem::create_directory(output))throw std::runtime_error("experiment output must be a new directory");
    if(hc_diagnostics_open((output.string()+".diagnostics.jsonl").c_str(),topology.housekeeping_core))
        throw std::runtime_error("cannot start independent runtime diagnostics");
    DiagnosticClose diagnostic_close;
    AffinityRestore affinity_restore;
    const auto binding=bind_current_thread(topology.control_core);
    if(binding.error)throw std::runtime_error("experiment control affinity failed");
    RuntimeManager manager(topology.control_core);
    auto dispatcher=std::make_shared<Dispatcher>(&manager);
    auto execution_contract=deployment.contract;execution_contract.serial_device_domain=resources.serial_device_domain;
    auto scheduler=std::make_shared<chapter4::FormalScheduler>(execution_contract);
    scheduler->set_release_limits(counts);
    if (options.timing_mode == RuntimeTimingMode::ACTUAL_FEEDBACK) scheduler->enable_actual_feedback();
    const auto weight=[&](const char* key){const auto found=deployment.policy_weights.find(key);return found==deployment.policy_weights.end()?0:found->second;};
    const chapter4::PolicyWeights weights{weight("weight_aoi"),weight("weight_progress"),weight("weight_queue"),
        weight("weight_reuse"),weight("weight_reconfiguration"),weight("weight_occupancy")};
    std::vector<std::unique_ptr<ReleaseTimer>> releases;
    std::shared_ptr<TraceArchive> archive;
    std::map<int,RuntimeEvent> first_payloads;
    try {
        const auto initialization_start=stamp_us();
        hc_runtime_diagnostic("BACKENDS_INITIALIZE_BEGIN","");
        for(const auto& backend:resources.backends) {
            const auto identity=std::to_string(backend.first);
            hc_runtime_diagnostic("BACKEND_INITIALIZE_BEGIN",identity.c_str());
            if(!backend.second->initialize())throw std::runtime_error("backend initialization failed");
            hc_runtime_diagnostic("BACKEND_INITIALIZE_END",identity.c_str());
        }
        const auto backend_ready=stamp_us();
        if(!resources.prepare_before_epoch())throw std::runtime_error("hardware/data initialization or initial Bypass confirmation failed");
        hc_runtime_diagnostic("INITIAL_DPR_AND_REFERENCE_PREPARATION_END","");
        const auto platform_ready=stamp_us();
        for(const auto& entry:counts)if(entry.second) {
            const auto identity=std::to_string(entry.first);
            hc_runtime_diagnostic("PAYLOAD_CREATE_BEGIN",identity.c_str());
            first_payloads[entry.first]=resources.payload_factory(entry.first,1);
            hc_runtime_diagnostic("PAYLOAD_CREATE_END",identity.c_str());
        }
        const auto payloads_ready=stamp_us();
        for(const auto& backend:resources.backends)dispatcher->register_execution_backend(backend.first,backend.second);
        manager.set_dispatcher(dispatcher);manager.set_timing_mode(options.timing_mode);manager.set_formal_scheduler(scheduler,weights);
        manager.set_soft_queue_capacity(options.soft_queue_capacity);
        manager.set_serial_device_domain(resources.serial_device_domain);
        manager.set_fft_npu_window(resources.fft_npu_window);
        manager.set_rp_phase_handoff(resources.rp_phase_handoff);
        manager.set_npu_timing(resources.npu_timing);
        manager.set_residency_verification(physical);
        if (options.configuration_reuse) manager.set_configuration_reuse(resources.residency_whitelist);
        for(const auto& task:tasks)for(const auto& node:task.second->nodes)
            if(node.node_type==NodeType::CPU && !dispatcher->supports_preemption(node.assigned_resource_id,node.function_id))
                throw std::runtime_error("CPU function lacks actual safe-point preemption qualification");
        archive=std::make_shared<TraceArchive>((output/"events.jsonl").string(),16384,16*1024*1024,topology.housekeeping_core);
        const auto trace_deadline=stamp_us()+5000000;
        while(archive->stats().writer_actual_core<0) {
            if(archive->stats().failed || stamp_us()>=trace_deadline)throw std::runtime_error("trace writer startup failed or timed out");
            std::this_thread::yield();
        }
        if(archive->stats().failed)throw std::runtime_error("trace writer affinity/startup failed");
        manager.set_trace_archive(archive);
        write_json(output/"initialization.json",{{"schema","formal-experiment-initialization-v1"},
            {"execution_scope",execution_scope},{"npu_mode",resources.npu_timing?"timer":"real"},
            {"hardware_qualified",resources.hardware_qualified}, {"initialization_evidence",resources.initialization_evidence},
            {"backend_initialization_us",backend_ready-initialization_start},{"platform_preparation_us",platform_ready-backend_ready},
            {"payload_preparation_us",payloads_ready-platform_ready},{"trace_and_binding_startup_us",stamp_us()-payloads_ready},
            {"initialization_excluded_from_experiment_epoch",true},
            {"single_job",options.single_job}, {"expected_jobs",expected_jobs}, {"expected_nodes",expected_nodes},
            {"finite_functional_validation",finite!=nullptr},{"finite_release_plan_sha256",finite?finite->source_sha256:""},
            {"periodic_deadline_certified",false},
            {"tick_ns",deployment.contract.tick_ns}, {"frozen_clock_preserved",deployment.contract.tick_ns==1000000},
            {"source_sha256",deployment.contract.source_sha256},{"release",deployment.release},
            {"release_commit",deployment.release_commit},{"mapping_id",deployment.mapping_id},
            {"functional_profile_sha256",deployment.functional_profile_sha256},{"parent_mapping_id",deployment.parent_mapping_id},
            {"old_mapping_rta_inherited",deployment.functional_profile_sha256.empty()&&!deployment.contract.frozen_wait_window_feedback},
            {"rta_source_manifest_sha256",deployment.manifest_sha256},
            {"manifest_sha256",deployment.manifest_sha256},
            {"timing_mode",options.timing_mode == RuntimeTimingMode::ACTUAL_FEEDBACK ? "ACTUAL_FEEDBACK" : "CONSERVATIVE_COMPATIBLE"},
            {"configuration_reuse",options.configuration_reuse},{"soft_queue_capacity",options.soft_queue_capacity},
            {"feedback_certificate",deployment.contract.frozen_wait_window_feedback?
                "FROZEN_WAIT_WINDOW_PRIORITY_GUARD_PHYSICAL_EXTENSION_NOT_A_NEW_RTA_CERTIFICATE":
                scheduler->actual_feedback() ? "PRIORITY_RESOURCE_OR_SERIAL_ENVELOPE_V2" : "NONE"}});
        if(finite) {
            Json plan{{"schema","formal-finite-execution-plan-v1"},{"source_sha256",finite->source_sha256},
                {"parent_manifest_sha256",finite->manifest_sha256},{"mapping_id",finite->mapping_id},
                {"functional_only",true},{"periodic_deadline_certified",false},{"expected_jobs",expected_jobs},
                {"expected_nodes",expected_nodes},{"tick_ns",deployment.contract.tick_ns},
                {"minimum_timeout_ms",finite->minimum_timeout_ms(deployment.contract)},{"releases",Json::array()}};
            plan["task_parameters"]=Json::array();
            for(const auto& entry:deployment.contract.tasks)plan["task_parameters"].push_back({{"task_id",entry.first},
                {"period",entry.second.period},{"offset",entry.second.offset},
                {"deadline",entry.second.deadline?Json(*entry.second.deadline):Json(nullptr)},
                {"priority",entry.second.priority},{"nodes",entry.second.nodes.size()}});
            for(const auto& entry:counts)for(unsigned sequence=1;sequence<=entry.second;++sequence) {
                const auto& task=deployment.contract.tasks.at(entry.first);
                plan["releases"].push_back({{"task_id",entry.first},{"sequence",sequence},
                    {"job_id",task.name+"_job"+std::to_string(sequence)},
                    {"release_tick",task.offset+(sequence-1)*task.period},
                    {"absolute_deadline_tick",task.deadline?Json(task.offset+(sequence-1)*task.period+*task.deadline):Json(nullptr)}});
            }
            write_json(output/"release_plan.json",plan);
        }
        if(timed_window){
            std::ofstream plan(output/"release_plan.jsonl");
            for(const auto& entry:counts)for(unsigned sequence=1;sequence<=entry.second;++sequence){
                const auto& task=deployment.contract.tasks.at(entry.first);const auto release=task.offset+(sequence-1)*task.period;
                plan<<Json{{"task_id",entry.first},{"sequence",sequence},{"job_id",task.name+"_job"+std::to_string(sequence)},
                    {"nodes",task.nodes.size()},{"hard",task.hard},
                    {"planned_release_us",release*(deployment.contract.tick_ns/1000)},
                    {"deadline_us",task.deadline?Json((release+*task.deadline)*(deployment.contract.tick_ns/1000)):Json(nullptr)},
                    {"scope",options.functional_window?"EXPLICIT_FUNCTIONAL_WINDOW_NOT_FROZEN_PERIODIC_AUTHORIZATION":"DEPLOYMENT_WINDOW"}}.dump()<<'\n';
            }
            plan.close();if(!plan)throw std::runtime_error("periodic release plan archive failed");
        }
        if(options.initialize_only) {
            hc_runtime_diagnostic("INITIALIZATION_ONLY_COMPLETE","no Job released or computation submitted");
            dispatcher->shutdown();archive->close();
            write_json(output/"summary.json",{{"stage","initialize"},{"stage_passed",true},{"passed",false},
                {"released_jobs",0},{"completed_nodes",0},{"numerical_acceptance","NOT_PERFORMED"}});
            return 0;
        }
        hc_runtime_diagnostic("RUNTIME_START_BEGIN","");
        manager.start();
        hc_runtime_diagnostic("RUNTIME_START_END","");
        write_json(output/"epoch.json",{{"experiment_epoch_monotonic_us",manager.release_epoch_us()},
            {"fpga_archive_timestamps","absolute steady clock microseconds; subtract experiment_epoch_monotonic_us"},
            {"runtime_archive_timestamps","relative microseconds"}});
        const auto window_boundary=timed_window?manager.release_epoch_us()+*options.duration_ms*1000:0;
        if(timed_window)manager.limit_release_window(window_boundary);
        for(const auto& entry:counts)if(entry.second) {
            const int task_id=entry.first;const auto prototype=tasks.at(task_id);
            releases.push_back(std::make_unique<ReleaseTimer>(&manager,prototype.get(),static_cast<int>(entry.second),
                [&,task_id,prototype](uint64_t sequence) {
                    auto event=sequence==1?std::move(first_payloads.at(task_id)):resources.payload_factory(task_id,sequence);
                    event.job_id=prototype->task_id+"_job"+std::to_string(sequence);return event;
                },window_boundary));
            releases.back()->start();
        }
        bool failed=false,timed_out=false,cancelled=false,trace_failed=false,data_archive_failed=false,first_submission_seen=false,window_closed=false,snapshot_written=false;
        while(true) {
            if(timed_window&&!window_closed&&stamp_us()>=window_boundary){
                manager.close_release_window(window_boundary);
                for(auto& release:releases)release->stop();
                window_closed=true;
            }
            const auto totals=manager.totals();
            if(window_closed&&!snapshot_written){
                const auto snapshot=manager.window_snapshot();
                if(!snapshot.empty()){
                    Json states=Json::array();for(const auto& row:snapshot)states.push_back({{"event",row.event},
                        {"task_id",row.task_id},{"job_id",row.job_id},{"observed_us",row.monotonic_us-manager.release_epoch_us()},{"state",row.tags}});
                    write_json(output/"window_summary.json",{{"schema","formal-window-summary-v1"},{"status","DRAINING"},
                        {"duration_ms",*options.duration_ms},{"window","[0,L)"},{"closure_snapshot",states},
                        {"unfinished_hard_is_deadline_miss",false},{"timestamped_final_counts_pending",true}});
                    snapshot_written=true;
                }
            }
            const auto terminal=totals.completed+totals.failed+totals.dropped;
            failed=totals.failed>0;
            cancelled=options.cancelled && options.cancelled();
            timed_out=manager.now_us()/1000>=options.timeout_ms;
            const auto trace_state=archive->stats();
            trace_failed=trace_state.failed || trace_state.lost || (resources.archive_health && !resources.archive_health());
            data_archive_failed=resources.data_archive_health&&!resources.data_archive_health();
            if(options.first_submission_only) {
                const auto rows=manager.trace_snapshot();
                first_submission_seen=std::any_of(rows.begin(),rows.end(),[](const auto& row){return row.event=="SUBMIT";});
            }
            const bool finished=timed_window?window_closed&&terminal==totals.released:terminal==expected_jobs;
            if(finished || failed || cancelled || timed_out || trace_failed || data_archive_failed || first_submission_seen)break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        for(auto& release:releases)release->stop();
        manager.stop();
        hc_runtime_diagnostic("RUNTIME_STOP_END","");
        if(resources.finish_data_archive&&!resources.finish_data_archive())data_archive_failed=true;
        const bool compute_outputs_complete=!resources.data_output_complete||resources.data_output_complete();
        if(options.first_submission_only) {
            const bool valid=first_submission_seen&&!failed&&!timed_out&&!cancelled&&!trace_failed&&!data_archive_failed&&archive->stats().complete();
            write_json(output/"summary.json",{{"stage","first-submit"},{"stage_passed",valid},{"passed",false},
                {"released_jobs",manager.totals().released},{"completed_nodes",manager.totals().completed_nodes},
                {"first_submission_seen",first_submission_seen},{"numerical_acceptance","NOT_PERFORMED"}});
            return valid?0:1;
        }
        Json outcomes=Json::array();
        const auto totals=manager.totals();
        const auto completed_jobs=totals.completed,completed_nodes=totals.completed_nodes;
        const bool hard_miss=totals.hard_deadline_misses>0;
        uint64_t timed_nodes=0;
        uint64_t real_npu_nodes=0,real_npu_uploads=0,observed_terminal_nodes=0;
        int64_t observation_end_us=0;
        {std::ifstream events(output/"events.jsonl");std::string line;
            while(std::getline(events,line)){
                const auto row=Json::parse(line);if(row.value("schema","")!="runtime-event-v2")continue;
                observation_end_us=std::max(observation_end_us,row.value("time_us",int64_t(0)));
                const auto event=row.value("event","");
                if(event=="NODE_COMPLETE"||event=="FAIL")++observed_terminal_nodes;
                if(event!="NODE_COMPLETE")continue;
                const auto tags=row.value("tags",Json::object());
                if(tags.value("timing_simulated","")=="true"){++timed_nodes;continue;}
                if(!physical||resources.npu_timing||tags.value("device_type","")!="NPU")continue;
                const auto function=tags.value("function_id","");
                if(function=="330"||function=="420")++real_npu_nodes;
                if(function=="322")++real_npu_uploads;
            }
        }
        if(options.single_job||finite)for(const auto& entry:counts)for(unsigned sequence=1;sequence<=entry.second;++sequence) {
            const auto identity=tasks.at(entry.first)->task_id+"_job"+std::to_string(sequence);
            const auto outcome=manager.get_job_outcome(identity);
            if(!outcome){outcomes.push_back({{"job_id",identity},{"status","NOT_RELEASED_OR_HISTORY_RETIRED"}});continue;}
            const bool completed=outcome->state==JobState::COMPLETED;
            const bool miss=outcome->deadline_monotonic_us>0 && outcome->finish_monotonic_us>outcome->deadline_monotonic_us;
            outcomes.push_back({{"task_id",entry.first},{"job_id",identity},{"status",completed?"COMPLETED":"FAILED_OR_CANCELLED"},
                {"completed_nodes",outcome->completed_nodes},{"total_nodes",outcome->total_nodes},
                {"release_us",outcome->release_monotonic_us-manager.release_epoch_us()},
                {"finish_us",outcome->finish_monotonic_us-manager.release_epoch_us()},
                {"actual_last_backend_end_us",outcome->actual_last_backend_end_us-manager.release_epoch_us()}, {"deadline_miss",miss}});
        }
        const auto usage=manager.usage_after_stop();
        Json streams=Json::object();
        for (const auto& stream : manager.soft_statistics()) {
            const auto& statistics=stream.second;
            streams[stream.first]={{"requested",statistics.requested},{"admitted",statistics.admitted},
                {"rejected_full",statistics.rejected_full},{"completed",statistics.completed},{"failed",statistics.failed},
                {"active",statistics.active},{"peak_active",statistics.peak_active},
                {"response_total_us",statistics.response_total_us},{"response_max_us",statistics.response_max_us}};
        }
        const bool all_terminal=totals.completed+totals.failed+totals.dropped==expected_jobs;
        const bool target_met=(options.single_job||finite)?(completed_jobs==expected_jobs && completed_nodes==expected_nodes):all_terminal;
        const bool resources_settled=!usage.live_jobs&&!usage.live_requests&&!usage.live_hard_predictions;
        const bool execution_completed=target_met&&!failed&&!timed_out&&!cancelled&&!trace_failed&&!data_archive_failed&&compute_outputs_complete&&resources_settled&&archive->stats().complete();
        const bool passed=execution_completed && !hard_miss &&
            !timed_out && !cancelled && !trace_failed && archive->stats().complete();
        if(timed_window){
            Json states=Json::array();
            for(const auto& row:manager.window_snapshot())states.push_back({{"event",row.event},{"job_id",row.job_id},
                {"task_id",row.task_id},{"observed_us",row.monotonic_us-manager.release_epoch_us()},{"state",row.tags}});
            uint64_t released_inside=0,completed_inside=0,dropped_inside=0,failed_inside=0;
            Json streams_in_window=Json::object();
            std::ifstream trace(output/"events.jsonl");std::string line;
            while(std::getline(trace,line)){
                const auto row=Json::parse(line);const auto kind=row.value("event","");
                const auto kind_time=kind=="JOB_COMPLETE"?row.value("finish_monotonic_us",int64_t(0)):row.value("monotonic_us",int64_t(0));
                if(row.value("schema","")!="runtime-event-v2"||kind_time>=window_boundary)continue;
                if(kind!="RELEASE_TIMING"&&kind!="JOB_COMPLETE"&&kind!="JOB_DROPPED"&&kind!="JOB_FAIL")continue;
                const auto task=row.value("task_id","");
                if(!streams_in_window.contains(task))streams_in_window[task]=Json::object();
                if(kind=="RELEASE_TIMING"){++released_inside;streams_in_window[task]["requested"]=streams_in_window[task].value("requested",0)+1;}
                if(kind=="JOB_COMPLETE"){
                    ++completed_inside;auto& stream=streams_in_window[task];stream["completed"]=stream.value("completed",0)+1;
                    const auto response=kind_time-row.value("start_monotonic_us",kind_time);
                    stream["response_total_us"]=stream.value("response_total_us",int64_t(0))+response;
                    stream["response_max_us"]=std::max(stream.value("response_max_us",int64_t(0)),response);
                }
                dropped_inside+=kind=="JOB_DROPPED";failed_inside+=kind=="JOB_FAIL";
            }
            for(auto& entry:streams_in_window.items()){
                auto& stream=entry.value();const auto done=stream.value("completed",0),requested=stream.value("requested",0);
                stream["throughput_jobs_per_second"]=window_closed?Json(double(done)*1000/ *options.duration_ms):Json(nullptr);
                stream["observation_throughput_jobs_per_second"]=observation_end_us>0?Json(double(done)*1000000/observation_end_us):Json(nullptr);
                stream["completion_rate"]=requested?Json(double(done)/requested):Json(nullptr);
                stream["response_mean_us"]=done?Json(double(stream.value("response_total_us",int64_t(0)))/done):Json(nullptr);
            }
            write_json(output/"window_summary.json",{{"schema","formal-window-summary-v1"},{"duration_ms",*options.duration_ms},
                {"window_closed",window_closed},{"actual_observation_us",observation_end_us},
                {"statistics_scope",window_closed?"CLOSED_FORMAL_WINDOW":"EARLY_TERMINATED_PARTIAL_OBSERVATION"},
                {"window","[0,L)"},{"expected_releases",expected_jobs},{"actual_enqueued_inside",released_inside},
                {"completed_inside",completed_inside},{"dropped_inside",dropped_inside},{"failed_inside",failed_inside},
                {"unfinished_inside",released_inside-completed_inside-dropped_inside-failed_inside},
                {"task_streams",streams_in_window},{"closure_snapshot",states},
                {"snapshot_scope","state observed on control thread; timestamped counts reconstructed from archived events"},
                {"unfinished_hard_is_deadline_miss",false},{"periodic_deadline_certified",false}});
            write_json(output/"drain_summary.json",{{"schema","formal-drain-summary-v1"},
                {"window_closed",window_closed},{"start_us",window_closed?Json(*options.duration_ms*1000):Json(nullptr)},
                {"end_us",manager.now_us()},{"completed_after_window",totals.completed-completed_inside},
                {"expected_releases",expected_jobs},{"actual_released",totals.released},
                {"unreleased",expected_jobs-totals.released},{"resources_settled",resources_settled},
                {"timed_out",timed_out},{"cancelled",cancelled},{"trace_complete",archive->stats().complete()}});
        }
        write_json(output/"summary.json",{{"schema","formal-experiment-summary-v1"},{"execution_scope",execution_scope},
            {"npu_mode",resources.npu_timing?"timer":"real"},{"npu_hardware_inference",real_npu_nodes>0},
            {"real_npu_backend_selected",!resources.npu_timing&&physical},
            {"timed_npu_completed_nodes",timed_nodes},{"real_npu_completed_nodes",real_npu_nodes},
            {"real_npu_input_uploads_completed",real_npu_uploads},
            {"npu_completion_scope",resources.npu_timing?"MONOTONIC_TIMER_AND_VERIFIED_REFERENCE_OUTPUT_NOT_INFERENCE":"DEVICE_API"},
            {"device_mode",resources.rp_phase_handoff?"rp-phased":resources.fft_npu_window?"fft-npu-window":"serial"},
            {"physical_compute_overlap_verified",false},{"functional_completion_only",true},
            {"passed",passed},{"completed_jobs",completed_jobs},{"completed_nodes",completed_nodes},{"expected_nodes",expected_nodes},
            {"expected_jobs",expected_jobs},{"finite_functional_validation",finite!=nullptr},
            {"finite_release_plan_sha256",finite?finite->source_sha256:""},{"periodic_deadline_certified",false},
            {"functional_execution_completed",execution_completed},{"resources_settled",resources_settled},
            {"trace_healthy",!trace_failed&&archive->stats().complete()},
            {"data_archive_healthy",!data_archive_failed},{"compute_outputs_complete",compute_outputs_complete},
            {"task_failed",totals.failed>0},{"window_closed",window_closed},{"actual_observation_us",observation_end_us},
            {"unreleased_jobs",expected_jobs-totals.released},{"uncompleted_nodes",expected_nodes-completed_nodes},
            {"unexecuted_nodes",expected_nodes-observed_terminal_nodes},
            {"hard_deadline_validation",hard_miss?"MISS_OBSERVED":passed?"COMPLETED_WORKLOAD_NO_MISS_OBSERVED_NOT_A_PROOF":"INCOMPLETE_EXPERIMENT_NOT_VALIDATED"},
            {"failed_jobs",totals.failed},{"hard_deadline_misses",totals.hard_deadline_misses},
            {"released_jobs",totals.released},{"dropped_jobs",totals.dropped},
            {"timed_out",timed_out},{"cancelled",cancelled},{"trace_failed",trace_failed},{"hard_deadline_miss",hard_miss},{"jobs",outcomes},
            {"peak_active_jobs",usage.peak_active_jobs},{"live_jobs",usage.live_jobs},{"live_requests",usage.live_requests},
            {"live_hard_predictions",usage.live_hard_predictions},{"numerical_acceptance","NOT_PERFORMED"},
            {"soft_streams",streams},{"certified_path_credit_ticks_sum_not_global",scheduler->certified_total()}});
        std::cout<<"FORMAL_EXPERIMENT jobs="<<completed_jobs<<" nodes="<<completed_nodes<<" passed="<<passed
                 <<" scope="<<execution_scope<<'\n';
        return passed?0:1;
    } catch(...) {
        hc_runtime_diagnostic("EXPERIMENT_EXCEPTION_CLEANUP_BEGIN","exception not yet rethrown; waiting for accepted work may block");
        try { throw; }
        catch(const std::exception& error) {
            std::fprintf(stderr,"EXPERIMENT_EXCEPTION_BEFORE_CLEANUP %s\n",error.what());
            std::fflush(stderr);
            hc_runtime_diagnostic("EXPERIMENT_EXCEPTION_REASON",error.what());
        } catch(...) {
            hc_runtime_diagnostic("EXPERIMENT_EXCEPTION_REASON","non-standard exception");
        }
        for(auto& release:releases)release->stop();
        manager.stop();
        for(const auto& backend:resources.backends)try{backend.second->shutdown();}catch(...){}
        if(archive)archive->close();
        throw;
    }
}
