#include "applications/csa.h"
#include "runtime/runtime_diagnostics.h"
extern "C" {
#include "csa_cpu_fft.h"
#include "csa_cpu_gain.h"
#include "csa_cpu_m2.h"
#include "csa_gain16.h"
#include "csa_layout.h"
}
#include <chrono>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <filesystem>
#include "icraft-xir/utils/json.hpp"
#include <fstream>
#include <linux/memfd.h>
#include <sys/syscall.h>
#include <condition_variable>
#include <deque>
#include <thread>
#include "runtime/cpu_topology.h"
#include "runtime/cpu_worker.h"

extern "C" int sha256_fd(int, char[65]);

class SarOutputArchive {
    struct Capacity {std::mutex mutex;unsigned live{0},limit;explicit Capacity(unsigned slots):limit(slots){}};
    struct Slot {
        std::shared_ptr<Capacity> state;
        explicit Slot(std::shared_ptr<Capacity> value):state(std::move(value)){
            std::lock_guard<std::mutex> guard(state->mutex);
            if(state->live>=state->limit)throw std::runtime_error("SAR output capacity exhausted; stop experiment without silently dropping Hard release");
            ++state->live;
        }
        ~Slot(){std::lock_guard<std::mutex> guard(state->mutex);--state->live;}
    };
public:
    struct Work {std::shared_ptr<BufferStorage> source,target;std::string path;bool complete;};
    std::shared_ptr<void> reserve(){
        return std::make_shared<Slot>(capacity_);
    }
    explicit SarOutputArchive(int core,unsigned slots):capacity_(std::make_shared<Capacity>(slots)),target_core_(core),worker_([this,core]{
        const auto affinity=bind_current_thread(core);
        {std::lock_guard<std::mutex> guard(mutex_);actual_core_=affinity.actual;failed_=affinity.error!=0||affinity.actual!=core;started_=true;}
        condition_.notify_all();
        try{for(;;){
            Work work;
            {std::unique_lock<std::mutex> guard(mutex_);condition_.wait(guard,[&]{return closing_||!queue_.empty();});
                if(queue_.empty())break;work=std::move(queue_.front());queue_.pop_front();}
            const auto begin=std::chrono::steady_clock::now();bool good=true;
            std::vector<uint8_t> block(1048576);
            for(uint64_t offset=0;offset<work.source->capacity();){
                const auto bytes=std::min<uint64_t>(block.size(),work.source->capacity()-offset);
                if(!work.source->read(offset,block.data(),bytes)||!work.target->write(offset,block.data(),bytes)){good=false;break;}
                offset+=bytes;
            }
            const auto elapsed=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-begin).count();
            const auto bytes=work.source->capacity();
            std::ofstream receipt(work.path+".archive.json");
            receipt<<nlohmann::json{{"archived",good},{"compute_output_complete",work.complete},
                {"bytes",bytes},{"archive_us",elapsed},{"included_in_node_API",false},
                {"target_core",target_core_},{"actual_core",actual_core_},
                {"physical_computation_simulated",false},{"power_loss_durability_claim",false}}.dump(2)<<'\n';
            receipt.close();
            {std::lock_guard<std::mutex> guard(mutex_);pending_bytes_-=bytes;failed_=failed_||!good||!receipt;incomplete_=incomplete_||!work.complete;++written_;}
            work.source.reset();work.target.reset();
        }}catch(...){std::lock_guard<std::mutex> guard(mutex_);failed_=true;queue_.clear();pending_bytes_=0;}
    }){
        std::unique_lock<std::mutex> guard(mutex_);condition_.wait(guard,[&]{return started_;});
    }
    ~SarOutputArchive(){close();}
    void enqueue(Work work){
        std::lock_guard<std::mutex> guard(mutex_);
        const auto bytes=work.source->capacity();
        if(closing_||failed_||bytes>uint64_t(capacity_->limit)*33554432-pending_bytes_){failed_=true;return;}
        try{queue_.push_back(std::move(work));pending_bytes_+=bytes;condition_.notify_one();}
        catch(...){failed_=true;}
    }
    bool healthy()const{std::lock_guard<std::mutex> guard(mutex_);return !failed_;}
    bool outputs_complete()const{std::lock_guard<std::mutex> guard(mutex_);return !incomplete_;}
    bool close(){
        {std::lock_guard<std::mutex> guard(mutex_);closing_=true;}condition_.notify_all();
        if(worker_.joinable())worker_.join();return healthy();
    }
private:
    std::shared_ptr<Capacity> capacity_;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::deque<Work> queue_;
    uint64_t pending_bytes_{0},written_{0};
    bool started_{false},closing_{false},failed_{false},incomplete_{false};
    int target_core_{-1},actual_core_{-1};
    std::thread worker_;
};

namespace {
struct SarCachedOutput final:ApplicationExecutionContext {
    std::shared_ptr<SarOutputArchive> archive;
    std::shared_ptr<BufferStorage> source,target;
    std::string path;
    ~SarCachedOutput(){archive->enqueue({source,target,path,source->validity==BufferValidity::VALID});}
};
}

bool SarReferenceData::archive_healthy()const{return !archive_||archive_->healthy();}
bool SarReferenceData::outputs_complete()const{return !archive_||archive_->outputs_complete();}
bool SarReferenceData::finish_archive(){return !archive_||archive_->close();}
void SarReferenceData::prepare_bounded_outputs(int core,unsigned slots){
    if(core<0||archive_||!slots||slots>16)throw std::invalid_argument("bounded SAR archive requires explicit affinity and 1..16 slots");
    archive_=std::make_shared<SarOutputArchive>(core,slots);
    if(!archive_->healthy())throw std::runtime_error("SAR archive affinity failed");
}
void SarReferenceData::bind_cached_outputs(std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>& payloads,
    const std::string& directory)const{
    if(!archive_)return;
    const auto original=std::dynamic_pointer_cast<const InvocationPayload>(payloads.at("S7_0"))->outputs.at(0).storage;
    if(original->capacity()!=33554432)throw std::runtime_error("S7 cache extent");
    const int descriptor=static_cast<int>(syscall(SYS_memfd_create,"sar-S7-output",MFD_CLOEXEC|MFD_ALLOW_SEALING));
    if(descriptor<0)throw std::runtime_error("S7 private memory allocation failed");
    const bool sized=ftruncate(descriptor,33554432)==0;
    auto cached=sized?BufferStorage::from_file(descriptor):nullptr;close(descriptor);
    if(!cached)throw std::runtime_error("S7 private memory extent failed");
    cached->allocation_owner=archive_->reserve();
    auto lifetime=std::make_shared<SarCachedOutput>();lifetime->archive=archive_;lifetime->source=cached;lifetime->target=original;
    lifetime->path=(std::filesystem::path(directory)/"s7_output.bin").string();
    for(auto& entry:payloads){
        auto payload=std::make_shared<InvocationPayload>(*std::dynamic_pointer_cast<const InvocationPayload>(entry.second));
        bool produces=false;
        for(auto& output:payload->outputs)if(output.storage==original){output.storage=cached;produces=true;}
        for(auto& input:payload->inputs)if(input.storage==original)input.storage=cached;
        if(produces)payload->application_context=lifetime;
        entry.second=std::move(payload);
    }
}

namespace {
constexpr const char* contract = "csa-typed-dag-v1";
constexpr const char* iq = "le-iq16-natural";
constexpr const char* phase = "le-complex-q15";
constexpr const char* gain_format = "le-u32-gain";

int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

ExecutionResult fail(const char* message) {
    ExecutionResult result;
    result.error_code = static_cast<int>(ExecutionError::OPERATOR_FAILED);
    result.error_message = message;
    return result;
}

bool read_frame(const BufferView& view, uint64_t local_index, void* data, std::size_t bytes, int64_t& reference_ns) {
    if (local_index > UINT64_MAX / bytes) return false;
    const auto relative = local_index * bytes;
    const auto start=std::chrono::steady_clock::now();
    const bool result=relative <= view.length && bytes <= view.length - relative &&
           view.storage->read(view.offset + relative, data, bytes);
    if(view.storage->read_only())reference_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now()-start).count();
    return result;
}

bool write_frame(const BufferView& view, uint64_t local_index, const void* data, std::size_t bytes) {
    if (local_index > UINT64_MAX / bytes) return false;
    const auto relative = local_index * bytes;
    return relative <= view.length && bytes <= view.length - relative &&
           view.storage->write(view.offset + relative, data, bytes);
}

ExecutionResult cpu_execute(const ExecutionRequest& request) {
    const auto payload = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
    if (!payload) return fail("CSA requires an InvocationPayload");
    const int function = request.target.function_id;
    if (function == 200 || function == 210 || function == 220) {
        const auto& input = payload->inputs.at(0);
        const auto& output = payload->outputs.at(0);
        const csa_layout_geometry geometry = function == 220
            ? csa_layout_geometry{2048,3000,3000,0,0} : csa_layout_geometry{2048,3000,4096,548,548};
        if (input.offset || output.offset || input.storage == output.storage ||
            input.storage->file_descriptor() < 0 || output.storage->file_descriptor() < 0)
            return fail("S4/S8 require distinct full-extent owned files");
        if (!input.storage->backing_unchanged()) return fail("layout reference changed before execution");
        struct stat input_info{}, output_info{};
        if (fstat(input.storage->file_descriptor(), &input_info) ||
            fstat(output.storage->file_descriptor(), &output_info) ||
            (input_info.st_dev == output_info.st_dev && input_info.st_ino == output_info.st_ino))
            return fail("S4/S8 refuse aliased file descriptors");
        const uint64_t input_size = function == 210 ? 33554432 : 24576000;
        const uint64_t output_size = function == 200 ? 33554432 : 24576000;
        if (input.length != input_size || output.length != output_size ||
            input.storage->capacity() != input_size || output.storage->capacity() != output_size)
            return fail("S4/S8 frozen geometry mismatch");
        if (csa_layout_transform_fds(input.storage->file_descriptor(), output.storage->file_descriptor(),
                                     &geometry, function == 210)) return fail("S4/S8 file layout failed");
        if (!input.storage->backing_unchanged()) return fail("layout reference changed during execution");
        ExecutionResult result;
        result.status = ExecutionStatus::SUCCEEDED;
        result.completed_frames = 1;
        return result;
    }
    const auto samples = static_cast<std::size_t>(payload->parameters.at("samples"));
    const auto stage = static_cast<csa_stage>(payload->parameters.at("stage"));
    const bool multiply = function == 110 || function == 130 || function == 150;
    const bool s10 = function == 160;
    const auto frames = payload->end - payload->begin;
    const auto bytes = samples * 4;
    if (frames > UINT64_MAX / bytes || payload->inputs[0].length != frames * bytes ||
        payload->outputs[0].length != frames * bytes ||
        ((multiply || s10) && payload->inputs[1].length != frames * (s10 ? 4 : bytes)) ||
        (s10 && payload->outputs[1].length != frames * 4))
        return fail("CSA Batch extent does not match its frame count");
    std::vector<uint32_t> input(samples), prepared(samples), coefficient(samples), output(samples);
    ExecutionResult result;
    int64_t reference_ns=0;
    const auto batch_failure = [&](const char* message) {
        auto failure = fail(message);
        failure.completed_frames = result.completed_frames;
        failure.timing.reference_read_us=reference_ns/1000;
        return failure;
    };
    for (uint64_t local = 0; local < frames; ++local) {
        CpuWorker::checkpoint();
        if (request.deadline_monotonic_us && now_us() >= request.deadline_monotonic_us)
            return batch_failure("CSA deadline reached between frames; output incomplete");
        if (!read_frame(payload->inputs[0], local, input.data(), bytes,reference_ns)) return batch_failure("CSA input read failed");
        unsigned gain = function == 110 ? 24 : function == 140 ? 32 : 0;
        uint8_t gain_bytes[4]{};
        if (multiply && !read_frame(payload->inputs[1], local, coefficient.data(), bytes,reference_ns))
            return batch_failure("CSA coefficient read failed");
        if (s10) {
            if (!read_frame(payload->inputs[1], local, gain_bytes, 4,reference_ns)) return batch_failure("CSA gain read failed");
            gain = static_cast<unsigned>(gain_bytes[0]) | (static_cast<unsigned>(gain_bytes[1]) << 8) |
                   (static_cast<unsigned>(gain_bytes[2]) << 16) | (static_cast<unsigned>(gain_bytes[3]) << 24);
            if (gain < 32 || gain > 8192) return batch_failure("CSA frozen gain outside range");
            if (payload->parameters.at("peak_safe") == 1) {
                csa_cpu_gain_choice choice{};
                if (csa_cpu_gain_choose(reinterpret_cast<uint8_t*>(input.data()), samples, gain, &choice))
                    return batch_failure("CSA safe gain selection failed");
                gain = choice.actual;
            }
        }
        const uint32_t* actual_input = input.data();
        if (gain) {
            csa_gain16_stats stats{};
            csa_gain_packed_iq32(input.data(), prepared.data(), samples, gain, &stats);
            if (stats.saturation_i_count || stats.saturation_q_count)
                return batch_failure("CSA fused input gain saturated; frame not executed");
            actual_input = prepared.data();
        }
        if (multiply) {
            csa_cpu_m2_stats stats{};
            if (csa_cpu_m2_process(reinterpret_cast<const uint8_t*>(actual_input),
                reinterpret_cast<const uint8_t*>(coefficient.data()), reinterpret_cast<uint8_t*>(output.data()),
                samples, &stats) || stats.saturation_i_count || stats.saturation_q_count)
                return batch_failure("CSA CPU M2 failed or saturated");
        } else {
            csa_cpu_fft_stats stats{};
            if (csa_cpu_fft_process(stage, reinterpret_cast<const uint8_t*>(actual_input),
                reinterpret_cast<uint8_t*>(output.data()), samples, &stats) ||
                stats.saturation_i_count || stats.saturation_q_count)
                return batch_failure("CSA CPU FFT/IFFT failed or saturated");
        }
        if (!write_frame(payload->outputs[0], local, output.data(), bytes)) return batch_failure("CSA output write failed");
        if (s10) {
            for (unsigned index = 0; index < 4; ++index) gain_bytes[index] = static_cast<uint8_t>(gain >> (index * 8));
            if (!write_frame(payload->outputs[1], local, gain_bytes, 4)) return batch_failure("CSA actual gain write failed");
        }
        ++result.completed_frames;
    }
    result.status = ExecutionStatus::SUCCEEDED;
    result.timing.reference_read_us=reference_ns/1000;
    return result;
}
}

bool register_csa_cpu_functions(ExecutionRegistry& registry, int resource, int core) {
    struct Entry { int function; int stage; int samples; const char* name; };
    const Entry entries[] = {{100,2,2048,"fft.s2.2048.forward.6aa"},
        {110,3,2048,"m2.s3"},{200,4,0,"cpu.layout.s4.transpose.pad548"},
        {120,5,4096,"fft.s5.4096.forward.aaa"},{130,6,4096,"m2.s6"},
        {140,7,4096,"ifft.s7.4096.aa9"},{210,8,0,"cpu.layout.s8.crop548.transpose"},
        {150,9,2048,"m2.s9"},{160,10,2048,"ifft.s10.2048.6aa"},
        {220,11,0,"cpu.layout.s11.merge.transpose"}};
    csa_typed_dag source{};
    if (csa_typed_dag_build_4batch(&source)) return false;
    for (const auto& entry : entries) {
        const char* symbol = nullptr;
        for (unsigned index = 0; index < source.node_count; ++index)
            if (source.nodes[index].hardware_function_number == static_cast<unsigned>(entry.function))
                symbol = source.nodes[index].hardware_function_id;
        if (entry.function == 220) symbol = entry.name;
        if (!symbol) return false;
        std::vector<ParameterConstraint> parameters{{"stage",entry.stage,entry.stage},
                                                    {"samples",entry.samples,entry.samples}};
        std::vector<std::string> inputs{iq}, outputs{iq};
        if (entry.function == 110 || entry.function == 130 || entry.function == 150) inputs.push_back(phase);
        if (entry.function == 160) {
            inputs.push_back(gain_format);
            outputs.push_back(gain_format);
            parameters.push_back({"peak_safe",0,1});
        }
        if (!registry.add_function({entry.function,symbol,contract,parameters,inputs,outputs}) ||
            !registry.add_implementation({entry.function,NodeType::CPU,"frozen-csa-cpu",cpu_execute,true}) ||
            !registry.add_capability({resource,ResourceKind::CPU,core,-1,entry.function,-1,
                                      "cpu:" + std::to_string(core),{}})) return false;
    }
    if (!registry.add_function({2048,"legacy.sar.2048.forward",contract,
                                {{"stage",2,2},{"samples",2048,2048}},{iq},{iq}}) ||
        !registry.add_implementation({2048,NodeType::CPU,"legacy-alias-to-frozen-s2",cpu_execute,true}) ||
        !registry.add_capability({resource,ResourceKind::CPU,core,-1,2048,-1,
                                  "cpu:" + std::to_string(core),{}})) return false;
    return true;
}

bool register_csa_fpga_functions(ExecutionRegistry& registry, int resource, const std::string& domain,int rp_id,int configuration_id,bool rp_phase_handoff) {
    if((rp_id<0)!=(configuration_id<0))return false;
    for (int function : {100, 110, 120, 130, 140, 150, 160, 2048}) {
        const bool m2=function==110||function==130||function==150;
        if(rp_id>=0&&((rp_id==1)!=m2))continue;
        std::vector<ParameterConstraint> parameters;
        if (function == 160) parameters.push_back({"peak_safe", 0, 0});
        if (!registry.add_implementation({function, NodeType::FPGA, "csa-formal-hardware-session", {},false,!m2&&function!=2048,
                rp_phase_handoff&&rp_id==0&&!m2&&function!=2048?RpHandoffRole::FRAME_SOURCE:RpHandoffRole::NONE}) ||
            !registry.add_capability({resource, rp_id<0?ResourceKind::STATIC_FPGA:ResourceKind::DFX_RP, -1, rp_id, function, configuration_id,
                                      domain, parameters})) return false;
    }
    return true;
}

std::vector<RpCompatibilityEntry> csa_static_compatibility(int resource) {
    std::vector<RpCompatibilityEntry> entries;
    for (int function : {100, 110, 120, 130, 140, 150, 160, 2048})
        entries.push_back({resource, -1, function, -1});
    return entries;
}

bool register_csa_cpu_resource(ExecutionRegistry& registry, int resource, int core) {
    for (int function : {100,110,200,120,130,140,210,150,160,220,2048})
        if (!registry.add_capability({resource,ResourceKind::CPU,core,-1,function,-1,
                                     "cpu:" + std::to_string(core),{}})) return false;
    return true;
}

std::unordered_map<std::string, std::shared_ptr<const ExecutionPayload>> bind_csa_payloads(
    const std::string& input_directory, const std::string& output_directory, bool peak_safe) {
    csa_typed_dag frozen{};
    if (csa_typed_dag_build_4batch(&frozen)) throw std::runtime_error("CSA frozen graph unavailable");
    const std::map<std::string,std::string> sources{{"s2_input","S2_input.bin"},
        {"phase1_q15","phase1.bin"},{"phase2_q15","phase2.bin"},
        {"phase3_q15","phase3.bin"},{"s10_gain_u32","gains.bin"}};
    std::map<std::string,uint64_t> extents;
    for (unsigned index = 0; index < frozen.node_count; ++index) {
        const auto& node = frozen.nodes[index];
        for (unsigned slot = 0; slot < node.input_count; ++slot) {
            const auto& slice = node.inputs[slot];
            extents[slice.buffer_id] = std::max(extents[slice.buffer_id], slice.byte_offset + slice.byte_length);
        }
        for (unsigned slot = 0; slot < node.output_count; ++slot) {
            const auto& slice = node.outputs[slot];
            extents[slice.buffer_id] = std::max(extents[slice.buffer_id], slice.byte_offset + slice.byte_length);
        }
    }
    extents["s10_actual_gain_u32"] = 12000;
    std::map<std::string,std::shared_ptr<BufferStorage>> buffers;
    for (const auto& source : sources) {
        const auto path = std::filesystem::path(input_directory) / source.second;
        const int descriptor = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (descriptor < 0) throw std::runtime_error("missing CSA input: " + path.string());
        auto buffer = BufferStorage::from_file(descriptor);
        close(descriptor);
        if (!buffer || buffer->capacity() != extents.at(source.first))
            throw std::runtime_error("CSA input extent mismatch: " + path.string());
        buffer->validity = BufferValidity::VALID;
        buffers[source.first] = std::move(buffer);
    }
    if (!std::filesystem::create_directory(output_directory)) throw std::runtime_error("CSA output directory must be new");
    for (const auto& entry : extents) {
        if (buffers.count(entry.first)) continue;
        const auto path = std::filesystem::path(output_directory) / (entry.first + ".bin");
        const int descriptor = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (descriptor < 0) throw std::runtime_error("cannot create CSA Buffer");
        const bool sized = ftruncate(descriptor, static_cast<off_t>(entry.second)) == 0;
        auto buffer = sized ? BufferStorage::from_file(descriptor) : nullptr;
        close(descriptor);
        if (!buffer) throw std::runtime_error("cannot size/retain CSA Buffer");
        buffers[entry.first] = std::move(buffer);
    }
    const auto format = [](csa_data_format value) {
        if (value == CSA_FMT_GAIN_U32_COLUMN) return gain_format;
        if (value == CSA_FMT_PHASE_Q15_COLUMN_2048 || value == CSA_FMT_PHASE_Q15_ROW_4096) return phase;
        return iq;
    };
    std::unordered_map<std::string, std::shared_ptr<const ExecutionPayload>> result;
    for (unsigned index = 0; index < frozen.node_count; ++index) {
        const auto& node = frozen.nodes[index];
        auto payload = std::make_shared<InvocationPayload>();
        payload->contract_version = contract;
        payload->begin = node.type == CSA_NODE_LAYOUT_GLOBAL ? 0 : node.begin;
        payload->end = node.type == CSA_NODE_LAYOUT_GLOBAL ? 1 : node.end;
        payload->parameters = {{"stage",node.stage},{"samples",node.samples_per_frame},{"peak_safe",peak_safe?1:0}};
        for (unsigned slot = 0; slot < node.input_count; ++slot) {
            const auto& slice = node.inputs[slot];
            payload->inputs.push_back({slice.buffer_id,format(slice.format),buffers.at(slice.buffer_id),
                                      slice.byte_offset,slice.byte_length,BufferAccess::READ});
        }
        for (unsigned slot = 0; slot < node.output_count; ++slot) {
            const auto& slice = node.outputs[slot];
            payload->outputs.push_back({slice.buffer_id,format(slice.format),buffers.at(slice.buffer_id),
                                       slice.byte_offset,slice.byte_length,BufferAccess::WRITE});
        }
        if (node.stage == CSA_STAGE_S10)
            payload->outputs.push_back({"s10_actual_gain_u32",gain_format,buffers.at("s10_actual_gain_u32"),
                                       static_cast<uint64_t>(node.begin)*4,static_cast<uint64_t>(node.frames)*4,BufferAccess::WRITE});
        result[node.id] = std::move(payload);
    }
    return result;
}

TaskTemplate build_csa_task(CsaMapping mapping, int cpu_resource, int core,
                            int fpga_resource, int64_t deadline) {
    csa_typed_dag frozen{};
    char error[256]{};
    if (csa_typed_dag_build_4batch(&frozen) || csa_typed_dag_validate(&frozen,error,sizeof(error)))
        throw std::runtime_error(error);
    TaskTemplate task{};
    task.task_id = frozen.graph_id;
    task.task_priority = 1;
    task.criticality = Criticality::HI;
    task.period_us = task.deadline_us = deadline;
    for (unsigned index = 0; index < frozen.node_count; ++index) {
        const auto& source = frozen.nodes[index];
        NodeTemplate node{};
        node.task_id = task.task_id;
        node.node_id = source.id;
        bool cpu = mapping == CsaMapping::M3 || source.type == CSA_NODE_LAYOUT_GLOBAL ||
                   (mapping == CsaMapping::M1 && source.type == CSA_NODE_M2_BATCH && source.stage != CSA_STAGE_S3);
        node.node_type = cpu ? NodeType::CPU : NodeType::FPGA;
        node.function_id = static_cast<int>(source.hardware_function_number);
        node.assigned_resource_id = cpu ? cpu_resource : fpga_resource;
        node.assigned_cpu_core = core;
        for (unsigned pred = 0; pred < source.predecessor_count; ++pred)
            node.predecessors.push_back(frozen.nodes[source.predecessors[pred]].id);
        for (unsigned succ = 0; succ < source.successor_count; ++succ) {
            node.successors.push_back(frozen.nodes[source.successors[succ]].id);
            task.edges.emplace_back(node.node_id,node.successors.back());
        }
        task.nodes.push_back(std::move(node));
    }
    return task;
}

TaskTemplate build_sar_task(CsaMapping mapping, int resource, int core, int fpga, int64_t deadline) {
    auto task = build_csa_task(mapping,resource,core,fpga,deadline);
    task.task_id = "hard_sar";
    const auto rename = [](std::string value) {
        if (value == "S4") return std::string("S4_global");
        if (value == "S8") return std::string("S8_global");
        return value;
    };
    for (auto& node : task.nodes) {
        node.task_id = task.task_id; node.node_id = rename(node.node_id);
        for (auto& predecessor : node.predecessors) predecessor = rename(predecessor);
        for (auto& successor : node.successors) successor = rename(successor);
    }
    for (auto& edge : task.edges) { edge.first = rename(edge.first); edge.second = rename(edge.second); }
    NodeTemplate merge{};
    merge.node_id = "S11_Merge"; merge.task_id = task.task_id; merge.node_type = NodeType::CPU;
    merge.function_id = 220; merge.assigned_cpu_core = core; merge.assigned_resource_id = resource;
    for (unsigned batch = 0; batch < 4; ++batch) {
        const auto predecessor = "S10_" + std::to_string(batch);
        merge.predecessors.push_back(predecessor);
        for (auto& node : task.nodes) if (node.node_id == predecessor) node.successors.push_back(merge.node_id);
        task.edges.emplace_back(predecessor,merge.node_id);
    }
    task.nodes.push_back(std::move(merge));
    return task;
}

std::shared_ptr<SarReferenceData> SarReferenceData::load(const std::string& manifest, const std::string& root,
                                                      SarReferenceStorage storage,int archive_core,unsigned output_slots) {
    hc_runtime_diagnostic("SAR_REFERENCE_LOAD_BEGIN",storage==SarReferenceStorage::VERIFIED_FILE?"verified file-backed; no memfd copy":"sealed memfd copy");
    const auto start = now_us();
    std::ifstream stream(manifest);
    const auto document = nlohmann::json::parse(stream);
    if (document.at("schema") != "sar-node-reference-v1" || document.at("node_count") != 31 || document.at("edge_count") != 36 ||
        document.at("graph_sha256") != "7bbedb1795c2f74f01707f96f058bd6cd852a473f35a557e6e716b1f56a93aa3")
        throw std::runtime_error("SAR references do not match frozen 31/36 graph");
    auto result = std::make_shared<SarReferenceData>();
    result->storage_ = storage;
    if(storage==SarReferenceStorage::HYBRID_BOUNDED){
        if(archive_core<0)throw std::invalid_argument("bounded SAR IO requires explicit archive affinity");
        result->prepare_bounded_outputs(archive_core,output_slots);
    }
    const auto directory = std::filesystem::canonical(root);
    struct Descriptor {
        int value;
        ~Descriptor() { if (value >= 0) close(value); }
    };
    Descriptor metadata{open(manifest.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW)};
    char manifest_hash[65]{};
    if (metadata.value < 0 || sha256_fd(metadata.value,manifest_hash)) throw std::runtime_error("reference manifest identity unavailable");
    result->manifest_sha256 = manifest_hash;
    const std::map<std::string,uint64_t> required{{"S2_input",24576000},{"phase1",24576000},{"phase2",33554432},
        {"phase3",24576000},{"gains",12000},{"S2",24576000},{"S3",24576000},{"S4",33554432},
        {"S5",33554432},{"S6",33554432},{"S7",33554432},{"S8",24576000},{"S9",24576000},{"S10",24576000}};
    for (const auto& asset : required) {
        const auto& definition = document.at("assets").at(asset.first);
        if (definition.at("bytes").get<uint64_t>() != asset.second) throw std::runtime_error("SAR reference extent mismatch");
        const auto relative = std::filesystem::path(definition.at("file").get<std::string>());
        if (relative.is_absolute()) throw std::runtime_error("reference path must be relative to data root");
        for (const auto& component : relative) if (component == "..") throw std::runtime_error("reference traversal denied");
        const auto path = std::filesystem::canonical(directory/relative);
        auto inside = path.lexically_relative(directory);
        if (inside.empty() || *inside.begin() == "..") throw std::runtime_error("reference escapes data root");
        Descriptor input{open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW)};
        struct stat info{};
        char hash[65]{};
        const auto expected = definition.at("sha256").get<std::string>();
        if (input.value < 0 || fstat(input.value,&info) || !S_ISREG(info.st_mode) ||
            static_cast<uint64_t>(info.st_size) != asset.second || sha256_fd(input.value,hash) || expected != hash)
            throw std::runtime_error("SAR reference SHA/size verification failed: " + asset.first);
        if (storage == SarReferenceStorage::VERIFIED_FILE || (storage==SarReferenceStorage::HYBRID_BOUNDED&&asset.first!="S6")) {
            auto buffer = BufferStorage::from_read_only_file(input.value);
            struct stat after{};
            if (!buffer || fstat(input.value,&after) || after.st_size!=info.st_size ||
                after.st_mtim.tv_sec!=info.st_mtim.tv_sec || after.st_mtim.tv_nsec!=info.st_mtim.tv_nsec ||
                after.st_ctim.tv_sec!=info.st_ctim.tv_sec || after.st_ctim.tv_nsec!=info.st_ctim.tv_nsec)
                throw std::runtime_error("cannot retain unchanged verified read-only reference");
            buffer->validity = BufferValidity::VALID;
            result->inputs_[asset.first] = std::move(buffer);
            result->loaded_bytes += asset.second;
            continue;
        }
        Descriptor memory{static_cast<int>(syscall(SYS_memfd_create,"sar-reference",MFD_CLOEXEC|MFD_ALLOW_SEALING))};
        if (memory.value < 0 || ftruncate(memory.value,static_cast<off_t>(asset.second)))
            throw std::runtime_error("cannot allocate in-memory reference");
        std::vector<uint8_t> block(262144);
        for (uint64_t offset = 0; offset < asset.second;) {
            const auto count = static_cast<size_t>(std::min<uint64_t>(block.size(),asset.second-offset));
            if (pread(input.value,block.data(),count,static_cast<off_t>(offset)) != static_cast<ssize_t>(count) ||
                pwrite(memory.value,block.data(),count,static_cast<off_t>(offset)) != static_cast<ssize_t>(count))
                throw std::runtime_error("reference preload failed; no execution admitted");
            offset += count;
        }
        if (fcntl(memory.value,F_ADD_SEALS,F_SEAL_WRITE|F_SEAL_GROW|F_SEAL_SHRINK|F_SEAL_SEAL) ||
            sha256_fd(memory.value,hash) || expected != hash) throw std::runtime_error("reference sealing/hash verification failed");
        auto buffer = BufferStorage::from_sealed_file(memory.value);
        if (!buffer) throw std::runtime_error("immutable reference unavailable");
        buffer->validity = BufferValidity::VALID;
        result->inputs_[asset.first] = std::move(buffer);
        result->loaded_bytes += asset.second;
        result->resident_copy_bytes += asset.second;
    }
    result->preload_us = now_us()-start;
    hc_runtime_diagnostic("SAR_REFERENCE_LOAD_END",storage==SarReferenceStorage::VERIFIED_FILE?"364392160 logical bytes; 0 memfd copy bytes; file IO remains in actual API":"sealed memfd resident copy retained");
    return result;
}

std::shared_ptr<BufferStorage> SarReferenceData::job_view(const std::string& asset) const {
    const auto& source = inputs_.at(asset);
    if (!source->backing_unchanged()) throw std::runtime_error("verified reference was modified");
    const auto seals=fcntl(source->file_descriptor(),F_GET_SEALS);
    auto result = seals>=0&&(seals&F_SEAL_WRITE)?BufferStorage::from_sealed_file(source->file_descriptor()):
        BufferStorage::from_read_only_file(source->file_descriptor());
    if (!result) throw std::runtime_error("cannot retain immutable Job reference");
    result->validity = BufferValidity::VALID;
    return result;
}

std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>> bind_sar_payloads(
    const std::string& input, const std::string& output, bool peak_safe, SarDataMode mode,
    std::shared_ptr<const SarReferenceData> references) {
    if (mode == SarDataMode::ReferenceReplay && !references) throw std::invalid_argument("ReferenceReplay requires verified preloaded data");
    auto result = bind_csa_payloads(input,output,peak_safe);
    if (result.count("S4")) { result["S4_global"] = result.at("S4"); result.erase("S4"); }
    if (result.count("S8")) { result["S8_global"] = result.at("S8"); result.erase("S8"); }
    auto terminal = std::make_shared<InvocationPayload>();
    terminal->contract_version = contract; terminal->parameters = {{"stage",11},{"samples",0}};
    const auto previous = std::dynamic_pointer_cast<const InvocationPayload>(result.at("S10_0"));
    terminal->inputs.push_back({"s10_output",iq,previous->outputs[0].storage,0,24576000,BufferAccess::READ});
    const auto path = std::filesystem::path(output)/"s11_output.bin";
    const int descriptor = open(path.c_str(),O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC,0644);
    if (descriptor < 0) throw std::runtime_error("S11 output must be new");
    const auto sized = ftruncate(descriptor,24576000) == 0;
    auto buffer = sized ? BufferStorage::from_file(descriptor) : nullptr;
    close(descriptor);
    if (!buffer) throw std::runtime_error("S11 output allocation failed");
    terminal->outputs.push_back({"s11_output",iq,buffer,0,24576000,BufferAccess::WRITE});
    result["S11_Merge"] = terminal;
    if(mode==SarDataMode::ReferenceReplay&&references)references->bind_cached_outputs(result,output);
    const std::map<std::string,std::string> names{{"s2_input","S2_input"},{"phase1_q15","phase1"},
        {"phase2_q15","phase2"},{"phase3_q15","phase3"},{"s10_gain_u32","gains"},
        {"s2_output","S2"},{"s3_output","S3"},{"s4_output","S4"},{"s5_output","S5"},
        {"s6_output","S6"},{"s7_output","S7"},{"s8_output","S8"},{"s9_output","S9"},{"s10_output","S10"}};
    std::map<std::string,std::shared_ptr<BufferStorage>> job_references;
    const auto binding_start = now_us();
    for (auto& entry : result) {
        auto payload = std::make_shared<InvocationPayload>(*std::dynamic_pointer_cast<const InvocationPayload>(entry.second));
        std::string sources;
        for (auto& view : payload->inputs) {
            const auto& asset = names.at(view.buffer_id);
            const bool fixed = asset == "S2_input" || asset == "gains" || asset.find("phase") == 0;
            if (references && (mode == SarDataMode::ReferenceReplay || fixed)) {
                if (!fixed) payload->lifetime_dependencies.push_back(view);
                if (!job_references.count(asset)) job_references[asset] = references->job_view(asset);
                view.storage = job_references.at(asset);
                sources += asset + "@" + std::to_string(view.offset) + "+" + std::to_string(view.length) + ":read_only_verified_reference;";
            } else sources += view.buffer_id + "@" + std::to_string(view.offset) + "+" + std::to_string(view.length) +
                (fixed ? ":frozen_input;" : ":actual_predecessor_output;");
        }
        payload->trace_tags = {{"sar_mode",mode == SarDataMode::Normal ? "Normal" : "ReferenceReplay"},
            {"input_source",sources},{"reference_used_as_completion","false"},
            {"numerical_validation","NOT_PERFORMED"},{"rm_tracking","owned_by_existing_backend_not_modified_by_data_mode"}};
        payload->trace_tags["reference_manifest_sha256"] = references ? references->manifest_sha256 : "none";
        payload->trace_tags["binding_timing_scope"] = "whole_job_once_before_release_not_per_node";
        payload->trace_tags["output_source"] = "actual_backend_only";
        if(payload->application_context)payload->trace_tags["output_archive_scope"]="PRIVATE_S7_MEMORY_ACTUAL_OUTPUT_ASYNC_FILE_AFTER_JOB_RELEASE_OF_CONTEXT";
        payload->trace_tags["reference_io_scope"] = references&&references->resident_copy_bytes?
            "bounded_or_sealed_memfd_for_selected_inputs; other_verified_files_remain_in_API; copy_before_epoch":
            "SHA_before_epoch; actual_reference_pread_in_backend_API; page_cache_reclaimable";
        payload->trace_tags["reference_read_measurement"] = "frame_read_API_wall_time_includes_metadata; layout_mixed_read_compute_write_unavailable=-1; subset_of_API_not_additive";
        entry.second = std::move(payload);
    }
    const auto binding_us = now_us()-binding_start;
    for (auto& entry : result) {
        auto payload = std::const_pointer_cast<InvocationPayload>(std::dynamic_pointer_cast<const InvocationPayload>(entry.second));
        payload->trace_tags["job_reference_binding_us"] = std::to_string(binding_us);
    }
    return result;
}
