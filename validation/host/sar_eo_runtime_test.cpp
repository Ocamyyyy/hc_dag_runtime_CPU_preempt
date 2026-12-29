#include "applications/csa.h"
#include "applications/eo.h"
#include "backend/npu_backend.h"
#include "backend/fpga_backend.h"
#include "device/linux_fpga_manager_driver.h"
#include "device/fpga_session_guard.h"
#include "runtime/cpu_topology.h"
#include "runtime/dispatcher.h"
#include "scheduling/scheduler.h"
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <sched.h>
#include <stdexcept>
#include <unistd.h>
#include <algorithm>

namespace {
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
class ControlledDriver : public IFpgaDeviceDriver {
public:
    bool initialize() override { return true; }
    bool configure_async(ReconfigurationRequest, CompletionCallback) override { return false; }
    bool reset_rp(int, int) override { return false; }
    bool execute_async(ExecutionRequest request, CompletionCallback callback) override {
        std::lock_guard<std::mutex> lock(mutex);
        if (closed || pending) return false;
        work = std::move(request); completion = std::move(callback); pending = true;
        return true;
    }
    bool started() { std::lock_guard<std::mutex> lock(mutex); return pending; }
    void finish(bool success) {
        CompletionCallback callback;
        ExecutionRequest request;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!pending) return;
            request = work; callback = std::move(completion); pending = false;
        }
        auto data = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        uint64_t sum = 0;
        for (const auto& input : data->inputs) {
            std::vector<uint32_t> values(input.length / 4);
            check(input.storage->read(input.offset, values.data(), input.length), "test driver input");
            for (auto value : values) sum += value;
        }
        if (success) check(data->outputs[0].storage->write(0, &sum, 8), "test driver output");
        FpgaDriverResult result;
        result.success = success; result.completed_frames = success ? 1 : 0;
        result.start_time_us = result.end_time_us = now_us();
        result.error_code = success ? 0 : 9999;
        callback(std::move(result));
    }
    void shutdown() override { { std::lock_guard<std::mutex> lock(mutex); closed = true; } finish(false); }
    std::mutex mutex;
    bool closed{false}, pending{false};
    ExecutionRequest work;
    CompletionCallback completion;
};

std::shared_ptr<InvocationPayload> payload(std::vector<BufferView> inputs, std::vector<BufferView> outputs) {
    auto result = std::make_shared<InvocationPayload>();
    result->contract_version = "test-interface-only";
    result->inputs = std::move(inputs); result->outputs = std::move(outputs);
    return result;
}

void runtime_test(const RuntimeCpuTopology& topology, bool succeed) {
    auto registry = std::make_shared<ExecutionRegistry>();
    check(registry->add_function({900,"unit.real.cpu.root","test-interface-only",{},{},{"words"}}),"CPU definition");
    check(registry->add_function({901,"unit.npu.interface.not.yolo","test-interface-only",{}, {"words","words"},{"sum"}}),"NPU definition");
    check(registry->add_function({902,"unit.real.cpu.consumer","test-interface-only",{}, {"sum"},{"sum"}}),"consumer definition");
    std::atomic<unsigned> roots{0}, consumers{0};
    check(registry->add_implementation({900,NodeType::CPU,"actual-unit-arithmetic",[&](const ExecutionRequest& request) {
        const auto data = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        std::vector<uint32_t> values(64);
        for (unsigned index = 0; index < values.size(); ++index) values[index] = index + 1;
        check(sched_getcpu() == request.target.cpu_core,"actual compute CPU");
        check(data->outputs[0].storage->write(0, values.data(), 256),"root arithmetic output");
        ++roots;
        ExecutionResult result; result.status = ExecutionStatus::SUCCEEDED; result.completed_frames = 1; return result;
    }}),"CPU implementation");
    check(registry->add_implementation({901,NodeType::NPU,"software-interface-driver-only",{}}),"NPU binding");
    check(registry->add_implementation({902,NodeType::CPU,"actual-unit-consumer",[&](const ExecutionRequest& request) {
        const auto data = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        uint64_t sum = 0;
        check(data->inputs[0].storage->read(0,&sum,8) && sum == 4160,"actual Buffer handoff");
        sum *= 2;
        check(data->outputs[0].storage->write(0,&sum,8),"consumer output");
        ++consumers;
        ExecutionResult result; result.status = ExecutionStatus::SUCCEEDED; result.completed_frames = 1; return result;
    }}),"consumer implementation");
    for (unsigned slot = 0; slot < 2; ++slot) {
        for (int function : {900,902})
            check(registry->add_capability({static_cast<int>(slot),ResourceKind::CPU,
                topology.compute_cores[slot],-1,function,-1,"cpu"+std::to_string(slot),{}}),"CPU capability");
    }
    check(registry->add_capability({50,ResourceKind::STATIC_NPU,-1,-1,901,-1,"shared-unit-device",{}}),"static NPU capability");
    check(registry->freeze(),"registry freeze");
    RuntimeManager manager(topology.control_core);
    auto dispatcher = std::make_shared<Dispatcher>(&manager);
    auto scheduler = std::make_shared<BaselineScheduler>();
    manager.set_dispatcher(dispatcher); manager.set_scheduler(scheduler);
    for (unsigned slot = 0; slot < 2; ++slot) {
        auto worker = std::make_shared<CpuWorker>(topology.compute_cores[slot]);
        auto backend = std::make_shared<CpuBackend>(worker,registry);
        check(backend->initialize(),"two real CPU Workers initialize");
        dispatcher->register_execution_backend(static_cast<int>(slot),backend);
    }
    auto driver = std::make_shared<ControlledDriver>();
    auto npu = std::make_shared<NpuBackend>(driver,registry);
    check(npu->initialize(),"software-only NPU interface initialize");
    dispatcher->register_execution_backend(50,npu);
    auto upper = std::make_shared<BufferStorage>(256), lower = std::make_shared<BufferStorage>(256);
    auto sum = std::make_shared<BufferStorage>(8), output = std::make_shared<BufferStorage>(8);
    TaskTemplate task{};
    task.task_id = "unit-not-sar-not-eo"; task.task_priority = 1; task.deadline_us = task.period_us = 2000000;
    task.max_active_jobs = 1;
    const std::array<const char*,4> names{{"upper","lower","device","consumer"}};
    for (unsigned index = 0; index < 4; ++index) {
        NodeTemplate node{};
        node.node_id = names[index]; node.task_id = task.task_id;
        node.node_type = index == 2 ? NodeType::NPU : NodeType::CPU;
        node.function_id = index == 2 ? 901 : index == 3 ? 902 : 900;
        node.assigned_resource_id = index == 2 ? 50 : index == 1 ? 1 : 0;
        node.assigned_cpu_core = topology.compute_cores[index == 1 ? 1 : 0];
        task.nodes.push_back(node);
    }
    for (auto edge : std::vector<std::pair<unsigned,unsigned>>{{0,2},{1,2},{2,3}}) {
        task.nodes[edge.first].successors.push_back(names[edge.second]);
        task.nodes[edge.second].predecessors.push_back(names[edge.first]);
        task.edges.emplace_back(names[edge.first],names[edge.second]);
    }
    RuntimeEvent release;
    release.type = EventType::JOB_RELEASE; release.job_id = succeed ? "success" : "failure";
    release.task_template = std::make_shared<TaskTemplate>(task);
    release.node_payloads["upper"] = payload({},{{"upper","words",upper,0,256,BufferAccess::WRITE}});
    release.node_payloads["lower"] = payload({},{{"lower","words",lower,0,256,BufferAccess::WRITE}});
    release.node_payloads["device"] = payload({{"upper","words",upper,0,256,BufferAccess::READ},
        {"lower","words",lower,0,256,BufferAccess::READ}},{{"sum","sum",sum,0,8,BufferAccess::WRITE}});
    release.node_payloads["consumer"] = payload({{"sum","sum",sum,0,8,BufferAccess::READ}},
        {{"output","sum",output,0,8,BufferAccess::WRITE}});
    auto held = registry->try_acquire_domain({NodeType::NPU,50,-1,-1,901,-1});
    check(static_cast<bool>(held),"hold device domain for Busy admission");
    manager.start();
    manager.post_event(release);
    auto second = release;
    second.job_id = "context-wait";
    if (succeed) manager.post_event(second);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (roots != 2 && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    check(roots == 2 && !driver->started() && !manager.get_job_outcome(release.job_id),"Busy retains ready node without failing job");
    held.reset();
    while (!driver->started() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    check(driver->started() && consumers == 0,"CPU fan-in precedes device and consumer waits");
    check(roots == 2,"next Job context waits without blocking the active Job's CPU successors");
    driver->finish(succeed);
    while (!manager.get_job_outcome(release.job_id) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    if (succeed) {
        while (!driver->started() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        check(roots==4 && driver->started(),"deferred Job context admitted after predecessor Job retires");
        driver->finish(true);
        while (!manager.get_job_outcome(second.job_id) && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        const auto next = manager.get_job_outcome(second.job_id);
        check(next && next->state==JobState::COMPLETED,"deferred Job progresses normally");
    }
    manager.stop();
    const auto outcome = manager.get_job_outcome(release.job_id);
    check(outcome.has_value(),"job outcome available");
    check(outcome->state == (succeed ? JobState::COMPLETED : JobState::FAILED),"success/failure propagation");
    check(consumers == (succeed ? 2u : 0u),"failure never starts consumer");
    const auto binding = manager.control_binding();
    check(binding.error == 0 && binding.actual == topology.control_core,"actual control CPU");
    for (const auto& name : {"upper","lower"}) {
        const auto& trace = outcome->node_traces.at(name);
        check(trace.actual_cpu_core == trace.assigned_core && trace.actual_cpu_core != binding.actual,"compute/control separation");
        check(trace.request_id != 0 && trace.completed_frames == 1,"structured execution Trace");
    }
    std::cout << "THREE_CORE control=" << binding.actual << " workers=" << topology.compute_cores[0]
              << ',' << topology.compute_cores[1] << " job=" << release.job_id << " completed=" << outcome->completed_nodes << '\n';
}

void model_and_sdk_test(const RuntimeCpuTopology& topology) {
    const auto sar = build_csa_task(CsaMapping::M3,0,topology.compute_cores[0],30,30000000);
    EoMapping mapping; mapping.cpu_cores = topology.compute_cores;
    const auto eo = build_eo_task(mapping);
    const auto soft = build_soft_eo_task(mapping);
    check(sar.nodes.size()==30 && sar.edges.size()==32 && eo.nodes.size()==7 && eo.edges.size()==7,"two distinct real DAG models");
    check(soft.nodes.size()==5 && soft.edges.size()==4 && soft.task_id!=eo.task_id &&
          soft.find_node("E2_NPU")->function_id!=eo.find_node("NPU")->function_id,"two distinct inference tasks, not two test images");
    check(eo.find_node("ImageMake_0")->predecessors==eo.find_node("ImageMake_1")->predecessors,"independent image siblings");
    auto registry = std::make_shared<ExecutionRegistry>();
    check(register_eo_functions(*registry,mapping,{}) && registry->freeze(),"EO definitions without fabricated implementations");
    check(!registry->implementation(330,NodeType::NPU),"missing native SDK capability refused on host");
    auto session = std::make_shared<EoSession>("must-not-be-created");
    check(!session->initialize(),"host has no emulated NPU session");
    char temporary[]="/tmp/hc-csa-bind-XXXXXX";
    check(mkdtemp(temporary)!=nullptr,"temporary binding directory");
    const auto input = std::filesystem::path(temporary)/"shape-fixtures-only-not-SAR-data";
    std::filesystem::create_directory(input);
    for (const auto& entry : std::map<std::string,uint64_t>{{"S2_input.bin",24576000},
             {"phase1.bin",24576000},{"phase2.bin",33554432},{"phase3.bin",24576000},{"gains.bin",12000}}) {
        const auto path = input/entry.first;
        std::ofstream stream(path,std::ios::binary);
        check(bool(stream),"create software-only Buffer shape fixture");
        stream.close();
        std::filesystem::resize_file(path,entry.second);
    }
    const auto output = std::filesystem::path(temporary)/"outputs";
    const auto bindings = bind_csa_payloads(input.string(),output.string(),true);
    check(bindings.size()==30,"frozen SAR payload binding count");
    const auto first = std::dynamic_pointer_cast<const InvocationPayload>(bindings.at("S2_0"));
    const auto later = std::dynamic_pointer_cast<const InvocationPayload>(bindings.at("S2_1"));
    check(first->outputs[0].storage==later->outputs[0].storage && later->outputs[0].offset==750*8192,"one shared file with global Batch offsets");
    const auto last = std::dynamic_pointer_cast<const InvocationPayload>(bindings.at("S10_3"));
    check(last->outputs.size()==2 && last->outputs[1].offset==9000,"actual gain metadata retained");
    std::filesystem::remove_all(temporary);
}

void soft_cpu_test(const RuntimeCpuTopology& topology) {
    struct SoftBox { uint16_t x0,y0,x1,y1,cls; };
    struct SoftDetection { SoftBox box; float score; unsigned index; };
    static_assert(sizeof(SoftDetection)==20,"soft EO detection contract");
    EoMapping mapping;mapping.cpu_cores=topology.compute_cores;
    auto registry=std::make_shared<ExecutionRegistry>();
    check(register_soft_eo_cpu_functions(*registry,mapping)&&registry->freeze(),"register independent soft EO CPU operators");
    check(!registry->implementation(420,NodeType::NPU)&&!registry->implementation(410,NodeType::FPGA),
          "unported soft native Session is rejected, not aliased to hard EO");
    auto worker=std::make_shared<CpuWorker>(topology.compute_cores[0]);
    CpuBackend backend(worker,registry);check(backend.initialize(),"soft CPU Backend");
    uint64_t identity=1;
    const auto run=[&](int function,std::shared_ptr<InvocationPayload> data) {
        ExecutionRequest request;request.request_id=identity++;request.job_id="soft-cpu-unit";request.node_id="operator";
        request.target={NodeType::CPU,0,topology.compute_cores[0],-1,function,-1};request.payload=std::move(data);
        std::promise<ExecutionResult> completed;
        check(backend.submit(request,[&](ExecutionResult result){completed.set_value(result);})==SubmitStatus::ACCEPTED,"soft operator accepted");
        check(completed.get_future().get().status==ExecutionStatus::SUCCEEDED,"soft real CPU operation succeeds");
        while(!worker->is_idle())std::this_thread::yield();
    };
    auto wide=std::make_shared<BufferStorage>(1802240),tensor=std::make_shared<BufferStorage>(901120);
    wide->validity=BufferValidity::VALID;
    for(std::size_t index=0;index<901120;++index)wide->bytes[2*index]=128;
    auto image=std::make_shared<InvocationPayload>();image->contract_version="soft-eo-graph-v1";
    image->inputs={{"wide","soft-eo.bgrx.s16",wide,0,1802240,BufferAccess::READ}};
    image->outputs={{"tensor","soft-eo.c4.i8",tensor,0,901120,BufferAccess::WRITE}};
    run(410,image);
    check(std::all_of(tensor->bytes.begin(),tensor->bytes.end(),[](uint8_t value){return value==0;}),"original soft mean/Q10 quantizer, no hard-EO LUT");
    auto decode=std::make_shared<InvocationPayload>();decode->contract_version="soft-eo-graph-v1";
    const std::array<uint64_t,3> sizes{{1351680,337920,84480}};
    const std::array<const char*,3> formats{{"soft-eo.c32.44x80","soft-eo.c32.22x40","soft-eo.c32.11x20"}};
    for(unsigned index=0;index<3;++index){
        auto head=std::make_shared<BufferStorage>(sizes[index]);head->validity=BufferValidity::VALID;
        std::fill(head->bytes.begin(),head->bytes.end(),static_cast<uint8_t>(-127));
        if(index==0){for(unsigned channel=0;channel<4;++channel)head->bytes[channel]=0;head->bytes[4]=head->bytes[5]=60;}
        decode->inputs.push_back({"head",formats[index],head,0,sizes[index],BufferAccess::READ});
    }
    auto candidates=std::make_shared<BufferStorage>(163848);
    decode->outputs={{"boxes","soft-eo.b1.detections.abi1",candidates,0,163848,BufferAccess::WRITE}};
    run(430,decode);
    uint64_t count=0;std::memcpy(&count,candidates->bytes.data(),8);
    check(count==1,"real frozen 80-class Decode, synthetic unit input only");
    const SoftDetection boxes[2]{{{0,0,10,10,0},.9f,0},{{0,0,10,10,1},.8f,1}};
    count=2;std::memcpy(candidates->bytes.data(),&count,8);std::memcpy(candidates->bytes.data()+8,boxes,sizeof(boxes));
    auto nms=std::make_shared<InvocationPayload>();nms->contract_version="soft-eo-graph-v1";
    auto kept=std::make_shared<BufferStorage>(163848);
    nms->inputs={{"boxes","soft-eo.b1.detections.abi1",candidates,0,163848,BufferAccess::READ}};
    nms->outputs={{"kept","soft-eo.b1.detections.abi1",kept,0,163848,BufferAccess::WRITE}};
    run(440,nms);std::memcpy(&count,kept->bytes.data(),8);
    check(count==2,"soft class-aware NMS preserves different classes; not hard single-class float NMS");
    auto encoded=std::make_shared<BufferStorage>(16);encoded->validity=BufferValidity::VALID;
    const auto formal_graph=build_soft_eo_formal_task(mapping);
    auto formal_payloads=bind_soft_eo_formal_payloads(encoded);
    check(formal_graph.nodes.size()==6&&formal_graph.edges.size()==5&&formal_payloads.size()==6,"formal soft six-node graph");
    const auto mutable_payload=[&](const char* name) {
        return std::make_shared<InvocationPayload>(*std::dynamic_pointer_cast<const InvocationPayload>(formal_payloads.at(name)));
    };
    auto mask=mutable_payload("E4_NMS"),gather=mutable_payload("E5_RESULT");
    mask->inputs[0].storage=candidates;gather->inputs[0].storage=candidates;
    run(441,mask);run(450,gather);
    const auto output=gather->outputs[0].storage;
    std::memcpy(&count,output->bytes.data(),8);check(count==2,"separate mask and actual gather");
    struct SoftResult {uint32_t original_index,cls;float score;uint16_t model[4];uint32_t source[4];};
    static_assert(sizeof(SoftResult)==36,"soft result ABI");
    SoftResult record{};std::memcpy(&record,output->bytes.data()+8,sizeof(record));
    check(record.cls==0&&record.source[2]==30&&record.source[3]==42,"frozen crop/stride source-coordinate delivery");
    count=0;std::memcpy(candidates->bytes.data(),&count,8);
    run(441,mask);run(450,gather);std::memcpy(&count,output->bytes.data(),8);
    check(count==0,"zero detections is a valid result, not a fake inference");
    backend.shutdown();
    std::cout<<"SOFT_EO_CPU ImageMake/Decode/NMS/Mask/Result PASS; graph=6/5; native NPU/FPGA not bound\n";
}

void manager_test(int core) {
    char temporary[]="/tmp/hc-manager-XXXXXX";
    check(mkdtemp(temporary)!=nullptr,"manager temporary directory");
    const std::filesystem::path directory(temporary);
    for (const auto& name : {"flags","firmware","rm.bin"}) std::ofstream(directory/name)<<"";
    std::ofstream(directory/"state")<<"operating\n";
    auto driver = std::make_shared<LinuxFpgaManagerDriver>(std::vector<FpgaFirmwareMapping>{{0,1,1,1,"rm.bin"}},
        LinuxFpgaManagerPaths{directory.string(),directory.string(),core});
    FpgaBackend backend(driver,{{0,1,1,1}});
    check(backend.initialize(),"FPGA Manager temporary-file initialize");
    ReconfigurationRequest request;
    request.configuration_request_id=1;request.resource_id=0;request.rp_id=1;request.function_id=1;request.bitstream_id=1;
    std::promise<ReconfigurationResult> completed;
    check(ffttest_session_claim()==0,"held hardware session");
    check(backend.configure(request,[](ReconfigurationResult){})==ReconfigurationSubmitStatus::DRIVER_REJECTED,
          "CONFIG rejected while physical session held");
    check(backend.get_rp_state(0,1)->state==RpState::UNCONFIGURED,"rejected CONFIG rollback");
    ffttest_session_release();
    check(backend.configure(request,[&](ReconfigurationResult result){completed.set_value(result);})==ReconfigurationSubmitStatus::ACCEPTED,
          "CONFIG accepted after session release");
    const auto result=completed.get_future().get();
    check(result.status==ReconfigurationStatus::SUCCEEDED,"temporary-file CONFIG completes");
    backend.shutdown();
    std::filesystem::remove_all(directory);
}
}

int main() {
    try {
        const auto cores=available_cpu_cores();
        check(cores.size()>=3,"three CPU cores are required; no silent fallback");
        RuntimeCpuTopology topology{cores[2],{{cores[0],cores[1]}},cores[2]};
        if (cores.size() >= 4) topology.housekeeping_core = cores[3];
        topology.validate();
        auto invalid=topology;invalid.compute_cores[1]=invalid.control_core;
        bool refused=false;try { invalid.validate(); } catch(...) { refused=true; }
        check(refused,"overlapping topology rejected");
        RuntimeManager bad(-1); refused=false;try { bad.start(); } catch(...) { refused=true; }
        check(refused,"runtime affinity failure is fatal");
        runtime_test(topology,true);runtime_test(topology,false);
        model_and_sdk_test(topology);
        soft_cpu_test(topology);
        manager_test(topology.device_core);
        std::cout<<"SAR/EO models, three-core runtime, NPU interface and CONFIG regression: PASS; NO BOARD ACCESS\n";
        return 0;
    } catch(const std::exception& error) { std::cerr<<"FAIL: "<<error.what()<<'\n';return 1; }
}
