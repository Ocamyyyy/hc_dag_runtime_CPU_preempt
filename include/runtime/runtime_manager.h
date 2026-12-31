// include/runtime_manager.h（Day5版）
#pragma once
#include "backend/backend.h"
#include "task_model.h"
#include <queue>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <unordered_map>
#include <memory>
#include <optional>
#include <unordered_set>
#include <iosfwd>
#include <functional>
#include <array>
#include "runtime/cpu_topology.h"
#include "scheduling/formal_scheduler.h"
#include "fpga_types.h"
#include "runtime/trace_archive.h"
#include "fpga_device_driver.h"

enum class EventType {
    JOB_RELEASE,
    NODE_COMPLETE,
    RESOURCE_IDLE,
    CPU_PROGRESS,
    CONFIG_COMPLETE,
    RESIDENCY_COMPLETE,
    WINDOW_END,
    SHUTDOWN
};

enum class RuntimeTimingMode { ACTUAL_FEEDBACK, CONSERVATIVE_COMPATIBLE };

struct RuntimeEvent {
    EventType           type;
    std::string         job_id;
    std::string         node_id;
    int64_t             timestamp_us  = 0;
    int64_t actual_release_us{0};
    const TaskTemplate* task_tmpl     = nullptr;
    std::shared_ptr<const TaskTemplate> task_template;
    std::optional<ExecutionResult> execution_result;
    std::shared_ptr<const ExecutionPayload> execution_payload;
    std::unordered_map<std::string, std::shared_ptr<const ExecutionPayload>> node_payloads;
    int64_t execution_start_us{0};
    int64_t execution_end_us{0};
    bool node_succeeded = true;
    int node_error_code = 0;
    std::string release_error;
    std::optional<ExecutionProgress> progress;
    std::optional<ReconfigurationResult> configuration_result;
    std::optional<FpgaDriverResult> residency_result;
    uint64_t residency_request_id{0};
    bool logical_release{false};
    bool logical_cancelled{false};
};

struct RuntimeJobOutcome {
    std::string job_id;
    JobState state{JobState::ACTIVE};
    int completed_nodes{0};
    int total_nodes{0};
    std::unordered_map<std::string, NodeTrace> node_traces;
    int64_t release_monotonic_us{0};
    int64_t finish_monotonic_us{0};
    int64_t deadline_monotonic_us{0};
    unsigned unsettled_nodes{0};
    int64_t actual_last_backend_end_us{0};
};

struct RuntimeTraceRecord {
    std::string event;
    std::string task_id;
    std::string job_id;
    std::string node_id;
    uint64_t request_id{0};
    int resource_id{-1};
    int64_t monotonic_us{0};
    int64_t conservative_execution_us{0};
    int64_t actual_occupancy_us{0};
    int64_t processor_service_us{-1};
    int error_code{0};
    std::string detail{};
    int64_t start_monotonic_us{0};
    int64_t finish_monotonic_us{0};
    int actual_cpu_core{-1};
    int driver_cpu_core{-1};
    std::map<std::string,std::string> tags{};
};

struct RuntimeUsage {
    size_t peak_active_jobs{0}, peak_live_nodes{0}, peak_inflight_requests{0}, peak_hard_predictions{0};
    size_t live_jobs{0}, live_requests{0}, live_hard_predictions{0}, retired_outcomes{0};
};

struct RuntimeTotals {
    uint64_t released{0}, completed{0}, failed{0}, dropped{0}, completed_nodes{0}, hard_deadline_misses{0};
};

struct SoftStreamStatistics {
    uint64_t requested{0}, admitted{0}, rejected_full{0}, completed{0}, failed{0};
    uint64_t active{0}, peak_active{0}, response_total_us{0}, response_max_us{0};
};

std::vector<NodeInstance*> get_initial_ready_nodes(JobInstance&);
std::vector<NodeInstance*> advance_dag(JobInstance&, const std::string&, int64_t,bool count_completion=true,bool release_dependencies=true);

class BaselineScheduler;
class Dispatcher;

class RuntimeManager {
public:
    explicit RuntimeManager(int core = 0);
    ~RuntimeManager();

    void post_event(RuntimeEvent evt);
    void start();
    void stop();
    int64_t now_us() const;
    int64_t release_epoch_us() const { return start_time_us_; }

    void set_scheduler(std::shared_ptr<BaselineScheduler> s);
    void set_dispatcher(std::shared_ptr<Dispatcher> d);
    void set_formal_scheduler(std::shared_ptr<chapter4::FormalScheduler> scheduler,
                              chapter4::PolicyWeights weights = {});
    void set_timing_mode(RuntimeTimingMode mode);
    bool uses_logical_budgets() const { return timing_mode_ == RuntimeTimingMode::CONSERVATIVE_COMPATIBLE; }
    void write_formal_trace(std::ostream& output) const;
    std::optional<RuntimeJobOutcome> get_job_outcome(
        const std::string& job_id) const;
    CpuBinding control_binding() const;
    std::optional<std::string> submit_soft_job(
        std::shared_ptr<const TaskTemplate> task,
        std::unordered_map<std::string, std::shared_ptr<const ExecutionPayload>> payloads,
        std::shared_ptr<const ExecutionPayload> input_context = {});
    std::vector<RuntimeTraceRecord> trace_snapshot() const;
    void write_trace(std::ostream& output) const;
    void set_trace_archive(std::shared_ptr<TraceArchive> archive);
    void set_history_limits(size_t trace_capacity, size_t outcome_capacity);
    uint64_t trace_history_evictions() const;
    RuntimeUsage usage_after_stop() const;
    RuntimeTotals totals() const;
    void close_release_window(int64_t end_monotonic_us);
    void limit_release_window(int64_t end_monotonic_us) { release_window_end_us_=end_monotonic_us; }
    std::vector<RuntimeTraceRecord> window_snapshot() const;
    void set_configuration_reuse(std::vector<chapter4::ResidentIdentity> whitelist);
    void set_soft_queue_capacity(unsigned capacity);
    void set_serial_device_domain(bool enabled) { serial_device_domain_=enabled; }
    void set_fft_npu_window(bool enabled) { fft_npu_window_=enabled; }
    void set_rp_phase_handoff(bool enabled) { rp_phase_handoff_=enabled; }
    void set_npu_timing(bool enabled) { npu_timing_=enabled; }
    void set_residency_verification(bool enabled) { verify_reuse_=enabled; }
    std::map<std::string,SoftStreamStatistics> soft_statistics() const;

private:
    bool first_submission_diagnosed_{false};
    uint64_t scheduler_calls_{0},scheduler_total_us_{0},scheduler_max_us_{0};
    uint64_t event_wakeups_{0},prediction_calls_{0},scheduler_service_us_{0};
    std::array<uint64_t,1024> decision_histogram_{};
    int64_t next_decision_us_{0};
    int64_t next_formal_boundary_us() const;
    int64_t scheduler_last_report_us_{0};
    chapter4::Tick last_plan_tick_{-1},last_plan_trace_tick_{-1};
    bool first_prediction_diagnosed_{false};
    void event_loop();
    void handle_job_release(const RuntimeEvent&);
    void handle_node_complete(const RuntimeEvent&);
    void handle_resource_idle(const RuntimeEvent&);

    // 遍历所有 CPU Worker，将空闲 Worker 对应队列的队头节点提交
    void try_dispatch();

    // 根据节点类型路由：CPU 节点入 Scheduler 队列，GPU 节点直接 submit
    void enqueue_node(NodeInstance* ni);
    void fail_job_submission(NodeInstance* ni, SubmitStatus status);
    void save_job_outcome(const JobInstance& job, JobState state);
    void trim_job_outcomes();
    void submit_node(NodeInstance* node);
    void retire_terminal_jobs();
    void admit_waiting_contexts();
    void record_trace(RuntimeTraceRecord record);
    void formal_dispatch();
    void formal_progress(const RuntimeEvent& event);
    bool formal_release(JobInstance& job);
    void formal_completed(NodeInstance& node, bool success);
    void formal_submitted(NodeInstance& node);
    void formal_configured(const RuntimeEvent& event);
    std::shared_ptr<chapter4::FormalScheduler> formal_;
    chapter4::PolicyWeights formal_weights_;
    chapter4::Schedule formal_jobs_;
    std::map<std::string,chapter4::Ref> formal_refs_;
    std::map<int,int64_t> formal_sequences_;
    struct DeviceFlight {
        chapter4::Ref ref;
        std::string job_id, node_id;
        int resource{-1};
        chapter4::Tick start{0}, end{0}, rec_end{0};
        bool configuring{false};
        bool verifying{false};
        bool awaits_api_start{false};
    };
    std::map<int,DeviceFlight> formal_devices_;
    bool serial_device_domain_{false}, formal_dirty_{true};
    bool control_trace_dirty_{true};
    std::map<uint64_t,int64_t> last_service_trace_us_;
    std::map<uint64_t,int64_t> compute_completed_us_;
    std::set<uint64_t> reference_dependencies_released_;
    bool fft_npu_window_{false};
    bool rp_phase_handoff_{false};
    bool npu_timing_{false};
    std::map<chapter4::Ref,std::string> formal_wait_reasons_;
    void formal_wait(NodeInstance& node,const std::string& reason);
    std::string device_lease_job_;
    bool verify_reuse_{false};
    std::set<chapter4::Ref> verified_reuse_;
    std::map<int,chapter4::ResidentIdentity> confirmed_residency_;
    void formal_verified(const RuntimeEvent& event);
    struct DeviceBatch {
        std::deque<chapter4::Ref> members;
        chapter4::Tick end{0};
        uint64_t identity{0};
        bool failed{false};
    };
    std::map<int,DeviceBatch> formal_batches_;
    uint64_t next_batch_id_{1};
    void formal_commit_action(const chapter4::SoftAction& action, const std::string& identity);
    void formal_continue_batches();
    std::map<uint64_t,std::pair<std::string,std::string>> formal_configurations_;
    std::map<int,std::string> formal_resident_;
    std::unique_ptr<chapter4::ResidencyLedger> residency_;
    std::vector<chapter4::ResidentIdentity> residency_whitelist_;
    std::map<uint64_t,chapter4::ResidentIdentity> residency_pending_;
    void refresh_residency();
    std::optional<chapter4::ResidentIdentity> resident_target(const NodeInstance& node) const;
    std::vector<chapter4::Saving> pending_savings_;
    std::map<chapter4::Ref, std::pair<std::string,std::string>> formal_owners_;
    std::set<chapter4::Ref> formal_budgeted_;
    std::map<int,chapter4::Tick> formal_releases_;
    std::map<chapter4::Ref,int64_t> formal_service_;
    uint64_t next_configuration_id_{1};
    chapter4::Tick formal_tick() const;
    std::optional<chapter4::Ref> formal_ref(const NodeInstance& node) const;
    bool formal_launch(NodeInstance* node, const std::optional<chapter4::SoftAction>& action = {});
    void formal_plan();
    bool hold_execution_result(const RuntimeEvent& event, NodeInstance& node);
    bool hold_configuration_result(const RuntimeEvent& event, NodeInstance& node);
    void drain_budget_boundaries();
    RuntimeTimingMode timing_mode_{RuntimeTimingMode::ACTUAL_FEEDBACK};
    std::map<uint64_t,RuntimeEvent> physical_completions_;
    std::map<uint64_t,bool> cpu_budget_ready_;
    std::set<uint64_t> physical_execution_seen_, physical_configuration_seen_;

    int                  core_;
    std::thread          thread_;
    std::atomic<bool>    running_{false};
    mutable std::mutex startup_mutex_;
    std::condition_variable startup_cv_;
    bool startup_ready_{false};
    CpuBinding control_binding_;

    std::queue<RuntimeEvent>   eq_;
    std::multimap<int64_t,RuntimeEvent> quantized_completions_;
    std::unordered_set<std::string> seen_release_ids_;
    std::unordered_map<std::string,uint64_t> accepted_periodic_sequences_;
    std::atomic<int64_t> release_window_end_us_{0};
    std::vector<RuntimeTraceRecord> window_snapshot_;
    std::unordered_map<std::string,uint64_t> periodic_sequences_;
    std::mutex                 eq_mutex_;
    std::condition_variable    eq_cv_;

    std::unordered_map<std::string, std::unique_ptr<JobInstance>> active_jobs_;
    std::unordered_map<std::string, std::shared_ptr<const TaskTemplate>> templates_;
    std::vector<NodeInstance*> pending_backend_;
    std::vector<std::string> waiting_contexts_;
    std::unordered_set<std::string> admitted_jobs_;
    std::atomic<uint64_t> next_external_job_{1};
    mutable std::mutex trace_mutex_;
    std::deque<RuntimeTraceRecord> trace_;
    std::shared_ptr<TraceArchive> trace_archive_;
    size_t trace_capacity_{8192}, outcome_capacity_{256};
    uint64_t trace_evictions_{0};
    bool trace_failure_reported_{false};
    RuntimeUsage usage_;
    std::unordered_map<std::string, RuntimeJobOutcome> job_outcomes_;
    std::deque<std::string> outcome_order_;
    struct InFlightExecution {
        std::string job_id;
        std::string node_id;
    };
    std::unordered_map<uint64_t, InFlightExecution> in_flight_executions_;
    mutable std::mutex jobs_mutex_;

    int64_t          start_time_us_;
    std::atomic<int> jobs_released_{0};
    std::atomic<int> jobs_completed_{0};
    std::atomic<int> jobs_failed_{0};
    std::atomic<uint64_t> jobs_dropped_{0}, successful_nodes_{0}, hard_deadline_misses_{0};
    unsigned soft_queue_capacity_{0};
    std::map<std::string,SoftStreamStatistics> soft_statistics_;

    std::shared_ptr<BaselineScheduler>  scheduler_;
    std::shared_ptr<Dispatcher>         dispatcher_;
};

class ReleaseTimer {
public:
    using PayloadFactory = std::function<RuntimeEvent(uint64_t)>;
    ReleaseTimer(RuntimeManager* mgr, const TaskTemplate* tmpl, int num_periods = 3,
                 PayloadFactory factory = {}, int64_t window_end_us = 0);
    ~ReleaseTimer();
    void start();
    void stop();
private:
    void run();
    RuntimeManager*      mgr_;
    const TaskTemplate*  tmpl_;
    std::shared_ptr<const TaskTemplate> owned_template_;
    PayloadFactory payload_factory_;
    int                  num_periods_;
    int64_t window_end_us_{0};
    std::thread          thread_;
    std::atomic<bool>    running_{false};
    std::mutex wait_mutex_;
    std::condition_variable wait_condition_;
    bool startup_ready_{false};
    CpuBinding release_binding_;
};
