#include "applications/formal_pilot.h"
#include "applications/csa.h"
#include "applications/eo.h"
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <fstream>
#include <fcntl.h>
#include <unistd.h>
#include "icraft-xir/utils/json.hpp"

extern "C" int sha256_fd(int,char[65]);

void apply_formal_functional_profile(chapter4::FrozenDeployment& deployment,
    const std::string& profile_path,const std::string& parameter_path) {
    const auto hash=[](const std::string& path){
        const int descriptor=open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);char value[65]{};
        if(descriptor<0)throw std::invalid_argument("missing functional profile input");
        const int status=sha256_fd(descriptor,value);close(descriptor);
        if(status)throw std::invalid_argument("functional profile hash failed");
        return std::string(value);
    };
    std::ifstream stream(profile_path),parameters(parameter_path);
    const auto profile=nlohmann::json::parse(stream),calibration=nlohmann::json::parse(parameters);
    if(!deployment.single_job_only||profile.at("schema")!="formal-three-rm-profile-v1"||
       profile.at("parent_manifest_sha256")!=deployment.manifest_sha256||profile.at("parent_mapping_id")!=deployment.mapping_id||
       profile.at("parameters_sha256")!=hash(parameter_path)||!profile.at("functional_only").get<bool>()||
       profile.at("initial_slack_policy")!="ZERO_WITH_EXISTING_ACTUAL_FEEDBACK_CERTIFICATION"||calibration.at("unit")!="ns")
        throw std::invalid_argument("functional profile lineage/parameter/safety policy mismatch");
    auto derived=deployment;std::set<std::pair<int,std::string>> changed;
    for(const auto& item:profile.at("overrides")){
        const int task_id=item.at("task_id");const std::string name=item.at("node_id");const int resource=item.at("resource_id");
        if(!changed.emplace(task_id,name).second)throw std::invalid_argument("duplicate functional override");
        auto& task=derived.contract.tasks.at(task_id);
        auto selected=std::find_if(task.nodes.begin(),task.nodes.end(),[&](const auto& node){return node.second.external_id==name;});
        if(selected==task.nodes.end())throw std::invalid_argument("unknown functional node override");
        auto& node=selected->second;
        const bool sar=task_id==1&&(name.rfind("S3_",0)==0||name.rfind("S6_",0)==0||name.rfind("S9_",0)==0);
        if(sar&&(resource==0||resource==1)){node.type=NodeType::CPU;node.resource=resource;node.rm.clear();node.reconfiguration=0;}
        else if((task_id==2||task_id==3)&&name=="E1_IMAGEMake"&&resource==11){node.type=NodeType::FPGA;node.resource=11;node.rm="ImageMake";}
        else throw std::invalid_argument("override outside three-RM functional qualification");
    }
    if(changed.size()!=14)throw std::invalid_argument("all twelve M2 nodes and two Soft ImageMake nodes must be explicit");
    for(auto& entry:derived.contract.tasks){auto& task=entry.second;
        for(auto& value:task.nodes){auto& node=value.second;
            const std::string application=entry.first==0?"hard_eo":entry.first==1?"hard_sar":"soft_eo";
            const auto resources=node.resource<0?derived.contract.cpus:std::vector<int>{node.resource};
            chapter4::Tick expected=0;
            for(int selected_resource:resources){
            const auto resource=node.type==NodeType::NPU?"NPU":node.type==NodeType::CPU?"CPU"+std::to_string(selected_resource):"RP"+std::to_string(selected_resource-10);
            int matches=0;
            for(const auto& demand:calibration.at("parameter_classes")){
                const auto aliases=demand.at("node_aliases").get<std::vector<std::string>>();
                if(demand.at("application")==application&&demand.at("resource")==resource&&
                   std::find(aliases.begin(),aliases.end(),node.external_id)!=aliases.end()){
                    const auto ns=demand.at("proposed_scheduling_demand_ns").get<int64_t>();
                    if(ns<=0)throw std::invalid_argument("nonpositive calibrated demand");
                    expected=std::max(expected,ns/derived.contract.tick_ns+(ns%derived.contract.tick_ns!=0));++matches;
                }
            }
            if(matches!=1)throw std::invalid_argument("missing/ambiguous calibrated functional node: "+node.external_id+":"+resource);
            }
            node.execution=expected;
            node.minimum_execution=0;node.minimum_reconfiguration=0;
            if(node.type==NodeType::FPGA){int targets=0;
                for(const auto& demand:calibration.at("DPR"))if(demand.at("resource")=="RP"+std::to_string(node.resource-10)&&demand.at("RM")==node.rm){
                    const auto ns=demand.at("proposed_scheduling_demand_ns").get<int64_t>();
                    if(ns<=0)throw std::invalid_argument("nonpositive calibrated DPR");
                    node.reconfiguration=ns/derived.contract.tick_ns+(ns%derived.contract.tick_ns!=0);++targets;
                }
                if(targets!=1||node.rm=="M2")throw std::invalid_argument("illegal three-RM DPR target");
            }
        }
        task.initial_slack.clear();task.analyze();
        if(task.hard)for(const auto& path:task.paths)task.initial_slack[path.first]=0;
    }
    chapter4::validate_reserved_demands(derived.contract,parameter_path,{{0,"hard_eo"},{1,"hard_sar"},{2,"soft_eo"},{3,"soft_eo"}});
    derived.parent_mapping_id=deployment.mapping_id;derived.mapping_id=profile.at("mapping_id");
    derived.functional_profile_sha256=hash(profile_path);derived.contract.source_sha256=derived.functional_profile_sha256;
    derived.contract.deployment_status="DERIVED_THREE_RM_FUNCTIONAL_NO_INHERITED_RTA_OR_INITIAL_SLACK";
    derived.serial_deadline_certified=false;deployment=std::move(derived);
}

void apply_formal_pilot_phases(chapter4::FrozenDeployment& deployment,
    const std::map<int,chapter4::Tick>& offsets) {
    if(!deployment.single_job_only||offsets.size()!=deployment.contract.tasks.size())
        throw std::invalid_argument("directed phase scenario requires a complete single-Job contract");
    for(const auto& entry:offsets)
        if(!deployment.contract.tasks.count(entry.first)||entry.second<0||entry.second>=deployment.window_end)
            throw std::invalid_argument("invalid directed task release phase");
    for(const auto& entry:offsets)deployment.contract.tasks.at(entry.first).offset=entry.second;
    deployment.serial_deadline_certified=false;
    deployment.contract.deployment_status="DIRECTED_RELEASE_PHASE_FUNCTIONAL_ONLY_NO_RTA_CERTIFICATE";
}

std::map<int,std::shared_ptr<const TaskTemplate>> build_formal_pilot_tasks(
    const chapter4::FrozenDeployment& deployment,const RuntimeCpuTopology& topology,
    const PilotRmBindings& configurations) {
    topology.validate();
    EoMapping mapping;mapping.cpu_cores=topology.compute_cores;
    mapping.image_resource=11;mapping.nms_resource=10;mapping.npu_resource=20;
    const auto hard_eo=build_eo_formal_task(mapping);
    const auto sar=build_sar_task(CsaMapping::M3,0,topology.compute_cores[0],10,
        *deployment.contract.tasks.at(1).deadline*(deployment.contract.tick_ns/1000));
    const auto soft_eo=build_soft_eo_formal_task(mapping);
    std::map<int,std::shared_ptr<const TaskTemplate>> tasks;
    for(const auto& entry:deployment.contract.tasks) {
        const auto& task=entry.second;
        const auto& source=task.id==0?hard_eo:task.id==1?sar:soft_eo;
        if(source.nodes.size()!=task.nodes.size())throw std::invalid_argument("application and frozen node counts differ");
        std::map<std::string,chapter4::ExecutionBinding> bindings;
        for(const auto& node_entry:task.nodes) {
            const auto& node=node_entry.second;
            const auto* application=source.find_node(node.external_id);
            if(!application)throw std::invalid_argument("missing real application function binding: "+node.external_id);
            std::set<std::string> predecessors;
            for(int predecessor:node.predecessors)predecessors.insert(task.nodes.at(predecessor).external_id);
            if(predecessors!=std::set<std::string>(application->predecessors.begin(),application->predecessors.end()))
                throw std::invalid_argument("application and frozen data dependencies differ");
            chapter4::ExecutionBinding binding;binding.function_id=application->function_id;
            if(node.type==NodeType::CPU) {
                const int selected=node.resource<0?deployment.contract.cpus.front():node.resource;
                const auto position=std::find(deployment.contract.cpus.begin(),deployment.contract.cpus.end(),selected);
                if(position==deployment.contract.cpus.end())throw std::invalid_argument("unknown logical CPU");
                binding.physical_cpu=topology.compute_cores.at(static_cast<size_t>(position-deployment.contract.cpus.begin()));
                binding.selected_cpu_resource=selected;
            } else if(node.type==NodeType::FPGA) {
                const auto configured=configurations.find({node.resource,node.rm});
                if(configured==configurations.end())throw std::invalid_argument("explicit RP/RM execution binding required");
                if(configured->second.rp_id!=(node.resource==10?0:node.resource==11?1:-1))
                    throw std::invalid_argument("logical RP resource and physical RP binding differ");
                binding.rp_id=configured->second.rp_id;binding.configuration_id=configured->second.configuration_id;
            }
            bindings.emplace(node.external_id,binding);
        }
        tasks[task.id]=std::make_shared<TaskTemplate>(deployment.instantiate(task.id,bindings));
    }
    return tasks;
}

std::map<int,unsigned> formal_pilot_release_counts(const chapter4::FrozenDeployment& deployment,
    bool single_job,chapter4::Tick window_end,const chapter4::FiniteReleasePlan* finite) {
    return chapter4::experiment_release_counts(deployment,single_job,window_end,finite);
}
