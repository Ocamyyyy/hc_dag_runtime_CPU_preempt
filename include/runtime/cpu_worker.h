#pragma once
#include "model/task_model.h"
#include <condition_variable>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>

class RuntimeManager;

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
    int get_core() const { return cpu_core_; }
    int get_actual_core() const { return actual_core_.load(); }
    int get_affinity_error() const { return affinity_error_.load(); }
    bool is_idle() const { return is_idle_.load(); }
    bool is_current_thread() const;
    bool accepting();
private:
    struct Work {
        int priority;
        uint64_t sequence;
        std::function<void()> operation;
        bool operator>(const Work& other) const {
            return priority != other.priority ? priority > other.priority
                                               : sequence > other.sequence;
        }
    };
    void worker_loop();
    int cpu_core_;
    RuntimeManager* mgr_;
    NodeExecutor executor_;
    std::mutex mutex_;
    std::mutex join_mutex_;
    std::condition_variable condition_;
    std::priority_queue<Work, std::vector<Work>, std::greater<Work>> queue_;
    std::thread thread_;
    uint64_t next_sequence_{0};
    bool started_{false};
    bool ready_{false};
    bool closed_{false};
    std::atomic<bool> is_idle_{true};
    std::atomic<int> actual_core_{-1};
    std::atomic<int> affinity_error_{0};
};
