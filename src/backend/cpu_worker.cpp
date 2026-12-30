#include "runtime/cpu_worker.h"
#include "backend/backend.h"
#include <cerrno>
#include <cstring>
#include <iostream>
#include <pthread.h>
#include <sched.h>
#include <stdexcept>
#include <sys/mman.h>
#include <ucontext.h>
#include <time.h>
#include <unistd.h>
#include <chrono>

namespace {
thread_local CpuWorker* current_worker = nullptr;
int64_t service_ns() {
    timespec value{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID,&value)) return -1;
    return int64_t(value.tv_sec)*1000000000 + value.tv_nsec;
}
int64_t wall_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

struct CpuWorker::Fiber {
    ucontext_t context{};
    void* memory{MAP_FAILED};
    std::size_t size{0};
    bool initialized{false}, complete{false};
    int error{0};
    int64_t received_ns{0}, anchor_ns{0};
    explicit Fiber(bool stack = true) {
        if (!stack) return;
        const auto page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
        size = 1024*1024 + 2*page;
        memory = mmap(nullptr,size,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        if (memory == MAP_FAILED) throw std::bad_alloc();
        if (mprotect(static_cast<char*>(memory)+page,size-2*page,PROT_READ|PROT_WRITE)) {
            munmap(memory,size); memory = MAP_FAILED;
            throw std::bad_alloc();
        }
        context.uc_stack.ss_sp = static_cast<char*>(memory)+page;
        context.uc_stack.ss_size = size-2*page;
    }
    ~Fiber() { if (memory != MAP_FAILED) munmap(memory,size); }
};

extern "C" void hc_cpu_checkpoint() { CpuWorker::checkpoint(); }

int CpuWorker::context_error() {
    return current_worker && current_worker->current_ && current_worker->current_->fiber
        ? current_worker->current_->fiber->error : 0;
}

int64_t CpuWorker::processor_service_us() {
    const auto now = service_ns();
    if (now < 0) return -1;
    if (current_worker && current_worker->current_ && current_worker->current_->fiber) {
        const auto& fiber = *current_worker->current_->fiber;
        return (fiber.received_ns + std::max<int64_t>(0,now-fiber.anchor_ns))/1000;
    }
    return now/1000;
}

void CpuWorker::set_service_observer(std::function<void(int64_t)> observer) {
    if (current_worker && current_worker->current_ && current_worker->current_->fiber)
        current_worker->current_->service_observer = std::move(observer);
}

void CpuWorker::reserve_logical_budget(int64_t budget_us, int64_t actual_service_us,
    std::function<void(ExecutionProgressKind,int64_t)> observer) {
    if (!current_worker || !current_worker->current_ || !current_worker->current_->fiber ||
        budget_us <= 0 || actual_service_us < 0 || !observer)
        throw std::invalid_argument("logical CPU reservation requires a cooperative context and measured service");
    auto& work = *current_worker->current_;
    work.logical_budget_us = budget_us;
    work.budget_remaining_us = std::max<int64_t>(0,budget_us-actual_service_us);
    work.budget_observer = std::move(observer);
    work.budget_reserved = true;
}

void CpuWorker::run_budget_hold() {
    auto& work = *current_;
    const auto report = [&](ExecutionProgressKind kind) {
        try { work.budget_observer(kind,work.logical_budget_us-work.budget_remaining_us); } catch (...) {}
    };
    report(work.hold_started ? ExecutionProgressKind::LOGICAL_RESUME : ExecutionProgressKind::LOGICAL_BEGIN);
    work.hold_started = true;
    while (true) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (closed_) {
            work.holding_budget = false;
            lock.unlock(); report(ExecutionProgressKind::LOGICAL_CANCELLED); return;
        }
        if (!work.budget_remaining_us) {
            work.holding_budget = false;
            lock.unlock(); report(ExecutionProgressKind::LOGICAL_COMPLETE); return;
        }
        if (!queue_.empty() && queue_.top()->priority < work.priority) {
            lock.unlock(); report(ExecutionProgressKind::LOGICAL_PREEMPT); return;
        }
        const auto begin = wall_us();
        condition_.wait_for(lock,std::chrono::microseconds(std::min<int64_t>(1000,work.budget_remaining_us)),[&] {
            return closed_ || (!queue_.empty() && queue_.top()->priority < work.priority);
        });
        const auto consumed = std::min(work.budget_remaining_us,std::max<int64_t>(0,wall_us()-begin));
        work.budget_remaining_us -= consumed;
        lock.unlock(); report(ExecutionProgressKind::LOGICAL_SERVICE);
    }
}

void CpuWorker::checkpoint() {
    auto* worker = current_worker;
    if (!worker || !worker->current_ || !worker->current_->fiber || worker->current_->fiber->error) return;
    const auto received=processor_service_us();
    const auto wall=wall_us();
    if(worker->current_->last_checkpoint_wall_us)worker->current_->maximum_checkpoint_wall_gap_us=std::max(worker->current_->maximum_checkpoint_wall_gap_us,wall-worker->current_->last_checkpoint_wall_us);
    worker->current_->last_checkpoint_wall_us=wall;
    worker->current_->maximum_checkpoint_service_gap_us=std::max(worker->current_->maximum_checkpoint_service_gap_us,received-worker->current_->last_checkpoint_service_us);
    worker->current_->last_checkpoint_service_us=received;
    if (worker->current_->service_observer) {
        const auto service = processor_service_us();
        if (service >= worker->current_->next_service_report_us) {
            worker->current_->next_service_report_us = service+1000;
            worker->current_->service_observer(service);
        }
    }
    if (worker->next_priority_.load() >= worker->current_->priority) return;
    {
        std::lock_guard<std::mutex> lock(worker->mutex_);
        if (worker->queue_.empty() || worker->queue_.top()->priority >= worker->current_->priority) return;
    }
    auto& work = *worker->current_;
    auto& fiber = *work.fiber;
    if (work.suspended) work.suspended(false,processor_service_us());
    fiber.received_ns += std::max<int64_t>(0,service_ns()-fiber.anchor_ns);
    if (swapcontext(&fiber.context,&worker->dispatcher_context_->context)) std::terminate();
    if (work.suspended) work.suspended(true,processor_service_us());
    work.last_checkpoint_wall_us=wall_us();
}

int64_t CpuWorker::max_checkpoint_service_gap_us(){
    if(!current_worker||!current_worker->current_)return -1;
    const auto& work=*current_worker->current_;
    return std::max(work.maximum_checkpoint_service_gap_us,processor_service_us()-work.last_checkpoint_service_us);
}
int64_t CpuWorker::max_checkpoint_wall_gap_us(){
    if(!current_worker||!current_worker->current_)return -1;
    const auto& work=*current_worker->current_;
    return std::max(work.maximum_checkpoint_wall_gap_us,work.last_checkpoint_wall_us?wall_us()-work.last_checkpoint_wall_us:0);
}

void CpuWorker::fiber_entry() {
    auto& work = *current_worker->current_;
    work.last_checkpoint_wall_us=wall_us();
    work.operation();
    work.fiber->complete = true;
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
    return post_work(priority,std::move(operation),{},false);
}

bool CpuWorker::post_cooperative(int priority, std::function<void()> operation,
                                  std::function<void(bool,int64_t)> suspended) {
    return post_work(priority,std::move(operation),std::move(suspended),true);
}

bool CpuWorker::post_work(int priority, std::function<void()> operation,
                          std::function<void(bool,int64_t)> suspended, bool cooperative) {
    auto work = std::make_shared<Work>();
    work->priority = priority;
    work->operation = std::move(operation);
    work->suspended = std::move(suspended);
    work->cooperative = cooperative;
    if (cooperative) work->fiber = std::make_shared<Fiber>();
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || !ready_ || !work->operation) return false;
    work->sequence = next_sequence_++;
    queue_.push(std::move(work));
    next_priority_.store(queue_.top()->priority);
    is_idle_.store(false);
    condition_.notify_all();
    return true;
}

void CpuWorker::worker_loop() {
    current_worker = this;
    dispatcher_context_ = std::make_unique<Fiber>(false);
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
        {
            std::unique_lock<std::mutex> lock(mutex_);
            condition_.wait(lock, [this] { return closed_ || !queue_.empty(); });
            if (queue_.empty() && closed_) break;
            current_ = queue_.top();
            queue_.pop();
            next_priority_.store(queue_.empty() ? INT_MAX : queue_.top()->priority);
        }
        actual_core_.store(sched_getcpu());
        if (current_->holding_budget) run_budget_hold();
        else if (current_->fiber) {
            auto& fiber = *current_->fiber;
            if (!fiber.initialized) {
                const auto stack = fiber.context.uc_stack;
                if (getcontext(&fiber.context)) fiber.error = errno;
                fiber.context.uc_stack = stack;
                fiber.context.uc_link = &dispatcher_context_->context;
                if (!fiber.error) makecontext(&fiber.context,&CpuWorker::fiber_entry,0);
                fiber.initialized = true;
            }
            fiber.anchor_ns = service_ns();
            if (fiber.error) { current_->operation(); fiber.complete = true; }
            else if (swapcontext(&dispatcher_context_->context,&fiber.context)) std::terminate();
            if (fiber.complete && current_->budget_reserved) {
                current_->holding_budget = true;
                run_budget_hold();
            }
        } else current_->operation();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (current_->holding_budget || (current_->fiber && !current_->fiber->complete)) queue_.push(current_);
            current_.reset();
            next_priority_.store(queue_.empty() ? INT_MAX : queue_.top()->priority);
            is_idle_.store(queue_.empty());
        }
    }
    current_worker = nullptr;
}
