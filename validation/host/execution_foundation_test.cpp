#include "backend/execution_registry.h"
#include "backend/fpga_backend.h"
#include "runtime/dispatcher.h"
#include "scheduling/scheduler.h"
#include <chrono>
#include <future>
#include <iostream>
#include <cstdio>
#include <unistd.h>
#include <sched.h>
#include <stdexcept>

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

int allowed_core() {
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    require(sched_getaffinity(0, sizeof(allowed), &allowed) == 0, "get allowed cores");
    for (int core = 0; core < CPU_SETSIZE; ++core)
        if (CPU_ISSET(core, &allowed)) return core;
    throw std::runtime_error("no available CPU");
}

int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::shared_ptr<InvocationPayload> payload(uint8_t value = 5) {
    auto data = std::make_shared<InvocationPayload>();
    data->contract_version = "fixture-v1";
    data->parameters["samples"] = 4;
    auto input = std::make_shared<BufferStorage>(4);
    input->bytes.assign(4, value);
    input->validity = BufferValidity::VALID;
    auto output = std::make_shared<BufferStorage>(4);
    data->inputs.push_back({"input", "u8", input, 0, 4, BufferAccess::READ});
    data->outputs.push_back({"output", "u8", output, 0, 4, BufferAccess::WRITE});
    return data;
}

std::shared_ptr<ExecutionRegistry> registry(int core, FunctionExecutor operation) {
    auto table = std::make_shared<ExecutionRegistry>();
    require(table->add_function({77, "test.increment", "fixture-v1", {{"samples", 4, 4}},
                                 {"u8"}, {"u8"}}), "function registration");
    require(!table->add_function({77, "duplicate", "v1", {}, {}, {}}), "duplicate function rejected");
    require(table->add_implementation({77, NodeType::CPU, "host-test-fixture", std::move(operation)}),
            "CPU implementation");
    require(table->add_implementation({77, NodeType::FPGA, "fake-driver-for-test-only", {}}),
            "FPGA implementation marker");
    require(table->add_capability({core, ResourceKind::CPU, core, -1, 77, -1, "cpu", {}}), "CPU capability");
    require(table->add_capability({30, ResourceKind::STATIC_FPGA, -1, -1, 77, -1, "dma0", {}}),
            "static FPGA capability");
    require(!table->add_capability({30, ResourceKind::STATIC_FPGA, -1, 0, 77, 1, "dma0", {}}),
            "static FPGA cannot claim an RP");
    require(table->freeze(), "registry freeze");
    require(!table->add_function({88, "late", "v1", {}, {}, {}}), "registry immutable");
    return table;
}

ExecutionResult increment(const ExecutionRequest& request) {
    auto data = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
    ExecutionResult result;
    if (data->inputs[0].storage->bytes[0] == 255) {
        result.error_message = "injected operator failure";
        return result;
    }
    for (std::size_t index = 0; index < 4; ++index)
        data->outputs[0].storage->bytes[index] = data->inputs[0].storage->bytes[index] + 1;
    result.status = ExecutionStatus::SUCCEEDED;
    result.completed_frames = data->end - data->begin;
    return result;
}

ExecutionRequest request(int core, uint64_t identity, std::shared_ptr<InvocationPayload> data) {
    ExecutionRequest work;
    work.request_id = identity;
    work.job_id = "job";
    work.node_id = "node";
    work.target = {NodeType::CPU, core, core, -1, 77, -1};
    work.payload = std::move(data);
    return work;
}

void test_cpu(int core) {
    std::promise<void> started;
    std::promise<void> release;
    auto released = release.get_future().share();
    auto table = registry(core, [&](const ExecutionRequest& work) {
        started.set_value();
        released.wait();
        return increment(work);
    });
    auto worker = std::make_shared<CpuWorker>(core);
    CpuBackend cpu(worker, table);
    auto data = payload();
    std::weak_ptr<BufferStorage> lifetime = data->outputs[0].storage;
    std::promise<ExecutionResult> done;
    auto result = done.get_future();
    std::atomic<int> calls{0};
    auto work = request(core, 1, data);
    require(cpu.submit(work, [](ExecutionResult) {}) == SubmitStatus::NOT_INITIALIZED, "uninitialized rejection");
    require(cpu.initialize(), "CPU initialization");
    auto invalid = work;
    invalid.target.configuration_id = 1;
    require(cpu.submit(invalid, [](ExecutionResult) {}) == SubmitStatus::UNSUPPORTED_TARGET, "bad resource rejected");
    invalid.payload.reset();
    auto malformed = payload();
    malformed->outputs[0].length = UINT64_MAX;
    require(cpu.submit(request(core, 9, malformed), [](ExecutionResult) {}) == SubmitStatus::INVALID_REQUEST,
            "overflow rejected");
    require(cpu.submit(work, [&](ExecutionResult value) { ++calls; done.set_value(std::move(value)); }) ==
            SubmitStatus::ACCEPTED, "asynchronous accept");
    started.get_future().wait();
    require(result.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout, "no premature completion");
    require(cpu.submit(request(core, 2, payload()), [](ExecutionResult) {}) == SubmitStatus::RESOURCE_BUSY, "busy rejection");
    auto closing = std::async(std::launch::async, [&] { cpu.shutdown(); });
    require(closing.wait_for(std::chrono::milliseconds(5)) == std::future_status::timeout, "shutdown drains");
    data.reset();
    work.payload.reset();
    require(!lifetime.expired(), "async storage retained");
    release.set_value();
    require(result.wait_for(std::chrono::seconds(2)) == std::future_status::ready, "completion arrives");
    const auto outcome = result.get();
    require(outcome.status == ExecutionStatus::SUCCEEDED && outcome.actual_target.cpu_core == core, "actual CPU result");
    closing.get();
    worker->stop();
    require(calls == 1, "exactly one callback");
    require(cpu.submit(request(core, 3, payload()), [](ExecutionResult) {}) == SubmitStatus::CLOSED, "closed rejection");
    require(lifetime.expired(), "storage released after shutdown");
}

void test_failure_deadline(int core) {
    auto worker = std::make_shared<CpuWorker>(core);
    CpuBackend cpu(worker, registry(core, increment));
    require(cpu.initialize(), "failure test initialize");
    auto data = payload(255);
    std::promise<ExecutionResult> done;
    require(cpu.submit(request(core, 1, data), [&](ExecutionResult value) { done.set_value(value); }) == SubmitStatus::ACCEPTED,
            "failure accepted");
    require(done.get_future().get().status == ExecutionStatus::FAILED, "failure reported");
    cpu.shutdown();
    require(data->outputs[0].storage->validity == BufferValidity::INVALID, "failed output invalid");
    worker->stop();

    auto second_worker = std::make_shared<CpuWorker>(core);
    CpuBackend timed(second_worker, registry(core, increment));
    require(timed.initialize(), "deadline initialize");
    auto expired = request(core, 2, payload());
    expired.deadline_monotonic_us = now_us() - 1;
    std::promise<ExecutionResult> timeout;
    require(timed.submit(expired, [&](ExecutionResult value) { timeout.set_value(value); }) == SubmitStatus::ACCEPTED,
            "expired accepted then asynchronously failed");
    require(timeout.get_future().get().error_code == static_cast<int>(ExecutionError::DEADLINE_EXPIRED), "deadline error");
    timed.shutdown();
    second_worker->stop();
}

void test_mock_contract() {
    MockBackend backend([](const ExecutionRequest&) { return 99; });
    require(backend.initialize(), "Mock initializes");
    auto work = request(allowed_core(), 1, payload());
    work.target.node_type = NodeType::FPGA;
    work.target.resource_id = 30;
    std::atomic<int> calls{0};
    std::promise<ExecutionResult> done;
    require(backend.submit(work,[&](ExecutionResult result) { ++calls; done.set_value(result); }) ==
            SubmitStatus::ACCEPTED,"Mock accepts");
    require(done.get_future().get().status == ExecutionStatus::FAILED,"Mock failure preserved");
    backend.shutdown();
    require(calls==1,"Mock callback unique");
    require(backend.submit(work,[&](ExecutionResult) { ++calls; })==SubmitStatus::CLOSED,"Mock closed rejects");
    require(calls==1,"Mock rejected does not callback");
}

void test_buffer_views() {
    auto first=payload();
    auto second=payload();
    auto shared=std::make_shared<BufferStorage>(8);
    first->outputs[0].storage=shared;
    second->outputs[0].storage=shared;
    second->outputs[0].offset=4;
    BufferLease lease, other;
    std::promise<void> buffer_locked,unlock_buffer;
    auto unlocked=unlock_buffer.get_future();
    std::thread holding([&]{std::lock_guard<std::mutex> lock(shared->mutex);buffer_locked.set_value();unlocked.wait();});
    buffer_locked.get_future().wait();
    const auto waiting=other.acquire(*first);
    unlock_buffer.set_value();holding.join();
    require(waiting==SubmitStatus::RESOURCE_BUSY,"control-side lease acquisition must not wait for a computing owner");
    require(lease.acquire(*first)==SubmitStatus::ACCEPTED,"lease accept");
    require(other.acquire(*second)==SubmitStatus::ACCEPTED,"disjoint output slices may execute concurrently");
    other.finish(true,false);
    lease.finish(true,false);
    require(shared->validity==BufferValidity::VALID,"both disjoint outputs published");
    require(other.acquire(*second)==SubmitStatus::ACCEPTED,"second slice accept");
    other.finish(true,false);
    require(shared->validity==BufferValidity::VALID,"all output ranges published");
    require(lease.acquire(*first)==SubmitStatus::ACCEPTED,"quarantine lease");
    lease.finish(false,true);
    require(other.acquire(*second)==SubmitStatus::ACCEPTED,"quarantine is restricted to the failed interval");
    other.finish(true,false);
}

void test_operator_contract_failures(int core) {
    auto worker=std::make_shared<CpuWorker>(core);
    CpuBackend cpu(worker,registry(core,[](const ExecutionRequest&) {
        ExecutionResult result;
        result.status=ExecutionStatus::SUCCEEDED;
        return result;
    }));
    require(cpu.initialize(),"incomplete batch initialize");
    auto data=payload();
    std::promise<ExecutionResult> done;
    require(cpu.submit(request(core,1,data),[&](ExecutionResult result){done.set_value(result);})==SubmitStatus::ACCEPTED,
            "incomplete request accepts");
    const auto result=done.get_future().get();
    require(result.status==ExecutionStatus::FAILED&&
            result.error_code==static_cast<int>(ExecutionError::INCOMPLETE_BATCH),"incomplete Batch fails");
    cpu.shutdown();
    auto bad_worker=std::make_shared<CpuWorker>(CPU_SETSIZE);
    CpuBackend bad(bad_worker,registry(CPU_SETSIZE,increment));
    require(!bad.initialize(),"invalid affinity must fail initialization");
    bad.shutdown();
}

void test_owned_file_storage() {
    auto* file=std::tmpfile();
    require(file!=nullptr,"temporary file");
    const uint8_t input[4]={1,2,3,4};
    require(std::fwrite(input,1,4,file)==4&&std::fflush(file)==0,"file contents");
    auto storage=BufferStorage::from_file(fileno(file));
    require(storage&&storage->capacity()==4,"owned file descriptor");
    std::fclose(file);
    uint8_t actual[4]{};
    require(storage->read(0,actual,4)&&actual[3]==4,"file survives source descriptor close");
    require(!storage->read(3,actual,2),"file read extent rejected");
    const uint8_t value=7;
    require(storage->write(2,&value,1)&&storage->read(0,actual,4)&&actual[2]==7,"owned file write");
}

TaskTemplate task(int core, bool fpga) {
    TaskTemplate graph{};
    graph.task_id = "generic";
    graph.task_priority = 1;
    graph.deadline_us = graph.period_us = 2000000;
    for (const auto& name : {"A", "B", "C"}) {
        NodeTemplate node{};
        node.node_id = name;
        node.task_id = graph.task_id;
        node.node_type = fpga && node.node_id != "C" ? NodeType::FPGA : NodeType::CPU;
        node.assigned_cpu_core = core;
        node.assigned_resource_id = node.node_type == NodeType::CPU ? core : 30;
        node.function_id = 77;
        node.accel_exec_us = 1000;
        if (node.node_id == "C") node.predecessors = {"A", "B"};
        else node.successors = {"C"};
        graph.nodes.push_back(node);
    }
    graph.edges = {{"A", "C"}, {"B", "C"}};
    return graph;
}

void test_runtime(int core, bool fpga, bool fail, bool mixed_failure=false) {
    auto table = registry(core, increment);
    auto worker = std::make_shared<CpuWorker>(core);
    auto cpu = std::make_shared<CpuBackend>(worker, table);
    require(cpu->initialize(), "runtime CPU initialize");
    RuntimeManager manager(core);
    auto dispatcher = std::make_shared<Dispatcher>(&manager);
    dispatcher->register_execution_backend(core, cpu);
    auto device = std::make_shared<FakeFpgaDeviceDriver>();
    auto accelerator = std::make_shared<FpgaBackend>(device,
        std::vector<RpCompatibilityEntry>{{30, -1, 77, -1}}, FpgaBackend::EventCallback{},
        FpgaBackendResourceMode::STATIC_FUNCTION, table);
    require(accelerator->initialize(), "fake FPGA initialize");
    dispatcher->register_execution_backend(30, accelerator);
    manager.set_scheduler(std::make_shared<BaselineScheduler>());
    manager.set_dispatcher(dispatcher);
    manager.start();
    auto graph = task(core, fpga);
    if (mixed_failure) {
        graph.nodes[0].node_type=NodeType::CPU;
        graph.nodes[0].assigned_resource_id=core;
        graph.nodes[1].node_type=NodeType::FPGA;
        graph.nodes[1].assigned_resource_id=30;
        graph.nodes[1].accel_exec_us=10000;
    }
    RuntimeEvent release;
    release.type = EventType::JOB_RELEASE;
    release.job_id = "runtime-job";
    release.task_tmpl = &graph;
    release.node_payloads = {{"A", payload(fail ? 255 : 1)}, {"B", payload()}, {"C", payload()}};
    manager.post_event(release);
    graph.nodes.clear();
    graph.edges.clear();
    std::optional<RuntimeJobOutcome> outcome;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!(outcome = manager.get_job_outcome(release.job_id)) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    require(outcome.has_value(), "runtime outcome");
    require(outcome->state == (fail ? JobState::FAILED : JobState::COMPLETED), "runtime status");
    require(fail ? outcome->completed_nodes <= 1 : outcome->completed_nodes == 3,
            "DAG advances exactly once");
    if (fail) require(outcome->node_traces.at("C").final_state == NodeState::PENDING, "failed successor blocked");
    RuntimeEvent duplicate;
    duplicate.type = EventType::NODE_COMPLETE;
    duplicate.job_id = release.job_id;
    duplicate.node_id = "A";
    duplicate.execution_result = ExecutionResult{};
    manager.post_event(std::move(duplicate));
    manager.stop();
    if (mixed_failure) {
        outcome=manager.get_job_outcome(release.job_id);
        require(outcome&&outcome->state==JobState::FAILED,"failed Job retained while sibling drains");
        require(outcome->node_traces.at("B").final_state==NodeState::COMPLETED,"accepted sibling safely drained");
        require(outcome->node_traces.at("C").final_state==NodeState::PENDING,"no successor after sibling drain");
    }
}
}

int main() {
    try {
        const int core = allowed_core();
        test_cpu(core);
        test_failure_deadline(core);
        test_mock_contract();
        test_buffer_views();
        test_operator_contract_failures(core);
        test_owned_file_storage();
        test_runtime(core, false, false);
        test_runtime(core, true, false);
        test_runtime(core, false, true);
        test_runtime(core, false, true, true);
        std::cout << "execution foundation: PASS (software only)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
