#include "device/device_handoff.h"
#include "backend/backend.h"
#include <future>
#include <iostream>
#include <stdexcept>

void check(bool valid,const char* message){if(!valid)throw std::runtime_error(message);}
int main(){
    try{
        for(const auto source:{RpHandoffRole::FRAME_SOURCE,RpHandoffRole::PARKABLE_SOURCE}){
            check(rp_handoff_compatible(source,RpHandoffRole::INDEPENDENT_WRITER),"supported source/Writer pair");
            check(rp_handoff_compatible(RpHandoffRole::INDEPENDENT_WRITER,source),"bidirectional admission");
            check(!rp_handoff_compatible(source,source)&&!rp_handoff_compatible(source,RpHandoffRole::NONE),"shared RX sources and unqualified combinations remain exclusive");
        }
        DeviceHandoff handoff;std::mutex session;std::unique_lock<std::mutex> fft(session);
        std::promise<void> requested,frame_started,closing;
        auto frame=frame_started.get_future();
        auto npu=std::async(std::launch::async,[&]{
            DeviceHandoff::NpuTurn turn(handoff,true);requested.set_value();
            std::unique_lock<std::mutex> lock(session);turn.acquired();
            handoff.open_compute();lock.unlock();frame.wait();
            handoff.request_close();closing.set_value();lock.lock();handoff.closed_compute();
        });
        requested.get_future().wait();check(handoff.should_yield(false),"NPU pending during an ordinary FFT Batch");
        handoff.yield_to_npu(fft);check(handoff.is_open()&&fft.owns_lock(),"FFT resumes only in published NPU compute window");
        frame_started.set_value();closing.get_future().wait();
        check(handoff.should_yield(true),"output waits for admitted frame boundary");
        handoff.yield_to_npu(fft);check(!handoff.is_open(),"output turn completed before ordinary FFT resume");
        check(npu.wait_for(std::chrono::seconds(2))==std::future_status::ready,"NPU thread settled");npu.get();
        {DeviceHandoff::NpuTurn cancelled(handoff,true);check(handoff.should_yield(false),"pending turn visible");}
        check(!handoff.should_yield(false),"abandoned pending turn cannot strand an accepted FFT");
        std::cout<<"DEVICE_HANDOFF_PASS host mutex protocol only; no hardware overlap claim\n";return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
