#include "device/linux_fpga_manager_driver.h"
#include "device/fpga_session_guard.h"
#include <filesystem>
#include <atomic>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace {
void check(bool value,const char* message){if(!value)throw std::runtime_error(message);}
}
int main() {
    const auto root=std::filesystem::temp_directory_path()/("hc-fpga-preparation-"+std::to_string(getpid()));
    try {
        check(std::filesystem::create_directory(root),"exclusive test root");
        std::filesystem::create_directory(root/"manager");std::filesystem::create_directory(root/"firmware");
        std::ofstream(root/"manager/flags")<<"0\n";std::ofstream(root/"manager/firmware")<<"\n";
        std::ofstream(root/"manager/state")<<"operating\n";std::ofstream(root/"firmware/unit.bin")<<"NOT_A_BITSTREAM";
        LinuxFpgaManagerPaths paths{(root/"manager").string(),(root/"firmware").string(),-1,true};
        check(!ffttest_session_claim(),"fixture owns device before preparation");
        LinuxFpgaManagerDriver blocked({{10,0,1,1,"unit.bin"}},paths);
        const bool blocked_initialized=blocked.initialize();
        ffttest_session_release();
        check(!blocked_initialized,"one-time flags preparation must not bypass shared hardware ownership");
        std::string initial_flags;std::ifstream(root/"manager/flags")>>initial_flags;
        check(initial_flags=="0","busy preparation never writes flags");
        LinuxFpgaManagerDriver driver({{10,0,1,1,"unit.bin"}},paths);
        check(driver.initialize(),"one-time flags preparation");
        std::string flags;std::ifstream(root/"manager/flags")>>flags;check(flags=="1","flags initialized before accepting CONFIG");
        const auto sentinel=std::filesystem::file_time_type::clock::now()-std::chrono::hours(1);
        std::filesystem::last_write_time(root/"manager/flags",sentinel);
        auto callbacks=std::make_shared<std::atomic<unsigned>>(0);
        for(uint64_t identity:{1,2}) {
            auto done=std::make_shared<std::promise<FpgaDriverResult>>();auto result=done->get_future();
            ReconfigurationRequest request;request.configuration_request_id=identity;request.resource_id=10;request.rp_id=0;request.function_id=1;request.bitstream_id=1;
            check(driver.configure_async(request,[callbacks,done](FpgaDriverResult value){++*callbacks;done->set_value(std::move(value));}),"configuration accepted");
            check(result.wait_for(std::chrono::seconds(2))==std::future_status::ready&&result.get().success,"simulated sysfs operation completed");
            check(std::filesystem::last_write_time(root/"manager/flags")==sentinel,"CONFIG verifies but does not rewrite prepared flags");
        }
        std::ofstream(root/"manager/flags")<<"0\n";
        auto done=std::make_shared<std::promise<FpgaDriverResult>>();auto result=done->get_future();
        ReconfigurationRequest request;request.configuration_request_id=3;request.resource_id=10;request.rp_id=0;request.function_id=1;request.bitstream_id=1;
        check(driver.configure_async(request,[callbacks,done](FpgaDriverResult value){++*callbacks;done->set_value(std::move(value));}),"changed-flag request accepted for asynchronous error reporting");
        check(result.wait_for(std::chrono::seconds(2))==std::future_status::ready,"changed flag callback");
        const auto failed=result.get();
        check(!failed.success&&failed.error_code==static_cast<int>(LinuxFpgaManagerErrorCode::FLAGS_STATE_CHANGED),"reset/lost flags fails closed; no unconditional repair during CONFIG");
        driver.shutdown();check(callbacks->load()==3,"one callback per accepted request and none after shutdown");
        std::filesystem::remove_all(root);
        std::cout<<"FPGA_PREPARATION_PASS regular-file simulation only; no real kernel/FPGA proof\n";return 0;
    }catch(const std::exception& error){std::filesystem::remove_all(root);std::cerr<<error.what()<<'\n';return 1;}
}
