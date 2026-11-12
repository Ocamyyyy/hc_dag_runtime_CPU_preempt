#include "applications/radarsat1_fft.h"
#include "device/sar_fft_device_driver.h"
#include "dispatcher.h"
#include "fpga_backend.h"
#include "runtime_manager.h"
#include "scheduler.h"

#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>

namespace {

volatile std::sig_atomic_t stop_requested = 0;

void handle_signal(int) { stop_requested = 1; }

const char* node_state_name(NodeState state) {
    switch (state) {
        case NodeState::PENDING: return "PENDING";
        case NodeState::READY: return "READY";
        case NodeState::DISPATCHED: return "DISPATCHED";
        case NodeState::PRE_EXEC: return "PRE_EXEC";
        case NodeState::ACCEL_WAIT: return "ACCEL_WAIT";
        case NodeState::ACCEL_EXEC: return "ACCEL_EXEC";
        case NodeState::POST_EXEC: return "POST_EXEC";
        case NodeState::COMPLETED: return "COMPLETED";
        case NodeState::FAILED: return "FAILED";
    }
    return "UNKNOWN";
}

const char* job_state_name(JobState state) {
    switch (state) {
        case JobState::ACTIVE: return "ACTIVE";
        case JobState::COMPLETED: return "COMPLETED";
        case JobState::FAILED: return "FAILED";
        case JobState::DEADLINE_MISSED: return "DEADLINE_MISSED";
    }
    return "UNKNOWN";
}

int64_t elapsed_us(int64_t start, int64_t end) {
    return start > 0 && end >= start ? end - start : -1;
}

int64_t monotonic_time_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(
               steady_clock::now().time_since_epoch())
        .count();
}

struct Options {
    bool run{false};
    bool confirm_fresh_reset{false};
    std::string config_path{"config/applications/radarsat1_fft.yaml"};
    std::optional<std::string> input_path;
    std::optional<std::string> reference_output_path;
    std::optional<std::string> output_path;
    std::optional<std::string> contract_path;
    std::optional<std::string> manifest_path;
    std::optional<unsigned> timeout_ms;
};

bool contains_verified_status(const std::string& path) {
    std::ifstream input(path);
    if (!input) return false;
    const std::string content{std::istreambuf_iterator<char>(input),
                              std::istreambuf_iterator<char>()};
    return content.find("\"status\": \"VERIFIED\"") != std::string::npos;
}

bool inspect(const Radarsat1FftApplicationConfig& config) {
    bool ready = true;
    std::cout << "READ-ONLY RADARSAT-1 FFT environment inspection\n";
    const auto inspect_path = [&](const std::string& path, int mode) {
        const bool exists = std::filesystem::exists(path);
        const bool accessible = exists && ::access(path.c_str(), mode) == 0;
        std::cout << path << " exists=" << exists
                  << " accessible=" << accessible << '\n';
        ready &= accessible;
    };
    inspect_path(config.input_path, R_OK);
    if (!config.reference_output_path.empty()) {
        inspect_path(config.reference_output_path, R_OK);
    }
    inspect_path(config.contract_path, R_OK);
    inspect_path(config.manifest_path, R_OK);
    inspect_path("/dev/mem", R_OK | W_OK);
    inspect_path("/dev/udmabuf0", R_OK | W_OK);
    inspect_path("/sys/class/u-dma-buf/udmabuf0/phys_addr", R_OK);
    inspect_path("/sys/class/u-dma-buf/udmabuf0/sync_owner", R_OK);

    std::error_code error;
    const auto input_size = std::filesystem::file_size(config.input_path, error);
    const bool valid_input = !error &&
                             (input_size == 1536 * 4 ||
                              input_size == kSarFftFrameBytes);
    std::cout << "input_size=" << (error ? 0 : input_size)
              << " valid_input=" << valid_input << '\n';
    ready &= valid_input;
    const bool verified = contains_verified_status(config.contract_path);
    std::cout << "contract_status_verified=" << verified << '\n';
    return ready && verified;
}

std::optional<RuntimeJobOutcome> wait_outcome(RuntimeManager& manager) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!stop_requested && std::chrono::steady_clock::now() < deadline) {
        auto outcome = manager.get_job_outcome("radarsat1-fft-job");
        if (outcome) return outcome;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return std::nullopt;
}

NodeState outcome_node_state(
    const std::optional<RuntimeJobOutcome>& outcome,
    const std::string& node_id) {
    if (!outcome) return NodeState::PENDING;
    const auto trace = outcome->node_traces.find(node_id);
    return trace == outcome->node_traces.end() ? NodeState::PENDING
                                               : trace->second.final_state;
}

void print_summary(const Radarsat1FftApplicationConfig& config,
                   const SarFftTaskContext& context,
                   const std::optional<RuntimeJobOutcome>& outcome,
                   int affinity_error, int worker_actual_core,
                   int64_t end_to_end_us, const std::string& failure) {
    const int64_t cpu_prepare_us = elapsed_us(
        context.cpu_prepare_start_time_us,
        context.cpu_prepare_complete_time_us);
    const int64_t dma_fft_us = elapsed_us(
        context.dma_start_time_us, context.dma_complete_time_us);
    const int64_t backend_us = elapsed_us(
        context.submit_time_us, context.callback_time_us);
    const int64_t cpu_process_us = elapsed_us(
        context.cpu_process_start_time_us,
        context.cpu_process_complete_time_us);

    std::cout << "EXPERIMENT TIMING cpu_a_prepare_us=" << cpu_prepare_us
              << " fpga_dma_fft_total_us=" << dma_fft_us
              << " fpga_backend_total_us=" << backend_us
              << " cpu_c_process_us=" << cpu_process_us
              << " dag_end_to_end_us=" << end_to_end_us << '\n';
    std::cout << "TIMING NOTE fpga_dma_fft_total_us includes DMA MM2S, "
                 "XFFT stream processing and DMA S2MM; it is not pure FFT "
                 "IP compute time\n";

    std::cout << "NODE SUMMARY node=" << config.prepare_node_id
              << " device=CPU target_cpu=" << config.cpu_core
              << " actual_cpu=" << context.cpu_prepare_actual_core
              << " resource=" << config.cpu_core
              << " execution_us=" << cpu_prepare_us
              << " status="
              << node_state_name(outcome_node_state(
                     outcome, config.prepare_node_id)) << '\n';
    std::cout << "NODE SUMMARY node=" << config.fft_node_id
              << " device=FPGA actual_cpu=-1"
              << " resource=" << config.fpga_resource_id
              << " execution_us=" << backend_us
              << " dma_fft_total_us=" << dma_fft_us
              << " backend_total_us=" << backend_us
              << " status="
              << node_state_name(outcome_node_state(
                     outcome, config.fft_node_id)) << '\n';
    std::cout << "NODE SUMMARY node=" << config.process_node_id
              << " device=CPU target_cpu=" << config.cpu_core
              << " actual_cpu=" << context.cpu_process_actual_core
              << " resource=" << config.cpu_core
              << " execution_us=" << cpu_process_us
              << " status="
              << node_state_name(outcome_node_state(
                     outcome, config.process_node_id)) << '\n';

    std::cout << "JOB SUMMARY job=radarsat1-fft-job"
              << " status="
              << (outcome ? job_state_name(outcome->state) : "NO_OUTCOME")
              << " completed_nodes="
              << (outcome ? outcome->completed_nodes : 0)
              << " total_nodes=" << (outcome ? outcome->total_nodes : 3)
              << " target_cpu=" << config.cpu_core
              << " worker_actual_cpu=" << worker_actual_core
              << " affinity_error=" << affinity_error
              << " error_code=" << context.error_code
              << " end_to_end_us=" << end_to_end_us
              << " error=\"" << (failure.empty() ? "none" : failure)
              << "\""
              << '\n';
}

int run(const Radarsat1FftApplicationConfig& config,
        bool confirm_fresh_reset) {
    auto context = std::make_shared<SarFftTaskContext>();
    auto payload = std::make_shared<SarFftExecutionPayload>(context);
    auto executor = make_ffttest_hardware_executor(
        {config.contract_path, config.manifest_path, config.timeout_ms,
         confirm_fresh_reset});
    auto driver = std::make_shared<SarFftDeviceDriver>(executor);
    auto backend = std::make_shared<FpgaBackend>(
        driver,
        std::vector<RpCompatibilityEntry>{{config.fpga_resource_id, -1,
                                            config.function_id, -1}},
        FpgaBackend::EventCallback{}, FpgaBackendResourceMode::STATIC_FUNCTION);
    if (!backend->initialize()) {
        std::cerr << "FFT hardware initialization/configuration failed\n";
        std::cout << "JOB SUMMARY job=radarsat1-fft-job"
                     " status=INITIALIZATION_FAILED completed_nodes=0"
                     " total_nodes=3 error_code=0"
                     " error=\"FFT hardware initialization/configuration "
                     "failed\"\n";
        return 1;
    }

    TaskTemplate task = build_radarsat1_fft_task(config);
    Radarsat1FftStatistics statistics;
    std::string cpu_error;
    RuntimeManager manager(0);
    auto scheduler = std::make_shared<BaselineScheduler>();
    auto dispatcher = std::make_shared<Dispatcher>(&manager);
    auto worker = std::make_shared<CpuWorker>(
        config.cpu_core, &manager, [&](NodeInstance& node) {
            auto node_payload =
                std::dynamic_pointer_cast<const SarFftExecutionPayload>(
                    node.execution_payload);
            if (!node_payload || node_payload->context != context) return false;
            return execute_radarsat1_cpu_node(
                node, config, context, statistics, cpu_error);
        });
    dispatcher->register_cpu_worker(config.cpu_core, worker);
    dispatcher->register_execution_backend(config.fpga_resource_id, backend);
    manager.set_scheduler(scheduler);
    manager.set_dispatcher(dispatcher);
    manager.start();
    worker->start();

    const int64_t release_time = monotonic_time_us();
    RuntimeEvent release;
    release.type = EventType::JOB_RELEASE;
    release.job_id = "radarsat1-fft-job";
    release.task_tmpl = &task;
    release.execution_payload = payload;
    manager.post_event(std::move(release));
    const auto outcome = wait_outcome(manager);
    const int64_t finish_time = monotonic_time_us();

    backend->shutdown();
    worker->stop();
    manager.stop();
    std::string failure = cpu_error;
    {
        std::lock_guard<std::mutex> lock(context->mutex);
        if (failure.empty()) failure = context->error_message;
        if (failure.empty() && worker->get_affinity_error() != 0) {
            failure = "pthread_setaffinity_np failed";
        }
        if (failure.empty() && outcome &&
            outcome->state != JobState::COMPLETED) {
            failure = "runtime node failure; see preceding RuntimeManager log";
        }
        if (failure.empty() && !outcome) {
            failure = stop_requested ? "stopped by signal"
                                     : "job outcome timeout";
        }
        print_summary(config, *context, outcome,
                      worker->get_affinity_error(),
                      worker->get_actual_core(), finish_time - release_time,
                      failure);
    }
    if (stop_requested) {
        std::cerr << "RADARSAT-1 FFT DAG stopped safely\n";
        return 130;
    }
    if (!outcome || outcome->state != JobState::COMPLETED) {
        std::cerr << "RADARSAT-1 FFT DAG failed or timed out";
        if (!cpu_error.empty()) std::cerr << ": " << cpu_error;
        std::cerr << '\n';
        return 1;
    }
    std::cout << "CPU_RESULT energy=" << statistics.energy
              << " peak_magnitude_squared="
              << statistics.peak_magnitude_squared;
    if (statistics.reference_checked) {
        std::cout << " snr_db=" << statistics.snr_db
                  << " correlation=" << statistics.correlation
                  << " reference_passed=" << statistics.reference_passed;
    }
    std::cout << '\n';
    return 0;
}

void usage(const char* program) {
    std::cerr
        << "Usage: " << program
        << " [--inspect-only] [--run --confirm-fresh-reset]"
        << " [--config PATH] [--input PATH] [--reference PATH]"
        << " [--output PATH] [--contract PATH] [--manifest PATH]"
        << " [--timeout-ms N]\n";
}

}

int main(int argc, char** argv) {
    Options options;
    try {
        for (int index = 1; index < argc; ++index) {
            const std::string argument = argv[index];
            if (argument == "--run") {
                options.run = true;
            } else if (argument == "--inspect-only") {
                options.run = false;
            } else if (argument == "--confirm-fresh-reset") {
                options.confirm_fresh_reset = true;
            } else if (argument == "--config" && index + 1 < argc) {
                options.config_path = argv[++index];
            } else if (argument == "--input" && index + 1 < argc) {
                options.input_path = argv[++index];
            } else if (argument == "--reference" && index + 1 < argc) {
                options.reference_output_path = argv[++index];
            } else if (argument == "--output" && index + 1 < argc) {
                options.output_path = argv[++index];
            } else if (argument == "--contract" && index + 1 < argc) {
                options.contract_path = argv[++index];
            } else if (argument == "--manifest" && index + 1 < argc) {
                options.manifest_path = argv[++index];
            } else if (argument == "--timeout-ms" && index + 1 < argc) {
                options.timeout_ms =
                    static_cast<unsigned>(std::stoul(argv[++index]));
            } else {
                usage(argv[0]);
                return 2;
            }
        }
    } catch (const std::exception&) {
        usage(argv[0]);
        return 2;
    }

    Radarsat1FftApplicationConfig config;
    std::string error_message;
    if (!load_radarsat1_fft_config(options.config_path, config,
                                    error_message)) {
        std::cerr << "Configuration error: " << error_message << '\n';
        return 2;
    }
    if (options.input_path) config.input_path = *options.input_path;
    if (options.reference_output_path) {
        config.reference_output_path = *options.reference_output_path;
    }
    if (options.output_path) config.output_path = *options.output_path;
    if (options.contract_path) config.contract_path = *options.contract_path;
    if (options.manifest_path) config.manifest_path = *options.manifest_path;
    if (options.timeout_ms) config.timeout_ms = *options.timeout_ms;

    const bool ready = inspect(config);
    if (!options.run) return ready ? 0 : 1;
    if (!ready || !options.confirm_fresh_reset) {
        std::cerr << "Refusing hardware execution: environment and explicit"
                     " fresh-reset confirmation are required\n";
        return 1;
    }
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    return run(config, options.confirm_fresh_reset);
}
