#include "applications/csa.h"
#include "backend/fpga_backend.h"
#include "device/csa_fpga_device_driver.h"
#ifdef _GNU_SOURCE
#undef _GNU_SOURCE
#endif
extern "C" {
#include "csa_fpga_backend.h"
#include "csa_cpu_fft.h"
#include "csa_cpu_m2.h"
#include "ffttest.h"
}
#include <chrono>
#include <condition_variable>
#include <future>
#include <iostream>
#include <stdexcept>

namespace {
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
int64_t clock_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
struct Model {
    int opens{0}, closes{0}, fft_routes{0}, m2_routes{0}, frames{0}, failure_at{0};
    csa_stage stage{CSA_STAGE_S2};
    std::mutex mutex;
    std::condition_variable condition;
    bool gate{false}, started{false}, release{false};
};
int open_model(void* pointer) { ++static_cast<Model*>(pointer)->opens; return 0; }
int close_model(void* pointer, int) { ++static_cast<Model*>(pointer)->closes; return 0; }
int route_fft(void* pointer, unsigned mode, unsigned samples) {
    auto& model = *static_cast<Model*>(pointer);
    ++model.fft_routes;
    check(samples == (mode == 1 || mode == 0 ? 2048u : 4096u), "mode/size contract");
    model.stage = mode == 1 ? CSA_STAGE_S2 : mode == 3 ? CSA_STAGE_S5 : mode == 2 ? CSA_STAGE_S7 : CSA_STAGE_S10;
    return 0;
}
int route_m2(void* pointer) { ++static_cast<Model*>(pointer)->m2_routes; return 0; }
bool fail_frame(Model& model) {
    {
        std::unique_lock<std::mutex> lock(model.mutex);
        ++model.frames;
        model.started = true;
        model.condition.notify_all();
        if (model.gate) model.condition.wait(lock, [&] { return model.release; });
    }
    return model.failure_at == model.frames;
}
int fft_model(void* pointer, const uint8_t* input, uint8_t* output, unsigned bytes) {
    auto& model = *static_cast<Model*>(pointer);
    if (fail_frame(model)) return -1;
    csa_cpu_fft_stats stats{};
    return csa_cpu_fft_process(model.stage, input, output, bytes / 4, &stats);
}
int m2_model(void* pointer, const uint8_t* input, const uint8_t* coefficient,
             uint8_t* output, unsigned samples, uint32_t* status) {
    auto& model = *static_cast<Model*>(pointer);
    if (fail_frame(model)) return -1;
    csa_cpu_m2_stats stats{};
    const int result = csa_cpu_m2_process(input, coefficient, output, samples, &stats);
    *status = (stats.saturation_i_count ? 128u : 0u) | (stats.saturation_q_count ? 256u : 0u);
    return result;
}
std::shared_ptr<const csa_fpga_hw_ops> operations() {
    return std::make_shared<csa_fpga_hw_ops>(csa_fpga_hw_ops{
        open_model, route_fft, fft_model, route_m2, m2_model, nullptr, close_model});
}
std::shared_ptr<ExecutionRegistry> registry() {
    auto result = std::make_shared<ExecutionRegistry>();
    check(register_csa_cpu_functions(*result, 0, 0), "CPU definitions");
    check(register_csa_fpga_functions(*result, 30), "FPGA capabilities");
    for (int function : {100,110,120,130,140,150,160,2048})
        check(result->add_capability({31,ResourceKind::STATIC_FPGA,-1,-1,function,-1,
                                      "fpga0.shared-dma-router",{}}), "shared resource capability");
    check(result->freeze(), "freeze dual-path registry");
    return result;
}
std::shared_ptr<InvocationPayload> data(int function, uint64_t frames = 1) {
    const int stage = function == 100 || function == 2048 ? 2 : function == 110 ? 3 : function == 120 ? 5 :
        function == 130 ? 6 : function == 140 ? 7 : function == 150 ? 9 : 10;
    const int samples = stage >= 5 && stage <= 7 ? 4096 : 2048;
    auto payload = std::make_shared<InvocationPayload>();
    payload->contract_version = "csa-typed-dag-v1";
    payload->end = frames;
    payload->parameters = {{"stage",stage},{"samples",samples},{"peak_safe",0}};
    auto input = std::make_shared<BufferStorage>(frames * samples * 4);
    input->validity = BufferValidity::VALID;
    const int amplitude = stage == 2 ? 8192 : stage == 5 ? 16384 : stage == 7 ? 512 : stage == 10 ? 128 : 10;
    for (uint64_t index = 0; index < frames; ++index) {
        input->bytes[index * samples * 4] = static_cast<uint8_t>(amplitude);
        input->bytes[index * samples * 4 + 1] = static_cast<uint8_t>(amplitude >> 8);
    }
    auto output = std::make_shared<BufferStorage>(input->capacity());
    payload->inputs.push_back({"input","le-iq16-natural",input,0,input->capacity(),BufferAccess::READ});
    payload->outputs.push_back({"output","le-iq16-natural",output,0,output->capacity(),BufferAccess::WRITE});
    if (stage == 3 || stage == 6 || stage == 9 || stage == 10) {
        const bool s10 = stage == 10;
        auto coefficient = std::make_shared<BufferStorage>(s10 ? frames * 4 : input->capacity());
        coefficient->validity = BufferValidity::VALID;
        if (s10) for (uint64_t index = 0; index < frames; ++index) coefficient->bytes[index * 4] = 32;
        else for (uint64_t index = 0; index < frames * samples; ++index) coefficient->bytes[index * 4 + 1] = 0x40;
        payload->inputs.push_back({"coefficient",s10 ? "le-u32-gain" : "le-complex-q15",coefficient,
                                   0,coefficient->capacity(),BufferAccess::READ});
        if (s10) {
            auto actual = std::make_shared<BufferStorage>(frames * 4);
            payload->outputs.push_back({"actual-gain","le-u32-gain",actual,0,frames*4,BufferAccess::WRITE});
        }
    }
    return payload;
}
ExecutionRequest request(int function, uint64_t identity, std::shared_ptr<InvocationPayload> payload) {
    ExecutionRequest work;
    work.request_id = identity;
    work.job_id = "test-only-model";
    work.node_id = "Batch";
    work.target = {NodeType::FPGA,30,-1,-1,function,-1};
    work.payload = std::move(payload);
    return work;
}
ExecutionResult run(FpgaBackend& backend, ExecutionRequest request) {
    std::promise<ExecutionResult> promise;
    auto result = promise.get_future();
    check(backend.submit(std::move(request), [&](ExecutionResult value) { promise.set_value(std::move(value)); }) ==
          SubmitStatus::ACCEPTED, "request accepted");
    check(result.wait_for(std::chrono::seconds(3)) == std::future_status::ready, "asynchronous result");
    return result.get();
}
void repeated_and_modes() {
    auto table = registry();
    auto model = std::make_shared<Model>();
    auto driver = CsaFpgaDeviceDriver::with_test_ops(table, operations(), model);
    FpgaBackend backend(driver,csa_static_compatibility(30),{},FpgaBackendResourceMode::STATIC_FUNCTION,table);
    check(backend.initialize(), "open shared model session");
    uint64_t identity = 1;
    for (int function : {100,100,120,140,110,130,150,160,2048}) {
        auto payload = data(function, 2);
        const auto result = run(backend,request(function,identity++,payload));
        check(result.status == ExecutionStatus::SUCCEEDED && result.completed_frames == 2,
              "entire repeated Batch completed");
        check(payload->outputs[0].storage->validity == BufferValidity::VALID, "outputs visible before callback");
        const int expected = function == 110 ? 120 : function == 130 || function == 150 ? 5 :
                             function == 140 ? 8 : function == 160 ? 2 : 4;
        const auto& bytes = payload->outputs[0].storage->bytes;
        check((bytes[0] | (static_cast<int>(bytes[1]) << 8)) == expected, "software hardware-ops model numerical check");
    }
    check(model->opens == 1 && model->frames == 18, "one session, multiple nodes and frames");
    check(backend.configure({},[](ReconfigurationResult){}) == ReconfigurationSubmitStatus::INVALID_REQUEST,
          "static SUBMIT never triggers DFX CONFIG");
    backend.shutdown();
    check(model->closes == 1, "shared session closes once");
}
void failure_and_timeout() {
    auto table = registry();
    auto model = std::make_shared<Model>();
    model->failure_at = 2;
    auto driver = CsaFpgaDeviceDriver::with_test_ops(table,operations(),model);
    FpgaBackend backend(driver,csa_static_compatibility(30),{},FpgaBackendResourceMode::STATIC_FUNCTION,table);
    check(backend.initialize(),"failure session initialize");
    auto payload = data(100,3);
    const auto result = run(backend,request(100,1,payload));
    check(result.status == ExecutionStatus::FAILED && result.completed_frames == 1, "partial Batch fails");
    check(result.buffers_quarantined && driver->quarantined(), "failed session quarantined");
    check(payload->outputs[0].storage->validity == BufferValidity::QUARANTINED, "Buffer quarantine visible");
    std::atomic<int> callbacks{0};
    check(backend.submit(request(100,2,data(100)),[&](ExecutionResult){++callbacks;}) ==
          SubmitStatus::DRIVER_REJECTED,"poisoned session cannot be reused");
    backend.shutdown();
    check(callbacks == 0 && model->closes == 1,"rejection has no callback or duplicate cleanup");

    model = std::make_shared<Model>();
    driver = CsaFpgaDeviceDriver::with_test_ops(table,operations(),model);
    FpgaBackend timed(driver,csa_static_compatibility(30),{},FpgaBackendResourceMode::STATIC_FUNCTION,table);
    check(timed.initialize(),"timed initialize");
    auto expired = request(100,3,data(100));
    expired.deadline_monotonic_us = clock_us() - 1;
    const auto timeout = run(timed,std::move(expired));
    check(timeout.status == ExecutionStatus::FAILED && model->frames == 0 &&
          timeout.error_code == static_cast<int>(CsaFpgaError::DEADLINE_EXPIRED),"expired request does not touch hardware");
    timed.shutdown();
}
void cancellation_and_drain(bool cancel) {
    auto table = registry();
    auto model = std::make_shared<Model>();
    model->gate = true;
    auto driver = CsaFpgaDeviceDriver::with_test_ops(table,operations(),model);
    auto backend = std::make_shared<FpgaBackend>(driver,csa_static_compatibility(30),
        FpgaBackend::EventCallback{},FpgaBackendResourceMode::STATIC_FUNCTION,table);
    FpgaBackend other(driver,csa_static_compatibility(31),{},FpgaBackendResourceMode::STATIC_FUNCTION,table);
    check(backend->initialize() && other.initialize(),"shared driver initialize idempotent");
    std::promise<ExecutionResult> promise;
    auto result = promise.get_future();
    std::atomic<int> callbacks{0};
    check(backend->submit(request(100,1,data(100,2)),[&](ExecutionResult value){++callbacks;promise.set_value(value);}) ==
          SubmitStatus::ACCEPTED,"gated accept");
    {
        std::unique_lock<std::mutex> lock(model->mutex);
        check(model->condition.wait_for(lock,std::chrono::seconds(2),[&]{return model->started;}),"frame started");
    }
    auto competitor = request(120,2,data(120));
    competitor.target.resource_id = 31;
    check(other.submit(competitor,[](ExecutionResult){}) == SubmitStatus::RESOURCE_BUSY,
          "shared DMA domain serializes different Backend resources");
    if(cancel) check(backend->cancel(1),"explicit cancel accepted");
    auto closed = std::async(std::launch::async,[&]{backend->shutdown();});
    check(closed.wait_for(std::chrono::milliseconds(5)) == std::future_status::timeout,"shutdown waits for accepted hardware operation");
    {
        std::lock_guard<std::mutex> lock(model->mutex);
        model->release = true;
    }
    model->condition.notify_all();
    check(result.wait_for(std::chrono::seconds(3)) == std::future_status::ready,"shutdown completion");
    const auto outcome = result.get();
    closed.get();
    check(callbacks == 1,"callback exactly once, before shutdown returns");
    check(outcome.status == (cancel ? ExecutionStatus::CANCELLED : ExecutionStatus::SUCCEEDED),"cancel/drain result");
    other.shutdown();
}

struct Handshake {
    unsigned request{0};
    int done{0};
    bool modern{false};
    uint64_t ticks{0};
};
int set_gpio(void* pointer,unsigned,unsigned request) {
    auto& model = *static_cast<Handshake*>(pointer);
    model.request = request;
    if (model.modern) model.done = request ? 0 : 1;
    else if (request) model.done = 1;
    return 0;
}
int read_gpio(void* pointer) { return static_cast<Handshake*>(pointer)->done; }
uint64_t tick_gpio(void* pointer) { return ++static_cast<Handshake*>(pointer)->ticks; }
void delay_gpio(void*,unsigned) {}
void handshake_compatibility() {
    Handshake model;
    struct gpio gpio{};
    gpio.ctx = &model;
    gpio.set_outputs = set_gpio;
    gpio.read_done = read_gpio;
    gpio.clock_ms = tick_gpio;
    gpio.sleep_us = delay_gpio;
    struct contract settings{};
    settings.mode = 1;
    settings.setup = 1;
    check(fft_configure(&gpio,&settings,100)==0,"legacy sticky handshake retained");
    check(fft_configure(&gpio,&settings,100)!=0,"legacy second config still rejects stale done");
    model = Handshake{};
    model.modern = true;
    check(fft_configure_csa(&gpio,&settings,100)==0,"CSA high-low handshake");
    check(fft_configure_csa(&gpio,&settings,100)==0,"CSA repeated configuration");
}

void invalid_requests_and_reentrancy() {
    auto table = registry();
    auto model = std::make_shared<Model>();
    auto driver = CsaFpgaDeviceDriver::with_test_ops(table,operations(),model);
    FpgaBackend backend(driver,csa_static_compatibility(30),{},FpgaBackendResourceMode::STATIC_FUNCTION,table);
    check(backend.initialize(),"negative session initialize");
    auto malformed = data(100);
    malformed->inputs[0].length = 4;
    auto work = request(100,1,malformed);
    check(!driver->supports(work),"invalid frame extents rejected before hardware");
    std::atomic<int> callbacks{0};
    check(backend.submit(work,[&](ExecutionResult){++callbacks;})==SubmitStatus::DRIVER_REJECTED,
          "malformed Batch rejected");
    check(model->frames==0 && callbacks==0,"rejection does not execute or complete");
    auto first = data(100);
    std::promise<ExecutionResult> done;
    std::atomic<bool> guarded{false};
    check(backend.submit(request(100,2,first),[&](ExecutionResult result){
        try { backend.shutdown(); } catch(const std::logic_error&) { guarded=true; }
        done.set_value(std::move(result));
    })==SubmitStatus::ACCEPTED,"reentrant callback request");
    check(done.get_future().get().status==ExecutionStatus::SUCCEEDED && guarded,
          "callback shutdown is rejected instead of deadlocking");
    check(backend.submit(request(100,2,data(100)),[&](ExecutionResult){++callbacks;})==SubmitStatus::DRIVER_REJECTED,
          "duplicate accepted identity rejected");
    backend.shutdown();
    check(callbacks==0,"duplicate has no completion");
}

void session_guard_test() {
    check(ffttest_session_claim()==0,"real device lease available");
    check(ffttest_session_claim()!=0,"legacy and CSA cannot claim concurrently");
    ffttest_session_release();
    check(ffttest_session_claim()==0,"clean close releases real lease");
    ffttest_session_quarantine();
    ffttest_session_release();
    check(ffttest_session_claim()!=0,"quarantined hardware cannot auto-recover");
}
}
int main() {
    try {
        repeated_and_modes();
        failure_and_timeout();
        cancellation_and_drain(true);
        cancellation_and_drain(false);
        handshake_compatibility();
        invalid_requests_and_reentrancy();
        session_guard_test();
        std::cout << "CSA FPGA adapter: PASS (injected hardware ops only; NO BOARD ACCESS)\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL: " << error.what() << '\n'; return 1; }
}
