#include "runtime/runtime_manager.h"
#include "runtime/dispatcher.h"
#include "scheduling/scheduler.h"
#include <chrono>
#include <algorithm>
#include <condition_variable>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace {
void require(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }
int64_t time_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
template<class Predicate> void until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("event convergence timeout");
        std::this_thread::yield();
    }
}
class ManualBackend final : public ExecutionBackend {
public:
    bool initialize() override { return true; }
    std::string backend_name() const override { return "software-interface-manual-events"; }
    bool is_preemptable() const override { return false; }
    SubmitStatus submit(ExecutionRequest request, CompletionCallback callback) override {
        std::lock_guard<std::mutex> lock(mutex);
        if (closed) return SubmitStatus::CLOSED;
        if (completion) return SubmitStatus::RESOURCE_BUSY;
        work = std::move(request); completion = std::move(callback); ++submissions;
        return SubmitStatus::ACCEPTED;
    }
    void finish(bool success) {
        CompletionCallback callback;
        ExecutionRequest request;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!completion) return;
            callback = std::move(completion); request = work;
        }
        ExecutionResult result;
        result.request_id = request.request_id; result.job_id = request.job_id; result.node_id = request.node_id;
        result.actual_target = request.target;
        result.status = success ? ExecutionStatus::SUCCEEDED : ExecutionStatus::CANCELLED;
        result.start_time_us = result.end_time_us = time_us();
        callback(std::move(result));
    }
    void shutdown() override { { std::lock_guard<std::mutex> lock(mutex); closed = true; } finish(false); }
    std::atomic<unsigned> submissions{0};
private:
    std::mutex mutex;
    bool closed{false};
    ExecutionRequest work;
    CompletionCallback completion;
};
std::shared_ptr<TaskTemplate> task(const std::string& name, Criticality criticality) {
    auto result = std::make_shared<TaskTemplate>();
    result->task_id = name; result->criticality = criticality; result->task_priority = 1;
    result->period_us = 2000000; result->deadline_us = criticality == Criticality::HI ? 2000000 : 0;
    result->max_active_jobs = 1;
    NodeTemplate node{};
    node.node_id = "node"; node.task_id = name; node.node_type = NodeType::FPGA;
    node.assigned_resource_id = 10; node.function_id = 9000;
    result->nodes.push_back(node);
    return result;
}
}

int main() {
    try {
        RuntimeManager manager(available_cpu_cores().front());
        auto dispatcher = std::make_shared<Dispatcher>(&manager);
        auto backend = std::make_shared<ManualBackend>();
        dispatcher->register_execution_backend(10,backend);
        manager.set_dispatcher(dispatcher); manager.set_scheduler(std::make_shared<BaselineScheduler>());
        auto soft = task("external",Criticality::LO);
        auto data = std::make_shared<ExecutionPayload>();
        require(!manager.submit_soft_job(soft,{},data),"external submission rejected before start");
        manager.start();
        auto hard = task("periodic",Criticality::HI);
        require(!manager.submit_soft_job(hard,{},data),"external Soft API cannot bypass Hard release");
        ReleaseTimer timer(&manager,hard.get(),2,[&](uint64_t) {
            RuntimeEvent event; event.execution_payload = data; return event;
        });
        hard->period_us = 1;
        timer.start();
        until([&] { return backend->submissions == 1; });
        RuntimeEvent next;
        next.type = EventType::JOB_RELEASE; next.job_id = "overlap"; next.task_template = hard; next.execution_payload = data;
        next.timestamp_us = time_us();
        const auto original_release = next.timestamp_us;
        manager.post_event(next);
        until([&] {
            const auto trace = manager.trace_snapshot();
            return std::any_of(trace.begin(),trace.end(),[](const auto& event) { return event.event == "CONTEXT_WAIT" && event.job_id == "overlap"; });
        });
        const auto trace = manager.trace_snapshot();
        require(std::any_of(trace.begin(),trace.end(),[&](const auto& event) {
            return event.event == "JOB_RELEASE" && event.job_id == "overlap" && event.monotonic_us == original_release;
        }),"overlapping Hard Job materialized at original release, not deferred");
        backend->finish(true);
        until([&] { return backend->submissions == 2; });
        backend->finish(true);
        until([&] { return manager.get_job_outcome("overlap").has_value(); });
        require(manager.get_job_outcome("overlap")->state == JobState::COMPLETED,"queued Hard context completes");
        const auto stop_begin = std::chrono::steady_clock::now();
        timer.stop();
        require(std::chrono::steady_clock::now()-stop_begin < std::chrono::milliseconds(200),"periodic stop interrupts long period wait");
        const auto identity = manager.submit_soft_job(soft,{},data);
        require(identity.has_value(),"valid local Soft request");
        soft->nodes.clear();
        until([&] { return backend->submissions == 3; });
        backend->finish(true);
        until([&] { return manager.get_job_outcome(*identity).has_value(); });
        require(manager.get_job_outcome(*identity)->state == JobState::COMPLETED &&
                manager.get_job_outcome(*identity)->deadline_monotonic_us == 0,"no fabricated deadline and template owned");
        const auto invalid_payload = task("factory-failure",Criticality::HI);
        ReleaseTimer failure_timer(&manager,invalid_payload.get(),1,[](uint64_t) -> RuntimeEvent {
            throw std::runtime_error("injected missing input");
        });
        failure_timer.start();
        until([&] { return manager.get_job_outcome("factory-failure_job1").has_value(); });
        failure_timer.stop();
        require(manager.get_job_outcome("factory-failure_job1")->state == JobState::FAILED && backend->submissions == 3,
                "payload factory failure reports a released failed Job without Backend execution");
        const auto racing = manager.submit_soft_job(task("stop-race",Criticality::LO),{},data);
        require(racing.has_value(),"accepted release before stop");
        manager.stop();
        require(manager.get_job_outcome(*racing).has_value(),"accepted local release not lost during shutdown");
        require(!manager.submit_soft_job(task("after-stop",Criticality::LO),{},data),"closed external submission rejected");
        std::ostringstream output; manager.write_trace(output);
        require(output.str().find("formal_scheduler_dispatch") != std::string::npos,"structured trace execution scope");
        {
            RuntimeManager window(available_cpu_cores().front());
            auto dispatch=std::make_shared<Dispatcher>(&window);auto device=std::make_shared<ManualBackend>();
            dispatch->register_execution_backend(10,device);window.set_dispatcher(dispatch);
            window.set_scheduler(std::make_shared<BaselineScheduler>());window.start();
            auto prototype=task("window-hard",Criticality::HI);
            RuntimeEvent release;release.type=EventType::JOB_RELEASE;release.task_template=prototype;
            window.post_event(std::move(release));until([&]{return device->submissions==1;});
            window.close_release_window(time_us());until([&]{return !window.window_snapshot().empty();});
            require(!window.get_job_outcome("window-hard_job1"),"window end does not cancel unfinished Hard work or fabricate a miss");
            require(window.window_snapshot().size()==2,"boundary and active Hard snapshot retained");
            RuntimeEvent late;late.type=EventType::JOB_RELEASE;late.task_template=prototype;window.post_event(std::move(late));
            require(window.totals().released==1,"window closure prevents late release");
            device->finish(true);until([&]{return window.get_job_outcome("window-hard_job1").has_value();});
            require(window.get_job_outcome("window-hard_job1")->state==JobState::COMPLETED,"in-flight operation completes during safe drain");
            window.stop();require(window.usage_after_stop().live_jobs==0,"drained context retired");
        }
        std::cout << "runtime releases PASS: overlapping Hard materialization, context admission, local Soft ownership, interruptible periodic stop, window snapshot/drain\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "runtime releases FAIL: " << error.what() << '\n'; return 1;
    }
}
