#include "applications/csa.h"
#include "applications/eo.h"
extern "C" {
#include "v2.h"
volatile sig_atomic_t interrupted=0;
int errorf(const char*,...){return -1;}
}
#include <vector>
#include <tuple>
#include <iostream>
#include <stdexcept>

namespace {
struct Registers {
    uint64_t elapsed_us{0};uint32_t gpio{0};
    std::vector<std::tuple<unsigned,unsigned,uint32_t>> writes;
};
uint32_t read_register(void* opaque,unsigned space,unsigned offset){
    const auto& registers=*static_cast<Registers*>(opaque);
    if(space==0&&(offset==4||offset==0x34))return 1;
    if(space==1&&offset==8)return (registers.gpio&4)?1:0;
    if(space==1&&offset==0)return registers.gpio;
    return 0;
}
int write_register(void* opaque,unsigned space,unsigned offset,uint32_t value){
    auto& registers=*static_cast<Registers*>(opaque);registers.writes.emplace_back(space,offset,value);
    if(space==1&&offset==0)registers.gpio=value;
    return 0;
}
void delay(void* opaque,unsigned microseconds){static_cast<Registers*>(opaque)->elapsed_us+=microseconds;}
uint64_t clock_ms(void* opaque){return static_cast<Registers*>(opaque)->elapsed_us/1000;}
void check(bool success,const char* message){if(!success)throw std::runtime_error(message);}
}
int main(){
    try{
        ExecutionRequest request;request.target.node_type=NodeType::FPGA;
        auto batch=std::make_shared<InvocationPayload>();batch->contract_version="csa-typed-dag-v1";
        batch->begin=512;batch->end=1024;request.payload=batch;
        check(eo_invocation_extent_valid(request,true),"shared SAR S5_1 Batch must reach actual CSA adapter");
        check(!eo_invocation_extent_valid(request,false),"legacy EO-only session still rejects CSA Batch");
        request.target.node_type=NodeType::NPU;
        check(!eo_invocation_extent_valid(request,true),"NPU image contract not weakened by FPGA Batch support");
        batch->begin=0;batch->end=1;
        check(eo_invocation_extent_valid(request,true),"single-image inference remains valid");
        request.target.node_type=NodeType::FPGA;batch->end=0;
        check(!eo_invocation_extent_valid(request,true),"empty CSA Batch rejected");
        for(unsigned mode=0;mode<4;++mode){
            Registers registers;Protocol protocol{};
            protocol.bus={&registers,read_register,write_register,delay,clock_ms};protocol.timeout=1;protocol.shadow=0x80002000;
            check(!fft_init(&protocol,mode),"imported actual FFT mode/ARM sequence");
            check(registers.writes.size()==5,"five ordered GPIO/guard writes, no extra DMA reset/configuration");
            check(registers.writes[0]==std::make_tuple(2u,0u,0u)&&registers.writes[2]==std::make_tuple(2u,0u,2u),"target guard ordering");
            check(protocol.shadow==(0x80002000|mode)&&registers.elapsed_us==40,"RP1 mailbox/sequence high bits retained, original delays");
            check(fft_init(&protocol,4)!=0&&registers.writes.size()==5,"unsupported mode cannot write registers");
        }
        check(writer_complete(0x21,0xeb,0,14080,14080,0,450560,225280,225280,14080),"352 Writer final B predicate");
        check(!writer_complete(0x21,0xeb,0,14080,14079,0,450560,225280,225280,14080)&&
              !writer_complete(0x21,0xeb,0,14080,14080,1,450560,225280,225280,14080),"partial output/outstanding AXI writes cannot complete");
        ExecutionRegistry registry;
        check(register_csa_cpu_functions(registry,0,0)&&register_csa_fpga_functions(registry,10,"joint-hardware",0,100)&&registry.freeze(),"reused registry dynamic FFT binding");
        for(int function:{100,120,140,160})check(registry.implementation(function,NodeType::FPGA)->independent_npu_compute,"FFT compute eligibility is a Registry trait, not Runtime function numbers");
        check(!registry.implementation(110,NodeType::FPGA)&&!registry.implementation(130,NodeType::FPGA),"unimplemented dynamic M2 not advertised");
        for(const auto& capability:registry.capabilities())if(capability.resource_id==10)
            check(capability.kind==ResourceKind::DFX_RP&&capability.rp_id==0&&capability.configuration_id==100,"dynamic RP is not falsely registered as static PL");
        std::cout<<"JOINT_RP_PROTOCOL_PASS imported C register ordering and Registry only; no hardware execution or numerical proof\n";
        return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
