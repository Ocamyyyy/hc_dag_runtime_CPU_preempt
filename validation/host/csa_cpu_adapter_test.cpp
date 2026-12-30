#include "applications/csa.h"
#include "runtime/cpu_worker.h"
extern "C" {
#include "csa_layout.h"
}
#include <future>
#include <iostream>
#include <sched.h>
#include <stdexcept>
#include <unistd.h>
#include <fcntl.h>

namespace {
void check(bool success, const char* message) {
    if (!success) throw std::runtime_error(message);
}
int core() {
    cpu_set_t cores;
    check(sched_getaffinity(0,sizeof(cores),&cores) == 0,"affinity mask");
    for (int index=0; index<CPU_SETSIZE; ++index) if (CPU_ISSET(index,&cores)) return index;
    throw std::runtime_error("no CPU");
}
std::shared_ptr<BufferStorage> memory(std::size_t size) {
    auto result = std::make_shared<BufferStorage>(size);
    result->validity = BufferValidity::VALID;
    return result;
}
void frame_test(int function,int stage,int samples,int amplitude,int expected,int actual_core,bool file_input=false) {
    auto table = std::make_shared<ExecutionRegistry>();
    check(register_csa_cpu_functions(*table,actual_core,actual_core),"register frozen CPU functions");
    check(table->freeze(),"freeze");
    auto worker = std::make_shared<CpuWorker>(actual_core);
    CpuBackend cpu(worker,table);
    check(cpu.initialize(),"CPU initialize");
    auto data = std::make_shared<InvocationPayload>();
    data->contract_version = "csa-typed-dag-v1";
    data->parameters = {{"stage",stage},{"samples",samples},{"peak_safe",0}};
    const auto bytes = static_cast<std::size_t>(samples)*4;
    auto input = memory(bytes);
    auto output = memory(bytes);
    input->bytes[0]=static_cast<uint8_t>(amplitude);
    input->bytes[1]=static_cast<uint8_t>(amplitude>>8);
    if(file_input) {
        char name[]="/tmp/hc-csa-reference-XXXXXX";
        const int writer=mkstemp(name);
        check(writer>=0&&write(writer,input->bytes.data(),bytes)==static_cast<ssize_t>(bytes),"file-backed reference contents");
        close(writer);const int reader=open(name,O_RDONLY|O_CLOEXEC);unlink(name);
        input=BufferStorage::from_read_only_file(reader);close(reader);
        check(bool(input),"read-only file-backed reference");input->validity=BufferValidity::VALID;
    }
    data->inputs.push_back({"input","le-iq16-natural",input,0,bytes,BufferAccess::READ});
    data->outputs.push_back({"output","le-iq16-natural",output,0,bytes,BufferAccess::WRITE});
    if (function==110 || function==130 || function==150) {
        auto coefficient=memory(bytes);
        for (int index=0; index<samples; ++index) coefficient->bytes[index*4+1]=0x40;
        data->inputs.push_back({"phase","le-complex-q15",coefficient,0,bytes,BufferAccess::READ});
    }
    if (function==160) {
        auto gain=memory(4);
        gain->bytes[0]=32;
        auto actual=memory(4);
        data->inputs.push_back({"gain","le-u32-gain",gain,0,4,BufferAccess::READ});
        data->outputs.push_back({"actual-gain","le-u32-gain",actual,0,4,BufferAccess::WRITE});
    }
    ExecutionRequest request;
    request.request_id=1;
    request.job_id="cpu-single-frame";
    request.node_id="operator";
    request.target={NodeType::CPU,actual_core,actual_core,-1,function,-1};
    request.payload=data;
    std::promise<ExecutionResult> done;
    check(cpu.submit(request,[&](ExecutionResult result){done.set_value(result);})==SubmitStatus::ACCEPTED,"operator accept");
    auto result=done.get_future().get();
    check(result.status==ExecutionStatus::SUCCEEDED,"operator success");
    check(result.completed_frames==1,"whole frame completed");
    check(result.timing.reference_read_us>=0,"reference read API accounted separately without subtracting it from CPU time");
    const int actual=output->bytes[0]+(static_cast<int>(output->bytes[1])<<8);
    check(actual==expected,"real CPU numerical result");
    cpu.shutdown();
    worker->stop();
}

void layout_test() {
    char first[]="/tmp/hc-layout-input-XXXXXX";
    char second[]="/tmp/hc-layout-output-XXXXXX";
    char third[]="/tmp/hc-layout-restored-XXXXXX";
    const int input=mkstemp(first), padded=mkstemp(second), restored=mkstemp(third);
    check(input>=0&&padded>=0&&restored>=0,"layout files");
    unlink(first);unlink(second);unlink(third);
    const csa_layout_geometry geometry{33,35,37,1,1};
    std::vector<uint32_t> values(33*35), result(values.size());
    for(std::size_t index=0;index<values.size();++index)values[index]=static_cast<uint32_t>(index+1);
    check(write(input,values.data(),values.size()*4)==static_cast<ssize_t>(values.size()*4),"layout input");
    check(csa_layout_transform_fds(input,padded,&geometry,0)==0,"real S4 layout core");
    check(csa_layout_transform_fds(padded,restored,&geometry,1)==0,"real S8 layout core");
    check(pread(restored,result.data(),result.size()*4,0)==static_cast<ssize_t>(result.size()*4),"layout readback");
    check(values==result,"tile edge transpose roundtrip");
    close(input);close(padded);close(restored);
}
}

int main() {
    try {
        const auto cpu=core();
        frame_test(100,2,2048,8192,4,cpu);
        frame_test(100,2,2048,8192,4,cpu,true);
        frame_test(2048,2,2048,8192,4,cpu);
        frame_test(120,5,4096,16384,4,cpu);
        frame_test(140,7,4096,512,8,cpu);
        frame_test(160,10,2048,128,2,cpu);
        frame_test(110,3,2048,10,120,cpu);
        frame_test(130,6,4096,10,5,cpu);
        frame_test(150,9,2048,10,5,cpu);
        layout_test();
        for (auto mapping:{CsaMapping::M1,CsaMapping::M2,CsaMapping::M3}) {
            auto task=build_csa_task(mapping,cpu,cpu,30,10000000);
            check(task.nodes.size()==30&&task.edges.size()==32,"frozen DAG size");
            int count=0;
            for(const auto& node:task.nodes) if(node.node_type==NodeType::CPU)++count;
            check(count==(mapping==CsaMapping::M1?10:mapping==CsaMapping::M2?2:30),"frozen mapping counts");
        }
        std::cout<<"CSA CPU operators and frozen graph: PASS (no FPGA execution)\n";
        return 0;
    }catch(const std::exception& error){std::cerr<<"FAIL: "<<error.what()<<'\n';return 1;}
}
