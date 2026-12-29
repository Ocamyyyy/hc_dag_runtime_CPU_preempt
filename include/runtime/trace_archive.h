#pragma once
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

struct TraceArchiveStats {
    uint64_t accepted{0}, written{0}, lost{0};
    size_t pending{0}, peak_pending{0}, pending_bytes{0}, peak_bytes{0};
    bool failed{false}, closed{false};
    int writer_target_core{-1}, writer_actual_core{-1}, affinity_error{0};
    bool complete() const { return closed && !failed && !lost && accepted == written; }
};

class TraceArchive {
public:
    explicit TraceArchive(const std::string& filename, size_t capacity = 4096,
                          size_t byte_capacity = 8*1024*1024, int writer_core = -1);
    ~TraceArchive();
    TraceArchive(const TraceArchive&) = delete;
    TraceArchive& operator=(const TraceArchive&) = delete;
    bool append(std::string row);
    TraceArchiveStats stats() const;
    void close();
private:
    void run();
    int descriptor_{-1};
    const size_t capacity_, byte_capacity_;
    const int writer_core_;
    std::string filename_;
    mutable std::mutex mutex_;
    std::mutex close_mutex_;
    std::condition_variable ready_;
    std::deque<std::string> queue_;
    TraceArchiveStats stats_;
    bool stopping_{false};
    std::thread worker_;
};
