#include "device/csa_fpga_device_driver.h"
#include "runtime/cpu_topology.h"
#ifdef _GNU_SOURCE
#undef _GNU_SOURCE
#endif
extern "C" {
#include "csa_fpga_formal_bridge.h"
}
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <sched.h>

namespace {
int64_t monotonic_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
thread_local const void* callback_owner = nullptr;

bool transfer_view(const BufferView& view, uint64_t frame, void* memory,
                   std::size_t bytes, bool output) {
    if (!bytes || frame > UINT64_MAX / bytes) return false;
    const uint64_t relative = frame * bytes;
    if (relative > view.length || bytes > view.length - relative) return false;
    return output ? view.storage->write(view.offset + relative, memory, bytes)
                  : view.storage->read(view.offset + relative, memory, bytes);
}
}

class CsaFpgaDeviceDriver::Impl {
public:
    Impl(CsaFpgaOptions configured_options, std::shared_ptr<const ExecutionRegistry> configured_registry)
        : options(std::move(configured_options)), registry(std::move(configured_registry)) {
        dag_valid = csa_typed_dag_build_4batch(&dag) == 0;
    }

    bool initialize() {
        std::unique_lock<std::mutex> lock(mutex);
        if (closing || closed || !registry) return false;
        if (initialized) return true;
        if (!dag_valid) return false;
        if (!test_ops) {
#ifndef __aarch64__
            return false;
#else
            if (!options.timeout_ms || options.timeout_ms > 600000 ||
                options.fft_contract_path.empty() || options.m2_contract_path.empty()) return false;
            if (ffttest_session_claim()) return false;
            owns_real_session = true;
            stopped = 0;
            if (fft_modes_validate_aa9_contract(options.fft_contract_path.c_str(), 1, &fft_contract) ||
                m2_validate_contract(options.m2_contract_path.c_str(), 4096, 1, &m2_contract)) {
                release_real_session();
                return false;
            }
            bridge = {&fft_contract, &m2_contract, options.timeout_ms, nullptr, 0};
            backend = csa_fpga_backend_create(&context, csa_fpga_formal_ops(), &bridge);
#endif
        } else {
            backend = csa_fpga_backend_create(&context, test_ops.get(), test_context.get());
        }
        if (backend.probe(backend.context) || backend.open(backend.context)) {
            if (owns_real_session) poisoned = true;
            release_real_session();
            return false;
        }
        try { worker = std::thread([this] { worker_loop(); }); }
        catch (...) {
            backend.close(backend.context);
            if (context.quarantined) poisoned = true;
            release_real_session();
            return false;
        }
        condition.wait(lock, [this] { return worker_started; });
        if (worker_affinity_error) {
            lock.unlock();
            worker.join();
            lock.lock();
            backend.close(backend.context);
            if (context.quarantined) poisoned = true;
            release_real_session();
            closed = true;
            return false;
        }
        initialized = true;
        return true;
    }

    std::optional<csa_dag_node> describe(const ExecutionRequest& request) const {
        if (request.target.node_type != NodeType::FPGA || request.target.rp_id != -1 ||
            request.target.configuration_id != -1) return std::nullopt;
        const auto data = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        if (!data || data->begin >= data->end || data->end > UINT32_MAX) return std::nullopt;
        const unsigned function = request.target.function_id == 2048 ? 100u
            : static_cast<unsigned>(request.target.function_id);
        for (unsigned index = 0; index < dag.node_count; ++index) {
            const auto& node = dag.nodes[index];
            if (node.hardware_function_number != function || node.fpga_capability != CSA_CAP_AVAILABLE ||
                data->begin < node.begin || data->end > node.end) continue;
            auto stage = data->parameters.find("stage");
            auto samples = data->parameters.find("samples");
            if (stage == data->parameters.end() || samples == data->parameters.end() ||
                stage->second != node.stage || samples->second != node.samples_per_frame) return std::nullopt;
            if (node.stage == CSA_STAGE_S10) {
                auto policy = data->parameters.find("peak_safe");
                if (policy == data->parameters.end() || policy->second != 0) return std::nullopt;
            }
            const uint64_t count = data->end - data->begin;
            const uint64_t bytes = node.bytes_per_frame;
            const bool s10 = node.stage == CSA_STAGE_S10;
            if (data->inputs.size() != node.input_count || data->outputs.size() != (s10 ? 2u : 1u) ||
                data->inputs[0].length != count * bytes || data->outputs[0].length != count * bytes ||
                (node.input_count == 2 && data->inputs[1].length != count * (s10 ? 4u : bytes)) ||
                (s10 && data->outputs[1].length != count * 4u)) return std::nullopt;
            auto batch = node;
            batch.begin = static_cast<uint32_t>(data->begin);
            batch.end = static_cast<uint32_t>(data->end);
            batch.frames = static_cast<uint32_t>(count);
            return batch;
        }
        return std::nullopt;
    }

    bool execute_async(ExecutionRequest request, CompletionCallback callback) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!initialized || closing || closed || poisoned || pending || current || !callback ||
            identities.count(request.request_id) || registry->validate(request) != SubmitStatus::ACCEPTED)
            return false;
        const auto node = describe(request);
        if (!node) return false;
        auto control = std::make_shared<Control>();
        control->identity = request.request_id;
        identities.insert(request.request_id);
        pending = Work{std::move(request), std::move(callback), *node, std::move(control)};
        condition.notify_all();
        return true;
    }

    bool cancel(uint64_t identity) {
        std::lock_guard<std::mutex> lock(mutex);
        if (current && current->identity == identity) { current->cancelled = true; return true; }
        if (pending && pending->control->identity == identity) {
            pending->control->cancelled = true;
            return true;
        }
        return false;
    }

    void shutdown() {
        if (callback_owner == this)
            throw std::logic_error("CSA Driver shutdown/destruction must be on its control thread");
        std::lock_guard<std::mutex> join_lock(join_mutex);
        {
            std::lock_guard<std::mutex> lock(mutex);
            closing = true;
        }
        condition.notify_all();
        if (worker.joinable()) worker.join();
        std::lock_guard<std::mutex> lock(mutex);
        if (initialized) {
            backend.close(backend.context);
            if (context.quarantined) poisoned = true;
            if (context.quarantined) std::cerr << "[CSA] session close failed or quarantined; no automatic reuse\n";
        }
        release_real_session();
        initialized = false;
        closed = true;
    }

    bool quarantined() const { return poisoned.load(); }

    bool supports(const ExecutionRequest& request) const {
        return dag_valid && registry && registry->validate(request) == SubmitStatus::ACCEPTED &&
               describe(request).has_value();
    }

    std::shared_ptr<const csa_fpga_hw_ops> test_ops;
    std::shared_ptr<void> test_context;
private:
    struct Control { uint64_t identity{0}; std::atomic<bool> cancelled{false}; };
    struct Work {
        ExecutionRequest request;
        CompletionCallback callback;
        csa_dag_node node;
        std::shared_ptr<Control> control;
    };

    void release_real_session() {
        if (!owns_real_session) return;
        if (poisoned) ffttest_session_quarantine();
        ffttest_session_release();
        owns_real_session = false;
    }

    FpgaDriverResult execute(Work& work) {
        FpgaDriverResult result;
        result.start_time_us = monotonic_us();
        const auto data = std::dynamic_pointer_cast<const InvocationPayload>(work.request.payload);
        const auto bytes = work.node.bytes_per_frame;
        std::vector<uint32_t> input(bytes / 4), coefficient(bytes / 4), output(bytes / 4);
        const auto fail = [&](CsaFpgaError code, const char* message) {
            result.success = false;
            result.error_code = static_cast<int>(code);
            result.error_message = message;
        };
        for (uint32_t global = work.node.begin; global < work.node.end; ++global) {
            if (work.control->cancelled) {
                fail(CsaFpgaError::CANCELLED, "cancelled at a frame boundary; no forced DMA interruption");
                result.cancelled = true;
                break;
            }
            if (work.request.deadline_monotonic_us && monotonic_us() >= work.request.deadline_monotonic_us) {
                fail(CsaFpgaError::DEADLINE_EXPIRED, "FPGA request deadline expired between frames");
                break;
            }
            const uint64_t local = global - work.node.begin;
            const bool s10 = work.node.stage == CSA_STAGE_S10;
            const std::size_t coefficient_bytes = s10 ? 4u : bytes;
            if (!transfer_view(data->inputs[0], local, input.data(), bytes, false) ||
                (work.node.input_count == 2 && !transfer_view(data->inputs[1], local, coefficient.data(), coefficient_bytes, false))) {
                fail(CsaFpgaError::IO_FAILED, "CSA input/coefficient/gain read failed");
                break;
            }
            csa_backend_buffer inputs[2] = {{nullptr, input.data(), bytes, CSA_OWNER_CPU},
                {nullptr, coefficient.data(), coefficient_bytes, CSA_OWNER_CPU}};
            csa_backend_buffer destination{nullptr, output.data(), bytes, CSA_OWNER_CPU};
            csa_backend_result frame{};
            if (csa_fpga_execute_frame(&backend, &work.node, global, inputs,
                                       work.node.input_count, &destination, &frame)) {
                fail(context.quarantined ? CsaFpgaError::HARDWARE_FAILED : CsaFpgaError::INVALID_BATCH,
                     context.quarantined ? "formal FPGA hardware route/phase failed or timed out; see native diagnostics"
                                         : "formal FPGA numeric preparation failed; frame not submitted");
                if (context.quarantined) {
                    poisoned = true;
                    result.buffers_quarantined = true;
                    backend.close(backend.context);
                }
                break;
            }
            if (!transfer_view(data->outputs[0], local, output.data(), bytes, true) ||
                (s10 && !transfer_view(data->outputs[1], local, coefficient.data(), 4, true))) {
                fail(CsaFpgaError::IO_FAILED, "CSA output/actual gain write failed");
                break;
            }
            ++result.completed_frames;
        }
        if (!result.error_code && result.completed_frames == work.node.frames) result.success = true;
        if (work.control->cancelled && !result.buffers_quarantined) {
            fail(CsaFpgaError::CANCELLED, "cancelled before completion publication");
            result.cancelled = true;
        }
        result.end_time_us = monotonic_us();
        if (work.request.deadline_monotonic_us && result.end_time_us > work.request.deadline_monotonic_us &&
            !result.error_code) fail(CsaFpgaError::DEADLINE_EXPIRED, "deadline expired at FPGA result collection");
        return result;
    }

    void worker_loop() {
        callback_owner = this;
        CpuBinding binding;
        if (options.device_cpu_core >= 0) binding = bind_current_thread(options.device_cpu_core);
        {
            std::lock_guard<std::mutex> lock(mutex);
            worker_affinity_error = binding.error;
            worker_started = true;
        }
        condition.notify_all();
        if (options.device_cpu_core >= 0)
            std::cout << "[CsaDevice] target_core=" << binding.target << " actual_core=" << binding.actual
                      << " affinity_error=" << binding.error << '\n';
        if (binding.error) { callback_owner = nullptr; return; }
        while (true) {
            std::optional<Work> work;
            {
                std::unique_lock<std::mutex> lock(mutex);
                condition.wait(lock, [this] { return closing || pending.has_value(); });
                if (!pending && closing) break;
                work = std::move(pending);
                pending.reset();
                current = work->control;
            }
            FpgaDriverResult result;
            const auto started = monotonic_us();
            try { result = execute(*work); }
            catch (const std::exception& error) {
                result.start_time_us = started;
                result.end_time_us = monotonic_us();
                result.error_code = static_cast<int>(CsaFpgaError::HARDWARE_FAILED);
                result.error_message = error.what();
                poisoned = true;
                result.buffers_quarantined = true;
                context.quarantined = 1;
                backend.close(backend.context);
            } catch (...) {
                result.start_time_us = started;
                result.end_time_us = monotonic_us();
                result.error_code = static_cast<int>(CsaFpgaError::HARDWARE_FAILED);
                result.error_message = "unexpected CSA execution exception";
                result.buffers_quarantined = true;
                poisoned = true;
                context.quarantined = 1;
                backend.close(backend.context);
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                current.reset();
            }
            result.actual_cpu_core = sched_getcpu();
            try { work->callback(std::move(result)); } catch (...) {}
        }
        callback_owner = nullptr;
    }

    CsaFpgaOptions options;
    std::shared_ptr<const ExecutionRegistry> registry;
    mutable std::mutex mutex;
    std::mutex join_mutex;
    std::condition_variable condition;
    std::thread worker;
    std::optional<Work> pending;
    std::shared_ptr<Control> current;
    std::set<uint64_t> identities;
    csa_typed_dag dag{};
    bool dag_valid{false};
    struct contract fft_contract{}, m2_contract{};
    csa_fpga_formal_bridge bridge{};
    csa_fpga_backend context{};
    csa_execution_backend backend{};
    bool initialized{false};
    bool worker_started{false};
    int worker_affinity_error{0};
    bool closing{false};
    bool closed{false};
    bool owns_real_session{false};
    std::atomic<bool> poisoned{false};
};

CsaFpgaDeviceDriver::CsaFpgaDeviceDriver(CsaFpgaOptions options,
    std::shared_ptr<const ExecutionRegistry> registry)
    : impl_(std::make_unique<Impl>(std::move(options), std::move(registry))) {}
CsaFpgaDeviceDriver::CsaFpgaDeviceDriver(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
CsaFpgaDeviceDriver::~CsaFpgaDeviceDriver() { shutdown(); }
bool CsaFpgaDeviceDriver::initialize() { return impl_->initialize(); }
bool CsaFpgaDeviceDriver::configure_async(ReconfigurationRequest, CompletionCallback) { return false; }
bool CsaFpgaDeviceDriver::execute_async(ExecutionRequest request, CompletionCallback callback) {
    return impl_->execute_async(std::move(request), std::move(callback));
}
bool CsaFpgaDeviceDriver::reset_rp(int, int) { return false; }
bool CsaFpgaDeviceDriver::cancel(uint64_t identity) { return impl_->cancel(identity); }
void CsaFpgaDeviceDriver::shutdown() { impl_->shutdown(); }
bool CsaFpgaDeviceDriver::quarantined() const { return impl_->quarantined(); }
bool CsaFpgaDeviceDriver::supports(const ExecutionRequest& request) const { return impl_->supports(request); }
bool CsaFpgaDeviceDriver::is_callback_thread() const { return callback_owner == impl_.get(); }
std::shared_ptr<CsaFpgaDeviceDriver> CsaFpgaDeviceDriver::with_test_ops(
    std::shared_ptr<const ExecutionRegistry> registry,
    std::shared_ptr<const csa_fpga_hw_ops> ops, std::shared_ptr<void> context) {
    if (!ops || !context || !ops->open || !ops->route_fft || !ops->fft_frame ||
        !ops->route_m2 || !ops->m2_frame || !ops->close) return {};
    auto impl = std::make_unique<Impl>(CsaFpgaOptions{}, std::move(registry));
    impl->test_ops = std::move(ops);
    impl->test_context = std::move(context);
    return std::shared_ptr<CsaFpgaDeviceDriver>(new CsaFpgaDeviceDriver(std::move(impl)));
}
