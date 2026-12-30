#include "runtime/trace_archive.h"
#include "runtime/cpu_topology.h"
#include "icraft-xir/utils/json.hpp"
#include <cerrno>
#include <algorithm>
#include <fcntl.h>
#include <fstream>
#include <stdexcept>
#include <unistd.h>
#include <sched.h>
#include <vector>

TraceArchive::TraceArchive(const std::string& filename, size_t capacity, size_t byte_capacity, int writer_core)
    : capacity_(capacity), byte_capacity_(byte_capacity), writer_core_(writer_core), filename_(filename) {
    if (!capacity || !byte_capacity) throw std::invalid_argument("trace capacity must be positive");
    descriptor_ = open(filename.c_str(), O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW, 0600);
    if (descriptor_ < 0) throw std::runtime_error("cannot create exclusive trace archive: " + filename);
    try { worker_ = std::thread([this] { run(); }); }
    catch (...) { ::close(descriptor_); descriptor_ = -1; throw; }
}

TraceArchive::~TraceArchive() { close(); }

bool TraceArchive::append(std::string row) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return false;
    if (stats_.failed || row.empty() || row.find('\n') != std::string::npos ||
        row.size() >= byte_capacity_ || queue_.size() >= capacity_ ||
        stats_.pending_bytes > byte_capacity_ - row.size() - 1) {
        ++stats_.lost;
        return false;
    }
    row.push_back('\n');
    stats_.pending_bytes += row.size();
    queue_.push_back(std::move(row));
    ++stats_.accepted;
    stats_.pending = queue_.size();
    stats_.peak_pending = std::max(stats_.peak_pending, stats_.pending);
    stats_.peak_bytes = std::max(stats_.peak_bytes, stats_.pending_bytes);
    ready_.notify_one();
    return true;
}

TraceArchiveStats TraceArchive::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void TraceArchive::close() {
    std::lock_guard<std::mutex> closing(close_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    ready_.notify_one();
    if (worker_.joinable()) worker_.join();
}

void TraceArchive::run() {
    const auto binding = writer_core_ >= 0 ? bind_current_thread(writer_core_) : CpuBinding{-1,sched_getcpu(),0};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.writer_target_core = binding.target;
        stats_.writer_actual_core = binding.actual;
        stats_.affinity_error = binding.error;
        stats_.failed |= binding.error != 0;
    }
    while (true) {
        std::string row;row.reserve(256*1024);size_t row_count=0;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            ready_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) break;
            while(!queue_.empty()&&row_count<256&&row.size()<256*1024){
                row+=queue_.front();stats_.pending_bytes-=queue_.front().size();queue_.pop_front();++row_count;
            }
            stats_.pending = queue_.size();
        }
        size_t offset = 0;
        while (offset < row.size()) {
            const auto count = write(descriptor_, row.data()+offset, row.size()-offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            offset += static_cast<size_t>(count);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (offset == row.size()) stats_.written+=row_count;
        else {
            stats_.failed = true;
            stats_.lost += row_count + queue_.size();
            queue_.clear();
            stats_.pending = stats_.pending_bytes = 0;
            break;
        }
    }
    const bool sync_failed = fsync(descriptor_) != 0;
    const bool close_failed = ::close(descriptor_) != 0;
    descriptor_ = -1;
    auto final = stats();
    final.closed = true;
    final.failed |= sync_failed || close_failed;
    try {
        std::ofstream receipt(filename_ + ".status.json", std::ios::trunc);
        receipt << nlohmann::json{{"schema","trace-archive-status-v1"},
            {"accepted",final.accepted}, {"written",final.written}, {"lost",final.lost},
            {"peak_pending",final.peak_pending}, {"peak_bytes",final.peak_bytes},
            {"queue_capacity",capacity_}, {"byte_capacity",byte_capacity_},
            {"writer_target_core",final.writer_target_core}, {"writer_actual_core",final.writer_actual_core},
            {"affinity_error",final.affinity_error},
            {"failed",final.failed}, {"complete",final.complete()}}.dump(2) << '\n';
        receipt.close();
        if (!receipt) final.failed = true;
    } catch (...) { final.failed = true; }
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.closed = true;
    stats_.failed |= final.failed;
}
