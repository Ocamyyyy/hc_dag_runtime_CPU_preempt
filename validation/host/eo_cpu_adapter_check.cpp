#include "api.h"
#include "applications/eo.h"
#include "runtime/cpu_worker.h"
#include "runtime/cpu_topology.h"
#include <atomic>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace {
void check(bool success,const std::string& message){if(!success)throw std::runtime_error(message);}
std::vector<uint8_t> read_file(const std::string& path){
    std::ifstream stream(path,std::ios::binary);check(bool(stream),"missing CPU reference: "+path);
    return {std::istreambuf_iterator<char>(stream),std::istreambuf_iterator<char>()};
}
using Bindings=std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>;
std::shared_ptr<const InvocationPayload> invocation(const Bindings& bindings,const std::string& node){
    return std::dynamic_pointer_cast<const InvocationPayload>(bindings.at(node));
}
std::vector<uint8_t> contents(const BufferView& view){
    std::vector<uint8_t> bytes(view.length);check(view.storage->read(view.offset,bytes.data(),bytes.size()),"Buffer read");return bytes;
}
class Harness {
public:
    std::array<int,2> cores;
    std::array<std::shared_ptr<CpuWorker>,2> workers;
    std::array<std::unique_ptr<CpuBackend>,2> backends;
    std::shared_ptr<ExecutionRegistry> registry=std::make_shared<ExecutionRegistry>();
    std::atomic<uint64_t> next{1};
    explicit Harness(std::array<int,2> selected):cores(selected){
        EoMapping mapping;mapping.formal_shared_device=true;mapping.cpu_cores=cores;
        auto unused=std::make_shared<EoSession>("unused-no-device-initialization");
        check(register_eo_functions(*registry,mapping,unused)&&registry->freeze(),"real CPU registry");
        for(unsigned slot=0;slot<2;slot++){
            workers[slot]=std::make_shared<CpuWorker>(cores[slot]);
            backends[slot]=std::make_unique<CpuBackend>(workers[slot],registry,true);
            check(backends[slot]->initialize(),"real CPU Worker affinity");
        }
    }
    ~Harness(){for(auto& backend:backends)if(backend)backend->shutdown();}
    std::future<ExecutionResult> submit(const Bindings& bindings,const std::string& node,int function,unsigned slot,
        int priority=0,std::function<void(ExecutionProgress)> progress={}){
        ExecutionRequest request;request.request_id=next++;
        request.job_id="private-cpu-context-"+std::to_string(reinterpret_cast<uintptr_t>(invocation(bindings,node)->application_context.get()));
        request.node_id=node;request.target={NodeType::CPU,int(slot),cores[slot],-1,function,-1};
        request.payload=bindings.at(node);request.priority=priority;request.on_progress=std::move(progress);
        auto completed=std::make_shared<std::promise<ExecutionResult>>();auto result=completed->get_future();
        const auto limit=std::chrono::steady_clock::now()+std::chrono::seconds(3);
        for(;;){
            const auto status=backends[slot]->submit(request,[completed](ExecutionResult value){completed->set_value(std::move(value));});
            if(status==SubmitStatus::ACCEPTED)break;
            check(status==SubmitStatus::RESOURCE_BUSY&&BufferLease::last_rejection()=="BUFFER_LEASE_METADATA_BUSY"&&
                  std::chrono::steady_clock::now()<limit,"CPU submit "+node+": "+BufferLease::last_rejection());
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return result;
    }
    void finish(std::future<ExecutionResult> result,unsigned slot){
        check(result.wait_for(std::chrono::seconds(60))==std::future_status::ready,"CPU completion timeout");
        const auto actual=result.get();check(actual.status==ExecutionStatus::SUCCEEDED,actual.error_message);
        check(actual.completed_frames==1&&actual.actual_target.cpu_core==cores[slot]&&actual.processor_service_us>=0,"actual affinity/service/completion");
    }
};
}
int main(int argc,char** argv){
    std::string directory;DagRuntime* oracle=nullptr;
    try{
        check(argc==2,"EO asset directory required");std::filesystem::current_path(argv[1]);
        char temporary[]="/tmp/hc-eo-cpu-r25-XXXXXX";check(mkdtemp(temporary)!=nullptr,"temporary directory");directory=temporary;
        const auto available=available_cpu_cores();check(available.size()>=2,"two allowed physical CPUs required");
        Harness harness({available[0],available[1]});
        std::cout<<"LOGICAL_CPU0="<<available[0]<<" LOGICAL_CPU1="<<available[1]<<" (QEMU host physical IDs)\n";
        const auto baseline=directory+"/oracle";const DagConfig config{baseline.c_str(),0,0};char error[512]{};
        oracle=dag_create(&config,error,sizeof error);check(oracle!=nullptr,error);
        check(!dag_job_begin(oracle,1,0,0)&&!dag_reference_heads(oracle,0),"CPU oracle uses reference heads, NOT NPU inference");
        const DagDetection* decoded=nullptr;size_t count=0;check(!dag_decode(oracle,&decoded,&count),"reference-head CPU Decode oracle");
        std::vector<uint8_t> expected_decode(1008008);uint64_t total=count;
        memcpy(expected_decode.data(),&total,8);memcpy(expected_decode.data()+8,decoded,count*sizeof(DagDetection));
        DagTicket ticket=0;check(!dag_nms_submit(oracle,DAG_CPU,decoded,count,&ticket)&&!dag_execute(oracle,ticket),"CPU NMS oracle");
        const void* kept=nullptr;size_t kept_bytes=0;check(!dag_output(oracle,ticket,&kept,&kept_bytes),"CPU NMS oracle output");
        std::vector<uint8_t> expected_nms(1008008);uint64_t kept_count=kept_bytes/sizeof(DagDetection);
        memcpy(expected_nms.data(),&kept_count,8);memcpy(expected_nms.data()+8,kept,kept_bytes);
        dag_destroy(oracle);oracle=nullptr;
        const auto expected_rgb=read_file("imagemake/data/test1.rgb"),expected_tensor=read_file("imagemake/data/test1.host-cast.c4");
        const auto bind_heads=[](const Bindings& bindings){
            const auto payload=invocation(bindings,"Decode");
            for(unsigned head=0;head<3;head++){
                const auto data=read_file("replay/hard-head"+std::to_string(head)+".bin");const auto& input=payload->inputs.at(head);
                check(data.size()==input.length&&input.storage->write(input.offset,data.data(),data.size()),"reference head Buffer binding");
                input.storage->validity=BufferValidity::VALID;
            }
        };
        const auto pipeline=[&](Bindings& bindings,bool single_core){
            const unsigned prepare=single_core?0:1;
            harness.finish(harness.submit(bindings,"Prepare",300,prepare),prepare);
            auto upper=contents(invocation(bindings,"Prepare")->outputs.at(0)),lower=contents(invocation(bindings,"Prepare")->outputs.at(1));
            upper.insert(upper.end(),lower.begin(),lower.end());check(upper==expected_rgb,"actual CPU RGB versus frozen bytes");
            for(const auto* node:{"ImageMake_0","ImageMake_1"})harness.finish(harness.submit(bindings,node,310,0),0);
            harness.finish(harness.submit(bindings,"Join",321,0),0);
            check(contents(invocation(bindings,"Join")->outputs.at(0))==expected_tensor,"cross-core actual joined tensor versus golden");
            bind_heads(bindings);harness.finish(harness.submit(bindings,"Decode",340,prepare),prepare);
            check(contents(invocation(bindings,"Decode")->outputs.at(0))==expected_decode,"actual CPU Decode versus reference-head oracle");
            harness.finish(harness.submit(bindings,"NMS",350,0),0);
            check(contents(invocation(bindings,"NMS")->outputs.at(0))==expected_nms,"actual CPU NMS versus golden");
        };
        for(unsigned round=0;round<2;round++){
            auto first=bind_eo_private_payloads(0,directory+"/first-"+std::to_string(round));
            auto second=bind_eo_private_payloads(0,directory+"/second-"+std::to_string(round));
            std::weak_ptr<ApplicationExecutionContext> lifetime=invocation(first,"Prepare")->application_context;
            check(invocation(first,"Prepare")->application_context!=invocation(second,"Prepare")->application_context,"independent Job contexts");
            check(invocation(first,"Join")->outputs[0].storage!=invocation(second,"Join")->outputs[0].storage,"independent writable Job buffers");
            auto concurrent=std::async(std::launch::async,[&]{pipeline(second,false);});pipeline(first,false);concurrent.get();
            first.clear();second.clear();
            const auto retired=std::chrono::steady_clock::now()+std::chrono::seconds(3);
            while(!lifetime.expired()&&std::chrono::steady_clock::now()<retired)std::this_thread::yield();
            check(lifetime.expired(),"completed Job context retired after callback closure release");
        }
        auto legacy=bind_eo_private_payloads(0,directory+"/single-core");pipeline(legacy,true);
        auto low=bind_eo_private_payloads(0,directory+"/preempt-low"),high=bind_eo_private_payloads(0,directory+"/preempt-high");
        harness.finish(harness.submit(low,"Prepare",300,1),1);
        std::future<ExecutionResult> urgent;std::atomic<bool> injected{false};std::atomic<unsigned> paused{0},resumed{0};
        auto running=harness.submit(low,"ImageMake_0",310,0,5,[&](ExecutionProgress progress){
            if(progress.kind==ExecutionProgressKind::PREEMPT)++paused;
            if(progress.kind==ExecutionProgressKind::RESUME)++resumed;
            if(progress.kind==ExecutionProgressKind::SERVICE&&!injected.exchange(true))urgent=harness.submit(high,"Prepare",300,0,-1);
        });
        harness.finish(std::move(running),0);check(injected&&urgent.valid(),"real CPU node preemption injection");
        harness.finish(std::move(urgent),0);check(paused>0&&resumed==paused,"actual safe-point PREEMPT/RESUME");
        const auto expected_half=std::vector<uint8_t>(expected_tensor.begin(),expected_tensor.begin()+819200);
        check(contents(invocation(low,"ImageMake_0")->outputs[0])==expected_half,"preempted computation preserved real output");
        low.clear();high.clear();legacy.clear();
        std::filesystem::remove_all(directory);
        std::cout<<"R25_REAL_CPU_CROSS_CORE_PASS: 4 concurrent/repeated Jobs, single-core regression, RGB/C4/Decode/NMS bit-exact, PREEMPT="<<paused<<" RESUME="<<resumed<<"; NPU SDK inference and MMIO NOT EXECUTED\n";
        return 0;
    }catch(const std::exception& error){
        if(oracle)dag_destroy(oracle);if(!directory.empty())std::filesystem::remove_all(directory);
        std::cerr<<"FAIL: "<<error.what()<<'\n';return 1;
    }
}
