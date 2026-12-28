#include "applications/csa.h"
#include "backend/fpga_backend.h"
#include "device/csa_fpga_device_driver.h"
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <fcntl.h>
#include <unistd.h>

namespace {
volatile std::sig_atomic_t interrupted = 0;
void signal_handler(int) { interrupted = 1; }
struct Options {
    bool run{false}, confirmed{false};
    int function{100};
    uint64_t begin{0}, frames{1};
    unsigned timeout_ms{2000}, deadline_ms{0};
    std::string input, coefficient, output, reference;
    std::string fft_contract{"config/hardware/csa/fft_hardware_contract.json"};
    std::string m2_contract{"config/hardware/csa/m2_hardware_contract.json"};
};
uint64_t number(const std::string& text) {
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("invalid unsigned integer");
    return std::stoull(text);
}
int64_t monotonic_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
void usage() {
    std::cout << "csa_fpga_node_board_test [--inspect-only] [--run --confirm-static-design]"
                 " --function 100|110|120|130|140|150|160|2048"
                 " --input PATH [--coefficient PATH] [--output NEW_PATH]"
                 " [--begin N] [--frames N] [--timeout-ms N] [--deadline-ms N]"
                 " [--fft-contract PATH] [--m2-contract PATH] [--reference PATH]\n";
}
Options parse(int argc, char** argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--run") options.run = true;
        else if (argument == "--inspect-only") options.run = false;
        else if (argument == "--confirm-static-design") options.confirmed = true;
        else {
            if (index + 1 >= argc) throw std::invalid_argument("missing option argument");
            const std::string value = argv[++index];
            if (argument == "--input") options.input = value;
            else if (argument == "--coefficient") options.coefficient = value;
            else if (argument == "--output") options.output = value;
            else if (argument == "--reference") options.reference = value;
            else if (argument == "--fft-contract") options.fft_contract = value;
            else if (argument == "--m2-contract") options.m2_contract = value;
            else if (argument == "--begin") options.begin = number(value);
            else if (argument == "--frames") options.frames = number(value);
            else if (argument == "--function") {
                const auto function = number(value);
                if (function > INT32_MAX) throw std::invalid_argument("function ID overflow");
                options.function = static_cast<int>(function);
            } else if (argument == "--timeout-ms" || argument == "--deadline-ms") {
                const auto duration = number(value);
                if (duration > 600000) throw std::invalid_argument("timeout too large");
                if (argument == "--timeout-ms") options.timeout_ms = static_cast<unsigned>(duration);
                else options.deadline_ms = static_cast<unsigned>(duration);
            } else throw std::invalid_argument("unknown option " + argument);
        }
    }
    if (!options.frames || options.frames > 750 || options.begin > 3000 ||
        !options.timeout_ms) throw std::invalid_argument("invalid frame range/timeout");
    return options;
}
bool inspect_path(const std::string& path, int mode) {
    const bool accessible = !path.empty() && ::access(path.c_str(), mode) == 0;
    std::cout << "INSPECT path=" << path << " accessible=" << accessible << '\n';
    return accessible;
}
std::shared_ptr<BufferStorage> input_file(const std::string& path) {
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) throw std::runtime_error("cannot open input " + path);
    auto buffer = BufferStorage::from_file(descriptor);
    ::close(descriptor);
    if (!buffer) throw std::runtime_error("input must be a regular file");
    buffer->validity = BufferValidity::VALID;
    return buffer;
}
std::shared_ptr<BufferStorage> output_file(const std::string& path, uint64_t bytes) {
    const int descriptor = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (descriptor < 0) throw std::runtime_error("output must be a new file: " + path);
    if (::ftruncate(descriptor, static_cast<off_t>(bytes))) {
        ::close(descriptor);
        throw std::runtime_error("cannot size output");
    }
    auto buffer = BufferStorage::from_file(descriptor);
    ::close(descriptor);
    if (!buffer) throw std::runtime_error("cannot retain output descriptor");
    return buffer;
}
bool compare_reference(const BufferView& view, const std::string& path) {
    auto reference = input_file(path);
    if (reference->capacity() != view.length) return false;
    std::vector<uint8_t> actual(16384), expected(16384);
    for (uint64_t offset = 0; offset < view.length;) {
        const auto bytes = static_cast<std::size_t>(std::min<uint64_t>(actual.size(), view.length - offset));
        if (!view.storage->read(view.offset + offset, actual.data(), bytes) ||
            !reference->read(offset, expected.data(), bytes) ||
            !std::equal(actual.begin(), actual.begin() + bytes, expected.begin())) return false;
        offset += bytes;
    }
    return true;
}
}

int main(int argc, char** argv) {
    try {
        const auto options = parse(argc, argv);
        auto registry = std::make_shared<ExecutionRegistry>();
        if (!register_csa_cpu_functions(*registry, 0, 0) ||
            !register_csa_fpga_functions(*registry, 30) || !registry->freeze())
            throw std::runtime_error("CSA registry initialization failed");
        const auto definition = registry->definition(options.function);
        if (!definition || !registry->implementation(options.function, NodeType::FPGA))
            throw std::invalid_argument("function is not a static FPGA capability");
        bool ready = inspect_path(options.fft_contract, R_OK);
        ready &= inspect_path(options.m2_contract, R_OK);
        ready &= inspect_path("/dev/mem", R_OK | W_OK);
        ready &= inspect_path("/dev/udmabuf0", R_OK | W_OK);
        if (!options.input.empty()) ready &= inspect_path(options.input, R_OK);
        if (!options.coefficient.empty()) ready &= inspect_path(options.coefficient, R_OK);
        std::cout << "MODE=" << (options.run ? "EXPLICIT_RUN" : "READ_ONLY")
                  << " function=" << options.function << " symbol=" << definition->symbol
                  << " begin=" << options.begin << " frames=" << options.frames << '\n';
        if (!options.run) return ready ? 0 : 1;
        if (!ready || !options.confirmed || options.input.empty() || options.output.empty())
            throw std::runtime_error("run requires ready devices, input, a new output and --confirm-static-design");
        auto data = std::make_shared<InvocationPayload>();
        data->contract_version = definition->contract_version;
        data->begin = options.begin;
        data->end = options.begin + options.frames;
        for (const auto& parameter : definition->parameters) data->parameters[parameter.name] = parameter.minimum;
        const auto frame_bytes = static_cast<uint64_t>(data->parameters.at("samples")) * 4;
        for (std::size_t index = 0; index < definition->input_formats.size(); ++index) {
            const auto bytes = index == 1 && options.function == 160 ? 4u : frame_bytes;
            auto storage = input_file(index == 0 ? options.input : options.coefficient);
            data->inputs.push_back({"input" + std::to_string(index), definition->input_formats[index],
                storage, options.begin * bytes, options.frames * bytes, BufferAccess::READ});
        }
        auto driver = std::make_shared<CsaFpgaDeviceDriver>(CsaFpgaOptions{
            options.fft_contract, options.m2_contract, options.timeout_ms}, registry);
        FpgaBackend backend(driver, csa_static_compatibility(30), {},
                            FpgaBackendResourceMode::STATIC_FUNCTION, registry);
        for (std::size_t index = 0; index < definition->output_formats.size(); ++index) {
            const auto bytes = index == 1 ? options.frames * 4 : options.frames * frame_bytes;
            auto storage = output_file(index == 0 ? options.output : options.output + ".gain.u32", bytes);
            data->outputs.push_back({"output" + std::to_string(index), definition->output_formats[index],
                                    storage, 0, bytes, BufferAccess::WRITE});
        }
        ExecutionRequest request;
        request.request_id = 1;
        request.job_id = "csa-single-node-board";
        request.node_id = definition->symbol;
        request.target = {NodeType::FPGA,30,-1,-1,options.function,-1};
        request.payload = data;
        if (!driver->supports(request)) throw std::runtime_error("invalid CSA node/Buffer/Batch request; hardware not initialized");
        if (!backend.initialize()) throw std::runtime_error("formal hardware session initialization failed");
        if (options.deadline_ms) request.deadline_monotonic_us = monotonic_us() + options.deadline_ms * 1000LL;
        std::promise<ExecutionResult> promise;
        auto completed = promise.get_future();
        std::signal(SIGINT, signal_handler);
        std::signal(SIGTERM, signal_handler);
        const auto status = backend.submit(request, [&](ExecutionResult result) { promise.set_value(std::move(result)); });
        if (status != SubmitStatus::ACCEPTED) throw std::runtime_error("SUBMIT rejected: " + std::to_string(static_cast<int>(status)));
        bool cancellation_sent = false;
        while (completed.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) {
            if (interrupted && !cancellation_sent) {
                cancellation_sent = true;
                backend.cancel(request.request_id);
            }
        }
        const auto result = completed.get();
        backend.shutdown();
        const bool success = result.status == ExecutionStatus::SUCCEEDED;
        std::cout << "NODE SUMMARY node=" << request.node_id << " device=FPGA resource=30 request_id=" << result.request_id
                  << " completed_frames=" << result.completed_frames << " expected_frames=" << options.frames
                  << " status=" << (success ? "SUCCEEDED" : "FAILED_OR_CANCELLED")
                  << " error_code=" << result.error_code << " quarantine=" << result.buffers_quarantined
                  << " teardown_quarantine=" << driver->quarantined() << " error=\"" << result.error_message << "\"\n"
                  << "EXPERIMENT TIMING backend_total_us=" << result.actual_exec_us
                  << " start_monotonic_us=" << result.start_time_us << " end_monotonic_us=" << result.end_time_us
                  << " boundary=Batch_IO_route_gain_DMA_cache_poll_not_pure_core\n";
        bool reference_ok = true;
        if (success && !options.reference.empty()) {
            reference_ok = compare_reference(data->outputs[0], options.reference);
            std::cout << "REFERENCE byte_exact_match=" << reference_ok << '\n';
        }
        return interrupted ? 130 : success && reference_ok && !driver->quarantined() ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        usage();
        return 1;
    }
}
