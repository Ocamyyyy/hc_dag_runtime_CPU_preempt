extern "C" {
#include "dual_session.h"
}
#include <array>
#include <iostream>
#include <stdexcept>

namespace {
void check(bool value,const char* message){if(!value)throw std::runtime_error(message);}
struct Registers { std::array<uint32_t,128> words{};uint32_t bank{1},mode{1};bool fail{false}; };
int read_register(void* pointer,uint64_t address,uint32_t* value) {
    auto& registers=*static_cast<Registers*>(pointer);
    if(registers.fail)return -1;
    if(address==MANUAL_MMU+4)*value=registers.bank;
    else if(address==MANUAL_MMU+0x1c)*value=registers.mode;
    else if(address>=MANUAL_MMU+0x20&&address<MANUAL_MMU+0x220&&address%4==0)
        *value=registers.words.at((address-MANUAL_MMU-0x20)/4);
    else return -1;
    return 0;
}
}
int main() {
    try {
        Registers registers;registers.words[32]=123;registers.words[96]=456;
        ManualNpuPolicy base{};base.reset_step=8;base.raw.ctx=&registers;base.raw.read32=read_register;
        base.io.ctx=&base;
        ManualNpuPolicy second{};
        check(!dual_policy_derive(&second,&base),"derive second policy without Device initialization");
        check(second.io.ctx==&second&&second.raw.ctx==&registers&&second.table[32]==123&&second.table[96]==456,"new per-Session policy, shared transport and actual MMU snapshot");
        check(!base.table[32]&&!base.range_count&&!base.applied,"original cold template not mutated");
        check(dual_policy_derive(&base,&base)!=0,"derive cannot overwrite base");
        check(dual_policy_begin(&second)!=0,"unapplied Session cannot execute");
        second.applied=1;registers.words[32]=567;
        check(!dual_policy_begin(&second)&&second.table[32]==567&&!second.submitted,
              "first use snapshots other model's current MMU without a Device reset or submission");
        second.applied=second.submitted=second.count_reached=second.outputs_read=1;
        second.segments=second.range_count=5;second.binding[0]={4096,8192,64};
        second.input_verified=second.clear_verified=1;second.run_base=10;second.run_size=72;
        registers.words[32]=789;
        check(!dual_policy_begin(&second),"resume same Session after all output consumption");
        check(second.table[32]==789&&!second.submitted&&!second.clear_verified&&!second.run_base&&
              second.applied&&second.segments==5&&second.range_count==5&&second.binding[0].physical==8192,
              "MMU refreshed, submission state cleared, retained allocations and bindings unchanged");
        check(dual_policy_resume(&second)!=0,"no resume before a new completed invocation");
        second.submitted=1;second.count_reached=1;second.outputs_read=0;
        check(dual_policy_begin(&second)!=0&&second.submitted,"unconsumed output cannot be rearmed");
        second.outputs_read=1;registers.fail=true;
        check(dual_policy_begin(&second)!=0&&second.failed,"MMU snapshot failure poisons Session, no blind reuse");
        registers.fail=false;
        check(dual_policy_begin(&second)!=0,"failed Session remains refused");
        check(dual_ranges_disjoint(4096,64,4160,64)&&!dual_ranges_disjoint(4096,128,4160,64)&&
              !dual_ranges_disjoint(UINT64_MAX-16,64,4096,64),"cross-model overlap and overflow rejected");
        std::cout<<"DUAL_SESSION_POLICY_PASS actual imported C helpers; software registers only, no SDK/FPGA numerical proof\n";return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
