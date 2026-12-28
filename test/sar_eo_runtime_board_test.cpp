#include "applications/csa.h"
#include "applications/eo.h"
#include "backend/fpga_backend.h"
#include "backend/npu_backend.h"
#include "device/csa_fpga_device_driver.h"
#include "device/eo_device_driver.h"
#include "runtime/cpu_topology.h"
#include "runtime/dispatcher.h"
#include "scheduling/scheduler.h"
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <thread>
#include <algorithm>

namespace {
volatile std::sig_atomic_t interrupted = 0;
void signal_stop(int) { interrupted = 1; }
struct Options {
    bool run{false};
    std::string application{"both"}, topology{"config/runtime/three_core.conf"};
    std::string timing{"config/applications/sar_eo.conf"};
    std::string profile, output, sar_data{"data/sar"}, eo_data{"data/eo"};
    CsaMapping sar_mapping{CsaMapping::M3};
    SarDataMode sar_mode{SarDataMode::Normal};
    std::string sar_references, sar_reference_root{"data"};
    std::string image_mapping{"cc"};
    std::string eo_model{"hard"};
    bool soft_image_fpga{false}, hard_image_option{false};
    bool fpga_nms{false};
    unsigned image_index{0};
};
Options parse(int argc, char** argv) {
    Options result;
    for (int index = 1; index < argc; ++index) {
        const std::string option = argv[index];
        if (option == "--run") result.run = true;
        else if (option == "--inspect-only") result.run = false;
        else {
            if (++index >= argc) throw std::invalid_argument("missing option value");
            const std::string value = argv[index];
            if (option == "--application") result.application = value;
            else if (option == "--topology") result.topology = value;
            else if (option == "--timing") result.timing = value;
            else if (option == "--confirm-profile") result.profile = value;
            else if (option == "--output") result.output = value;
            else if (option == "--sar-data") result.sar_data = value;
            else if (option == "--sar-reference-manifest") result.sar_references = value;
            else if (option == "--sar-reference-root") result.sar_reference_root = value;
            else if (option == "--sar-data-mode") {
                if (value != "Normal" && value != "ReferenceReplay") throw std::invalid_argument("SAR mode must be Normal or ReferenceReplay");
                result.sar_mode = value == "Normal" ? SarDataMode::Normal : SarDataMode::ReferenceReplay;
            }
            else if (option == "--eo-data") result.eo_data = value;
            else if (option == "--eo-images") { result.image_mapping = value; result.hard_image_option = true; }
            else if (option == "--eo-model") result.eo_model = value;
            else if (option == "--soft-image") {
                if (value!="cpu" && value!="fpga") throw std::invalid_argument("soft ImageMake backend must be cpu or fpga");
                result.soft_image_fpga=value=="fpga";
            }
            else if (option == "--eo-image") {
                if (value != "0" && value != "1") throw std::invalid_argument("EO image index must be 0 or 1");
                result.image_index = value == "1";
            } else if (option == "--eo-nms") {
                if (value != "cpu" && value != "fpga") throw std::invalid_argument("EO NMS must be cpu or fpga");
                result.fpga_nms = value == "fpga";
            } else if (option == "--sar-mapping") {
                if (value != "M1" && value != "M2" && value != "M3") throw std::invalid_argument("unknown SAR mapping");
                result.sar_mapping = value == "M1" ? CsaMapping::M1 : value == "M2" ? CsaMapping::M2 : CsaMapping::M3;
            } else throw std::invalid_argument("unknown option " + option);
        }
    }
    if (result.application != "sar" && result.application != "eo" && result.application != "both")
        throw std::invalid_argument("application must be sar, eo or both");
    if (result.image_mapping != "cc" && result.image_mapping != "cf" &&
        result.image_mapping != "fc" && result.image_mapping != "ff") throw std::invalid_argument("invalid EO mapping");
    if (result.eo_model!="hard" && result.eo_model!="soft")
        throw std::invalid_argument("EO model must be hard (640x640) or soft (640x352); simultaneous model sessions are not admitted");
    if (result.eo_model=="soft" && (result.hard_image_option || result.image_index!=0))
        throw std::invalid_argument("soft EO has one ImageMake and scene A; use --soft-image, not hard EO half/image selectors");
    return result;
}
const char* device_name(NodeType type) {
    return type == NodeType::CPU ? "CPU" : type == NodeType::NPU ? "NPU" : "FPGA";
}
void summary(const RuntimeJobOutcome& outcome) {
    for (const auto& entry : outcome.node_traces) {
        const auto& trace = entry.second;
        std::cout << "NODE SUMMARY job=" << outcome.job_id << " node=" << entry.first
                  << " request_id=" << trace.request_id << " device=" << device_name(trace.resource_type)
                  << " resource=" << trace.resource_id << " function=" << trace.function_id
                  << " rp=" << trace.rp_id << " configuration=" << trace.configuration_id
                  << " target_cpu=" << trace.assigned_core << " actual_cpu=" << trace.actual_cpu_core
                  << " driver_cpu=" << trace.driver_cpu_core
                  << " ready_us=" << trace.t_ready_us << " dispatch_us=" << trace.t_dispatch_us
                  << " start_us=" << (trace.resource_type==NodeType::CPU ? trace.t_pre_start_us : trace.t_accel_start_us)
                  << " finish_us=" << trace.t_finish_us << " execution_us=" << trace.total_node_us
                  << " frames=" << trace.completed_frames << " quarantine=" << trace.buffers_quarantined
                  << " state=" << static_cast<int>(trace.final_state) << " error_code=" << trace.error_code
                  << " error=\"" << trace.error_message << "\"\n";
    }
    std::cout << "JOB SUMMARY job=" << outcome.job_id << " completed=" << outcome.completed_nodes
              << " total=" << outcome.total_nodes << " state=" << static_cast<int>(outcome.state)
              << " unsettled=" << outcome.unsettled_nodes << " release_us=" << outcome.release_monotonic_us
              << " finish_us=" << outcome.finish_monotonic_us
              << " deadline_us=" << outcome.deadline_monotonic_us
              << " end_to_end_us=" << outcome.finish_monotonic_us - outcome.release_monotonic_us << '\n';
}
}

int main(int argc, char** argv) {
    try {
        const auto options = parse(argc, argv);
        const auto topology = RuntimeCpuTopology::load(options.topology);
        std::ifstream timing_file(options.timing);
        if (!timing_file) throw std::runtime_error("cannot read application timing config");
        std::map<std::string,int64_t> timings;
        std::string line;
        while (std::getline(timing_file,line)) {
            const auto separator = line.find('=');
            if (separator == std::string::npos) throw std::runtime_error("invalid timing config line");
            const auto text = line.substr(separator+1);
            std::size_t consumed=0;
            const auto value = std::stoll(text,&consumed);
            if (consumed!=text.size() || value<0 || !timings.emplace(line.substr(0,separator),value).second)
                throw std::runtime_error("invalid/duplicate timing value");
        }
        if (timings.size()!=9) throw std::runtime_error("exactly nine timing fields are required");
        const bool sar = options.application != "eo", eo = options.application != "sar";
        if (eo && sar && options.sar_mapping != CsaMapping::M3)
            throw std::runtime_error("SAR FPGA and EO/NPU coexistence is NOT VERIFIED; use SAR M3 or separate boots");
        EoMapping mapping;
        mapping.cpu_cores = topology.compute_cores;
        mapping.fpga_image = options.eo_model=="soft" ? std::array<bool,2>{{options.soft_image_fpga,options.soft_image_fpga}}
            : std::array<bool,2>{{options.image_mapping[0] == 'f', options.image_mapping[1] == 'f'}};
        mapping.fpga_nms = options.fpga_nms;
        const std::string eo_timing=options.eo_model=="soft"?"soft_eo_":"eo_";
        mapping.period_us = timings.at(eo_timing+"period_us");
        mapping.deadline_us = timings.at(eo_timing+"deadline_us");
        mapping.offset_us = timings.at(eo_timing+"offset_us");
        auto sar_task = build_sar_task(options.sar_mapping, 0, topology.compute_cores[0], 30, timings.at("sar_deadline_us"));
        sar_task.period_us = timings.at("sar_period_us");
        sar_task.offset_us = timings.at("sar_offset_us");
        if (!sar_task.period_us || !sar_task.deadline_us || !mapping.period_us || !mapping.deadline_us)
            throw std::runtime_error("periods/deadlines must be positive");
        for (auto& node : sar_task.nodes) if (node.node_type == NodeType::CPU) {
            const unsigned slot = node.node_id.back() == '1' || node.node_id.back() == '3' ? 1 : 0;
            node.assigned_resource_id = static_cast<int>(slot);
            node.assigned_cpu_core = topology.compute_cores[slot];
        } else node.assigned_cpu_core = topology.device_core;
        auto eo_task = options.eo_model=="soft" ? build_soft_eo_task(mapping) : build_eo_task(mapping);
        for (auto& node : eo_task.nodes)
            if (node.node_type != NodeType::CPU) node.assigned_cpu_core = topology.device_core;
        std::cout << "INSPECT control=" << topology.control_core << " compute=" << topology.compute_cores[0]
                  << ',' << topology.compute_cores[1] << " device_worker=" << topology.device_core
                  << " SAR=" << sar_task.nodes.size() << "/" << sar_task.edges.size()
                  << " EO=" << eo_task.nodes.size() << "/" << eo_task.edges.size()
                  << " eo_model="<<options.eo_model
                  << " eo_sdk_compiled=" << eo_sdk_available() << " mode=" << (options.run ? "RUN" : "READ_ONLY") << '\n';
        if (eo && options.eo_model=="soft") {
            std::cout<<"BLOCKED soft EO 352: real CPU ImageMake/Decode/NMS available; native Prepare/FPGA/NPU Session adapter not integrated; no 640-model fallback\n";
            if (options.run) throw std::runtime_error("soft EO native profile and four-PR-before-Session contract must be adapted separately");
            return 0;
        }
        if (eo && !eo_sdk_available()) throw std::runtime_error("hard EO device adapter is not built; configure HC_BUILD_EO_DEVICE=ON for AArch64");
        std::cout << "SAR_DATA mode=" << (options.sar_mode == SarDataMode::Normal ? "Normal" : "ReferenceReplay")
                  << " nodes=" << sar_task.nodes.size() << " edges=" << sar_task.edges.size()
                  << " numerical_validation=NOT_PERFORMED reference_output_is_execution_result=false\n";
        if (sar && options.sar_mode == SarDataMode::ReferenceReplay && options.sar_references.empty())
            throw std::runtime_error("ReferenceReplay requires --sar-reference-manifest and matching data root");
        if (!options.run) return 0;
        const std::string expected_profile = eo ? "try9b-d-native" : "csa-static";
        if (options.profile != expected_profile || options.output.empty())
            throw std::runtime_error("explicit --confirm-profile " + expected_profile + " and a new --output directory are required");
        const auto root = std::filesystem::current_path();
        const auto output = std::filesystem::absolute(options.output);
        const auto sar_data = std::filesystem::absolute(options.sar_data);
        const auto eo_data = std::filesystem::absolute(options.eo_data);
        std::shared_ptr<SarReferenceData> references;
        if (sar && !options.sar_references.empty()) {
            references = SarReferenceData::load(std::filesystem::absolute(options.sar_references).string(),
                std::filesystem::absolute(options.sar_reference_root).string());
            std::cout << "REFERENCE_PRELOAD us=" << references->preload_us << " bytes=" << references->loaded_bytes
                      << " storage=sealed_memfd pinned=false boundary=before_job_release\n";
        }
        auto registry = std::make_shared<ExecutionRegistry>();
        if (!register_csa_cpu_functions(*registry, 0, topology.compute_cores[0]) ||
            !register_csa_cpu_resource(*registry, 1, topology.compute_cores[1])) throw std::runtime_error("CPU registry failed");
        if (sar && options.sar_mapping != CsaMapping::M3 && !register_csa_fpga_functions(*registry, 30))
            throw std::runtime_error("CSA FPGA registry failed");
        auto session = eo ? std::make_shared<EoSession>((output / "eo-device").string()) : nullptr;
        if (eo && !register_eo_functions(*registry, mapping, session)) throw std::runtime_error("EO registry failed");
        if (!registry->freeze()) throw std::runtime_error("registry freeze failed");
        if (!std::filesystem::create_directory(output)) throw std::runtime_error("output directory must be new");
        RuntimeEvent sar_release, eo_release;
        sar_release.type = eo_release.type = EventType::JOB_RELEASE;
        sar_release.job_id = "sar-image-1"; eo_release.job_id = "eo-image-1";
        sar_release.task_template = std::make_shared<TaskTemplate>(sar_task);
        eo_release.task_template = std::make_shared<TaskTemplate>(eo_task);
        if (sar) sar_release.node_payloads = bind_sar_payloads(sar_data.string(), (output / "sar").string(),
            false, options.sar_mode, references);
        if (eo) eo_release.node_payloads = bind_eo_payloads(options.image_index);
        const auto preflight = [&](const RuntimeEvent& event) {
            for (const auto& node : event.task_template->nodes) {
                ExecutionRequest request;
                request.request_id = 1; request.job_id = event.job_id; request.node_id = node.node_id;
                request.target = {node.node_type, node.assigned_resource_id, node.assigned_cpu_core,
                                  node.assigned_region_id, node.function_id, node.configuration_id};
                request.payload = event.node_payloads.at(node.node_id);
                if (registry->validate(request) != SubmitStatus::ACCEPTED)
                    throw std::runtime_error("unsupported node/mapping: " + node.node_id);
            }
        };
        if (sar) preflight(sar_release);
        if (eo) preflight(eo_release);
        RuntimeManager manager(topology.control_core);
        auto dispatcher = std::make_shared<Dispatcher>(&manager);
        auto scheduler = std::make_shared<BaselineScheduler>();
        manager.set_dispatcher(dispatcher); manager.set_scheduler(scheduler);
        for (unsigned slot = 0; slot < 2; ++slot) {
            auto worker = std::make_shared<CpuWorker>(topology.compute_cores[slot]);
            auto backend = std::make_shared<CpuBackend>(worker, registry);
            if (!backend->initialize()) throw std::runtime_error("CPU Worker affinity initialization failed");
            dispatcher->register_execution_backend(static_cast<int>(slot), backend);
        }
        if (eo) {
            std::filesystem::current_path(eo_data);
            auto driver = std::make_shared<EoDeviceDriver>(session, registry, mapping, topology.device_core);
            auto fpga = std::make_shared<FpgaBackend>(driver, eo_resident_compatibility(mapping),
                FpgaBackend::EventCallback{}, FpgaBackendResourceMode::RESIDENT_RP, registry);
            auto npu = std::make_shared<NpuBackend>(driver, registry);
            if (!fpga->initialize() || !npu->initialize()) throw std::runtime_error("EO hardware/SDK admission failed; no automatic recovery");
            dispatcher->register_execution_backend(mapping.image_resource, fpga);
            dispatcher->register_execution_backend(mapping.nms_resource, fpga);
            dispatcher->register_execution_backend(mapping.npu_resource, npu);
        } else if (sar && options.sar_mapping != CsaMapping::M3) {
            auto driver = std::make_shared<CsaFpgaDeviceDriver>(CsaFpgaOptions{
                (root / "config/hardware/csa/fft_hardware_contract.json").string(),
                (root / "config/hardware/csa/m2_hardware_contract.json").string(), 2000, topology.device_core}, registry);
            auto fpga = std::make_shared<FpgaBackend>(driver, csa_static_compatibility(30),
                FpgaBackend::EventCallback{}, FpgaBackendResourceMode::STATIC_FUNCTION, registry);
            if (!fpga->initialize()) throw std::runtime_error("CSA hardware session initialization failed");
            dispatcher->register_execution_backend(30, fpga);
        }
        const auto binding = bind_current_thread(topology.control_core);
        if (binding.error) throw std::runtime_error("main/control affinity failed");
        manager.start();
        std::signal(SIGINT, signal_stop); std::signal(SIGTERM, signal_stop);
        const auto release_origin = std::chrono::steady_clock::now();
        std::vector<std::pair<int64_t,RuntimeEvent>> releases;
        if (sar) releases.emplace_back(sar_task.offset_us,sar_release);
        if (eo) releases.emplace_back(eo_task.offset_us,eo_release);
        std::stable_sort(releases.begin(),releases.end(),[](const auto& first,const auto& second){return first.first<second.first;});
        for (const auto& release : releases) {
            const auto planned = release_origin+std::chrono::microseconds(release.first);
            while (!interrupted && std::chrono::steady_clock::now()<planned)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (interrupted) break;
            manager.post_event(release.second);
        }
        std::set<std::string> remaining;
        if (sar) remaining.insert(sar_release.job_id);
        if (eo) remaining.insert(eo_release.job_id);
        const auto window = std::max(sar ? sar_task.offset_us+sar_task.deadline_us : int64_t{0},
                                     eo ? eo_task.offset_us+eo_task.deadline_us : int64_t{0});
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(window) + std::chrono::seconds(5);
        while (!remaining.empty() && !interrupted && std::chrono::steady_clock::now() < deadline) {
            for (auto iterator = remaining.begin(); iterator != remaining.end();) {
                if (manager.get_job_outcome(*iterator)) iterator = remaining.erase(iterator);
                else ++iterator;
            }
            if (!remaining.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        manager.stop();
        std::ofstream runtime_trace(output/"runtime-trace.jsonl");
        manager.write_trace(runtime_trace);
        if (!runtime_trace) throw std::runtime_error("runtime trace write failed");
        bool success = !interrupted && remaining.empty();
        for (const auto& id : {sar_release.job_id, eo_release.job_id}) {
            const auto outcome = manager.get_job_outcome(id);
            if (!outcome) continue;
            summary(*outcome);
            success &= outcome->state == JobState::COMPLETED && outcome->completed_nodes == outcome->total_nodes;
        }
        const auto eo_outcome = manager.get_job_outcome(eo_release.job_id);
        if (eo_outcome && eo_outcome->state == JobState::COMPLETED) {
            for (const auto& name : {"NPU","Decode","NMS"}) {
                const auto data = std::dynamic_pointer_cast<const InvocationPayload>(eo_release.node_payloads.at(name));
                for (std::size_t index=0;index<data->outputs.size();++index) {
                    const auto& view = data->outputs[index];
                    std::vector<uint8_t> bytes(view.length);
                    if (view.storage->validity!=BufferValidity::VALID ||
                        !view.storage->read(view.offset,bytes.data(),bytes.size()))
                        throw std::runtime_error("EO completed output is invalid");
                    std::ofstream artifact(output/(std::string("eo-")+name+"-"+std::to_string(index)+".bin"),std::ios::binary);
                    artifact.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
                    if (!artifact) throw std::runtime_error("EO output artifact write failed");
                    if (std::string(name)!="NPU") {
                        uint64_t count=0;std::memcpy(&count,bytes.data(),sizeof(count));
                        std::cout<<"EO_RESULT node="<<name<<" count="<<count<<" source=actual_owned_output\n";
                    }
                }
            }
        }
        std::cout << "EXPERIMENT TIMING boundary=owned_node_envelopes_not_pure_IP clock=steady_clock\n";
        if (sar) std::cout << "SAR_NUMERICAL_ACCEPTANCE=NOT_PERFORMED ReferenceReplay_is_not_end_to_end_image_validation\n";
        return success ? 0 : interrupted ? 130 : 1;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
