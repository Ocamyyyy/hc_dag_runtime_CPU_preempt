#include "runtime/cpu_worker.h"
#include <cerrno>
#include <cstring>
#include <iostream>
#include <pthread.h>
#include <sched.h>
#include <stdexcept>

namespace {
thread_local const CpuWorker* current_worker = nullptr;
}

CpuWorker::CpuWorker(int core, RuntimeManager* manager, NodeExecutor executor)
    : cpu_core_(core), mgr_(manager), executor_(std::move(executor)) {}

CpuWorker::~CpuWorker() { stop(); }

void CpuWorker::start() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (closed_) return;
    if (!started_) {
        thread_ = std::thread([this] { worker_loop(); });
        started_ = true;
    }
    condition_.wait(lock, [this] { return ready_; });
}

bool CpuWorker::is_current_thread() const {
    return current_worker == this;
}

bool CpuWorker::accepting() {
    std::lock_guard<std::mutex> lock(mutex_);
    return ready_ && !closed_;
}

void CpuWorker::stop() {
    if (is_current_thread()) throw std::logic_error("CpuWorker cannot join itself");
    std::lock_guard<std::mutex> join_lock(join_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
    }
    condition_.notify_all();
    if (thread_.joinable()) thread_.join();
}

bool CpuWorker::post(int priority, std::function<void()> operation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || !ready_ || !operation) return false;
    queue_.push({priority, next_sequence_++, std::move(operation)});
    is_idle_.store(false);
    condition_.notify_all();
    return true;
}

void CpuWorker::worker_loop() {
    current_worker = this;
    int error = EINVAL;
    if (cpu_core_ >= 0 && cpu_core_ < CPU_SETSIZE) {
        cpu_set_t cores;
        CPU_ZERO(&cores);
        CPU_SET(cpu_core_, &cores);
        error = pthread_setaffinity_np(pthread_self(), sizeof(cores), &cores);
    }
    affinity_error_.store(error);
    actual_core_.store(sched_getcpu());
    std::cout << "[CpuWorker] target_core=" << cpu_core_
              << " actual_core=" << actual_core_.load()
              << " affinity_error=" << error << " " << std::strerror(error) << '\n';
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ready_ = true;
    }
    condition_.notify_all();
    while (true) {
        std::function<void()> operation;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            condition_.wait(lock, [this] { return closed_ || !queue_.empty(); });
            if (queue_.empty() && closed_) break;
            operation = queue_.top().operation;
            queue_.pop();
        }
        actual_core_.store(sched_getcpu());
        operation();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            is_idle_.store(queue_.empty());
        }
    }
    current_worker = nullptr;
}
