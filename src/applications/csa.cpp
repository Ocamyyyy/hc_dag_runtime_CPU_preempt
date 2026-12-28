#include "applications/csa.h"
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

bool read_frame(const BufferView& view, uint64_t local_index, void* data, std::size_t bytes) {
    if (local_index > UINT64_MAX / bytes) return false;
    const auto relative = local_index * bytes;
    return relative <= view.length && bytes <= view.length - relative &&
           view.storage->read(view.offset + relative, data, bytes);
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
    if (function == 200 || function == 210) {
        const auto& input = payload->inputs.at(0);
        const auto& output = payload->outputs.at(0);
        const csa_layout_geometry geometry{2048, 3000, 4096, 548, 548};
        if (input.offset || output.offset || input.storage == output.storage ||
            input.storage->file_descriptor() < 0 || output.storage->file_descriptor() < 0)
            return fail("S4/S8 require distinct full-extent owned files");
        struct stat input_info{}, output_info{};
        if (fstat(input.storage->file_descriptor(), &input_info) ||
            fstat(output.storage->file_descriptor(), &output_info) ||
            (input_info.st_dev == output_info.st_dev && input_info.st_ino == output_info.st_ino))
            return fail("S4/S8 refuse aliased file descriptors");
        const uint64_t input_size = function == 200 ? 24576000 : 33554432;
        const uint64_t output_size = function == 200 ? 33554432 : 24576000;
        if (input.length != input_size || output.length != output_size ||
            input.storage->capacity() != input_size || output.storage->capacity() != output_size)
            return fail("S4/S8 frozen geometry mismatch");
        if (csa_layout_transform_fds(input.storage->file_descriptor(), output.storage->file_descriptor(),
                                     &geometry, function == 210)) return fail("S4/S8 file layout failed");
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
    const auto batch_failure = [&](const char* message) {
        auto failure = fail(message);
        failure.completed_frames = result.completed_frames;
        return failure;
    };
    for (uint64_t local = 0; local < frames; ++local) {
        if (request.deadline_monotonic_us && now_us() >= request.deadline_monotonic_us)
            return batch_failure("CSA deadline reached between frames; output incomplete");
        if (!read_frame(payload->inputs[0], local, input.data(), bytes)) return batch_failure("CSA input read failed");
        unsigned gain = function == 110 ? 24 : function == 140 ? 32 : 0;
        uint8_t gain_bytes[4]{};
        if (multiply && !read_frame(payload->inputs[1], local, coefficient.data(), bytes))
            return batch_failure("CSA coefficient read failed");
        if (s10) {
            if (!read_frame(payload->inputs[1], local, gain_bytes, 4)) return batch_failure("CSA gain read failed");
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
    return result;
}
}

bool register_csa_cpu_functions(ExecutionRegistry& registry, int resource, int core) {
    struct Entry { int function; int stage; int samples; const char* name; };
    const Entry entries[] = {{100,2,2048,"fft.s2.2048.forward.6aa"},
        {110,3,2048,"m2.s3"},{200,4,0,"cpu.layout.s4.transpose.pad548"},
        {120,5,4096,"fft.s5.4096.forward.aaa"},{130,6,4096,"m2.s6"},
        {140,7,4096,"ifft.s7.4096.aa9"},{210,8,0,"cpu.layout.s8.crop548.transpose"},
        {150,9,2048,"m2.s9"},{160,10,2048,"ifft.s10.2048.6aa"}};
    csa_typed_dag source{};
    if (csa_typed_dag_build_4batch(&source)) return false;
    for (const auto& entry : entries) {
        const char* symbol = nullptr;
        for (unsigned index = 0; index < source.node_count; ++index)
            if (source.nodes[index].hardware_function_number == static_cast<unsigned>(entry.function))
                symbol = source.nodes[index].hardware_function_id;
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
            !registry.add_implementation({entry.function,NodeType::CPU,"frozen-csa-cpu",cpu_execute}) ||
            !registry.add_capability({resource,ResourceKind::CPU,core,-1,entry.function,-1,
                                      "cpu:" + std::to_string(core),{}})) return false;
    }
    if (!registry.add_function({2048,"legacy.sar.2048.forward",contract,
                                {{"stage",2,2},{"samples",2048,2048}},{iq},{iq}}) ||
        !registry.add_implementation({2048,NodeType::CPU,"legacy-alias-to-frozen-s2",cpu_execute}) ||
        !registry.add_capability({resource,ResourceKind::CPU,core,-1,2048,-1,
                                  "cpu:" + std::to_string(core),{}})) return false;
    return true;
}

bool register_csa_fpga_functions(ExecutionRegistry& registry, int resource, const std::string& domain) {
    for (int function : {100, 110, 120, 130, 140, 150, 160, 2048}) {
        std::vector<ParameterConstraint> parameters;
        if (function == 160) parameters.push_back({"peak_safe", 0, 0});
        if (!registry.add_implementation({function, NodeType::FPGA, "csa-formal-hardware-session", {}}) ||
            !registry.add_capability({resource, ResourceKind::STATIC_FPGA, -1, -1, function, -1,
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
    for (int function : {100,110,200,120,130,140,210,150,160,2048})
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
