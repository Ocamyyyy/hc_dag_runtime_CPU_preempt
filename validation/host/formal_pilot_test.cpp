#include "applications/formal_pilot.h"
#include "runtime/experiment.h"
#include "runtime/cpu_worker.h"
#include "backend/execution_registry.h"
#include "backend/fpga_backend.h"
#include "backend/npu_backend.h"
#include <filesystem>
#include <iostream>
#include <set>
#include <stdexcept>
#include <unistd.h>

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
        check(argc==2,"source directory required");const auto source=std::filesystem::path(argv[1]);
        auto deployment=chapter4::FrozenDeployment::load((source/"references/chapter4/formal_dual_soft_20261229_v2").string());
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
        const auto periodic=formal_pilot_release_counts(deployment,false,deployment.window_end);
        check(periodic.at(0)==60&&periodic.at(1)==10&&periodic.at(2)==60&&periodic.at(3)==60,"periodic parameters preserved, not shortened for single-job mode");
        deployment.contract.tick_ns=100000;
        const auto tasks=build_formal_pilot_tasks(deployment,topology,rm);
        auto registry=std::make_shared<ExecutionRegistry>();
        std::set<int> definitions;std::set<std::pair<int,NodeType>> implementations;
        std::set<std::tuple<int,int,int,int>> capabilities;std::set<std::tuple<int,int,int,int>> compatibility;
        std::atomic<unsigned> actual_cpu_computations{0};
        for(const auto& task:tasks)for(const auto& node:task.second->nodes) {
            if(definitions.insert(node.function_id).second)check(registry->add_function({node.function_id,"HOST_PROTOCOL_FIXTURE_NOT_APPLICATION","fixture",{},{},{"u64"}}),"fixture definition");
            if(implementations.insert({node.function_id,node.node_type}).second) {
                FunctionExecutor execute;
                if(node.node_type==NodeType::CPU)execute=[&](const ExecutionRequest& request){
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
        unsigned preparations=0;devices.prepare_before_epoch=[&]{++preparations;return true;};
        devices.initialization_evidence="HOST_PROTOCOL_ONLY; no Bypass loaded; no NPU model switched";
        std::vector<std::weak_ptr<BufferStorage>> storage;
        std::set<const BufferStorage*> identities;std::map<int,unsigned> factories;
        devices.payload_factory=[&](int identity,uint64_t sequence){
            check(sequence==1,"no periodic repetition in single-job validation");++factories[identity];RuntimeEvent event;
            for(const auto& node:tasks.at(identity)->nodes) {
                auto payload=std::make_shared<InvocationPayload>();payload->contract_version="fixture";
                auto output=std::make_shared<BufferStorage>(8);check(identities.insert(output.get()).second,"each node/job has independent writable buffer");storage.push_back(output);
                payload->outputs.push_back({"word","u64",output,0,8,BufferAccess::WRITE});
                payload->trace_tags={{"execution_scope","HOST_PROTOCOL_VALIDATION"},{"clock_scale","1/10; not board timing"}};
                event.node_payloads[node.node_id]=payload;
            }
            return event;
        };
        ExperimentOptions options;options.single_job=true;options.window_end=deployment.window_end;options.timeout_ms=20000;
        options.scope=ExperimentScope::HOST_PROTOCOL_VALIDATION;options.output_directory=(scratch/"run").string();
        const int result=run_formal_experiment(deployment,tasks,topology,devices,options);
        if(result)std::cerr<<"fixture trace retained at "<<scratch<<'\n';
        check(result==0,"51-node generic Runtime protocol completion; not real SAR/EO devices");
        check(preparations==1&&factories.size()==4&&storage.size()==51&&actual_cpu_computations>0,"one initialization, four preloads, real CPU fixture arithmetic");
        for(const auto& item:storage)check(item.expired(),"all per-job buffers released after accepted work settles");
        check(available_cpu_cores().size()==cores.size(),"caller affinity restored after experiment");
        std::filesystem::remove_all(scratch);
        std::cout<<"FORMAL_PILOT_PASS four templates, 51-node HOST PROTOCOL ONLY, scaled clock, one release each, future periods unchanged; no FPGA/NPU hardware\n";
        return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
