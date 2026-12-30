#pragma once
#include "model/task_model.h"
#include <condition_variable>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <memory>
#include <climits>

extern "C" void hc_cpu_checkpoint();

class RuntimeManager;
enum class ExecutionProgressKind;

class CpuWorker {
public:
    using NodeExecutor = std::function<bool(NodeInstance&)>;
    CpuWorker(int cpu_core, RuntimeManager* manager = nullptr,
              NodeExecutor executor = {});
    ~CpuWorker();
    void start();
    void stop();
    void submit(NodeInstance* node);
    bool post(int priority, std::function<void()> operation);
    bool post_cooperative(int priority, std::function<void()> operation,
                          std::function<void(bool, int64_t)> suspended);
    static void checkpoint();
    static int64_t max_checkpoint_service_gap_us();
    static int64_t max_checkpoint_wall_gap_us();
    static int64_t processor_service_us();
    static void set_service_observer(std::function<void(int64_t)> observer);
    static void reserve_logical_budget(int64_t budget_us, int64_t actual_service_us,
        std::function<void(ExecutionProgressKind,int64_t)> observer);
    static int context_error();
    int get_core() const { return cpu_core_; }
    int get_actual_core() const { return actual_core_.load(); }
    int get_affinity_error() const { return affinity_error_.load(); }
    bool is_idle() const { return is_idle_.load(); }
    bool is_current_thread() const;
    bool accepting();
private:
    struct Fiber;
    struct Work {
        int priority;
        uint64_t sequence;
        std::function<void()> operation;
        std::function<void(bool,int64_t)> suspended;
        std::function<void(int64_t)> service_observer;
        int64_t next_service_report_us{0};
        int64_t last_checkpoint_service_us{0},maximum_checkpoint_service_gap_us{0};
        int64_t last_checkpoint_wall_us{0},maximum_checkpoint_wall_gap_us{0};
        int64_t logical_budget_us{0}, budget_remaining_us{0};
        bool budget_reserved{false}, holding_budget{false}, hold_started{false};
        std::function<void(ExecutionProgressKind,int64_t)> budget_observer;
        std::shared_ptr<Fiber> fiber;
        bool cooperative{false};
    };
    struct Later {
        bool operator()(const std::shared_ptr<Work>& first, const std::shared_ptr<Work>& second) const {
            return first->priority != second->priority ? first->priority > second->priority
                                                      : first->sequence > second->sequence;
        }
    };
    bool post_work(int priority, std::function<void()> operation,
                   std::function<void(bool,int64_t)> suspended, bool cooperative);
    static void fiber_entry();
    void worker_loop();
    void run_budget_hold();
    int cpu_core_;
    RuntimeManager* mgr_;
    NodeExecutor executor_;
    std::mutex mutex_;
    std::mutex join_mutex_;
    std::condition_variable condition_;
    std::priority_queue<std::shared_ptr<Work>, std::vector<std::shared_ptr<Work>>, Later> queue_;
    std::shared_ptr<Work> current_;
    std::unique_ptr<Fiber> dispatcher_context_;
    std::atomic<int> next_priority_{INT_MAX};
    std::thread thread_;
    uint64_t next_sequence_{0};
    bool started_{false};
    bool ready_{false};
    bool closed_{false};
    std::atomic<bool> is_idle_{true};
    std::atomic<int> actual_core_{-1};
    std::atomic<int> affinity_error_{0};
};
