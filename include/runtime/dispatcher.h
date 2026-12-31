#pragma once
#include "backend/backend.h"
#include "runtime/cpu_worker.h"
#include "runtime/runtime_manager.h"
#include <unordered_map>

struct BackendSubmission {
    SubmitStatus status{SubmitStatus::INVALID_REQUEST};
    uint64_t request_id{0};
    std::string backend_name{};
};

class Dispatcher {
public:
    explicit Dispatcher(RuntimeManager* manager);
    void register_cpu_worker(int resource, std::shared_ptr<CpuWorker> worker);
    void register_execution_backend(int resource, std::shared_ptr<ExecutionBackend> backend);
    BackendSubmission submit_fpga(NodeInstance* node);
    BackendSubmission submit_execution(NodeInstance* node);
    bool has_backend(int resource) const;
    bool supports_preemption(int resource, int function_id) const;
    bool supports_npu_compute_window(const NodeInstance& node) const;
    RpHandoffRole rp_handoff_role(const NodeInstance& node) const;
    int cpu_core(int resource) const;
    ReconfigurationSubmitStatus configure(NodeInstance* node, uint64_t identity);
    bool verify_residency(NodeInstance* node,uint64_t identity);
    std::optional<RpStateSnapshot> rp_state(int resource, int rp) const;
    void shutdown();
    const std::unordered_map<int, std::shared_ptr<CpuWorker>>& get_cpu_workers() const {
        return cpu_workers_;
    }
private:
    RuntimeManager* mgr_;
    std::unordered_map<int, std::shared_ptr<CpuWorker>> cpu_workers_;
    std::unordered_map<int, std::shared_ptr<ExecutionBackend>> backends_;
    std::atomic<uint64_t> next_request_id_{1};
};
