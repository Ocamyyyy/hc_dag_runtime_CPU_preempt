#include "backend/execution_payload.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>

BufferStorage::~BufferStorage() { if (descriptor_ >= 0) ::close(descriptor_); }

std::shared_ptr<BufferStorage> BufferStorage::from_file(int descriptor) {
    struct stat info{};
    if (::fstat(descriptor, &info) || !S_ISREG(info.st_mode) || info.st_size < 0) return {};
    const int copy = ::fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return {};
    auto buffer = std::make_shared<BufferStorage>(0);
    buffer->descriptor_ = copy;
    buffer->file_size_ = static_cast<uint64_t>(info.st_size);
    return buffer;
}

std::shared_ptr<BufferStorage> BufferStorage::from_sealed_file(int descriptor) {
    const int seals = ::fcntl(descriptor,F_GET_SEALS);
    const int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    if (seals < 0 || (seals & required) != required) return {};
    auto buffer = from_file(descriptor);
    if (buffer) buffer->read_only_ = true;
    return buffer;
}

std::shared_ptr<BufferStorage> BufferStorage::from_read_only_file(int descriptor) {
    const auto flags = ::fcntl(descriptor,F_GETFL);
    if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY || ::flock(descriptor,LOCK_SH|LOCK_NB)) return {};
    auto buffer = from_file(descriptor);
    if (!buffer || ::fstat(descriptor,&buffer->backing_identity_)) return {};
    buffer->read_only_ = true;
    buffer->verify_backing_ = true;
    return buffer;
}

bool BufferStorage::backing_unchanged() const {
    if (!verify_backing_) return true;
    struct stat current{};
    if (::fstat(descriptor_,&current)) return false;
    return current.st_dev == backing_identity_.st_dev && current.st_ino == backing_identity_.st_ino &&
        current.st_size == backing_identity_.st_size &&
        current.st_mtim.tv_sec == backing_identity_.st_mtim.tv_sec &&
        current.st_mtim.tv_nsec == backing_identity_.st_mtim.tv_nsec &&
        current.st_ctim.tv_sec == backing_identity_.st_ctim.tv_sec &&
        current.st_ctim.tv_nsec == backing_identity_.st_ctim.tv_nsec;
}

uint64_t BufferStorage::capacity() const { return descriptor_ < 0 ? bytes.size() : file_size_; }

bool BufferStorage::read(uint64_t offset, void* output, std::size_t size) const {
    if (!backing_unchanged()) return false;
    if (offset > capacity() || size > capacity() - offset) return false;
    if (descriptor_ < 0) { std::memcpy(output, bytes.data() + offset, size); return true; }
    std::size_t completed = 0;
    while (completed < size) {
        const auto count = ::pread(descriptor_, static_cast<uint8_t*>(output) + completed,
                                   size - completed, static_cast<off_t>(offset + completed));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        completed += static_cast<std::size_t>(count);
    }
    return backing_unchanged();
}

bool BufferStorage::write(uint64_t offset, const void* input, std::size_t size) {
    if (read_only_) return false;
    if (offset > capacity() || size > capacity() - offset) return false;
    if (descriptor_ < 0) { std::memcpy(bytes.data() + offset, input, size); return true; }
    std::size_t completed = 0;
    while (completed < size) {
        const auto count = ::pwrite(descriptor_, static_cast<const uint8_t*>(input) + completed,
                                    size - completed, static_cast<off_t>(offset + completed));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        completed += static_cast<std::size_t>(count);
    }
    return true;
}

SubmitStatus BufferLease::acquire(const InvocationPayload& payload) {
    if (!storage_.empty()) return SubmitStatus::INVALID_REQUEST;
    std::vector<std::shared_ptr<BufferStorage>> buffers;
    for (const auto& output : payload.outputs)
        if (output.storage && output.storage->read_only()) return SubmitStatus::INVALID_REQUEST;
    for (const auto* views : {&payload.inputs, &payload.outputs, &payload.lifetime_dependencies}) {
        for (const auto& view : *views) {
            if (!view.storage) return SubmitStatus::INVALID_REQUEST;
            buffers.push_back(view.storage);
        }
    }
    std::sort(buffers.begin(), buffers.end(),
              std::owner_less<std::shared_ptr<BufferStorage>>{});
    buffers.erase(std::unique(buffers.begin(), buffers.end()), buffers.end());
    std::vector<std::unique_lock<std::mutex>> locks;
    for (const auto& buffer : buffers) {
        locks.emplace_back(buffer->mutex,std::try_to_lock);
        if(!locks.back().owns_lock())return SubmitStatus::RESOURCE_BUSY;
    }
    for (const auto& buffer : buffers) {
        if (buffer->leased&&!buffer->read_only()) return SubmitStatus::RESOURCE_BUSY;
        if (buffer->validity == BufferValidity::QUARANTINED)
            return SubmitStatus::INVALID_REQUEST;
    }
    auto required_inputs = payload.inputs;
    required_inputs.insert(required_inputs.end(),payload.lifetime_dependencies.begin(),payload.lifetime_dependencies.end());
    for (const auto& view : required_inputs) {
        if (view.access != BufferAccess::READ || view.offset > view.storage->capacity() ||
            view.length > view.storage->capacity()-view.offset) return SubmitStatus::INVALID_REQUEST;
        const bool partial_valid = std::any_of(view.storage->valid_ranges.begin(),
            view.storage->valid_ranges.end(), [&](const auto& range) {
                return range.first <= view.offset && range.second >= view.offset + view.length;
            });
        if (view.storage->validity != BufferValidity::VALID && !partial_valid)
            return SubmitStatus::INVALID_REQUEST;
    }
    storage_ = std::move(buffers);
    outputs_ = payload.outputs;
    for (const auto& buffer : storage_) if(!buffer->read_only())buffer->leased = true;
    return SubmitStatus::ACCEPTED;
}

void BufferLease::finish(bool success, bool quarantine, bool release) {
    for (const auto& buffer : storage_) {
        std::lock_guard<std::mutex> lock(buffer->mutex);
        if (quarantine && !buffer->read_only()) buffer->validity = BufferValidity::QUARANTINED;
        else {
            bool is_output = false;
            for (const auto& view : outputs_) {
                if (view.storage != buffer) continue;
                is_output = true;
                if (success) buffer->valid_ranges.emplace_back(view.offset, view.offset + view.length);
            }
            if (is_output && !success) {
                buffer->validity = BufferValidity::INVALID;
                buffer->valid_ranges.clear();
            } else if (is_output) {
                std::sort(buffer->valid_ranges.begin(), buffer->valid_ranges.end());
                std::vector<std::pair<uint64_t,uint64_t>> merged;
                for (const auto& range : buffer->valid_ranges) {
                    if (merged.empty() || merged.back().second < range.first) merged.push_back(range);
                    else merged.back().second = std::max(merged.back().second, range.second);
                }
                buffer->valid_ranges = std::move(merged);
                if (buffer->valid_ranges.size() == 1 && buffer->valid_ranges[0].first == 0 &&
                    buffer->valid_ranges[0].second == buffer->capacity()) buffer->validity = BufferValidity::VALID;
            }
        }
        if (release) buffer->leased = false;
    }
    if (release) storage_.clear();
    outputs_.clear();
}

void BufferLease::abandon() {
    for (const auto& buffer : storage_) {
        std::lock_guard<std::mutex> lock(buffer->mutex);
        buffer->leased = false;
    }
    storage_.clear();
    outputs_.clear();
}

BufferLease::~BufferLease() { abandon(); }
