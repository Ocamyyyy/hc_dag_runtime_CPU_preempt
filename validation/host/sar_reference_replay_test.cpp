#include "applications/csa.h"
#include "runtime/dispatcher.h"
#include "scheduling/scheduler.h"
#include "icraft-xir/utils/json.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <set>
#include <linux/memfd.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

extern "C" int sha256_fd(int,char[65]);
namespace {
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
int64_t now() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
template<class Predicate> void until(Predicate predicate) {
    const auto limit = now()+2000000;
    while (!predicate()) { if (now()>limit) throw std::runtime_error("completion timeout"); std::this_thread::yield(); }
}
std::shared_ptr<BufferStorage> reference_value() {
    const int descriptor = static_cast<int>(syscall(SYS_memfd_create,"reference-unit",MFD_CLOEXEC|MFD_ALLOW_SEALING));
    const uint64_t value = 42;
    check(descriptor>=0 && write(descriptor,&value,8)==8,"reference fixture create");
    check(fcntl(descriptor,F_ADD_SEALS,F_SEAL_WRITE|F_SEAL_GROW|F_SEAL_SHRINK|F_SEAL_SEAL)==0,"kernel read-only sealing");
    auto buffer = BufferStorage::from_sealed_file(descriptor);
    check(buffer && !buffer->write(0,&value,8) && pwrite(descriptor,&value,8,0)<0,"reference cannot be overwritten");
    close(descriptor); buffer->validity=BufferValidity::VALID; return buffer;
}

void file_reference() {
    ExecutionTiming timing;timing.reference_read_us=43;
    check(execution_timing_tags(timing).at("reference_read_us")=="43","reference read time exported without adding it to total API");
    char path[]="/tmp/hc-read-only-reference-XXXXXX";
    const auto writer=mkstemp(path);const uint64_t value=73;
    check(writer>=0&&write(writer,&value,8)==8,"file reference fixture");
    const auto reader=open(path,O_RDONLY|O_CLOEXEC);
    auto buffer=BufferStorage::from_read_only_file(reader);close(reader);
    check(buffer&&buffer->read_only()&&buffer->capacity()==8&&buffer->bytes.empty(),"no anonymous copy for file reference");
    uint64_t actual=0;check(buffer->read(0,&actual,8)&&actual==value&&!buffer->write(0,&value,8),"read-only reference IO");
    check(ftruncate(writer,4)==0&&!buffer->read(0,&actual,8)&&!buffer->backing_unchanged(),"changed reference rejected");
    close(writer);unlink(path);
}
class GatedBackend final : public ExecutionBackend {
public:
    bool initialize() override { return true; }
    std::string backend_name() const override { return "HOST_INTERFACE_ONLY_NOT_FPGA"; }
    bool is_preemptable() const override { return false; }
    SubmitStatus submit(ExecutionRequest request, CompletionCallback callback) override {
        std::lock_guard<std::mutex> lock(mutex);
        if (closed) return SubmitStatus::CLOSED;
        if (completion) return SubmitStatus::RESOURCE_BUSY;
        auto data=std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        if (!data || !callback) return SubmitStatus::INVALID_REQUEST;
        lease=std::make_unique<BufferLease>();
        if (lease->acquire(*data)!=SubmitStatus::ACCEPTED) return SubmitStatus::INVALID_REQUEST;
        work=std::move(request); completion=std::move(callback); accepted=true;
        return SubmitStatus::ACCEPTED;
    }
    void finish(bool success) {
        CompletionCallback callback; ExecutionRequest request;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!completion) return;
            request=work; callback=std::move(completion);
            const auto data=std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
            const uint64_t actual=99;
            if (success) check(data->outputs[0].storage->write(0,&actual,8),"actual unit producer output");
            lease->finish(success,!success); lease.reset();
        }
        ExecutionResult result;
        result.request_id=request.request_id; result.job_id=request.job_id; result.node_id=request.node_id;
        result.actual_target=request.target; result.status=success?ExecutionStatus::SUCCEEDED:ExecutionStatus::FAILED;
        result.error_code=success?0:9009; result.completed_frames=success?1:0;
        result.start_time_us=result.end_time_us=now();
        callback(std::move(result));
    }
    void shutdown() override { { std::lock_guard<std::mutex> lock(mutex); closed=true; } finish(false); }
    std::atomic<bool> accepted{false};
private:
    bool closed{false}; std::mutex mutex;
    CompletionCallback completion; ExecutionRequest work; std::unique_ptr<BufferLease> lease;
};

void flow(bool replay, bool succeed) {
    const auto cores=available_cpu_cores(); check(cores.size()>=3,"three available cores required");
    auto registry=std::make_shared<ExecutionRegistry>();
    check(registry->add_function({9001,"real-unit-add","unit",{},{"u64"},{"u64"}}),"unit definition");
    std::atomic<unsigned> executions{0};
    check(registry->add_implementation({9001,NodeType::CPU,"real-add-not-sar-emulation",[&](const ExecutionRequest& request) {
        const auto data=std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        uint64_t value=0; check(data->inputs[0].storage->read(0,&value,8),"consumer input"); ++value;
        check(data->outputs[0].storage->write(0,&value,8),"actual consumer compute");
        if (request.node_id=="consumer") ++executions;
        ExecutionResult result; result.status=ExecutionStatus::SUCCEEDED; result.completed_frames=1; return result;
    }}),"unit real CPU binding");
    check(registry->add_capability({0,ResourceKind::CPU,cores[0],-1,9001,-1,"cpu-unit",{}}) && registry->freeze(),"unit resource");
    RuntimeManager manager(cores[2]);
    auto dispatcher=std::make_shared<Dispatcher>(&manager);
    auto producer=std::make_shared<GatedBackend>();
    auto worker=std::make_shared<CpuWorker>(cores[0]);
    auto cpu=std::make_shared<CpuBackend>(worker,registry); check(cpu->initialize(),"CPU initialization");
    dispatcher->register_execution_backend(10,producer); dispatcher->register_execution_backend(0,cpu);
    manager.set_dispatcher(dispatcher); manager.set_scheduler(std::make_shared<BaselineScheduler>());
    auto actual=std::make_shared<BufferStorage>(8), output=std::make_shared<BufferStorage>(8), reference=reference_value();
    auto input=std::make_shared<InvocationPayload>(), consume=std::make_shared<InvocationPayload>();
    input->outputs={{"actual","u64",actual,0,8,BufferAccess::WRITE}};
    consume->contract_version="unit";
    consume->inputs={{"input","u64",replay?reference:actual,0,8,BufferAccess::READ}};
    consume->outputs={{"output","u64",output,0,8,BufferAccess::WRITE}};
    if (replay) consume->lifetime_dependencies={{"actual-edge","u64",actual,0,8,BufferAccess::READ}};
    consume->trace_tags={{"sar_mode",replay?"ReferenceReplay":"Normal"},{"reference_used_as_completion","false"}};
    TaskTemplate task{};
    task.task_id="unit-replay-control-not-sar-hardware"; task.task_priority=0; task.criticality=Criticality::HI;
    task.period_us=task.deadline_us=2000000;
    NodeTemplate first{}, second{};
    first.node_id="producer"; first.task_id=task.task_id; first.node_type=NodeType::FPGA;
    first.assigned_resource_id=10; first.function_id=9000; first.successors={"consumer"};
    second.node_id="consumer"; second.task_id=task.task_id; second.node_type=NodeType::CPU;
    second.assigned_resource_id=0; second.assigned_cpu_core=cores[0]; second.function_id=9001; second.predecessors={"producer"};
    task.nodes={first,second}; task.edges={{"producer","consumer"}};
    RuntimeEvent release; release.type=EventType::JOB_RELEASE; release.job_id="unit";
    release.task_template=std::make_shared<TaskTemplate>(task); release.node_payloads={{"producer",input},{"consumer",consume}};
    manager.start(); manager.post_event(release); until([&] { return producer->accepted.load(); });
    auto probe_payload=std::make_shared<InvocationPayload>(*consume);
    probe_payload->inputs[0].storage=reference;
    probe_payload->lifetime_dependencies.clear();
    probe_payload->outputs[0].storage=std::make_shared<BufferStorage>(8);
    auto probe_node=second; probe_node.node_id="barrier"; probe_node.task_id="barrier"; probe_node.predecessors.clear();
    auto probe_task=task; probe_task.task_id="barrier"; probe_task.nodes={probe_node}; probe_task.edges.clear();
    RuntimeEvent probe; probe.type=EventType::JOB_RELEASE; probe.job_id="barrier";
    probe.task_template=std::make_shared<TaskTemplate>(probe_task); probe.node_payloads={{"barrier",probe_payload}};
    manager.post_event(probe);
    until([&] { return manager.get_job_outcome("barrier").has_value(); });
    check(executions==0,"valid preloaded input must not release successor before real completion event");
    producer->finish(succeed);
    until([&] { return manager.get_job_outcome("unit").has_value(); }); manager.stop();
    const auto outcome=manager.get_job_outcome("unit");
    check(outcome->state==(succeed?JobState::COMPLETED:JobState::FAILED),"real failure is not masked by reference");
    check(executions==(succeed?1u:0u),"successor advances once only on successful physical/interface completion");
    if (succeed) {
        uint64_t value=0, previous=0;
        check(output->read(0,&value,8) && value==(replay?43u:100u),"reference changes input, not actual output publication");
        check(actual->read(0,&previous,8) && previous==99,"actual output not replaced by reference");
        check(outcome->node_traces.at("consumer").backend_name=="CpuBackend","actual backend recorded");
    }
    check(reference->validity==BufferValidity::VALID,"immutable reference is not a device output");
}

void assets(const std::string& root) {
    const auto refs=SarReferenceData::load(root+"/config/applications/csa/references/manifest.json",root+"/data");
    check(refs->loaded_bytes==364392160&&refs->resident_copy_bytes==0,"all assets verified without a memfd copy");
    char temporary[]="/tmp/hc-sar-replay-XXXXXX";
    check(mkdtemp(temporary)!=nullptr,"temporary Job output root");
    const auto directory=std::filesystem::path(temporary);
    auto normal=bind_sar_payloads(root+"/data/sar",(directory/"normal").string(),false,SarDataMode::Normal,refs);
    auto replay=bind_sar_payloads(root+"/data/sar",(directory/"replay").string(),false,SarDataMode::ReferenceReplay,refs);
    check(normal.size()==31 && replay.size()==31,"both modes keep all 31 nodes");
    const auto get=[](const auto& jobs,const std::string& node) { return std::dynamic_pointer_cast<const InvocationPayload>(jobs.at(node)); };
    check(get(normal,"S3_0")->inputs[0].storage==get(normal,"S2_0")->outputs[0].storage,"Normal uses actual predecessor output");
    check(get(replay,"S3_0")->inputs[0].storage!=get(replay,"S2_0")->outputs[0].storage &&
          get(replay,"S3_0")->inputs[0].storage->read_only(),"Replay reference and actual output isolated");
    auto merge=std::make_shared<InvocationPayload>(*get(replay,"S11_Merge"));
    check(merge->lifetime_dependencies.size()==1,"Replay retains actual edge lease without reading its values");
    merge->lifetime_dependencies.clear();
    const auto core=available_cpu_cores().front();
    auto registry=std::make_shared<ExecutionRegistry>(); check(register_csa_cpu_functions(*registry,0,core) && registry->freeze(),"real CPU merge registration");
    ExecutionRequest request; request.target={NodeType::CPU,0,core,-1,220,-1}; request.payload=merge;
    request.request_id=1; request.job_id="layout-unit"; request.node_id="S11_Merge";
    CpuBackend backend(std::make_shared<CpuWorker>(core),registry); check(backend.initialize(),"real CPU Backend merge startup");
    std::promise<ExecutionResult> completed;
    check(backend.submit(request,[&](ExecutionResult result) { completed.set_value(std::move(result)); })==SubmitStatus::ACCEPTED,"real CPU Backend accepts S11");
    const auto result=completed.get_future().get(); backend.shutdown();
    check(result.status==ExecutionStatus::SUCCEEDED && result.completed_frames==1,"real existing zero-pad transpose kernel executes S11");
    check(result.timing.reference_read_us==-1,"layout read/compute/write cannot be falsely split into disk-only time");
    char hash[65]{}; check(sha256_fd(merge->outputs[0].storage->file_descriptor(),hash)==0,"actual S11 output hash");
    std::ifstream stream(root+"/config/applications/csa/references/manifest.json");
    const auto catalog=nlohmann::json::parse(stream);
    check(catalog.at("assets").at("S11_Merge").at("sha256")==hash,"S11 actual CPU result matches independent lossless reference derivation");
    std::cout<<"REFERENCE_ASSETS bytes="<<refs->loaded_bytes<<" preload_us="<<refs->preload_us<<" S11_layout_match=1 no_FFT_or_hardware_executed\n";
    std::filesystem::remove_all(directory);
}
}

void cached_output_archive(bool complete=true){
    char directory[]="/tmp/hc-sar-cache-XXXXXX";
    check(mkdtemp(directory)!=nullptr,"private cache fixture");
    const auto path=std::filesystem::path(directory)/"s7_output.bin";
    const int descriptor=open(path.c_str(),O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    check(descriptor>=0&&ftruncate(descriptor,33554432)==0,"sparse archive target");
    auto target=BufferStorage::from_file(descriptor);close(descriptor);
    SarReferenceData references;references.prepare_bounded_outputs(available_cpu_cores().back());
    std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>> payloads;
    for(unsigned index=0;index<4;++index){
        auto payload=std::make_shared<InvocationPayload>();
        payload->outputs={{"s7_output","unit",target,index*8388608u,8388608,BufferAccess::WRITE}};
        payloads["S7_"+std::to_string(index)]=payload;
    }
    references.bind_cached_outputs(payloads,directory);
    auto cached=std::dynamic_pointer_cast<const InvocationPayload>(payloads.at("S7_0"))->outputs[0].storage;
    check(cached!=target&&cached->capacity()==33554432,"actual output is private RAM, not frozen reference");
    const uint64_t actual=12345;check(cached->write(0,&actual,sizeof actual),"fixture actual write");
    if(complete)cached->validity=BufferValidity::VALID;
    payloads.clear();check(references.finish_archive(),"archive drains after context release");
    uint64_t observed=0;check(target->read(0,&observed,8)&&observed==actual,"actual RAM data, not reference result, archived");
    std::ifstream receipt(path.string()+".archive.json");const auto report=nlohmann::json::parse(receipt);
    check(report.at("archived").get<bool>()&&report.at("compute_output_complete").get<bool>()==complete,"archive completion explicit");
    check(references.archive_healthy()&&references.outputs_complete()==complete,"successful IO is independent of aborted computation");
    std::filesystem::remove_all(directory);
}

void cached_output_reuse(){
    char directory[]="/tmp/hc-sar-slots-XXXXXX";check(mkdtemp(directory)!=nullptr,"slot fixture");
    const auto path=std::filesystem::path(directory)/"s7_output.bin";
    const int descriptor=open(path.c_str(),O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    check(descriptor>=0&&ftruncate(descriptor,33554432)==0,"slot target");
    auto target=BufferStorage::from_file(descriptor);close(descriptor);
    SarReferenceData references;references.prepare_bounded_outputs(available_cpu_cores().back(),1);
    const auto payload=[&]{auto invocation=std::make_shared<InvocationPayload>();
        invocation->outputs={{"s7_output","unit",target,0,33554432,BufferAccess::WRITE}};
        return std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>{{"S7_0",invocation}};};
    for(unsigned job=0;job<6;++job){
        auto current=payload();bool bound=false;
        const auto capacity_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
        while(!bound&&std::chrono::steady_clock::now()<capacity_deadline){
            try{references.bind_cached_outputs(current,directory);bound=true;}
            catch(const std::runtime_error& error){
                if(std::string(error.what()).find("SAR output capacity exhausted")!=0)throw;
                std::this_thread::yield();
            }
        }
        check(bound,"capacity released after actual storage destructor, not just weak_ptr expiration");
        auto buffer=std::dynamic_pointer_cast<const InvocationPayload>(current.at("S7_0"))->outputs[0].storage;
        buffer->validity=BufferValidity::VALID;std::weak_ptr<BufferStorage> retained=buffer;
        bool rejected=false;try{auto competing=payload();references.bind_cached_outputs(competing,directory);}catch(const std::runtime_error&){rejected=true;}
        check(rejected,"a live or archived output keeps its bounded capacity token");
        buffer.reset();current.clear();
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
        while(!retained.expired()&&std::chrono::steady_clock::now()<deadline)std::this_thread::yield();
        check(retained.expired(),"completed archive releases buffer and capacity for the next Job");
    }
    check(references.finish_archive(),"six Jobs safely reuse one bounded output slot");std::filesystem::remove_all(directory);
}

int main(int argc,char** argv) {
    try {
        file_reference();
        auto immutable=reference_value();
        InvocationPayload illegal;
        illegal.outputs={{"cannot-write","u64",immutable,0,8,BufferAccess::WRITE}};
        BufferLease lease;
        check(lease.acquire(illegal)==SubmitStatus::INVALID_REQUEST,"reference cannot be leased as an output");
        bool missing=false;
        try { bind_sar_payloads("/absent","/absent",false,SarDataMode::ReferenceReplay); }
        catch (const std::invalid_argument&) { missing=true; }
        check(missing,"Replay fails closed without reference cache; no Normal fallback");
        const auto task=build_sar_task(CsaMapping::M3,0,0,30,120000000);
        check(task.nodes.size()==31 && task.edges.size()==36,"latest SAR graph");
        if (argc>=2) {
            std::ifstream stream(std::string(argv[1])+"/config/scheduling/chapter4/contracts/hard_sar/graph.json");
            const auto graph=nlohmann::json::parse(stream);
            std::set<std::pair<std::string,std::string>> expected;
            for (const auto& edge : graph.at("edges")) expected.emplace(edge.at("source").get<std::string>(),edge.at("target").get<std::string>());
            check(expected==std::set<std::pair<std::string,std::string>>(task.edges.begin(),task.edges.end()),"same frozen 36 dependency edges in both data modes");
        }
        cached_output_archive();cached_output_archive(false);cached_output_reuse();flow(false,true); flow(true,true); flow(true,false);
        if (argc==3 && std::string(argv[2])=="--verify-assets") assets(argv[1]);
        std::cout<<"SAR reference input/control tests PASS; not FPGA/numerical-image acceptance\n"; return 0;
    } catch (const std::exception& error) { std::cerr<<"REPLAY FAIL: "<<error.what()<<'\n'; return 1; }
}
