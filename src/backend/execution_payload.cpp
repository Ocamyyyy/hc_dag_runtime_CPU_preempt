#include "backend/execution_payload.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>

struct BufferRangeState {
    struct Hold {const BufferLease* owner;uint64_t begin,end;bool write;};
    std::vector<Hold> holds;
    std::vector<std::pair<uint64_t,uint64_t>> valid,invalid,quarantined;
    std::vector<std::weak_ptr<BufferStorage>> aliases;
    bool immutable{false};
};
namespace {
std::mutex lease_mutex;
std::map<std::pair<uint64_t,uint64_t>,std::weak_ptr<BufferRangeState>> file_ranges;
thread_local std::string lease_rejection;
bool overlaps(uint64_t begin,uint64_t end,uint64_t other_begin,uint64_t other_end){return begin<other_end&&other_begin<end;}
void remove_range(std::vector<std::pair<uint64_t,uint64_t>>& ranges,uint64_t begin,uint64_t end){
    std::vector<std::pair<uint64_t,uint64_t>> remaining;
    for(const auto& range:ranges){
        if(!overlaps(begin,end,range.first,range.second))remaining.push_back(range);
        else {if(range.first<begin)remaining.emplace_back(range.first,begin);if(range.second>end)remaining.emplace_back(end,range.second);}
    }
    ranges=std::move(remaining);
}
void merge_ranges(std::vector<std::pair<uint64_t,uint64_t>>& ranges){
    std::sort(ranges.begin(),ranges.end());std::vector<std::pair<uint64_t,uint64_t>> merged;
    for(const auto& range:ranges){if(merged.empty()||merged.back().second<range.first)merged.push_back(range);else merged.back().second=std::max(merged.back().second,range.second);}
    ranges=std::move(merged);
}
bool intersects(const std::vector<std::pair<uint64_t,uint64_t>>& ranges,uint64_t begin,uint64_t end){
    return std::any_of(ranges.begin(),ranges.end(),[&](const auto& range){return overlaps(begin,end,range.first,range.second);});
}
}

BufferStorage::~BufferStorage() { if (descriptor_ >= 0) ::close(descriptor_); }

std::shared_ptr<BufferStorage> BufferStorage::from_file(int descriptor) {
    struct stat info{};
    if (::fstat(descriptor, &info) || !S_ISREG(info.st_mode) || info.st_size < 0) return {};
    const int copy = ::fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return {};
    auto buffer = std::make_shared<BufferStorage>(0);
    buffer->descriptor_ = copy;
    buffer->file_size_ = static_cast<uint64_t>(info.st_size);
    {
        std::lock_guard<std::mutex> lock(lease_mutex);
        for(auto iterator=file_ranges.begin();iterator!=file_ranges.end();)if(iterator->second.expired())iterator=file_ranges.erase(iterator);else ++iterator;
        const auto key=std::make_pair(uint64_t(info.st_dev),uint64_t(info.st_ino));
        buffer->range_state_=file_ranges[key].lock();
        if(!buffer->range_state_){buffer->range_state_=std::make_shared<BufferRangeState>();file_ranges[key]=buffer->range_state_;}
        auto& aliases=buffer->range_state_->aliases;
        aliases.erase(std::remove_if(aliases.begin(),aliases.end(),[](const auto& alias){return alias.expired();}),aliases.end());
        aliases.push_back(buffer);
    }
    return buffer;
}

std::shared_ptr<BufferStorage> BufferStorage::from_sealed_file(int descriptor) {
    const int seals = ::fcntl(descriptor,F_GET_SEALS);
    const int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    if (seals < 0 || (seals & required) != required) return {};
    auto buffer = from_file(descriptor);
    if (buffer){std::lock_guard<std::mutex> lock(lease_mutex);buffer->read_only_=true;buffer->range_state_->immutable=true;}
    return buffer;
}

std::shared_ptr<BufferStorage> BufferStorage::from_read_only_file(int descriptor) {
    const auto flags = ::fcntl(descriptor,F_GETFL);
    if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY || ::flock(descriptor,LOCK_SH|LOCK_NB)) return {};
    auto buffer = from_file(descriptor);
    if (!buffer || ::fstat(descriptor,&buffer->backing_identity_)) return {};
    buffer->read_only_ = true;
    buffer->verify_backing_ = true;
    {std::lock_guard<std::mutex> lock(lease_mutex);buffer->range_state_->immutable=true;}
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
    lease_rejection.clear();
    if (!storage_.empty()) return SubmitStatus::INVALID_REQUEST;
    std::unique_lock<std::mutex> transaction(lease_mutex,std::try_to_lock);
    if(!transaction.owns_lock()){lease_rejection="BUFFER_LEASE_METADATA_BUSY";return SubmitStatus::RESOURCE_BUSY;}
    std::vector<std::shared_ptr<BufferStorage>> buffers;
    for (const auto& output : payload.outputs)
        if (output.access!=BufferAccess::WRITE||(output.storage && output.storage->read_only())) return SubmitStatus::INVALID_REQUEST;
    for (const auto* views : {&payload.inputs, &payload.outputs, &payload.lifetime_dependencies}) {
        for (const auto& view : *views) {
            if (!view.storage||!view.length||view.offset>view.storage->capacity()||view.length>view.storage->capacity()-view.offset) return SubmitStatus::INVALID_REQUEST;
            buffers.push_back(view.storage);
        }
    }
    std::sort(buffers.begin(), buffers.end(),
              std::owner_less<std::shared_ptr<BufferStorage>>{});
    buffers.erase(std::unique(buffers.begin(), buffers.end()), buffers.end());
    std::vector<std::unique_lock<std::mutex>> locks;
    for (const auto& buffer : buffers) {
        locks.emplace_back(buffer->mutex,std::try_to_lock);
        if(!locks.back().owns_lock()){lease_rejection="BUFFER_METADATA_BUSY";return SubmitStatus::RESOURCE_BUSY;}
    }
    for (const auto& buffer : buffers) {
        if (buffer->validity == BufferValidity::QUARANTINED)
            return SubmitStatus::INVALID_REQUEST;
        if(!buffer->range_state_){
            if(buffer->file_descriptor()>=0){
                struct stat info{};if(fstat(buffer->file_descriptor(),&info)||uint64_t(info.st_size)!=buffer->capacity())return SubmitStatus::INVALID_REQUEST;
                const auto key=std::make_pair(uint64_t(info.st_dev),uint64_t(info.st_ino));
                buffer->range_state_=file_ranges[key].lock();
                if(!buffer->range_state_){buffer->range_state_=std::make_shared<BufferRangeState>();file_ranges[key]=buffer->range_state_;}
            }else buffer->range_state_=std::make_shared<BufferRangeState>();
        }
    }
    for(auto iterator=file_ranges.begin();iterator!=file_ranges.end();)if(iterator->second.expired())iterator=file_ranges.erase(iterator);else ++iterator;
    auto required_inputs = payload.inputs;
    required_inputs.insert(required_inputs.end(),payload.lifetime_dependencies.begin(),payload.lifetime_dependencies.end());
    for (const auto& view : required_inputs) {
        if (view.access != BufferAccess::READ || view.offset > view.storage->capacity() ||
            view.length > view.storage->capacity()-view.offset) return SubmitStatus::INVALID_REQUEST;
        const bool partial_valid = std::any_of(view.storage->valid_ranges.begin(),
            view.storage->valid_ranges.end(), [&](const auto& range) {
                return range.first <= view.offset && range.second >= view.offset + view.length;
            });
        const auto& state=*view.storage->range_state_;
        const bool canonical_valid=std::any_of(state.valid.begin(),state.valid.end(),[&](const auto& range){return range.first<=view.offset&&range.second>=view.offset+view.length;});
        if (intersects(state.quarantined,view.offset,view.offset+view.length)||intersects(state.invalid,view.offset,view.offset+view.length)||
            (view.storage->validity != BufferValidity::VALID && !partial_valid&&!canonical_valid))
            return SubmitStatus::INVALID_REQUEST;
    }
    for(const auto* views:{&payload.inputs,&payload.outputs,&payload.lifetime_dependencies})for(const auto& view:*views){
        const auto& state=*view.storage->range_state_;
        if(view.access==BufferAccess::WRITE&&state.immutable)return SubmitStatus::INVALID_REQUEST;
        if(intersects(state.quarantined,view.offset,view.offset+view.length))return SubmitStatus::INVALID_REQUEST;
        if(std::any_of(state.holds.begin(),state.holds.end(),[&](const auto& hold){return overlaps(view.offset,view.offset+view.length,hold.begin,hold.end)&&(hold.write||view.access==BufferAccess::WRITE);})){
            lease_rejection="BUFFER_RANGE_CONFLICT:"+view.buffer_id+":"+std::to_string(view.offset)+"+"+std::to_string(view.length);return SubmitStatus::RESOURCE_BUSY;
        }
    }
    storage_ = std::move(buffers);
    outputs_ = payload.outputs;
    for(const auto* views:{&payload.inputs,&payload.outputs,&payload.lifetime_dependencies})for(const auto& view:*views){
        auto state=view.storage->range_state_;state->holds.push_back({this,view.offset,view.offset+view.length,view.access==BufferAccess::WRITE});
        if(std::find(ranges_.begin(),ranges_.end(),state)==ranges_.end())ranges_.push_back(state);
        if(!view.storage->read_only())view.storage->leased=true;
    }
    return SubmitStatus::ACCEPTED;
}

std::string BufferLease::last_rejection(){return lease_rejection;}
void BufferLease::clear_rejection(){lease_rejection.clear();}

void BufferLease::finish(bool success, bool quarantine, bool release) {
    std::lock_guard<std::mutex> transaction(lease_mutex);
    for(const auto& state:ranges_){
        if(quarantine&&!state->immutable)for(const auto& hold:state->holds)if(hold.owner==this)state->quarantined.emplace_back(hold.begin,hold.end);
        for(const auto& view:outputs_)if(view.storage->range_state_==state){
            remove_range(state->valid,view.offset,view.offset+view.length);
            if(success){state->valid.emplace_back(view.offset,view.offset+view.length);remove_range(state->invalid,view.offset,view.offset+view.length);}
            else state->invalid.emplace_back(view.offset,view.offset+view.length);
        }
        merge_ranges(state->valid);merge_ranges(state->invalid);merge_ranges(state->quarantined);
    }
    for (const auto& buffer : storage_) {
        std::lock_guard<std::mutex> lock(buffer->mutex);
        if (quarantine && !buffer->read_only()&&buffer->range_state_->quarantined.size()==1&&buffer->range_state_->quarantined[0]==std::make_pair(uint64_t(0),buffer->capacity())) buffer->validity = BufferValidity::QUARANTINED;
        else {
            bool is_output = false;
            for (const auto& view : outputs_) {
                if (view.storage != buffer) continue;
                is_output = true;
                if (success) buffer->valid_ranges.emplace_back(view.offset, view.offset + view.length);
            }
            if (is_output && !success) {
                if(buffer->validity==BufferValidity::VALID)buffer->valid_ranges={{0,buffer->capacity()}};
                for(const auto& view:outputs_)if(view.storage==buffer)remove_range(buffer->valid_ranges,view.offset,view.offset+view.length);
                buffer->validity = BufferValidity::INVALID;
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
        if (release) buffer->leased = std::any_of(buffer->range_state_->holds.begin(),buffer->range_state_->holds.end(),[&](const auto& hold){return hold.owner!=this;});
    }
    if(release){
        for(const auto& state:ranges_){
            state->holds.erase(std::remove_if(state->holds.begin(),state->holds.end(),[&](const auto& hold){return hold.owner==this;}),state->holds.end());
            for(auto iterator=state->aliases.begin();iterator!=state->aliases.end();)if(auto alias=iterator->lock()){
                std::lock_guard<std::mutex> lock(alias->mutex);alias->leased=!state->holds.empty()&&!alias->read_only();++iterator;
            }else iterator=state->aliases.erase(iterator);
        }
        ranges_.clear();storage_.clear();
    }
    outputs_.clear();
}

void BufferLease::abandon() {
    std::lock_guard<std::mutex> transaction(lease_mutex);
    for(const auto& state:ranges_){
        state->holds.erase(std::remove_if(state->holds.begin(),state->holds.end(),[&](const auto& hold){return hold.owner==this;}),state->holds.end());
        for(auto iterator=state->aliases.begin();iterator!=state->aliases.end();)if(auto alias=iterator->lock()){
            std::lock_guard<std::mutex> lock(alias->mutex);alias->leased=!state->holds.empty()&&!alias->read_only();++iterator;
        }else iterator=state->aliases.erase(iterator);
    }
    for (const auto& buffer : storage_) {
        std::lock_guard<std::mutex> lock(buffer->mutex);
        buffer->leased = !buffer->range_state_->holds.empty()&&!buffer->read_only();
    }
    storage_.clear();
    outputs_.clear();
    ranges_.clear();
}

BufferLease::~BufferLease() { abandon(); }
