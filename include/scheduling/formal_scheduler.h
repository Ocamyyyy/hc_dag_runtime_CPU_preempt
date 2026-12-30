#pragma once
#include "model/scheduling_contract.h"
#include <iosfwd>
#include <deque>
#include <functional>

namespace chapter4 {
struct Ref {
    int task{-1};
    int64_t job{-1};
    int node{-1};
    auto key() const { return std::make_tuple(task, job, node); }
    bool operator<(const Ref& other) const { return key() < other.key(); }
    bool operator==(const Ref& other) const { return key() == other.key(); }
};

struct Interval {
    Tick start{0};
    Tick end{0};
};

struct Prediction {
    std::vector<Interval> cpu;
    std::optional<Interval> device;
    Tick config_end{0};
};

struct JobSnapshot {
    int task{-1};
    int64_t id{-1};
    Tick release{0};
    std::set<int> completed;
    std::map<int, Tick> cpu_service;
    std::map<int, std::vector<Interval>> executed_cpu_intervals;
    std::map<int, Prediction> predictions;
};

struct FixedOccupancy {
    int resource{-1};
    Tick end{0};
    Tick rec_end{0};
    std::optional<Ref> hard_node;
};

using Schedule = std::map<JobKey, JobSnapshot>;
Schedule predict_hard(const Contract& contract, const Schedule& jobs, Tick now,
                      const std::vector<FixedOccupancy>& fixed = {});
std::map<int, Interval> waiting_windows(const Task& task, const JobSnapshot* job,
                                      Tick release, Tick now);
Tick union_length(std::vector<Interval> intervals);

enum class Mode { Baseline, ConfigReuse, SlackReclaim };
enum class ActionKind { Fpga, Npu };
struct Debit {
    PathKey key;
    Tick cost{0};
    bool future{false};
};

struct Candidate {
    ActionKind kind{ActionKind::Fpga};
    int resource{-1};
    Tick duration{0};
    Tick rec{0};
};

struct Admission {
    bool accepted{false};
    std::string reason;
    std::vector<Debit> debits;
    uint64_t revision{0};
    Candidate candidate;
};

struct Saving {
    Ref node;
    Tick conservative_execution{0};
    Tick actual_execution{0};
    Tick conservative_configuration{0};
    Tick actual_configuration{0};
    bool completed_successfully{false};
    bool same_execution_boundary{false};
    bool same_configuration_boundary{false};
};

struct SoftReady {
    Ref node;
    Tick release{0};
    Tick remaining{0};
    unsigned completed_nodes{0};
    std::optional<Tick> latest_valid_release;
};
using SoftQueues = std::map<std::pair<int,int>,std::vector<SoftReady>>;
struct PolicyWeights {
    double aoi{0};
    double progress{0};
    double queue{0};
    double reuse{0};
    double reconfiguration{0};
    double occupancy{0};
};
struct SoftAction {
    NodeType type{NodeType::UNKNOWN};
    int resource{-1};
    std::vector<Ref> instances;
    Admission admission;
    double score{0};
};
struct SoftDecision {
    std::vector<SoftAction> cpu;
    std::optional<SoftAction> fpga;
};

class FormalScheduler {
public:
    explicit FormalScheduler(Contract contract, Mode mode = Mode::Baseline);
    void update(Schedule schedule, Tick now);
    Admission assess(Candidate candidate) const;
    bool commit(const Admission& admission, const std::string& action_id);
    void materialize(int task, Tick release);
    void record_saving(const Saving& saving);
    void record_overrun(Ref node, Tick measured, Tick budget);
    void record_overrun(Ref node, Tick measured, Tick budget, bool configuration);
    void settle_phase(Ref node, bool configuration, Tick measured, Tick budget);
    bool soft_cpu_enabled() const;
    void set_release_limits(std::map<int,unsigned> limits);
    bool release_allowed(int task, Tick release) const;
    void advance_clock(Tick now);
    void suspend_soft(const std::string& reason);
    void clear_prediction_failure();
    void clear_settled_soft_overrun();
    void clear_device_start_wait();
    void write_trace(std::ostream& output) const;
    void set_trace_sink(std::function<void(std::string)> sink) { trace_sink_ = std::move(sink); }
    uint64_t revision() const { return revision_; }
    uint64_t admission_calls() const { return admission_calls_; }
    uint64_t utility_calls() const { return utility_calls_; }
    uint64_t trace_evictions() const { return trace_evictions_; }
    void retire_settled_job(JobKey identity, bool aborted = false);
    double remaining(PathKey key) const;
    const std::map<PathKey, double>& future_reservations() const { return future_; }
    bool soft_enabled() const { return !overrun_; }
    void enable_actual_feedback();
    bool actual_feedback() const { return feedback_; }
    void set_soft_occupancies(std::vector<FixedOccupancy> occupancies);
    Tick certified_total() const { return certified_total_; }
    const Contract& contract() const { return contract_; }
    const Schedule& schedule() const { return schedule_; }
    SoftDecision select_cpu_fpga(const SoftQueues& queues, const std::set<int>& idle,
                                 const std::map<int,std::string>& resident, bool rec_idle,
                                 const PolicyWeights& weights, bool preemptible_cpu=false) const;
    std::optional<SoftAction> select_npu(const SoftQueues& queues, const std::set<int>& idle,
                                       const PolicyWeights& weights) const;
private:
    struct Trace {
        std::string event;
        Tick time{0};
        PathKey path{-1, 0, -1};
        Ref node;
        double debit{0};
        Tick execution_candidate{0};
        Tick configuration_candidate{0};
        std::string detail;
        double remaining_budget{-1}, initial_budget{-1};
        Tick certified{0};
        Tick used{0};
    };
    Contract contract_;
    Mode mode_;
    Tick now_{0};
    uint64_t revision_{0};
    mutable uint64_t admission_calls_{0},utility_calls_{0};
    bool overrun_{false};
    std::set<Ref> overrun_nodes_;
    std::map<std::pair<Ref,bool>,Tick> overrun_debits_;
    std::set<std::pair<Ref,bool>> unsettled_overruns_,settled_phases_;
    std::map<int,unsigned> release_limits_;
    void reassess_feedback();
    std::set<std::string> safety_reasons_;
    bool feedback_{false};
    Tick certified_total_{0};
    std::vector<FixedOccupancy> soft_occupancies_;
    std::map<PathKey,Tick> credited_;
    std::optional<Tick> feedback_headroom(Tick added) const;
    Admission assess_feedback(Candidate candidate) const;
    Schedule schedule_;
    std::map<PathKey, double> current_;
    std::map<PathKey, double> future_;
    std::map<int,Tick> retired_release_;
    std::set<std::string> committed_;
    std::set<Ref> savings_;
    void record_trace(Trace event);
    std::string trace_row(const Trace& event) const;
    std::deque<Trace> trace_;
    std::function<void(std::string)> trace_sink_;
    uint64_t trace_evictions_{0};
};

struct ResidentIdentity {
    int resource{-1};
    int rp{-1};
    std::string shell;
    std::string rm;
    std::string bitstream_sha256;
    int configuration_id{-1};
    bool operator==(const ResidentIdentity& other) const;
};

class ResidencyLedger {
public:
    explicit ResidencyLedger(std::vector<ResidentIdentity> whitelist);
    void begin(uint64_t config_id, ResidentIdentity target, bool rp_idle);
    bool complete(uint64_t config_id, bool success, bool restored);
    void invalidate(int resource, int rp = -1);
    bool reusable(const ResidentIdentity& target, bool idle, bool restartable) const;
private:
    std::vector<ResidentIdentity> whitelist_;
    std::map<std::pair<int,int>, ResidentIdentity> resident_;
    std::map<uint64_t, ResidentIdentity> pending_;
    uint64_t latest_identity_{0};
};
}
