#include "applications/formal_pilot.h"
#include "applications/csa.h"
#include "applications/eo.h"
#include "runtime/experiment.h"
#include "icraft-xir/utils/json.hpp"
#include <algorithm>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

extern "C" int sha256_fd(int,char[65]);
namespace {
using Json=nlohmann::json;
struct Options {
    std::filesystem::path root{"."},configuration{"config/runtime/formal_single_job.json"},hardware;
    std::string sar_mode{"ReferenceReplay"},output{"runs/formal-single-job"};
    bool run{false},inspect{false},single{true},single_requested{false},periodic{false},verify_assets{false};
    bool experimental_npu_dpr{false},acknowledge_unverified_dpr{false};
    int64_t timeout_ms{180000},window_ms{900001};
};
Options parse(int argc,char** argv) {
    Options result;
    for(int index=1;index<argc;++index) {
        const std::string option=argv[index];
        if(option=="--run")result.run=true;
        else if(option=="--inspect-only")result.inspect=true;
        else if(option=="--single-job"){result.single=true;result.single_requested=true;}
        else if(option=="--periodic"){result.periodic=true;result.single=false;}
        else if(option=="--verify-assets")result.verify_assets=true;
        else if(option=="--experimental-npu-dpr")result.experimental_npu_dpr=true;
        else if(option=="--acknowledge-unverified-dpr")result.acknowledge_unverified_dpr=true;
        else {
            if(++index>=argc)throw std::invalid_argument("missing argument for "+option);
            const std::string value=argv[index];
            if(option=="--root")result.root=value;
            else if(option=="--configuration")result.configuration=value;
            else if(option=="--hardware-manifest")result.hardware=value;
            else if(option=="--sar-mode")result.sar_mode=value;
            else if(option=="--output")result.output=value;
            else if(option=="--timeout-ms"||option=="--window-ms") {
                size_t consumed=0;const auto number=std::stoll(value,&consumed);
                if(consumed!=value.size()||number<=0)throw std::invalid_argument("positive integer milliseconds required");
                if(option=="--timeout-ms")result.timeout_ms=number;else result.window_ms=number;
            }else throw std::invalid_argument("unknown argument "+option);
        }
    }
    if(result.run&&result.inspect)throw std::invalid_argument("--run and --inspect-only are exclusive");
    if(result.experimental_npu_dpr!=result.acknowledge_unverified_dpr)
        throw std::invalid_argument("experimental NPU/DPR requires both --experimental-npu-dpr and --acknowledge-unverified-dpr");
    if(result.single_requested&&result.periodic)throw std::invalid_argument("--single-job and --periodic are exclusive");
    if(result.sar_mode!="Normal"&&result.sar_mode!="ReferenceReplay")throw std::invalid_argument("unknown SAR input mode");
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
}

int main(int argc,char** argv) {
    try {
        const auto options=parse(argc,argv);
        const auto config_path=local(options.root,options.configuration);
        const auto config=read_json(config_path);
        if(config.at("schema")!="formal-pilot-single-job-v1")throw std::invalid_argument("wrong pilot configuration schema");
        const auto deployment=chapter4::FrozenDeployment::load(local(options.root,
            config_path.parent_path()/config.at("deployment_package").get<std::string>()).string());
        const auto topology=RuntimeCpuTopology::load(local(options.root,config_path.parent_path()/config.at("topology").get<std::string>()).string());
        PilotRmBindings bindings;
        for(const auto& binding:config.at("rm_bindings")) {
            if(!bindings.emplace(std::make_pair(binding.at("resource_id").get<int>(),binding.at("rm").get<std::string>()),
                PilotRmBinding{binding.at("rp_id").get<int>(),binding.at("configuration_id").get<int>()}).second)
                throw std::invalid_argument("duplicate RP/RM binding");
        }
        const auto tasks=build_formal_pilot_tasks(deployment,topology,bindings);
        const auto counts=formal_pilot_release_counts(deployment,options.single,options.window_ms);
        EoMapping mapping;mapping.cpu_cores=topology.compute_cores;mapping.image_resource=11;mapping.nms_resource=10;mapping.npu_resource=20;mapping.fpga_nms=true;
        auto registry=std::make_shared<ExecutionRegistry>();
        auto session=std::make_shared<EoSession>(options.output,options.experimental_npu_dpr);
        if(!session->configure_soft_model(local(options.root,config_path.parent_path()/config.at("soft_model_json").get<std::string>()).string(),
            local(options.root,config_path.parent_path()/config.at("soft_model_raw").get<std::string>()).string()))
            throw std::runtime_error("dual-model paths must be configured before initialization");
        if(!register_csa_cpu_functions(*registry,0,topology.compute_cores[0]) ||
           !register_csa_cpu_resource(*registry,1,topology.compute_cores[1]) || !register_csa_fpga_functions(*registry,10) ||
           !register_eo_functions(*registry,mapping,session) || !register_soft_eo_cpu_functions(*registry,mapping))
            throw std::runtime_error("existing application registry construction failed");
        if(eo_sdk_available()&&!register_soft_eo_npu_function(*registry,mapping,session))
            throw std::runtime_error("Soft 352 NPU registration failed");
        if(!registry->freeze())throw std::runtime_error("registry freeze failed");
        const auto capabilities=registry->capabilities();
        Json report{{"schema","formal-joint-board-inspection-v1"},{"inspection_completed",true},{"hardware_executed",false},
            {"ready_for_run",false},{"single_job",options.single},{"sar_mode",options.sar_mode},{"timing_mode","CONSERVATIVE_COMPATIBLE"},
            {"timeout_ms",options.timeout_ms},{"release_horizon_ms",options.window_ms},{"output_directory",options.output},
            {"frozen_periods_changed",false},{"future_reservation_rules_changed",false},{"initial_bypass_confirmed",false},
            {"control_core",topology.control_core},{"compute_cores",topology.compute_cores},{"housekeeping_core",topology.housekeeping_core},
            {"backend_blockers",config.at("execution_blockers")},{"sdk_linked",eo_sdk_available()}};
        report["dpr_admission_policy"]=options.experimental_npu_dpr?"EXPERIMENTAL_UNVERIFIED_NPU_DPR":"CONSERVATIVE";
        report["deployment"]={{"release",deployment.release},{"release_commit",deployment.release_commit},{"mapping_id",deployment.mapping_id},
            {"manifest_sha256",deployment.manifest_sha256},{"runtime_interface_sha256",deployment.contract.source_sha256}};
        report["dpr_safety_certified"]=false;
        report["dpr_experimental_authorization"]=options.acknowledge_unverified_dpr;
        unsigned total=0;
        for(const auto& task:tasks) {
            total+=static_cast<unsigned>(task.second->nodes.size())*counts.at(task.first);
            Json nodes=Json::array();
            for(const auto& node:task.second->nodes) {
                const auto implementation=registry->implementation(node.function_id,node.node_type);
                const auto matched=std::any_of(capabilities.begin(),capabilities.end(),[&](const auto& capability){
                    const auto type=capability.kind==ResourceKind::CPU?NodeType::CPU:capability.kind==ResourceKind::STATIC_NPU?NodeType::NPU:NodeType::FPGA;
                    return type==node.node_type&&capability.resource_id==node.assigned_resource_id&&capability.function_id==node.function_id&&
                        capability.rp_id==node.assigned_region_id&&capability.configuration_id==node.configuration_id;
                });
                const ExecutionTarget target{node.node_type,node.assigned_resource_id,node.assigned_cpu_core,node.assigned_region_id,node.function_id,node.configuration_id};
                nodes.push_back({{"node_id",node.node_id},{"function_id",node.function_id},{"resource_id",node.assigned_resource_id},
                    {"rp_id",node.assigned_region_id},{"configuration_id",node.configuration_id},{"implementation_present",bool(implementation)},
                    {"capability_matches",matched},{"cooperative_private_cpu",node.node_type==NodeType::CPU&&implementation&&implementation->cooperative_cpu&&registry->is_private_cpu_domain(target)}});
            }
            report["tasks"].push_back({{"task_id",task.first},{"name",task.second->task_id},{"release_count",counts.at(task.first)},
                {"nodes",task.second->nodes.size()},{"edges",task.second->edges.size()},{"period_us",task.second->period_us},
                {"offset_us",task.second->offset_us},{"bindings",nodes}});
        }
        report["scheduled_computation_nodes"]=total;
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
        const bool verify=options.verify_assets || (options.run && config.at("execution_blockers").empty());
        for(const auto& group:config.at("asset_groups")) {
            if(group=="sar-reference"&&options.sar_mode=="Normal")continue;
            for(const auto& asset:catalog.at("groups").at(group.get<std::string>()).at("files"))
                report["assets"].push_back(inspect_asset(options.root,asset,verify));
        }
        Json manager=Json::object();
        for(const auto* name:{"flags","firmware","state"}) {
            const std::filesystem::path path=std::filesystem::path("/sys/class/fpga_manager/fpga0")/name;
            manager[name]={{"exists",std::filesystem::exists(path)},{"readable",access(path.c_str(),R_OK)==0},{"writable",access(path.c_str(),W_OK)==0}};
            if(std::string(name)=="state"&&access(path.c_str(),R_OK)==0){std::ifstream stream(path);std::string state;std::getline(stream,state);manager[name]["value"]=state;}
        }
        report["fpga_manager"]=manager;
        if(!options.hardware.empty())report["selected_hardware_inventory"]=read_json(local(options.root,options.hardware));
        else report["selected_hardware_inventory"]=nullptr;
        std::cout<<report.dump(2)<<'\n';
        if(options.run){std::cerr<<"BLOCKED: combined real-device provider and CPU bindings still pending; experimental DPR authorization does not create missing adapters; no hardware started\n";return 2;}
        return 0;
    }catch(const std::exception& error){std::cerr<<"formal joint inspection failed: "<<error.what()<<'\n';return 1;}
}
