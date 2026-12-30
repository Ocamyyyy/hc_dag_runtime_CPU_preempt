#include "device/fpga_session_guard.h"
#include "device/linux_fpga_manager_driver.h"
#include "fpga_backend.h"
#include <atomic>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace {
void check(bool value,const char* message) { if(!value)throw std::runtime_error(message); }

void output_timeout_case() {
    check(!hc_experimental_eo_session_claim()&&!hc_experimental_eo_session_ready(),"experimental session ready");
    check(!hc_experimental_eo_operation_begin(1)&&!hc_experimental_eo_npu_window_begin(),"NPU API window open");
    int context=0;
    check(!hc_fpga_configuration_claim(1,&context)&&context==3,"configuration retained during NPU API window");
    check(hc_experimental_eo_output_begin(1000)!=0,"output wait has a monotonic timeout");
    check(ffttest_session_is_quarantined(),"timeout latches shared failure, never auto-recovers");
    check(hc_fpga_configuration_claim(1,nullptr)!=0,"no new configuration after timeout");
    hc_fpga_configuration_release();
    hc_experimental_eo_operation_end();
    ffttest_session_release();
    check(ffttest_session_claim()!=0,"release does not clear quarantine");
}

void coordination_case() {
    check(!ffttest_session_claim(),"legacy device owner");
    check(!hc_experimental_eo_npu_window_begin()&&!hc_experimental_eo_output_begin(1000),"default resident-only hooks remain no-ops");
    check(hc_fpga_configuration_claim(1,nullptr)!=0,"experimental mode never bypasses legacy FFT/DMA owner");
    ffttest_session_release();
    check(!hc_fpga_only_session_claim()&&!hc_experimental_eo_session_ready(),"FPGA-only owner without real NPU context");
    int fpga_context=-1;
    check(!hc_fpga_configuration_claim(0,&fpga_context)&&fpga_context==0,"FPGA-only DPR does not need NPU authorization");
    hc_fpga_configuration_release();
    check(!hc_experimental_eo_operation_begin(0),"actual FPGA operation owned");
    check(hc_fpga_configuration_claim(0,nullptr)!=0,"timer does not remove physical FPGA/DMA conflict protection");
    hc_experimental_eo_operation_end();ffttest_session_release();
    check(!hc_experimental_eo_session_claim(),"experimental EO owner");
    check(hc_fpga_configuration_claim(1,nullptr)!=0,"initialization remains exclusive");
    check(!hc_experimental_eo_session_ready(),"initialization complete");
    check(hc_fpga_configuration_claim(0,nullptr)!=0,"default gate preserved for resident session");
    check(!hc_experimental_eo_operation_begin(HC_EO_CPU_COMPUTATION),"actual CPU-only transaction class");
    check(!hc_fpga_configuration_claim(1,nullptr),"CPU-only work does not prohibit DPR");
    hc_fpga_configuration_release();
    hc_experimental_eo_operation_end();
    check(!hc_experimental_eo_operation_begin(0),"CPU/device preparation transaction");
    check(hc_fpga_configuration_claim(1,nullptr)!=0,"FPGA/DMA/preparation not mistaken for NPU computation");
    hc_experimental_eo_operation_end();
    check(!hc_experimental_eo_operation_begin(1)&&!hc_experimental_eo_npu_window_begin(),"NPU window");
    int context=0;
    check(!hc_fpga_configuration_claim(1,&context)&&context==3,"explicit configuration admitted during NPU API window");
    check(hc_fpga_configuration_claim(1,nullptr)!=0,"one shared configuration port");
    auto output=std::async(std::launch::async,[]{return hc_experimental_eo_output_begin(2000000);});
    check(output.wait_for(std::chrono::milliseconds(5))==std::future_status::timeout,"output CDMA waits for accepted configuration");
    hc_fpga_configuration_release();
    check(output.get()==0,"output phase resumes after configuration drains");
    check(hc_fpga_configuration_claim(1,nullptr)!=0,"output CDMA phase is exclusive");
    hc_experimental_eo_operation_end();
    check(!hc_fpga_configuration_claim(1,&context)&&context==1,"idle resident session permits explicit configuration");
    ffttest_session_release();
    check(ffttest_session_claim()!=0,"configuration remains owned when session owner exits");
    hc_fpga_configuration_release();
    check(!ffttest_session_claim(),"fully released control resources available");
    ffttest_session_release();
}

void driver_case(const std::filesystem::path& root) {
    std::filesystem::create_directory(root/"manager");
    std::filesystem::create_directory(root/"firmware");
    std::ofstream(root/"manager/flags")<<"1\n";
    std::ofstream(root/"manager/firmware")<<"\n";
    std::ofstream(root/"manager/state")<<"operating\n";
    std::ofstream(root/"firmware/unit.bin")<<"NOT_A_BITSTREAM";
    LinuxFpgaManagerPaths paths{(root/"manager").string(),(root/"firmware").string()};
    const std::vector<FpgaFirmwareMapping> mappings{{10,0,1,1,"unit.bin"}};
    paths.experimental_npu_dpr=true;
    { LinuxFpgaManagerDriver invalid(mappings,paths);check(!invalid.initialize(),"missing second explicit acknowledgment rejected"); }
    paths.experimental_npu_dpr=false;
    LinuxFpgaManagerDriver conservative(mappings,paths);
    check(conservative.initialize(),"default driver init");
    paths.experimental_npu_dpr=paths.acknowledge_unverified_dpr=true;
    auto driver=std::make_shared<LinuxFpgaManagerDriver>(mappings,paths);
    FpgaBackend backend(driver,{{10,0,1,1}});
    check(backend.initialize(),"experimental backend init");
    check(!hc_experimental_eo_session_claim()&&!hc_experimental_eo_session_ready(),"retained NPU-session protocol fixture");
    ReconfigurationRequest request{1,10,0,1,1,0};
    std::atomic<unsigned> rejected_callbacks{0};
    check(!conservative.configure_async(request,[&](FpgaDriverResult){++rejected_callbacks;}),"default driver still rejects resident NPU session");
    auto callbacks=std::make_shared<std::atomic<unsigned>>(0);
    const auto submit=[&](uint64_t identity) {
        request.configuration_request_id=identity;
        auto promise=std::make_shared<std::promise<ReconfigurationResult>>();auto result=promise->get_future();
        check(backend.configure(request,[promise,callbacks](ReconfigurationResult completion){++*callbacks;promise->set_value(std::move(completion));})==ReconfigurationSubmitStatus::ACCEPTED,
              "explicit request accepted through existing FpgaBackend");
        check(result.wait_for(std::chrono::seconds(2))==std::future_status::ready,"asynchronous configuration completed");
        return result.get();
    };
    auto first=submit(2);
    check(first.status==ReconfigurationStatus::SUCCEEDED&&first.experimental_npu_dpr&&first.npu_session_at_submit&&!first.npu_call_active_at_submit,
          "resident idle CONFIG succeeds, experiment provenance reaches ReconfigurationResult");
    check(hc_fpga_configuration_generation()==1,"confirmed configuration invalidates prior resident-only assumptions");
    check(!hc_experimental_eo_operation_begin(1)&&!hc_experimental_eo_npu_window_begin(),"NPU API window active");
    check(!hc_experimental_eo_fft_begin()&&hc_experimental_eo_fft_begin()!=0,"one FFT lease within NPU compute activity");
    int context=0;check(hc_fpga_configuration_claim(1,&context)!=0,"FFT lease excludes CONFIG and shared arena access");
    hc_experimental_eo_fft_end();
    auto second=submit(3);
    check(second.status==ReconfigurationStatus::SUCCEEDED&&second.npu_call_active_at_submit,"CONFIG admitted during modeled NPU API call, not proof of physical overlap");
    check(hc_fpga_configuration_generation()==2,"each successful CONFIG advances identity generation once");
    check(!hc_experimental_eo_output_begin(1000000),"output ownership restored after CONFIG");
    hc_experimental_eo_operation_end();
    check(backend.get_rp_state(10,0)->state==RpState::READY,"successful CONFIG updates only RP state");
    auto invalid=request;invalid.configuration_request_id=4;invalid.bitstream_id=2;
    check(backend.configure(invalid,[&](ReconfigurationResult){++rejected_callbacks;})==ReconfigurationSubmitStatus::UNSUPPORTED_MAPPING,
          "experimental authorization does not bypass RP/RM whitelist");
    std::ofstream(root/"manager/state")<<"write error\n";
    check(!hc_experimental_eo_operation_begin(1)&&!hc_experimental_eo_npu_window_begin(),"failure during modeled NPU API call");
    auto failed=submit(5);
    check(failed.status==ReconfigurationStatus::FAILED&&failed.error_code==static_cast<int>(LinuxFpgaManagerErrorCode::STATE_NOT_OPERATING),"real file state error remains failure");
    check(ffttest_session_is_quarantined()&&backend.get_rp_state(10,0)->state==RpState::ERROR,"failure quarantines session and invalidates RP");
    check(hc_experimental_eo_output_begin(1000000)!=0,"failed concurrent CONFIG cannot release a successful output transfer");
    check(hc_fpga_configuration_generation()==2,"failed CONFIG never certifies another configuration generation");
    hc_experimental_eo_operation_end();
    request.configuration_request_id=6;
    check(!driver->configure_async(request,[&](FpgaDriverResult){++rejected_callbacks;}),"no blind resubmission after failure");
    backend.shutdown();conservative.shutdown();
    check(callbacks->load()==3&&rejected_callbacks.load()==0,"accepted exactly once, rejected never, shutdown drains callbacks");
    ffttest_session_release();
    check(ffttest_session_claim()!=0,"no automatic recovery after releasing session metadata");
}
}

int main(int argc,char** argv) {
    char pattern[]="/tmp/hc-experimental-dpr-XXXXXX";
    std::filesystem::path root;
    try {
        if(argc==2&&std::string(argv[1])=="--timeout")output_timeout_case();
        else {
            check(argc==1,"unknown test arguments");
            coordination_case();
            const auto directory=mkdtemp(pattern);check(directory!=nullptr,"private regular-file fixture");root=directory;
            driver_case(root);
            std::filesystem::remove_all(root);
        }
        std::cout<<"EXPERIMENTAL_DPR_PASS software ownership/regular-files only; no actual NPU, DPR, physical overlap or numerical acceptance\n";
        return 0;
    }catch(const std::exception& error){if(!root.empty())std::filesystem::remove_all(root);std::cerr<<error.what()<<'\n';return 1;}
}
