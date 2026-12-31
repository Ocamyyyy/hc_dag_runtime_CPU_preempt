#pragma once

#include "backend/backend.h"
#include <map>
#include <mutex>
#include <vector>
#include <sys/stat.h>

enum class BufferValidity { EMPTY, VALID, INVALID, QUARANTINED };
enum class BufferAccess { READ, WRITE };
struct BufferRangeState;

struct BufferStorage {
    explicit BufferStorage(std::size_t size) : bytes(size) {}
    ~BufferStorage();
    static std::shared_ptr<BufferStorage> from_file(int descriptor);
    static std::shared_ptr<BufferStorage> from_sealed_file(int descriptor);
    static std::shared_ptr<BufferStorage> from_read_only_file(int descriptor);
    bool backing_unchanged() const;
    bool read_only() const { return read_only_; }
    uint64_t capacity() const;
    int file_descriptor() const { return descriptor_; }
    bool read(uint64_t offset, void* output, std::size_t size) const;
    bool write(uint64_t offset, const void* input, std::size_t size);
    std::vector<uint8_t> bytes;
    std::shared_ptr<void> allocation_owner;
    mutable std::mutex mutex;
    BufferValidity validity{BufferValidity::EMPTY};
    std::vector<std::pair<uint64_t, uint64_t>> valid_ranges;
    bool leased{false};
private:
    friend class BufferLease;
    std::shared_ptr<BufferRangeState> range_state_;
    int descriptor_{-1};
    uint64_t file_size_{0};
    bool read_only_{false};
    bool verify_backing_{false};
    struct stat backing_identity_{};
};

struct BufferView {
    std::string buffer_id;
    std::string format;
    std::shared_ptr<BufferStorage> storage;
    uint64_t offset{0};
    uint64_t length{0};
    BufferAccess access{BufferAccess::READ};
};

struct ApplicationExecutionContext {
    virtual ~ApplicationExecutionContext() = default;
};

struct InvocationPayload final : ExecutionPayload {
    bool reference_driven{false};
    std::shared_ptr<ApplicationExecutionContext> application_context;
    std::string contract_version;
    std::map<std::string, int64_t> parameters;
    uint64_t begin{0};
    uint64_t end{1};
    std::vector<BufferView> inputs;
    std::vector<BufferView> outputs;
    std::vector<BufferView> lifetime_dependencies;
};

class BufferLease : public ExecutionOwnership {
public:
    SubmitStatus acquire(const InvocationPayload& payload);
    static std::string last_rejection();
    static void clear_rejection();
    void finish(bool success, bool quarantine, bool release = true);
    void release() override { abandon(); }
    void abandon();
    ~BufferLease();
private:
    std::vector<std::shared_ptr<BufferStorage>> storage_;
    std::vector<BufferView> outputs_;
    std::vector<std::shared_ptr<BufferRangeState>> ranges_;
};
