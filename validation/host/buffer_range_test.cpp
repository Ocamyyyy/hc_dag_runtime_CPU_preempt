#include "backend/execution_payload.h"
#include <future>
#include <iostream>
#include <stdexcept>
#include <fcntl.h>
#include <unistd.h>
namespace {
void check(bool value,const char* message){if(!value)throw std::runtime_error(message);}
InvocationPayload view(std::shared_ptr<BufferStorage> storage,uint64_t offset,uint64_t length,BufferAccess access){
    InvocationPayload result;BufferView data{"range","bytes",storage,offset,length,access};
    if(access==BufferAccess::READ)result.inputs.push_back(data);else result.outputs.push_back(data);return result;
}
}
int main(){try{
    auto memory=std::make_shared<BufferStorage>(64);memory->validity=BufferValidity::VALID;
    auto first=view(memory,0,32,BufferAccess::WRITE),second=view(memory,32,32,BufferAccess::WRITE);
    BufferLease one,two,conflict;
    check(one.acquire(first)==SubmitStatus::ACCEPTED&&two.acquire(second)==SubmitStatus::ACCEPTED,"adjacent writes concurrent");
    check(conflict.acquire(view(memory,16,32,BufferAccess::READ))==SubmitStatus::RESOURCE_BUSY,"overlapping reader blocked by writers");
    check(BufferLease::last_rejection().find("BUFFER_RANGE_CONFLICT")==0,"specific conflict evidence");
    one.finish(true,false);two.finish(true,false);
    check(one.acquire(view(memory,0,64,BufferAccess::READ))==SubmitStatus::ACCEPTED&&two.acquire(view(memory,0,64,BufferAccess::READ))==SubmitStatus::ACCEPTED,"overlapping reads allowed");
    check(conflict.acquire(first)==SubmitStatus::RESOURCE_BUSY,"writer blocked by readers");one.abandon();two.abandon();
    check(one.acquire(first)==SubmitStatus::ACCEPTED,"writer retained");one.finish(true,false,false);
    check(two.acquire(first)==SubmitStatus::RESOURCE_BUSY,"logical output ownership retained");one.release();
    check(two.acquire(first)==SubmitStatus::ACCEPTED,"retained permission released");two.finish(false,false);
    check(one.acquire(view(memory,0,32,BufferAccess::READ))==SubmitStatus::INVALID_REQUEST,"failed output invalid");
    check(one.acquire(view(memory,32,32,BufferAccess::READ))==SubmitStatus::ACCEPTED,"failure does not invalidate other slice");one.abandon();
    auto other=std::make_shared<BufferStorage>(64);other->validity=BufferValidity::VALID;
    auto dependency=view(memory,32,32,BufferAccess::READ);dependency.lifetime_dependencies.push_back({"dependent","bytes",other,0,16,BufferAccess::READ});
    check(one.acquire(dependency)==SubmitStatus::ACCEPTED,"lifetime dependency range retained");
    check(two.acquire(view(other,0,16,BufferAccess::WRITE))==SubmitStatus::RESOURCE_BUSY,"dependency conflicts with writer");
    check(two.acquire(view(other,16,16,BufferAccess::WRITE))==SubmitStatus::ACCEPTED,"other dependency interval independent");two.finish(true,false);one.abandon();
    char path[]="/tmp/hc-range-XXXXXX";int descriptor=mkstemp(path);check(descriptor>=0&&!ftruncate(descriptor,64),"file fixture");unlink(path);
    auto alias_a=BufferStorage::from_file(descriptor),alias_b=BufferStorage::from_file(descriptor);close(descriptor);
    auto write_a=view(alias_a,0,32,BufferAccess::WRITE),write_b=view(alias_b,32,32,BufferAccess::WRITE);
    check(one.acquire(write_a)==SubmitStatus::ACCEPTED&&two.acquire(write_b)==SubmitStatus::ACCEPTED,"file alias disjoint writes");
    check(conflict.acquire(view(alias_b,0,32,BufferAccess::WRITE))==SubmitStatus::RESOURCE_BUSY,"same inode aliases conflict");
    one.finish(true,false);two.finish(true,false);
    auto alias_reader=view(alias_b,0,64,BufferAccess::READ);check(one.acquire(alias_reader)==SubmitStatus::ACCEPTED,"published validity shared across file aliases");one.abandon();
    check(one.acquire(write_a)==SubmitStatus::ACCEPTED,"alias failed interval");one.finish(false,true);
    check(two.acquire(view(alias_b,0,32,BufferAccess::READ))==SubmitStatus::INVALID_REQUEST,"alias cannot evade quarantine");
    check(two.acquire(view(alias_b,32,32,BufferAccess::READ))==SubmitStatus::ACCEPTED,"alias quarantine does not cover other interval");two.abandon();
    check(!alias_a->leased&&!alias_b->leased,"alias ownership flags drain consistently");
    char immutable_path[]="/tmp/hc-immutable-XXXXXX";int mutable_fd=mkstemp(immutable_path);check(mutable_fd>=0&&!ftruncate(mutable_fd,64),"immutable fixture");
    int readonly_fd=open(immutable_path,O_RDONLY|O_CLOEXEC);unlink(immutable_path);
    auto frozen=BufferStorage::from_read_only_file(readonly_fd),mutable_alias=BufferStorage::from_file(mutable_fd);
    close(readonly_fd);close(mutable_fd);check(frozen&&mutable_alias,"immutable aliases");
    check(one.acquire(view(mutable_alias,0,16,BufferAccess::WRITE))==SubmitStatus::INVALID_REQUEST,"writable alias cannot overwrite verified immutable reference");
    check(one.acquire(view(other,0,16,BufferAccess::WRITE))==SubmitStatus::ACCEPTED,"transaction blocker");
    auto transaction=view(memory,32,16,BufferAccess::WRITE);transaction.outputs.push_back({"blocked","bytes",other,0,16,BufferAccess::WRITE});
    check(two.acquire(transaction)==SubmitStatus::RESOURCE_BUSY,"all-or-none failure");
    check(conflict.acquire(view(memory,32,16,BufferAccess::WRITE))==SubmitStatus::ACCEPTED,"no partial lock retained");conflict.finish(true,false);one.abandon();
    for(int stage:{5,6,7,9,10}){
        auto stage_buffer=std::make_shared<BufferStorage>(65536);
        auto low=view(stage_buffer,0,32768,BufferAccess::WRITE),high=view(stage_buffer,32768,32768,BufferAccess::WRITE);
        check(one.acquire(low)==SubmitStatus::ACCEPTED&&two.acquire(high)==SubmitStatus::ACCEPTED,"SAR-like independent Batch ranges simultaneously owned");
        std::promise<void> begin;auto ready=begin.get_future().share();
        auto first=std::async(std::launch::async,[&]{ready.wait();std::vector<uint8_t> bytes(32768,stage);check(stage_buffer->write(0,bytes.data(),bytes.size()),"first real memory operation");one.finish(true,false);});
        auto second=std::async(std::launch::async,[&]{ready.wait();std::vector<uint8_t> bytes(32768,stage+1);check(stage_buffer->write(32768,bytes.data(),bytes.size()),"second real memory operation");two.finish(true,false);});
        begin.set_value();first.get();second.get();
        check(stage_buffer->validity==BufferValidity::VALID&&stage_buffer->bytes[0]==stage&&stage_buffer->bytes[32768]==stage+1,"parallel interval writes preserve both outputs");
    }
    std::cout<<"BUFFER_RANGE_PASS disjoint/read sharing, aliases, validity, lifetime, quarantine, retained ownership, atomic rollback\n";return 0;
}catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}}
