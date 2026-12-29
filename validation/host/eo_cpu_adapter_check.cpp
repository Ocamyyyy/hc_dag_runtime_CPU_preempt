#include "api.h"
#include "applications/eo.h"
#include "runtime/cpu_worker.h"
#include "runtime/cpu_topology.h"
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <unistd.h>
#include <future>

namespace {
void check(bool success, const char* message) { if (!success) throw std::runtime_error(message); }
}
int main(int argc, char** argv) {
    DagRuntime* session = nullptr;
    std::string directory;
    try {
        check(argc == 2,"EO asset directory required");
        std::filesystem::current_path(argv[1]);
        char temporary[] = "/tmp/hc-eo-cpu-XXXXXX";
        check(mkdtemp(temporary) != nullptr,"CPU temporary directory");
        directory = temporary;
        const auto output = directory + "/node-output";
        const DagConfig config{output.c_str(),0,0};
        char error[512]{};
        session = dag_create(&config,error,sizeof(error));
        if (!session) throw std::runtime_error(error);
        check(!dag_job_begin(session,1,0,0),"CPU-only job");
        const unsigned char* rgb = nullptr;
        std::size_t bytes = 0;
        check(!dag_prepare(session,0,&rgb,&bytes) && bytes == 1228800,"real CPU letterbox/RGB");
        DagTicket tickets[2]{};
        for (unsigned half = 0; half < 2; ++half)
            check(!dag_image_submit(session,half,DAG_CPU,1,rgb+half*614400,614400,&tickets[half]),"independent CPU ImageMake submission");
        check(!dag_execute(session,tickets[1]) && !dag_execute(session,tickets[0]),"real CPU ImageMake reverse sibling order");
        const unsigned char* joined = nullptr;
        check(!dag_join(session,tickets[0],tickets[1],&joined,&bytes) && bytes == 1638400,"real CPU stitch");
        for (std::size_t offset = 3; offset < bytes; offset += 4)
            check(joined[offset] == 0,"actual C4 padding lane");
        const DagDetection boxes[2]{{0,.9f,10,10,30,30},{1,.8f,10,10,30,30}};
        DagTicket nms = 0;
        check(!dag_nms_submit(session,DAG_CPU,boxes,2,&nms) && !dag_execute(session,nms),"real CPU NMS");
        const void* kept = nullptr;
        check(!dag_output(session,nms,&kept,&bytes) && bytes == sizeof(DagDetection),"NMS kept one overlapping box");
        const DagDetection* decoded = nullptr;
        std::size_t count = 0;
        check(dag_decode(session,&decoded,&count) != 0,"Decode refuses nonexistent NPU heads; no replay");
        dag_destroy(session); session = nullptr;
        const auto cores=available_cpu_cores();check(cores.size()>=2,"two CPU cores required for adapter check");
        EoMapping mapping;mapping.formal_shared_device=true;mapping.cpu_cores={cores[0],cores[1]};
        auto registry=std::make_shared<ExecutionRegistry>();auto hardware=std::make_shared<EoSession>(directory+"/unused-device");
        check(register_eo_functions(*registry,mapping,hardware)&&register_soft_eo_cpu_functions(*registry,mapping)&&registry->freeze(),"private CPU registry");
        auto bindings=bind_eo_private_payloads(0,directory+"/private-context");
        auto worker=std::make_shared<CpuWorker>(cores[0]);CpuBackend backend(worker,registry,true);
        check(backend.initialize()&&backend.supports_preemption(300)&&backend.supports_preemption(340),"actual private CPU safe-point route");
        uint64_t identity=1;
        for(const auto& step:std::vector<std::pair<std::string,int>>{{"Prepare",300},{"ImageMake_0",310},{"ImageMake_1",310},{"Join",321}}){
            ExecutionRequest request;request.request_id=identity++;request.job_id="cpu-only-private-check";request.node_id=step.first;
            request.target={NodeType::CPU,0,cores[0],-1,step.second,-1};request.payload=bindings.at(step.first);
            std::promise<ExecutionResult> completed;auto result=completed.get_future();
            check(backend.submit(request,[&](ExecutionResult value){completed.set_value(std::move(value));})==SubmitStatus::ACCEPTED,"CPU accepted");
            const auto actual=result.get();check(actual.status==ExecutionStatus::SUCCEEDED&&actual.completed_frames==1&&actual.actual_target.cpu_core==cores[0],"actual private CPU output/affinity");
        }
        auto nms_payload=std::dynamic_pointer_cast<const InvocationPayload>(bindings.at("NMS"));
        std::vector<uint8_t> candidates(1008008);uint64_t candidate_count=2;
        memcpy(candidates.data(),&candidate_count,8);memcpy(candidates.data()+8,boxes,sizeof boxes);
        check(nms_payload->inputs[0].storage->write(0,candidates.data(),candidates.size()),"private NMS actual candidates");
        nms_payload->inputs[0].storage->validity=BufferValidity::VALID;
        ExecutionRequest nms_request;nms_request.request_id=identity++;nms_request.job_id="cpu-only-private-check";nms_request.node_id="NMS";
        nms_request.target={NodeType::CPU,0,cores[0],-1,350,-1};nms_request.payload=nms_payload;
        std::promise<ExecutionResult> nms_completed;auto nms_result=nms_completed.get_future();
        check(backend.submit(nms_request,[&](ExecutionResult value){nms_completed.set_value(std::move(value));})==SubmitStatus::ACCEPTED,"private NMS registered");
        check(nms_result.get().status==ExecutionStatus::SUCCEEDED,"private NMS executed on existing CPU Worker");
        uint64_t private_kept=0;check(nms_payload->outputs[0].storage->read(0,&private_kept,8)&&private_kept==1,"private NMS output");
        backend.shutdown();
        std::filesystem::remove_all(directory);
        std::cout << "EO real CPU node API and private CpuBackend: PASS; Prepare/ImageMake_1/ImageMake_0/Stitch/NMS; NPU and MMIO NOT EXECUTED\n";
        return 0;
    } catch (const std::exception& error) {
        if (session) dag_destroy(session);
        if (!directory.empty()) std::filesystem::remove_all(directory);
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
