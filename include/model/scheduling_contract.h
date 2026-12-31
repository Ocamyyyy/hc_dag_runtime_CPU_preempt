#pragma once
#include "model/task_model.h"
#include <map>
#include <optional>
#include <set>
#include <tuple>

namespace chapter4 {
using Tick = int64_t;
using JobKey = std::pair<int, int64_t>;
using PathKey = std::tuple<int, Tick, int>;

struct Node {
    int id{-1};
    std::string external_id;
    NodeType type{NodeType::UNKNOWN};
    int resource{-1};
    Tick execution{0};
    Tick reconfiguration{0};
    std::optional<Tick> minimum_execution;
    std::optional<Tick> minimum_reconfiguration;
    std::string rm;
    std::vector<int> predecessors;
    Tick minimum_occupancy() const;
};

struct Task {
    int id{-1};
    std::string name;
    bool hard{false};
    Tick period{0};
    std::optional<Tick> deadline;
    Tick offset{0};
    int priority{-1};
    std::map<int, Node> nodes;
    std::vector<int> order;
    std::map<int, std::vector<int>> paths;
    std::map<int, Tick> est;
    std::map<int, Tick> lst;
    std::map<int, double> initial_slack;
    void analyze();
};

struct Contract {
    std::string parameter_version;
    std::string input_sha256;
    std::string source_sha256;
    std::string deployment_status;
    Tick tick_ns{0};
    std::vector<int> cpus;
    std::vector<int> rps;
    std::vector<int> npus;
    int rec{-1};
    bool serial_device_domain{false};
    bool frozen_wait_window_feedback{false};
    std::map<int, std::string> initial_rm;
    std::map<int, Task> tasks;
    static Contract load(const std::string& path, const std::string& expected_sha256,
                         const std::map<int,std::string>& instance_names = {});
};

struct ExecutionBinding;
struct FrozenDeployment {
    Contract contract;
    std::string release, release_commit, manifest_sha256, mapping_id;
    Tick window_start{0}, window_end{0};
    std::map<int,unsigned> max_active_jobs;
    std::map<int,unsigned> release_limits;
    bool single_job_only{false};
    bool serial_deadline_certified{false};
    std::string functional_profile_sha256, parent_mapping_id;
    std::map<std::string,double> policy_weights;
    static FrozenDeployment load(const std::string& package_root, const std::string& expected_manifest_sha256 = {});
    TaskTemplate instantiate(int task_id, const std::map<std::string,ExecutionBinding>& bindings) const;
};

struct FiniteReleasePlan {
    std::string manifest_sha256, mapping_id, source_sha256;
    std::map<int,unsigned> counts;
    Tick shutdown_grace_ms{0};
    static FiniteReleasePlan load(const std::string& path, const FrozenDeployment& deployment);
    void validate(const FrozenDeployment& deployment) const;
    Tick last_release(const Contract& contract) const;
    Tick last_hard_deadline(const Contract& contract) const;
    Tick minimum_timeout_ms(const Contract& contract) const;
};

std::map<int,unsigned> experiment_release_counts(const FrozenDeployment& deployment,
    bool single_job, Tick window_end, const FiniteReleasePlan* finite = nullptr,
    bool functional_window = false);
Tick window_drain_timeout_ms(const FrozenDeployment& deployment, Tick window_end,
    const std::map<int,unsigned>& counts, Tick grace_ms = 60000);

struct ExecutionBinding {
    int function_id{-1};
    int physical_cpu{-1};
    int selected_cpu_resource{-1};
    int rp_id{-1};
    int configuration_id{-1};
};
TaskTemplate instantiate_template(const Contract& contract, int task_id,
    const std::map<std::string,ExecutionBinding>& bindings);

Tick checked_add(Tick left, Tick right);
unsigned release_count(const Task& task, bool single_job, Tick window_end);
void validate_reserved_demands(const Contract& contract,const std::string& parameters,
                              const std::map<int,std::string>& applications);
}
