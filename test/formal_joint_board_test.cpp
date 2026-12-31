#include "applications/formal_pilot.h"
#include "applications/csa.h"
#include "applications/eo.h"
#include "backend/fpga_backend.h"
#include "backend/npu_backend.h"
#include "backend/npu_timing_backend.h"
#include "device/eo_device_driver.h"
#include "runtime/cpu_worker.h"
#include "runtime/experiment.h"
#include "icraft-xir/utils/json.hpp"
#include <algorithm>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>
#include <future>
#include <csignal>
#include <set>
#include <mutex>
#include <cerrno>

extern "C" int sha256_fd(int,char[65]);
namespace {
using Json=nlohmann::json;
struct Options {
    std::filesystem::path root{"."},configuration{"config/runtime/formal_single_job.json"},hardware,scenario,release_plan,functional_profile;
    std::string sar_mode{"ReferenceReplay"},output{"runs/formal-single-job"};
    std::string eo_mode{"Normal"};
    std::string npu_mode{"real"};
    bool run{false},inspect{false},single{true},single_requested{false},periodic{false},verify_assets{false};
    bool timeout_requested{false};
    bool duration_requested{false},functional_window{false};
    bool acknowledge_resource_model_gap{false};
    unsigned sar_output_slots{4};
    bool experimental_npu_dpr{false},acknowledge_unverified_dpr{false};
    std::string firmware_root{"/lib/firmware"};
    std::string firmware_mode{"external"};
    std::string timing_mode{"ACTUAL_FEEDBACK"};
    std::string diagnostic_stage{"full"};
    std::string reference_storage{"file"};
    std::string lease_mode{"durable"};
    std::string device_mode{"serial"};
    bool acknowledge_compute_window{false};
    bool configuration_reuse{true};
    bool reuse_requested{false};
    bool require_handoff{false};
    unsigned soft_queue_capacity{3};
    int64_t timeout_ms{300000},window_ms{900001};
};
Options parse(int argc,char** argv) {
    Options result;
    for(int index=1;index<argc;++index) {
        const std::string option=argv[index];
        if(option=="--run")result.run=true;
        else if(option=="--inspect-only")result.inspect=true;
        else if(option=="--single-job"){result.single=true;result.single_requested=true;}
        else if(option=="--periodic"){result.periodic=true;result.single=false;}
        else if(option=="--functional-window")result.functional_window=true;
        else if(option=="--acknowledge-resource-model-gap")result.acknowledge_resource_model_gap=true;
        else if(option=="--verify-assets")result.verify_assets=true;
        else if(option=="--require-rp-handoff")result.require_handoff=true;
        else if(option=="--no-rm-reuse"){result.configuration_reuse=false;result.reuse_requested=true;}
        else if(option=="--rm-reuse"){result.configuration_reuse=true;result.reuse_requested=true;}
        else if(option=="--experimental-npu-dpr")result.experimental_npu_dpr=true;
        else if(option=="--acknowledge-unverified-dpr")result.acknowledge_unverified_dpr=true;
        else if(option=="--acknowledge-unverified-compute-window")result.acknowledge_compute_window=true;
        else if(option=="--confirm-current-boot"){}
        else {
            if(++index>=argc)throw std::invalid_argument("missing argument for "+option);
            const std::string value=argv[index];
            if(option=="--root")result.root=value;
            else if(option=="--configuration")result.configuration=value;
            else if(option=="--phase-scenario")result.scenario=value;
            else if(option=="--release-plan")result.release_plan=value;
            else if(option=="--functional-profile")result.functional_profile=value;
            else if(option=="--hardware-manifest")result.hardware=value;
            else if(option=="--sar-mode")result.sar_mode=value;
            else if(option=="--eo-mode")result.eo_mode=value;
            else if(option=="--npu-mode")result.npu_mode=value;
            else if(option=="--output")result.output=value;
            else if(option=="--firmware-root")result.firmware_root=value;
            else if(option=="--firmware-mode")result.firmware_mode=value;
            else if(option=="--timing-mode")result.timing_mode=value;
            else if(option=="--diagnostic-stage")result.diagnostic_stage=value;
            else if(option=="--sar-reference-storage")result.reference_storage=value;
            else if(option=="--lease-mode")result.lease_mode=value;
            else if(option=="--device-mode")result.device_mode=value;
            else if(option=="--soft-queue-capacity") {
                size_t consumed=0;const auto capacity=std::stoul(value,&consumed);
                if(consumed!=value.size() || !capacity || capacity>3)throw std::invalid_argument("Soft capacity must be 1..3 within frozen capacity");
                result.soft_queue_capacity=static_cast<unsigned>(capacity);
            }
            else if(option=="--sar-output-slots"){
                size_t consumed=0;const auto number=std::stoul(value,&consumed);
                if(consumed!=value.size()||number<3||number>16)throw std::invalid_argument("SAR output slots must be 3..16");
                result.sar_output_slots=static_cast<unsigned>(number);
            }
            else if(option=="--timeout-ms"||option=="--window-ms"||option=="--duration-ms") {
                size_t consumed=0;const auto number=std::stoll(value,&consumed);
                if(consumed!=value.size()||number<=0)throw std::invalid_argument("positive integer milliseconds required");
                if(option=="--timeout-ms"){result.timeout_ms=number;result.timeout_requested=true;}else result.window_ms=number;
                if(option=="--duration-ms"){result.duration_requested=true;result.periodic=true;result.single=false;}
            }else throw std::invalid_argument("unknown argument "+option);
        }
    }
    if(result.run&&result.inspect)throw std::invalid_argument("--run and --inspect-only are exclusive");
    if(result.npu_mode!="real"&&result.npu_mode!="timer")throw std::invalid_argument("npu-mode must be real or timer");
    if(result.npu_mode=="timer"&&result.device_mode!="serial")throw std::invalid_argument("timer mode is not a physical FFT/NPU compute-window experiment");
    if(result.diagnostic_stage!="initialize"&&result.diagnostic_stage!="first-submit"&&result.diagnostic_stage!="full")
        throw std::invalid_argument("diagnostic-stage must be initialize, first-submit or full");
    if(result.reference_storage!="file"&&result.reference_storage!="sealed-memory"&&result.reference_storage!="hybrid-bounded")
        throw std::invalid_argument("sar-reference-storage must be file or sealed-memory");
    if(result.device_mode!="serial"&&result.device_mode!="fft-npu-window"&&result.device_mode!="rp-phased")throw std::invalid_argument("device mode must be serial, rp-phased or fft-npu-window");
    if(!result.release_plan.empty()){
        if(result.single_requested||result.periodic||!result.scenario.empty())throw std::invalid_argument("finite release plan cannot be combined with single-job, periodic or directed phases");
        result.single=false;
        if(!result.timeout_requested)result.timeout_ms=600000;
        if(result.device_mode!="rp-phased"||result.npu_mode!="real"||result.timing_mode!="ACTUAL_FEEDBACK")
            throw std::invalid_argument("finite multi-Job validation requires rp-phased, real NPU and ACTUAL_FEEDBACK");
    }
    if(result.run&&result.device_mode=="fft-npu-window"&&!result.acknowledge_compute_window)throw std::invalid_argument("compute window requires --acknowledge-unverified-compute-window");
    if(result.device_mode=="fft-npu-window"&&(!result.experimental_npu_dpr||!result.acknowledge_unverified_dpr))throw std::invalid_argument("FFT/NPU window requires explicit experimental authorization");
    if(result.experimental_npu_dpr!=result.acknowledge_unverified_dpr)
        throw std::invalid_argument("experimental NPU/DPR requires both --experimental-npu-dpr and --acknowledge-unverified-dpr");
    if(result.single_requested&&result.periodic)throw std::invalid_argument("--single-job and --periodic are exclusive");
    if(result.functional_window&&!result.duration_requested)throw std::invalid_argument("functional-window requires explicit duration");
    if(result.duration_requested&&!result.scenario.empty())throw std::invalid_argument("duration and directed phase scenario are exclusive");
    if(result.sar_mode!="Normal"&&result.sar_mode!="ReferenceReplay")throw std::invalid_argument("unknown SAR input mode");
    if(result.eo_mode!="Normal"&&result.eo_mode!="ReferenceReplay")throw std::invalid_argument("unknown EO input mode");
    if(result.eo_mode=="ReferenceReplay"&&result.timing_mode!="ACTUAL_FEEDBACK")throw std::invalid_argument("EO reference dependencies require ACTUAL_FEEDBACK physical-tail accounting");
    if(result.timing_mode!="ACTUAL_FEEDBACK"&&result.timing_mode!="CONSERVATIVE_COMPATIBLE")throw std::invalid_argument("unknown timing mode");
    if(result.timing_mode=="CONSERVATIVE_COMPATIBLE" && !result.reuse_requested)result.configuration_reuse=false;
    if(result.configuration_reuse && result.timing_mode!="ACTUAL_FEEDBACK")throw std::invalid_argument("RM reuse requires ACTUAL_FEEDBACK residual safety checks; fixed-model baseline must retain its timing assumptions");
    if(result.firmware_mode!="external"&&result.firmware_mode!="bundled")throw std::invalid_argument("firmware-mode must be external or bundled");
    if(result.periodic&&result.timeout_ms<=result.window_ms)throw std::invalid_argument("periodic mode requires timeout longer than its release window");
    result.root=std::filesystem::canonical(result.root);return result;
}
Json read_json(const std::filesystem::path& path){std::ifstream stream(path);if(!stream)throw std::runtime_error("missing configuration "+path.string());return Json::parse(stream);}
std::filesystem::path local(const std::filesystem::path& root,const std::filesystem::path& path) {
    const auto resolved=std::filesystem::weakly_canonical(root/path);
    const auto relative=resolved.lexically_relative(root);
    if(relative.empty()||*relative.begin()=="..")throw std::invalid_argument("asset path escapes deployment root");
    return resolved;
}
Json inspect_asset(const std::filesystem::path& root,const Json& asset,bool verify) {
    const auto path=local(root,asset.at("path").get<std::string>());
    const bool exists=std::filesystem::is_regular_file(path);
    const bool size=exists&&std::filesystem::file_size(path)==asset.at("bytes").get<uint64_t>();
    bool hash=false;
    if(size&&verify){const int descriptor=open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);char value[65]{};
        if(descriptor>=0){hash=!sha256_fd(descriptor,value)&&asset.at("sha256")==value;close(descriptor);}}
    return {{"path",asset.at("path")},{"exists",exists},{"size_matches",size},{"sha256_checked",verify},{"sha256_matches",verify?Json(hash):Json(nullptr)}};
}
volatile std::sig_atomic_t stopped=0;
bool hardware_process_started=false;
void stop_requested(int){stopped=1;}
bool digest_matches(const std::filesystem::path& path,uint64_t bytes,const std::string& expected){
    if(!std::filesystem::is_regular_file(path)||std::filesystem::is_symlink(path)||std::filesystem::file_size(path)!=bytes)return false;
    const int descriptor=open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);char digest[65]{};
    if(descriptor<0)return false;const bool matched=!sha256_fd(descriptor,digest)&&expected==digest;close(descriptor);return matched;
}
std::vector<EoFirmwareBinding> firmware_bindings(const Json& inventory){
    if(inventory.at("schema")!="formal-pilot-firmware-inventory-v1")throw std::invalid_argument("wrong firmware inventory schema");
    std::vector<EoFirmwareBinding> result;std::set<std::pair<int,std::string>> seen;
    for(const auto& record:inventory.at("firmware")){
        const int resource=record.at("resource_id"),partition=record.at("rp_id"),configuration=record.at("configuration_id");
        const auto rm=record.at("rm").get<std::string>();const auto name=record.at("basename").get<std::string>();
        const auto sha=record.at("sha256").get<std::string>();const auto bytes=record.at("bytes").get<uint64_t>();
        if(resource!=10+partition||partition<0||partition>1||configuration<0||name.empty()||name=="."||name==".."||
           name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")!=std::string::npos||
           sha.size()!=64||sha.find_first_not_of("0123456789abcdef")!=std::string::npos||!bytes||!seen.emplace(partition,rm).second)
            throw std::invalid_argument("illegal firmware identity/basename");
        std::vector<int> functions;
        if(!partition&&rm=="FFT")functions={100,120,140,160,2048};
        else if(!partition&&rm=="NMS")functions={350,441};
        else if(partition&&rm=="ImageMake")functions={310,410};
        else if(rm=="Bypass")functions={9000+partition};
        else if(partition&&rm=="M2")functions={110,130,150};
        else throw std::invalid_argument("RP/RM outside the real pilot capability whitelist");
        const int expected=rm=="Bypass"?(partition?209:109):rm=="FFT"?100:rm=="NMS"?101:rm=="M2"?200:201;
        if(configuration!=expected)throw std::invalid_argument("firmware configuration identity differs from the frozen pilot binding");
        for(int function:functions)result.push_back({resource,partition,function,configuration,name,sha,rm,bytes});
    }
    for(const auto& required:std::vector<std::pair<int,std::string>>{{0,"FFT"},{0,"NMS"},{0,"Bypass"},{1,"ImageMake"},{1,"Bypass"}})
        if(!seen.count(required))throw std::invalid_argument("five matching RMs including both initial Bypass are required");
    return result;
}
void stage_firmware(const std::vector<EoFirmwareBinding>& bindings,const std::filesystem::path& source,const std::filesystem::path& destination){
    if(!std::filesystem::is_directory(destination))throw std::runtime_error("kernel firmware directory must already exist");
    std::set<std::string> staged;
    for(const auto& binding:bindings){
        if(!staged.insert(binding.basename).second)continue;
        const auto original=source/binding.basename,target=destination/binding.basename;
        if(!digest_matches(original,binding.bytes,binding.sha256))throw std::runtime_error("source firmware changed before staging");
        if(std::filesystem::exists(target)){
            if(!digest_matches(target,binding.bytes,binding.sha256))throw std::runtime_error("refusing to replace different existing firmware: "+target.string());
            continue;
        }
        std::ifstream input(original,std::ios::binary);const int descriptor=open(target.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0644);
        if(!input||descriptor<0)throw std::runtime_error("cannot stage registered firmware");
        bool success=true;char block[65536];
        while(input){input.read(block,sizeof block);std::streamsize count=input.gcount();size_t offset=0;
            while(offset<static_cast<size_t>(count)){const auto amount=write(descriptor,block+offset,count-offset);
                if(amount<0&&errno==EINTR)continue;if(amount<=0){success=false;break;}offset+=amount;}
            if(!success)break;
        }
        success=success&&input.eof()&&!fsync(descriptor);if(close(descriptor))success=false;
        if(!success||!digest_matches(target,binding.bytes,binding.sha256))throw std::runtime_error("firmware staging failed; inspect incomplete destination manually, no overwrite/retry");
    }
}
}

int main(int argc,char** argv) {
    try {
        const auto options=parse(argc,argv);
        const auto config_path=local(options.root,options.configuration);
        const auto config=read_json(config_path);
        if(config.at("schema")!="formal-pilot-single-job-v1")throw std::invalid_argument("wrong pilot configuration schema");
        auto deployment=chapter4::FrozenDeployment::load(local(options.root,
            config_path.parent_path()/config.at("deployment_package").get<std::string>()).string(),config.value("expected_manifest_sha256",std::string{}));
        const auto parent_interface_sha256=deployment.contract.source_sha256;
        if(!options.functional_profile.empty()){
            if((options.release_plan.empty()&&options.scenario.empty()&&!options.functional_window)||options.device_mode!="rp-phased")
                throw std::invalid_argument("derived profile requires independent finite plan and staged real devices");
            apply_formal_functional_profile(deployment,local(options.root,options.functional_profile).string(),
                local(options.root,config_path.parent_path()/config.at("calibration_parameters").get<std::string>()).string());
        }
        std::optional<chapter4::FiniteReleasePlan> finite;
        if(!options.release_plan.empty()) {
            finite=chapter4::FiniteReleasePlan::load(local(options.root,options.release_plan).string(),deployment);
            if(options.timeout_ms<finite->minimum_timeout_ms(deployment.contract))throw std::invalid_argument("timeout does not cover last Hard absolute deadline plus shutdown allowance");
        }
        if(options.reference_storage=="hybrid-bounded"&&!options.single&&!finite&&!options.duration_requested)
            throw std::invalid_argument("bounded SAR matrix cache is qualified only for single or finite two-Job plans");
        if(options.reference_storage=="hybrid-bounded"&&options.sar_mode!="ReferenceReplay")
            throw std::invalid_argument("bounded reference IO requires explicit ReferenceReplay; Normal is unchanged");
        Json phase_scenario=nullptr;
        if(!options.scenario.empty()){
            if(!options.single)throw std::invalid_argument("directed phases authorize only one Job per task");
            phase_scenario=read_json(local(options.root,options.scenario));
            if(phase_scenario.at("schema")!="formal-directed-phases-v1"||
               phase_scenario.at("parent_manifest_sha256")!=deployment.manifest_sha256||
               !phase_scenario.at("functional_only").get<bool>())throw std::invalid_argument("invalid directed phase lineage");
            std::map<int,chapter4::Tick> offsets;
            for(const auto& item:phase_scenario.at("offset_ms").items()){
                const auto value=item.value().get<int64_t>();
                if(value<0||value>300000||value*1000000%deployment.contract.tick_ns)
                    throw std::invalid_argument("directed phases must be bounded integral scheduling ticks");
                offsets.emplace(std::stoi(item.key()),value*1000000/deployment.contract.tick_ns);
            }
            apply_formal_pilot_phases(deployment,offsets);
            if(phase_scenario.contains("initial_rm")){
                if(options.functional_profile.empty()||options.device_mode!="rp-phased")throw std::invalid_argument("primed handoff needs derived three-RM profile");
                if(phase_scenario.at("initial_rm")!=Json{{"10","FFT"},{"11","ImageMake"}})throw std::invalid_argument("unsupported initial RM priming");
                deployment.contract.initial_rm={{10,"FFT"},{11,"ImageMake"}};
            }
        }
        if(options.require_handoff&&options.scenario.empty())throw std::invalid_argument("handoff coverage requires separate directed scenario");
        const auto topology=RuntimeCpuTopology::load(local(options.root,config_path.parent_path()/config.at("topology").get<std::string>()).string());
        PilotRmBindings bindings;
        for(const auto& binding:config.at("rm_bindings")) {
            if(!bindings.emplace(std::make_pair(binding.at("resource_id").get<int>(),binding.at("rm").get<std::string>()),
                PilotRmBinding{binding.at("rp_id").get<int>(),binding.at("configuration_id").get<int>()}).second)
                throw std::invalid_argument("duplicate RP/RM binding");
        }
        const auto tasks=build_formal_pilot_tasks(deployment,topology,bindings);
        if(options.window_ms>INT64_MAX/1000000||options.window_ms*1000000%deployment.contract.tick_ns)
            throw std::invalid_argument("window must fit integral contract ticks");
        const auto window_tick=options.window_ms*1000000/deployment.contract.tick_ns;
        const auto counts=chapter4::experiment_release_counts(deployment,options.single,window_tick,finite?&*finite:nullptr,options.functional_window);
        const auto window_timeout=options.duration_requested?chapter4::window_drain_timeout_ms(deployment,window_tick,counts):0;
        if(options.duration_requested&&options.timeout_ms<window_timeout)
            throw std::invalid_argument("timeout must cover the final Hard absolute deadline and 60s shutdown allowance");
        if(options.duration_requested&&options.reference_storage=="hybrid-bounded"){
            const auto& sar=deployment.contract.tasks.at(1);
            if(!sar.deadline||*sar.deadline<=0||options.sar_output_slots<2+(*sar.deadline-1)/sar.period+1)
                throw std::invalid_argument("SAR slots must cover deadline/period concurrency plus two archive slots; no Hard dropping fallback");
        }
        EoMapping mapping;mapping.cpu_cores=topology.compute_cores;mapping.image_resource=11;mapping.nms_resource=10;mapping.npu_resource=20;mapping.fpga_nms=true;
        mapping.formal_shared_device=true;
        mapping.rp_phase_handoff=options.device_mode=="rp-phased";
        mapping.rp_image_phases=mapping.rp_phase_handoff&&config.value("rp_image_phases",!options.functional_profile.empty());
        mapping.npu_timing=options.npu_mode=="timer";
        mapping.fft_npu_window=options.device_mode=="fft-npu-window";
        auto registry=std::make_shared<ExecutionRegistry>();
        const auto output=std::filesystem::absolute(options.output);
        auto session=std::make_shared<EoSession>((output/"device").string(),options.experimental_npu_dpr);
        if(!session->configure_npu_timing(mapping.npu_timing))throw std::runtime_error("NPU timing configuration rejected");
        if(!session->configure_fft_npu_window(mapping.fft_npu_window))throw std::runtime_error("compute-window configuration rejected");
        if(!session->configure_rp_phase_handoff(mapping.rp_phase_handoff))throw std::runtime_error("RP phase handoff configuration rejected");
        if(!session->configure_rp_image_phases(mapping.rp_image_phases))throw std::runtime_error("RP image phase configuration rejected");
        if(options.lease_mode!="durable"&&options.lease_mode!="ownership-checkpoint")throw std::invalid_argument("invalid lease mode");
        if(!session->configure_lease_checkpoints(options.lease_mode=="ownership-checkpoint"))throw std::runtime_error("lease checkpoint mode rejected");
        if(!mapping.npu_timing&&!session->configure_soft_model(local(options.root,config_path.parent_path()/config.at("soft_model_json").get<std::string>()).string(),
            local(options.root,config_path.parent_path()/config.at("soft_model_raw").get<std::string>()).string()))
            throw std::runtime_error("dual-model paths must be configured before initialization");
        if(!register_csa_cpu_functions(*registry,0,topology.compute_cores[0]) ||
           !register_csa_cpu_resource(*registry,1,topology.compute_cores[1]) || !register_csa_fpga_functions(*registry,10,mapping.rp_phase_handoff?"eo.rp:0":"eo.shared-session-dma-cdma-npu",0,100,mapping.rp_phase_handoff) ||
           !register_csa_fpga_functions(*registry,11,mapping.rp_phase_handoff?"eo.rp:1":"eo.shared-session-dma-cdma-npu",1,200,mapping.rp_phase_handoff) ||
           !register_eo_functions(*registry,mapping,session) || !register_soft_eo_cpu_functions(*registry,mapping))
            throw std::runtime_error("existing application registry construction failed");
        if(eo_sdk_available()&&!register_soft_eo_npu_function(*registry,mapping,session))
            throw std::runtime_error("Soft 352 NPU registration failed");
        if(!registry->freeze())throw std::runtime_error("registry freeze failed");
        const auto capabilities=registry->capabilities();
        Json report{{"schema","formal-joint-board-inspection-v1"},{"inspection_completed",true},{"hardware_executed",false},
            {"ready_for_run",false},{"single_job",options.single},{"sar_mode",options.sar_mode},{"timing_mode",options.timing_mode},
            {"diagnostic_stage",options.diagnostic_stage},{"sar_reference_storage",options.reference_storage},
            {"lease_mode",options.lease_mode},{"sar_matrix_cache_bound_bytes",options.reference_storage=="hybrid-bounded"?(uint64_t(options.duration_requested?options.sar_output_slots:2)+1)*33554432:0},
            {"sar_output_slots",options.duration_requested?options.sar_output_slots:2},
            {"duration_ms",options.duration_requested?Json(options.window_ms):Json(nullptr)},
            {"functional_window",options.functional_window},{"window_scope","HALF_OPEN_RELEASE_THEN_SAFE_DRAIN_NOT_PERIODIC_RTA_CERTIFICATION"},
            {"minimum_window_timeout_ms",window_timeout},
            {"sar_archive_scratch_bytes",options.reference_storage=="hybrid-bounded"?1048576:0},
            {"reference_storage_timing_review_required",true},{"parameter_freeze_complete",false},
            {"calibration_budget_match_scope","PARAMETER_IDENTITY_ONLY_NOT_RUNTIME_WCET_OR_RTA_CERTIFICATION"},
            {"configuration_reuse",options.configuration_reuse},{"soft_queue_capacity",options.soft_queue_capacity},
            {"device_mode",options.device_mode},{"compute_window_hardware_validated",false},
            {"timeout_ms",options.timeout_ms},{"release_horizon_ms",options.window_ms},{"output_directory",options.output},
            {"frozen_periods_changed",false},{"future_reservation_rules_changed",false},{"initial_bypass_confirmed",false},
            {"control_core",topology.control_core},{"compute_cores",topology.compute_cores},{"housekeeping_core",topology.housekeeping_core},
            {"backend_blockers",config.at("execution_blockers")},{"sdk_linked",eo_sdk_available()}};
        report["dpr_admission_policy"]=options.experimental_npu_dpr?"EXPERIMENTAL_UNVERIFIED_NPU_DPR":"CONSERVATIVE";
        const int executable=open("/proc/self/exe",O_RDONLY|O_CLOEXEC);char executable_hash[65]{};
        if(executable<0)throw std::runtime_error("cannot identify running executable");
        const int hashed=sha256_fd(executable,executable_hash);close(executable);
        if(hashed)throw std::runtime_error("running executable SHA unavailable");
        report["executable_sha256"]=executable_hash;
        report["npu_mode"]=options.npu_mode;
        report["MODEL_EXPERIMENT_READY"]=deployment.contract.frozen_wait_window_feedback;
        report["DEPLOYMENT_APPROVED"]=false;
        report["resource_model_gap_acknowledged"]=options.acknowledge_resource_model_gap;
        report["scheduler_implementation"]="chapter4::FormalScheduler";
        report["feedback_semantics"]=deployment.contract.frozen_wait_window_feedback?
            "FROZEN_WAIT_WINDOW_PLUS_PRIORITY_RESIDUAL_GUARD_WITH_CONSERVATIVE_DEVICE_PROGRESS":"LEGACY_ACTUAL_FEEDBACK_ENVELOPE";
        report["npu_hardware_inference"]=!mapping.npu_timing;
        report["npu_sdk_sessions_created"]=mapping.npu_timing?Json(0):Json(nullptr);
        report["npu_timing_parameters"]=Json::array();
        for(const auto& task:deployment.contract.tasks)for(const auto& node:task.second.nodes)if(node.second.type==NodeType::NPU)
            report["npu_timing_parameters"].push_back({{"task_id",task.first},{"node_id",node.first},
                {"duration_us",node.second.execution*(deployment.contract.tick_ns/1000)},
                {"source","FROZEN_NODE_RESERVED_EXECUTION_NO_EXTRA_MARGIN"},{"physical_dma",false},{"rec",false}});
        report["deployment"]={{"release",deployment.release},{"release_commit",deployment.release_commit},{"mapping_id",deployment.mapping_id},
            {"manifest_sha256",deployment.manifest_sha256},{"runtime_interface_sha256",parent_interface_sha256}};
        report["directed_phase_scenario"]=phase_scenario;
        report["require_rp_handoff"]=options.require_handoff;
        report["frozen_offsets_changed_in_memory_only"]=!options.scenario.empty();
        report["directed_scenario_rta_certified"]=false;
        report["single_job_only_contract"]=deployment.single_job_only;
        report["functional_profile_sha256"]=deployment.functional_profile_sha256;
        report["parent_mapping_id"]=deployment.parent_mapping_id;
        report["old_rta_and_initial_slack_inherited"]=deployment.functional_profile_sha256.empty()&&!deployment.contract.frozen_wait_window_feedback;
        report["rta_source_manifest_sha256"]=deployment.manifest_sha256;
        report["initial_slack_policy"]=deployment.functional_profile_sha256.empty()?"FROZEN_PARENT":"ZERO_WITH_EXISTING_ACTUAL_FEEDBACK_CERTIFICATION";
        report["soft352_writer_phases_enabled"]=mapping.rp_image_phases;
        report["local_dpr_concurrent_runtime_qualified"]=false;
        report["finite_functional_validation"]=finite.has_value();
        report["periodic_deadline_certified"]=false;
        report["finite_release_plan_sha256"]=finite?finite->source_sha256:"";
        if(finite){report["last_planned_release_ms"]=finite->last_release(deployment.contract)*deployment.contract.tick_ns/1000000;
            report["last_hard_absolute_deadline_ms"]=finite->last_hard_deadline(deployment.contract)*deployment.contract.tick_ns/1000000;
            report["release_horizon_ms"]=(finite->last_release(deployment.contract)+1)*deployment.contract.tick_ns/1000000;
            report["minimum_timeout_ms"]=finite->minimum_timeout_ms(deployment.contract);}
        report["serial_deadline_certified"]=deployment.serial_deadline_certified;
        report["parallel_model_rta_is_not_serial_deadline_proof"]=true;
        report["dpr_safety_certified"]=false;
        report["dpr_experimental_authorization"]=options.acknowledge_unverified_dpr;
        report["real_entrypoint_wired"]=true;
        report["planned_physical_device_sessions"]=1;
        report["device_serialization"]=mapping.rp_phase_handoff?"RP_OWNERSHIP_RETAINED_NMS_IMAGE_PARK_OR_COMPLETED_FFT_FRAME_HANDOFF_NPU_M2_CONFIG_EXCLUSIVE":
            mapping.fft_npu_window?"EXPERIMENTAL_FFT_ONLY_NPU_COMPUTE_PHASE_SHARED_ARENA_LEASE":"ENGINEERING_SHARED_DMA_CDMA_ROUTER_WORKER_NOT_A_HARDWARE_PARALLELISM_CLAIM";
        report["rp_phase_handoff_integrated"]=mapping.rp_phase_handoff;
        report["rp_phase_runtime_board_validated"]=false;
        report["cpu_preemption_scope"]="ACTUAL_SAFEPOINTS_OPAQUE_CODEC_RESIZE_SORT_SPANS_NOT_WCET_CERTIFIED";
        bool all_bindings=true;
        Json application_mapping_errors=Json::array();
        unsigned total=0;
        for(const auto& task:tasks) {
            for(const auto& error:eo_cpu_mapping_errors(*task.second))application_mapping_errors.push_back(task.second->task_id+": "+error);
            total+=static_cast<unsigned>(task.second->nodes.size())*counts.at(task.first);
            Json nodes=Json::array();
            for(const auto& node:task.second->nodes) {
                const auto implementation=registry->implementation(node.function_id,node.node_type);
                const auto matched=std::any_of(capabilities.begin(),capabilities.end(),[&](const auto& capability){
                    const auto type=capability.kind==ResourceKind::CPU?NodeType::CPU:capability.kind==ResourceKind::STATIC_NPU?NodeType::NPU:NodeType::FPGA;
                    return type==node.node_type&&capability.resource_id==node.assigned_resource_id&&capability.function_id==node.function_id&&
                        (type!=NodeType::CPU||capability.cpu_core==node.assigned_cpu_core)&&
                        capability.rp_id==node.assigned_region_id&&capability.configuration_id==node.configuration_id;
                });
                const ExecutionTarget target{node.node_type,node.assigned_resource_id,node.assigned_cpu_core,node.assigned_region_id,node.function_id,node.configuration_id};
                if(!implementation||!matched||(node.node_type==NodeType::CPU&&
                   (!implementation->cooperative_cpu||!registry->is_private_cpu_domain(target))))all_bindings=false;
                nodes.push_back({{"node_id",node.node_id},{"function_id",node.function_id},{"resource_id",node.assigned_resource_id},
                    {"rp_id",node.assigned_region_id},{"configuration_id",node.configuration_id},{"implementation_present",bool(implementation)},
                    {"capability_matches",matched},{"cooperative_private_cpu",node.node_type==NodeType::CPU&&implementation&&implementation->cooperative_cpu&&registry->is_private_cpu_domain(target)}});
            }
            report["tasks"].push_back({{"task_id",task.first},{"name",task.second->task_id},{"release_count",counts.at(task.first)},
                {"nodes",task.second->nodes.size()},{"edges",task.second->edges.size()},{"period_us",task.second->period_us},
                {"offset_us",task.second->offset_us},{"bindings",nodes}});
        }
        report["scheduled_computation_nodes"]=total;
        report["application_mapping_errors"]=application_mapping_errors;
        report["application_mapping_executable"]=application_mapping_errors.empty()&&all_bindings;
        report["hard_eo_cpu_context_policy"]="NODE_AFFINITY_WITH_RELEASE_ACQUIRE_JOB_HANDOFF_NONBLOCKING_REENTRY_REJECTION";
        const auto switch_evidence_path=local(options.root,config_path.parent_path()/config.at("npu_switch_evidence").get<std::string>());
        char evidence_sha[65]{};
        const int evidence_fd=open(switch_evidence_path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
        const bool evidence_verified=evidence_fd>=0 && !sha256_fd(evidence_fd,evidence_sha) &&
            std::string(evidence_sha)=="a1a35a18bfbf38e9c3fa3c7f61722947d9a8d60e662536c4d7f1b942c9b67f0b";
        if(evidence_fd>=0)close(evidence_fd);
        if(!evidence_verified)throw std::runtime_error("pinned dual-model evidence SHA256 mismatch");
        const auto switch_evidence=read_json(switch_evidence_path);
        report["npu_switch_qualification"]={{"status",switch_evidence.at("status")},
            {"BOOT_sha256",switch_evidence.at("BOOT_sha256")},{"evidence_sha256",evidence_sha},
            {"DPR_count",switch_evidence.at("DPR_count")},{"Native_global_drain",switch_evidence.at("Native_global_drain")},
            {"physical_free_allowed",switch_evidence.at("physical_free_allowed")},
            {"runtime_adapter_ported",true},{"runtime_adapter_compiled",eo_sdk_available()},
            {"post_session_DPR_qualified",false},{"session_DPR_status","UNDER_USER_VALIDATION"}};
        const auto catalog=read_json(local(options.root,config_path.parent_path()/config.at("asset_manifest").get<std::string>()));
        const bool verify=options.verify_assets || options.run;
        bool assets_valid=true;
        for(const auto& group:config.at("asset_groups")) {
            if(group=="sar-reference"&&options.sar_mode=="Normal")continue;
            for(const auto& asset:catalog.at("groups").at(group.get<std::string>()).at("files")){
                auto checked=inspect_asset(options.root,asset,verify);
                if(!checked.at("exists").get<bool>()||!checked.at("size_matches").get<bool>()||
                   (verify&&!checked.at("sha256_matches").get<bool>()))assets_valid=false;
                report["assets"].push_back(std::move(checked));
            }
        }
        Json manager=Json::object();
        for(const auto* name:{"flags","firmware","state"}) {
            const std::filesystem::path path=std::filesystem::path("/sys/class/fpga_manager/fpga0")/name;
            manager[name]={{"exists",std::filesystem::exists(path)},{"readable",access(path.c_str(),R_OK)==0},{"writable",access(path.c_str(),W_OK)==0}};
            if(std::string(name)=="state"&&access(path.c_str(),R_OK)==0){std::ifstream stream(path);std::string state;std::getline(stream,state);manager[name]["value"]=state;}
        }
        report["fpga_manager"]=manager;
        std::vector<std::string> errors;
        std::shared_ptr<EoReferenceData> eo_references;
        report["eo_mode"]=options.eo_mode;
        if(options.eo_mode=="ReferenceReplay"||mapping.npu_timing){
            try{eo_references=EoReferenceData::load(options.root.string(),local(options.root,"config/applications/eo_reference.json").string());
                const auto definitions=read_json(local(options.root,"config/applications/eo_reference.json"));
                for(const auto& entry:std::vector<std::pair<std::string,std::string>>{{"soft_model_json","soft_model"},{"soft_model_raw","soft_weights"}}){
                    const auto& asset=definitions.at("assets").at(entry.second);
                    if(!digest_matches(local(options.root,config_path.parent_path()/config.at(entry.first).get<std::string>()),asset.at("bytes"),asset.at("sha256")))
                        throw std::runtime_error("active Soft model differs from EO reference model");
                }
                report["eo_reference_manifest_sha256"]=eo_references->manifest_sha256;report["eo_reference_assets_verified"]=true;}
            catch(const std::exception& error){report["eo_reference_assets_verified"]=false;errors.push_back(error.what());}
        }
        std::ifstream boot_stream("/proc/sys/kernel/random/boot_id");std::string boot_id;std::getline(boot_stream,boot_id);
        if(boot_id.size()!=36||boot_id.find_first_not_of("0123456789abcdef-")!=std::string::npos)
            errors.push_back("current boot identity unavailable; cannot check W3 admission lease");
        else {
            const auto state=local(options.root,std::filesystem::path("data/eo/w3-state")/boot_id);
            const bool lease=std::filesystem::exists(state/"lease.json");
            const bool recovery=std::filesystem::exists(state/"recovery-required.json");
            report["w3_current_boot_admission"]={{"boot_id",boot_id},{"state_directory",state.string()},
                {"lease_present",lease},{"recovery_required",recovery},{"read_only_check",true}};
            if(lease||recovery)errors.push_back("W3 current-boot lease/recovery record retained; full cold recovery required, no retry/deletion");
        }
        if(deployment.contract.frozen_wait_window_feedback&&config.value("frozen_selected_budgets",false)){
            report["calibration_budget_match"]=true;
            report["calibration_budget_match_scope"]="SHA_PINNED_SELECTED_EXECUTION_BUDGET_AND_RTA_PATHS_NOT_OLD_R4_PARAMETERS";
        }else if(config.contains("calibration_parameters")){
            try{chapter4::validate_reserved_demands(deployment.contract,local(options.root,config_path.parent_path()/config.at("calibration_parameters").get<std::string>()).string(),
                {{0,"hard_eo"},{1,"hard_sar"},{2,"soft_eo"},{3,"soft_eo"}});report["calibration_budget_match"]=true;}
            catch(const std::exception& error){report["calibration_budget_match"]=false;errors.push_back(std::string("NEW_FREEZE_REQUIRED: ")+error.what());}
        }else{report["calibration_budget_match"]=false;errors.push_back("NEW_FREEZE_REQUIRED: calibration_parameters must be bound to a reviewed frozen deployment");}
        if(config.value("requires_resource_model_ack",false)&&!options.acknowledge_resource_model_gap)
            errors.push_back("DEPLOYMENT_APPROVED=false: explicit --acknowledge-resource-model-gap required for the bounded research experiment, not a Hard guarantee");
        if(deployment.contract.frozen_wait_window_feedback&&(!options.duration_requested||options.functional_window||
            !options.functional_profile.empty()||options.npu_mode!="real"||options.device_mode!="rp-phased"||options.timing_mode!="ACTUAL_FEEDBACK"))
            errors.push_back("frozen QHA93608 experiment requires duration, real NPU, staged RP and ACTUAL_FEEDBACK without functional overrides");
        if(!eo_sdk_available())errors.push_back("AArch64 real EO/SDK adapter not compiled");
        if(!all_bindings)errors.push_back("one or more real function/resource/CPU safe-point bindings missing");
        if(!application_mapping_errors.empty())errors.push_back("application context conflicts with DAG mapping; see application_mapping_errors");
        if(!assets_valid)errors.push_back("missing or mismatched local model/input/reference/SDK asset package");
        if(!mapping.npu_timing&&!options.experimental_npu_dpr)errors.push_back("explicit --experimental-npu-dpr --acknowledge-unverified-dpr required for this Session-resident DPR experiment");
        report["boot_file_checked"]=false;
        report["device_worker_architecture"]={{"workers",{"CONFIG","RP0","RP1","NPU"}},
            {"target_cpu",topology.device_core},{"physical_session_count",1},
            {"global_W3_engineering_lock_retained",!mapping.fft_npu_window},{"physical_parallelism_verified",false},
            {"whole_arena_ownership_retained",true},{"config_during_compute_window",false}};
        if(mapping.npu_timing){
            report["device_worker_architecture"]["workers"]={"CONFIG","RP0","RP1","NPU_TIMER"};
            report["dpr_admission_policy"]="REAL_FPGA_ONLY_NO_RESIDENT_NPU_SESSION";
            report["device_serialization"]="REAL_FPGA_SHARED_DOMAIN_RETAINED_LOGICAL_NPU_TIMER_INDEPENDENT";
        }
        report["resource_capabilities"]=Json::array();
        for(const auto& capability:registry->capabilities())report["resource_capabilities"].push_back({
            {"function_id",capability.function_id},{"resource_id",capability.resource_id},
            {"cpu_core",capability.cpu_core},{"rp_id",capability.rp_id},{"configuration_id",capability.configuration_id},
            {"serialization_domain",capability.serialization_domain}});
        report["firmware_mode"]=options.firmware_mode;
        report["firmware_copy_required"]=options.firmware_mode=="bundled";
        report["flags_written"]=false;
        report["initial_configuration_basis"]="USER_CONFIRMED_TRY9_FFT_PLUS_IMAGEMake_NOT_INDEPENDENT_LIVE_ID";
        if(manager["flags"]["readable"].get<bool>()){
            std::ifstream stream("/sys/class/fpga_manager/fpga0/flags");std::string flags;stream>>flags;manager["flags"]["value"]=flags;
        }
        const auto flags=manager["flags"].value("value",std::string{});
        if(!manager["flags"]["readable"].get<bool>()||(flags!="1"&&flags!="0x1"&&flags!="00000001")||
           !manager["firmware"]["writable"].get<bool>()||!manager["state"]["readable"].get<bool>()||manager["state"].value("value",std::string{})!="operating")
            errors.push_back("FPGA Manager flags must already be 1; firmware write permission and operating state required; flags are never written");
        report["fpga_manager"]=manager;
        if(access("/dev/mem",R_OK|W_OK)||access("/dev/udmabuf0",R_OK|W_OK))errors.push_back("real /dev/mem or /dev/udmabuf0 unavailable");
        const auto firmware_relative=std::filesystem::weakly_canonical(options.firmware_root).lexically_relative(std::filesystem::weakly_canonical("/lib/firmware"));
        if(!std::filesystem::is_directory(options.firmware_root)||firmware_relative.empty()||*firmware_relative.begin()=="..")
            errors.push_back("firmware-root must be an existing directory inside the kernel /lib/firmware root");
        const auto available=available_cpu_cores();
        for(int core:{topology.compute_cores[0],topology.compute_cores[1],topology.control_core,topology.housekeeping_core})
            if(std::find(available.begin(),available.end(),core)==available.end())errors.push_back("frozen physical CPU unavailable: "+std::to_string(core));
        Json inventory;std::vector<EoFirmwareBinding> firmware;std::filesystem::path firmware_source;
        if(!options.hardware.empty()){
            inventory=read_json(local(options.root,options.hardware));firmware=firmware_bindings(inventory);
            report["selected_hardware_inventory"]=inventory;
            if(!inventory.value("selection_confirmed",false))errors.push_back("hardware manifest is reference-only, not a selected matching release");
            firmware_source=options.firmware_mode=="external"?std::filesystem::path(options.firmware_root):
                local(options.root,inventory.at("firmware_directory").get<std::string>());
            report["live_shell_authenticated"]=false;
            report["initial_configuration"]=inventory.value("initial_configuration",Json::object());
            std::set<std::string> seen;
            for(const auto& entry:firmware)if(seen.insert(entry.basename).second){
                Json asset{{"path",(firmware_source/entry.basename).lexically_relative(options.root).generic_string()},
                           {"bytes",entry.bytes},{"sha256",entry.sha256}};
                Json checked;
                if(options.firmware_mode=="external"){
                    const auto path=firmware_source/entry.basename;
                    const bool exists=std::filesystem::is_regular_file(path)&&!std::filesystem::is_symlink(path);
                    const bool size=exists&&std::filesystem::file_size(path)==entry.bytes;
                    checked={{"path",path.string()},{"exists",exists},{"size_matches",size},{"sha256_checked",verify},
                        {"sha256_matches",verify?Json(size&&digest_matches(path,entry.bytes,entry.sha256)):Json(nullptr)}};
                }else checked=inspect_asset(options.root,asset,verify);
                report["firmware_assets"].push_back(checked);
                if(!checked.at("exists").get<bool>()||!checked.at("size_matches").get<bool>()||(verify&&!checked.at("sha256_matches").get<bool>()))
                    errors.push_back("missing/mismatched matching-shell RM: "+entry.basename);
            }
        }else{report["selected_hardware_inventory"]=nullptr;errors.push_back("explicit --hardware-manifest with five registered TRY9 RMs required; BOOT file not required");}
        report["preflight_errors"]=errors;report["real_function_bindings_complete"]=all_bindings;
        report["ready_for_run"]=errors.empty()&&verify;
        std::cout<<report.dump(2)<<'\n';
        if(options.run){
            if(!errors.empty()){std::cerr<<"PREFLIGHT_FAILED: no device initialized; resolve listed deployment/environment conditions\n";return 2;}
            if(std::filesystem::exists(output))throw std::runtime_error("experiment output must be a new directory");
            std::filesystem::create_directories(output.parent_path());
            if(options.firmware_mode=="bundled")stage_firmware(firmware,firmware_source,options.firmware_root);
            if(!session->configure_shared_device(std::filesystem::canonical(options.firmware_root).string()))throw std::runtime_error("shared device configuration failed before initialization");
            std::filesystem::current_path(local(options.root,"data/eo"));
            std::signal(SIGINT,stop_requested);std::signal(SIGTERM,stop_requested);
            auto driver=std::make_shared<EoDeviceDriver>(session,registry,mapping,topology.device_core,firmware);
            std::vector<RpCompatibilityEntry> compatibility;
            for(const auto& entry:firmware)compatibility.push_back({entry.resource_id,entry.rp_id,entry.function_id,entry.configuration_id});
            auto device_events=std::make_shared<TraceArchive>((output.string()+".fpga_events.jsonl"),4096,8*1024*1024,topology.housekeeping_core);
            auto fpga=std::make_shared<FpgaBackend>(driver,compatibility,[device_events](FpgaEvent event){
                device_events->append(Json{{"domain",static_cast<int>(event.domain)},{"event",static_cast<int>(event.type)},
                    {"request_id",event.request_id},{"resource_id",event.resource_id},{"rp_id",event.rp_id},{"function_id",event.function_id},
                    {"configuration_id",event.bitstream_id},{"start_monotonic_us",event.start_time_us},{"end_monotonic_us",event.end_time_us},
                    {"error_code",event.error_code},{"phase",event.request_id>=UINT64_MAX-3?"INITIALIZATION":"TASK"}}.dump());
            },FpgaBackendResourceMode::DYNAMIC_RECONFIGURABLE,registry);
            ExperimentResources resources;resources.backends[10]=resources.backends[11]=fpga;
            if(mapping.npu_timing)resources.backends[20]=std::make_shared<NpuTimingBackend>(registry,
                [eo_references](const ExecutionRequest& request){return eo_references->timing_output(request);},topology.device_core);
            else resources.backends[20]=std::make_shared<NpuBackend>(driver,registry);
            for(unsigned slot=0;slot<2;++slot){auto worker=std::make_shared<CpuWorker>(topology.compute_cores[slot]);
                resources.backends[slot]=std::make_shared<CpuBackend>(worker,registry,true);}
            auto references=std::make_shared<std::shared_ptr<SarReferenceData>>();
            resources.prepare_before_epoch=[&,references,fpga]{
                Json initial_configurations=Json::array();
                if(eo_references)eo_references->prepare((output/"eo_reference_cpu_preparation").string(),mapping.npu_timing);
                if(options.reference_storage=="hybrid-bounded"){
                    std::ifstream memory("/proc/meminfo");std::string row;uint64_t available=0;
                    while(std::getline(memory,row))if(row.rfind("MemAvailable:",0)==0)available=std::stoull(row.substr(13))*1024;
                    const auto required=(uint64_t(options.duration_requested?options.sar_output_slots:2)+1)*33554432+134217728+1048576;
                    if(available<required)throw std::runtime_error("bounded SAR slots plus 128MiB headroom and archive scratch unavailable; no swap fallback");
                }
                if(options.sar_mode=="ReferenceReplay")*references=SarReferenceData::load(
                    local(options.root,config_path.parent_path()/config.at("sar_reference_manifest").get<std::string>()).string(),
                    local(options.root,"data").string(),options.reference_storage=="file"?SarReferenceStorage::VERIFIED_FILE:
                        options.reference_storage=="hybrid-bounded"?SarReferenceStorage::HYBRID_BOUNDED:SarReferenceStorage::SEALED_MEMORY,
                        topology.housekeeping_core,options.duration_requested?options.sar_output_slots:2);
                for(int partition:{0,1}){
                    const auto promise=std::make_shared<std::promise<ReconfigurationResult>>();auto completed=promise->get_future();
                    const ReconfigurationRequest request{UINT64_MAX-static_cast<uint64_t>(partition),10+partition,partition,9000+partition,partition?209:109,0};
                    if(fpga->configure(request,[promise](ReconfigurationResult result){promise->set_value(std::move(result));})!=ReconfigurationSubmitStatus::ACCEPTED||
                       completed.wait_for(std::chrono::seconds(60))!=std::future_status::ready)return false;
                    const auto result=completed.get();const auto state=fpga->get_rp_state(10+partition,partition);
                    if(result.status!=ReconfigurationStatus::SUCCEEDED||!state||state->state!=RpState::READY||
                       state->current_bitstream_id!=(partition?209:109)||state->current_function_id!=9000+partition)return false;
                    initial_configurations.push_back({{"rp_id",partition},{"configuration_id",result.bitstream_id},
                        {"start_monotonic_us",result.start_time_us},{"end_monotonic_us",result.end_time_us},
                        {"actual_config_us",result.actual_config_us},{"state","READY_BYPASS"}});
                }
                if(phase_scenario.contains("initial_rm"))for(int partition:{0,1}){
                    const int function=partition?310:140,configuration=partition?201:100;
                    auto promise=std::make_shared<std::promise<ReconfigurationResult>>();auto completed=promise->get_future();
                    const ReconfigurationRequest request{UINT64_MAX-2-static_cast<uint64_t>(partition),10+partition,partition,function,configuration,0};
                    if(fpga->configure(request,[promise](ReconfigurationResult result){promise->set_value(std::move(result));})!=ReconfigurationSubmitStatus::ACCEPTED||
                       completed.wait_for(std::chrono::seconds(60))!=std::future_status::ready)return false;
                    const auto result=completed.get();const auto state=fpga->get_rp_state(10+partition,partition);
                    if(result.status!=ReconfigurationStatus::SUCCEEDED||!state||state->state!=RpState::READY||state->current_bitstream_id!=configuration)return false;
                    initial_configurations.push_back({{"phase","DIRECTED_SCENARIO_PRIMING_BEFORE_EPOCH"},{"rp_id",partition},
                        {"configuration_id",configuration},{"start_monotonic_us",result.start_time_us},{"end_monotonic_us",result.end_time_us}});
                }
                std::ofstream initialization(output/"platform_initialization.json");
                initialization<<Json{{"phase","BEFORE_EXPERIMENT_EPOCH"},{"included_in_job_response",false},
                    {"npu_mode",options.npu_mode},{"npu_sdk_sessions_created",mapping.npu_timing?Json(0):Json(2)},
                    {"incoming_configuration","USER_CONFIRMED_FFT_PLUS_IMAGEMake"},{"firmware_mode",options.firmware_mode},
                    {"flags_written",false},{"session_ready",session->healthy()},{"lease_mode",options.lease_mode},
                    {"executable_sha256",report.at("executable_sha256")},
                    {"reference_storage",options.reference_storage},{"initial_dpr",initial_configurations}}.dump(2)<<'\n';
                initialization.close();return bool(initialization);
            };
            resources.payload_factory=[&,references](int identity,uint64_t sequence){
                const auto suffix="task"+std::to_string(identity)+"_job"+std::to_string(sequence);
                RuntimeEvent event;event.type=EventType::JOB_RELEASE;event.task_template=tasks.at(identity);
                if(options.eo_mode=="ReferenceReplay"&&identity!=1)event.node_payloads=eo_references->instantiate(identity,(output/("hard_eo_cpu_"+suffix)).string());
                else if(identity==0)event.node_payloads=bind_eo_private_payloads(0,(output/("hard_eo_cpu_"+suffix)).string());
                else if(identity==1)event.node_payloads=bind_sar_payloads(local(options.root,"data/sar").string(),
                    (output/("sar_"+suffix)).string(),false,options.sar_mode=="ReferenceReplay"?SarDataMode::ReferenceReplay:SarDataMode::Normal,*references);
                else{
                    const auto image=local(options.root,"data/eo/soft/input.jpg");std::ifstream stream(image,std::ios::binary);
                    const auto bytes=std::filesystem::file_size(image);auto storage=std::make_shared<BufferStorage>(bytes);
                    if(!stream.read((char*)storage->bytes.data(),bytes))throw std::runtime_error("Soft actual JPEG preload failed");
                    storage->validity=BufferValidity::VALID;event.node_payloads=bind_soft_eo_formal_payloads(storage);
                }
                if(mapping.npu_timing&&identity!=1)eo_references->attach_timing_context(identity,event.node_payloads);
                for(const auto& node:tasks.at(identity)->nodes){
                    auto invocation=std::make_shared<InvocationPayload>(*std::dynamic_pointer_cast<const InvocationPayload>(event.node_payloads.at(node.node_id)));
                    invocation->trace_tags["task_stream_id"]=std::to_string(identity);
                    invocation->trace_tags["rm_id"]=std::to_string(node.configuration_id);
                    invocation->trace_tags["lease_mode"]=options.lease_mode;
                    invocation->trace_tags["sar_reference_storage"]=identity==1?options.reference_storage:"not_applicable";
                    if(node.node_type==NodeType::FPGA||(node.node_type==NodeType::NPU&&!mapping.npu_timing))
                        invocation->trace_tags["reports_device_api_start"]="true";
                    if(identity!=1){
                        invocation->trace_tags["eo_mode"]=options.eo_mode;
                        if(options.eo_mode!="ReferenceReplay")invocation->trace_tags["input_source"]="ACTUAL_PREDECESSOR_OUTPUT_OR_FIXED_REAL_INPUT_AND_LIVE_NPU_INPUT_LEASE";
                        invocation->trace_tags["npu_mode"]=options.npu_mode;
                        if(!mapping.npu_timing&&node.node_type==NodeType::NPU){
                            invocation->trace_tags["npu_output_source"]=node.function_id==322?
                                "ACTUAL_SDK_INPUT_UPLOAD_LIVE_LEASE_TOKEN":"ACTUAL_SDK_FORWARD_PRIVATE_JOB_HEAD_BUFFERS";
                            invocation->trace_tags["hardware_inference"]=node.function_id==322?"false":"true";
                            invocation->trace_tags["execution_mode"]="REAL_NPU_SDK";
                        }
                        if(mapping.npu_timing){
                            invocation->trace_tags["npu_output_source"]="MODEL_IMAGE_NODE_MATCHED_VERIFIED_REFERENCE_NOT_HARDWARE_INFERENCE";
                            if(node.node_type==NodeType::NPU){
                                invocation->trace_tags["execution_mode"]="NPU_TIMING_SIMULATION";
                                invocation->trace_tags["input_source"]="PRELOADED_VERIFIED_REFERENCE_BOUNDARY_TIMER_NO_DMA_NO_REC";
                            }
                        }
                    }
                    if(identity==0 && node.node_id=="InputUpload")invocation->trace_tags["device_transaction"]="begin";
                    if(identity==0 && node.node_id=="NPU")invocation->trace_tags["device_transaction"]="end";
                    invocation->trace_tags["device_worker_policy"]="FOUR_CPU2_DEVICE_WORKERS_SHARED_W3_SESSION_GUARDED";
                    event.node_payloads[node.node_id]=invocation;
                    ExecutionRequest request;request.request_id=1;request.job_id="initial-payload-check";request.node_id=node.node_id;
                    request.target={node.node_type,node.assigned_resource_id,node.assigned_cpu_core,node.assigned_region_id,node.function_id,node.configuration_id};
                    request.payload=invocation;
                    if(registry->validate(request)!=SubmitStatus::ACCEPTED)throw std::runtime_error("real payload/registry mismatch: "+node.node_id);
                }
                return event;
            };
            resources.hardware_qualified=true;
            resources.archive_health=[device_events]{const auto state=device_events->stats();
                return !state.failed&&!state.lost;};
            resources.data_archive_health=[references]{return !*references||(*references)->archive_healthy();};
            resources.data_output_complete=[references]{return !*references||(*references)->outputs_complete();};
            resources.finish_data_archive=[references]{return !*references||(*references)->finish_archive();};
            resources.serial_device_domain=!mapping.fft_npu_window;
            resources.fft_npu_window=mapping.fft_npu_window;
            resources.rp_phase_handoff=mapping.rp_phase_handoff;
            resources.npu_timing=mapping.npu_timing;
            for(const auto& entry:inventory.at("firmware"))resources.residency_whitelist.push_back({
                entry.at("resource_id"),entry.at("rp_id"),inventory.at("hardware_profile"),entry.at("rm"),entry.at("sha256"),entry.at("configuration_id")});
            resources.initialization_evidence="EXPLICIT_EXPERIMENTAL_AUTHORIZATION; VERIFIED_ASSET_SHA; ACTUAL_INITIAL_BYPASS_CHECK_BEFORE_EPOCH; NOT_A_HARDWARE_SAFETY_CERTIFICATE";
            ExperimentOptions experiment;experiment.single_job=options.single;experiment.timeout_ms=options.timeout_ms;experiment.window_end=options.window_ms;
            if(options.duration_requested)experiment.duration_ms=options.window_ms;
            experiment.functional_window=options.functional_window;
            experiment.finite_release_plan=finite;
            if(mapping.npu_timing)experiment.scope=ExperimentScope::MIXED_TIMED_NPU;
            experiment.initialize_only=options.diagnostic_stage=="initialize";
            experiment.first_submission_only=options.diagnostic_stage=="first-submit";
            experiment.timing_mode=options.timing_mode=="ACTUAL_FEEDBACK"?RuntimeTimingMode::ACTUAL_FEEDBACK:RuntimeTimingMode::CONSERVATIVE_COMPATIBLE;
            experiment.configuration_reuse=options.configuration_reuse;experiment.soft_queue_capacity=options.soft_queue_capacity;
            experiment.output_directory=output.string();experiment.cancelled=[](){return stopped!=0;};
            const auto save_events=[&]{device_events->close();
                if(!device_events->stats().complete())throw std::runtime_error("device event archive incomplete");
                Json workers=Json::array();
                for(const auto& worker:driver->statistics())workers.push_back({{"name",worker.name},{"target_core",worker.target_core},
                    {"actual_core",worker.actual_core},{"affinity_error",worker.affinity_error},
                    {"accepted",worker.accepted},{"completed",worker.completed},{"peak_pending",worker.peak_pending}});
                std::ofstream worker_report(output/"device_workers.json");
                Json states=Json::array();bool settled=true;
                for(const auto& worker:driver->statistics())if(worker.accepted!=worker.completed)settled=false;
                for(int partition:{0,1}){
                    const auto state=fpga->get_rp_state(10+partition,partition);
                    if(!state||state->state!=RpState::READY)settled=false;
                    states.push_back({{"resource_id",10+partition},{"rp_id",partition},
                        {"state",state?static_cast<int>(state->state):-1},
                        {"configuration_id",state?state->current_bitstream_id:-1}});
                }
                worker_report<<Json{{"workers",workers},{"shared_W3_engineering_lock_retained",true},
                    {"rp_phase_handoff_enabled",mapping.rp_phase_handoff},{"all_workers_and_rps_settled",settled},
                    {"rp_states",states},{"physical_parallelism_verified",false}}.dump(2)<<'\n';
                worker_report.close();if(!worker_report)throw std::runtime_error("device worker statistics incomplete");
                if(!settled)throw std::runtime_error("accepted device operations or RP states not fully settled");};
            int result=1;
            hardware_process_started=true;
            try{result=run_formal_experiment(deployment,tasks,topology,std::move(resources),experiment);}
            catch(...){if(*references)(*references)->finish_archive();if(std::filesystem::is_directory(output))save_events();throw;}
            const bool data_archived=!*references||(*references)->finish_archive();
            std::ofstream(output/"sar_io_status.json")<<Json{{"archive_complete",data_archived},
                {"compute_outputs_complete",!*references||(*references)->outputs_complete()},
                {"reference_storage",options.reference_storage},{"included_in_node_API",false},
                {"reference_resident_copy_bytes",*references?(*references)->resident_copy_bytes:0},
                {"archive_power_loss_durability_claim",false}}.dump(2)<<'\n';
            if(!data_archived){
                auto summary=read_json(output/"summary.json");summary["passed"]=false;summary["data_archive_complete"]=false;
                std::ofstream(output/"summary.json")<<summary.dump(2)<<'\n';result=1;
            }
            if(options.require_handoff){
                std::ifstream stream(output/"events.jsonl");std::string row;unsigned acquired=0,written=0;
                while(std::getline(stream,row)){const auto event=Json::parse(row);const auto kind=event.value("event","");
                    acquired+=kind=="TRANSFER_ACQUIRED";written+=kind=="WRITER_COMPLETE";}
                const bool covered=acquired&&written;
                std::ofstream(output/"phase_acceptance.json")<<Json{{"phase_handoff_covered",covered},
                    {"transfer_acquired",acquired},{"writer_complete",written},{"compute_overlap_proven",false}}.dump(2)<<'\n';
                auto summary=read_json(output/"summary.json");summary["phase_coverage_required"]=true;
                summary["required_handoff_covered"]=covered;summary["passed"]=summary.at("passed").get<bool>()&&covered;
                std::ofstream(output/"summary.json")<<summary.dump(2)<<'\n';
                if(!covered)result=1;
            }
            save_events();std::cout.flush();std::cerr.flush();fflush(nullptr);_exit(result);
        }
        if(options.verify_assets&&!assets_valid)return 2;
        return 0;
    }catch(const std::exception& error){std::cerr<<"formal joint failed: "<<error.what()<<'\n';
        if(hardware_process_started){std::cout.flush();std::cerr.flush();fflush(nullptr);_exit(1);}return 1;}
}
