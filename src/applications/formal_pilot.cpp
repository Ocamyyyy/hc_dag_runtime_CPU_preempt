#include "applications/formal_pilot.h"
#include "applications/csa.h"
#include "applications/eo.h"
#include <limits>
#include <stdexcept>
#include <algorithm>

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
    bool single_job,chapter4::Tick window_end) {
    if(window_end<=deployment.window_start)throw std::invalid_argument("empty experiment release window");
    if(deployment.single_job_only && !single_job)throw std::invalid_argument("functional contract does not authorize periodic deployment");
    std::map<int,unsigned> counts;
    for(const auto& entry:deployment.contract.tasks) {
        counts[entry.first]=chapter4::release_count(entry.second,single_job,window_end);
        const auto limit=deployment.release_limits.find(entry.first);
        if(limit!=deployment.release_limits.end())counts[entry.first]=std::min(counts[entry.first],limit->second);
    }
    return counts;
}
