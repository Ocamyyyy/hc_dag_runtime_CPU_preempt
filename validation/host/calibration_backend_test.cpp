#include "backend/fpga_backend.h"
#include "device/eo_device_driver.h"
#include "applications/csa.h"
#include "runtime/cpu_topology.h"
#include <atomic>
#include <future>
#include <iostream>
#include <stdexcept>

namespace {
void check(bool value,const char* message){if(!value)throw std::runtime_error(message);}
class InspectionSession final : public EoSession {
public:
    InspectionSession():EoSession("HOST_ONLY_NO_DEVICE",true){}
    bool initialize()override{++initialized;return true;}
    void shutdown()override{}
    bool shared_device()const override{return true;}
    FpgaDriverResult configure(const ReconfigurationRequest&,const std::string&,uint64_t,const std::string&,const std::string&)override{
        ++loads;FpgaDriverResult result;result.success=true;return result;
    }
    FpgaDriverResult verify_residency(const ReconfigurationRequest&,const std::string&)override{
        ++inspections;FpgaDriverResult result;result.success=!fail;return result;
    }
    std::atomic<unsigned> initialized{0},loads{0},inspections{0};std::atomic<bool> fail{false};
};
}
int main(){try{
    const auto cores=available_cpu_cores();check(cores.size()>=3,"three available host cores");
    auto registry=std::make_shared<ExecutionRegistry>();
    check(register_csa_cpu_functions(*registry,0,cores[0])&&register_csa_cpu_resource(*registry,1,cores[1]),"CSA CPU registration");
    check(register_csa_fpga_functions(*registry,10,"shared",0,100)&&register_csa_fpga_functions(*registry,11,"shared",1,200)&&registry->freeze(),"both RP function profiles coexist");
    for(int function:{110,130,150}){
        bool found=false;for(const auto& capability:registry->capabilities())if(capability.function_id==function&&capability.resource_id==11&&capability.configuration_id==200)found=true;
        check(found&&bool(registry->implementation(function,NodeType::FPGA)),"all three M2 functions on RP1");
    }
    auto session=std::make_shared<InspectionSession>();EoMapping mapping;mapping.formal_shared_device=true;
    auto driver=std::make_shared<EoDeviceDriver>(session,registry,mapping,cores[2],std::vector<EoFirmwareBinding>{{11,1,110,200,"M2.bin",std::string(64,'a'),"M2",1}});
    std::atomic<unsigned> config_events{0};
    FpgaBackend backend(driver,{{11,1,110,200}},[&](FpgaEvent){++config_events;},FpgaBackendResourceMode::DYNAMIC_RECONFIGURABLE,registry);
    check(backend.initialize(),"backend initialization");
    std::promise<ReconfigurationResult> configured;auto first=configured.get_future();
    check(backend.configure({1,11,1,110,200,0},[&](ReconfigurationResult result){configured.set_value(result);})==ReconfigurationSubmitStatus::ACCEPTED,"CONFIG accepted");
    const auto configured_result=first.get();
    check(configured_result.status==ReconfigurationStatus::SUCCEEDED&&configured_result.driver_cpu_core==cores[2]&&session->loads==1,"one load and real CONFIG Worker identity");
    const auto before=config_events.load();std::atomic<unsigned> callbacks{0};
    std::promise<FpgaDriverResult> inspected;auto second=inspected.get_future();
    check(backend.verify_residency_async({2,11,1,110,200,0},[&](FpgaDriverResult result){++callbacks;inspected.set_value(result);}),"read-only Worker probe accepted");
    const auto result=second.get();
    check(result.success&&result.actual_cpu_core==cores[2]&&session->inspections==1&&session->loads==1,"probe uses existing device Worker, no additional load");
    check(backend.get_rp_state(11,1)->state==RpState::READY&&config_events==before,"probe is neither CONFIG nor node COMPLETE");
    check(!backend.verify_residency_async({3,11,1,110,201,0},[&](FpgaDriverResult){++callbacks;}),"mismatched identity rejected");
    check(!backend.verify_residency_async({2,11,1,110,200,0},[&](FpgaDriverResult){++callbacks;}),"duplicate probe rejected");
    session->fail=true;std::promise<FpgaDriverResult> failed;auto failure=failed.get_future();
    check(backend.verify_residency_async({4,11,1,110,200,0},[&](FpgaDriverResult value){++callbacks;failed.set_value(value);}),"failure probe accepted");
    check(!failure.get().success&&backend.get_rp_state(11,1)->state==RpState::ERROR,"uncertain residency invalidates RP");
    backend.shutdown();
    check(callbacks==2&&session->initialized==1&&!backend.verify_residency_async({5,11,1,110,200,0},[&](FpgaDriverResult){++callbacks;}),"callbacks unique and closed rejection");
    std::cout<<"CALIBRATION_BACKEND_PASS host controlled Session only; no physical hardware measured\n";return 0;
}catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}}
