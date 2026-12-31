#include "device/eo_device_driver.h"
#include "runtime/cpu_topology.h"
#include "device/fpga_session_guard.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <sched.h>

namespace {
thread_local const void* current_eo_driver = nullptr;
int64_t clock_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

class EoDeviceDriver::Impl {
public:
    struct Work {
        ExecutionRequest request;
        CompletionCallback callback;
        std::optional<EoFirmwareBinding> firmware;
        ReconfigurationRequest configuration;
        int partition{-1};
        int64_t enqueued{0};
        bool inspection{false};
    };
    struct Lane {
        std::thread worker;
        std::deque<Work> pending;
        DeviceWorkerStatistics statistics;
        bool startup{false};
    };
    Impl(std::shared_ptr<EoSession> owner, std::shared_ptr<const ExecutionRegistry> functions,
         EoMapping fixed, int core, std::vector<EoFirmwareBinding> bindings)
        : session(std::move(owner)), registry(std::move(functions)), mapping(std::move(fixed)),
          device_core(core), firmware(std::move(bindings)) {
        const std::array<std::string,4> names{{"CONFIG","RP0","RP1","NPU"}};
        for (size_t index=0;index<lanes.size();++index) {
            if(mapping.npu_timing&&index==3){lanes[index].statistics.name="NPU_SDK_DISABLED";continue;}
            lanes[index].statistics.name=names[index];
            lanes[index].statistics.target_core=core;
        }
    }
    bool initialize() {
        std::unique_lock<std::mutex> lifecycle(join_mutex);
        std::unique_lock<std::mutex> lock(mutex);
        if (initialized) return true;
        if (closing || !session || !registry || (mapping.formal_shared_device && (!session->shared_device() || firmware.empty()))) return false;
        soft_supported=session->supports_soft_model();
        for (size_t index=0;index<lanes.size();++index) {
            if(mapping.npu_timing&&index==3)continue;
            try { lanes[index].worker=std::thread([this,index] { loop(index); }); }
            catch (...) { closing=true;break; }
            condition.wait(lock,[&] { return lanes[index].startup; });
            if (lanes[index].statistics.affinity_error || (index==0 && !session_ready)) { closing=true;break; }
        }
        initialized=!closing;
        lock.unlock();condition.notify_all();
        if (!initialized) {
            for (auto& lane:lanes) if (lane.worker.joinable()) lane.worker.join();
            session->shutdown();
            shutdown_complete=true;
        }
        return initialized;
    }
    bool execute_async(ExecutionRequest request,CompletionCallback callback) {
        const bool npu=request.target.node_type==NodeType::NPU;
        if(npu&&mapping.npu_timing)return false;
        const int partition=request.target.rp_id;
        if (!npu && (request.target.node_type!=NodeType::FPGA || partition<0 || partition>1)) return false;
        std::lock_guard<std::mutex> lock(mutex);
        const auto implementation=registry?registry->implementation(request.target.function_id,request.target.node_type):std::nullopt;
        if(mapping.rp_phase_handoff){
            if(npu&&(rp_owned[0]||rp_owned[1]))return false;
            if(!npu&&npu_owned)return false;
            const auto role=implementation?implementation->rp_handoff_role:RpHandoffRole::NONE;
            for(unsigned rp=0;rp<2;++rp)if(rp_owned[rp]&&(rp==static_cast<unsigned>(partition)||
                !rp_handoff_compatible(role,rp_roles[rp])))return false;
        }
        if(mapping.fft_npu_window&&npu&&((rp_owned[0]&&!rp_compute_eligible[0])||(rp_owned[1]&&!rp_compute_eligible[1])))return false;
        if(mapping.fft_npu_window&&npu_owned&&!npu&&(!implementation||!implementation->independent_npu_compute))return false;
        auto& lane=lanes[npu?3:static_cast<size_t>(partition+1)];
        if (!initialized || closing || !callback || identities.count(request.request_id) || identities.size()>=65536 ||
            lane.pending.size()>=8 || (npu?npu_owned:rp_owned[partition]) || registry->validate(request)!=SubmitStatus::ACCEPTED) return false;
        if (npu && (request.target.resource_id!=mapping.npu_resource || partition!=-1 || request.target.configuration_id!=-1 ||
            (request.target.function_id!=330 && request.target.function_id!=322 &&
             !(request.target.function_id==420 && soft_supported)))) return false;
        if (!npu && !mapping.formal_shared_device && !resident(request.target)) return false;
        Work work;work.request=std::move(request);work.callback=std::move(callback);work.partition=npu?-1:partition;
        work.enqueued=clock_us();identities.insert(work.request.request_id);
        if (npu) npu_owned=true;else {rp_owned[partition]=true;rp_compute_eligible[partition]=implementation&&implementation->independent_npu_compute;
            rp_roles[partition]=implementation?implementation->rp_handoff_role:RpHandoffRole::NONE;}
        lane.pending.push_back(std::move(work));++lane.statistics.accepted;
        lane.statistics.peak_pending=std::max<uint64_t>(lane.statistics.peak_pending,lane.pending.size());
        condition.notify_all();return true;
    }
    bool configure_async(ReconfigurationRequest request,CompletionCallback callback,bool inspection=false) {
        std::lock_guard<std::mutex> lock(mutex);
        const auto implementation=registry?registry->implementation(request.function_id,NodeType::FPGA):std::nullopt;
        if(mapping.rp_phase_handoff&&(rp_owned[0]||rp_owned[1]||npu_owned))return false;
        if(mapping.fft_npu_window&&(rp_owned[0]||rp_owned[1]||(npu_owned&&(!inspection||
            !implementation||!implementation->independent_npu_compute))))return false;
        if (!mapping.formal_shared_device || !initialized || closing || !callback || !request.configuration_request_id ||
            request.rp_id<0 || request.rp_id>1 || rp_owned[request.rp_id] || lanes[0].pending.size()>=8 ||
            configuration_identities.size()>=65536 || configuration_identities.count(request.configuration_request_id)) return false;
        const auto binding=std::find_if(firmware.begin(),firmware.end(),[&](const auto& entry) {
            return entry.resource_id==request.resource_id && entry.rp_id==request.rp_id &&
                entry.function_id==request.function_id && entry.configuration_id==request.bitstream_id;
        });
        if (binding==firmware.end()) return false;
        Work work;work.callback=std::move(callback);work.configuration=request;work.firmware=*binding;
        work.partition=request.rp_id;work.enqueued=clock_us();
        work.inspection=inspection;
        configuration_identities.insert(request.configuration_request_id);rp_owned[request.rp_id]=true;rp_roles[request.rp_id]=RpHandoffRole::NONE;
        auto& lane=lanes[0];lane.pending.push_back(std::move(work));++lane.statistics.accepted;
        lane.statistics.peak_pending=std::max<uint64_t>(lane.statistics.peak_pending,lane.pending.size());
        condition.notify_all();return true;
    }
    bool resident(const ExecutionTarget& target) const {
        for (const auto& entry:eo_resident_compatibility(mapping))
            if (target.node_type==NodeType::FPGA && target.resource_id==entry.resource_id &&
                target.rp_id==entry.rp_id && target.function_id==entry.function_id && target.configuration_id==entry.bitstream_id)
                return session->fpga_residency_known();
        return false;
    }
    void loop(size_t index) {
        current_eo_driver=this;
        const auto binding=bind_current_thread(device_core);
        bool ready=!binding.error && sched_getcpu()==device_core;
        if (index==0 && ready) { try { ready=session->initialize(); } catch (...) { ready=false; } }
        {
            std::lock_guard<std::mutex> lock(mutex);
            lanes[index].statistics.actual_core=sched_getcpu();
            lanes[index].statistics.affinity_error=binding.error?binding.error:ready?0:-1;
            if (index==0) session_ready=ready;
            lanes[index].startup=true;
        }
        condition.notify_all();
        if (!ready) std::cerr<<"[DeviceWorker] startup failed lane="<<index<<" target_core="<<device_core
                            <<" actual_core="<<sched_getcpu()<<" affinity_error="<<binding.error<<'\n';
        while (ready) {
            std::optional<Work> work;
            {
                std::unique_lock<std::mutex> lock(mutex);
                condition.wait(lock,[&] { return closing || !lanes[index].pending.empty(); });
                if (lanes[index].pending.empty() && closing) break;
                work=std::move(lanes[index].pending.front());lanes[index].pending.pop_front();
            }
            FpgaDriverResult completion;
            const auto worker_start=clock_us();completion.start_time_us=worker_start;
            try {
                if (work->firmware) {
                    const auto& entry=*work->firmware;
                    completion=work->inspection?session->verify_residency(work->configuration,entry.rm):
                        session->configure(work->configuration,entry.basename,entry.bytes,entry.sha256,entry.rm);
                } else if (work->request.deadline_monotonic_us && worker_start>=work->request.deadline_monotonic_us) {
                    completion.error_code=static_cast<int>(ExecutionError::DEADLINE_EXPIRED);
                    completion.error_message="device deadline expired in queue";
                } else {
                    const auto result=session->execute(work->request);
                    completion.success=result.status==ExecutionStatus::SUCCEEDED;
                    completion.completed_frames=result.completed_frames;completion.buffers_quarantined=result.buffers_quarantined;
                    completion.error_code=result.error_code;completion.error_message=result.error_message;completion.timing=result.timing;
                    if (result.timing.api_start_us) completion.start_time_us=result.timing.api_start_us;
                }
            } catch (const std::exception& error) {
                ffttest_session_quarantine();completion.error_message=error.what();
                completion.error_code=static_cast<int>(ExecutionError::OPERATOR_FAILED);completion.buffers_quarantined=true;
            } catch (...) {
                ffttest_session_quarantine();completion.error_message="unexpected device operation exception";
                completion.error_code=static_cast<int>(ExecutionError::OPERATOR_FAILED);completion.buffers_quarantined=true;
            }
            completion.end_time_us=clock_us();completion.actual_cpu_core=sched_getcpu();
            completion.timing.enqueued_us=work->enqueued;completion.timing.worker_start_us=worker_start;
            if (!completion.timing.api_start_us) completion.timing.api_start_us=completion.start_time_us;
            completion.timing.api_end_us=completion.end_time_us;
            if (completion.actual_cpu_core!=device_core) {
                completion.success=false;completion.error_code=static_cast<int>(ExecutionError::AFFINITY_FAILED);
                completion.error_message="device Worker affinity changed";completion.buffers_quarantined=true;ffttest_session_quarantine();
            }
            if (completion.success && !work->firmware && work->request.deadline_monotonic_us && completion.end_time_us>work->request.deadline_monotonic_us) {
                completion.success=false;completion.error_code=static_cast<int>(ExecutionError::DEADLINE_EXPIRED);
                completion.error_message="device deadline exceeded after bounded API completion";
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (work->partition<0) npu_owned=false;else {rp_owned[work->partition]=false;rp_compute_eligible[work->partition]=false;}
                ++lanes[index].statistics.completed;
            }
            completion.timing.callback_emit_us=clock_us();
            try { work->callback(std::move(completion)); } catch (...) {}
        }
        current_eo_driver=nullptr;
    }
    void shutdown() {
        if (current_eo_driver==this) throw std::logic_error("device shutdown cannot join its callback thread");
        std::lock_guard<std::mutex> lifecycle(join_mutex);
        if (shutdown_complete) return;
        {std::lock_guard<std::mutex> lock(mutex);closing=true;initialized=false;}
        condition.notify_all();
        for (auto& lane:lanes) if (lane.worker.joinable()) lane.worker.join();
        if (session) session->shutdown();
        shutdown_complete=true;
    }
    std::vector<DeviceWorkerStatistics> statistics() const {
        std::lock_guard<std::mutex> lock(mutex);std::vector<DeviceWorkerStatistics> result;
        for (const auto& lane:lanes) result.push_back(lane.statistics);
        return result;
    }
    std::shared_ptr<EoSession> session;
    std::shared_ptr<const ExecutionRegistry> registry;
    EoMapping mapping;int device_core;
    std::vector<EoFirmwareBinding> firmware;
    mutable std::mutex mutex;
    std::mutex join_mutex;std::condition_variable condition;
    std::array<Lane,4> lanes;
    std::array<bool,2> rp_owned{{false,false}};
    std::array<RpHandoffRole,2> rp_roles{{RpHandoffRole::NONE,RpHandoffRole::NONE}};
    std::array<bool,2> rp_compute_eligible{{false,false}};
    std::set<uint64_t> identities,configuration_identities;
    bool initialized{false},session_ready{false},closing{false},npu_owned{false},soft_supported{false},shutdown_complete{false};
};

EoDeviceDriver::EoDeviceDriver(std::shared_ptr<EoSession> session,std::shared_ptr<const ExecutionRegistry> registry,
    EoMapping mapping,int core,std::vector<EoFirmwareBinding> firmware)
    : impl_(std::make_unique<Impl>(std::move(session),std::move(registry),std::move(mapping),core,std::move(firmware))) {}
EoDeviceDriver::~EoDeviceDriver() { shutdown(); }
bool EoDeviceDriver::initialize() { return impl_->initialize(); }
bool EoDeviceDriver::configure_async(ReconfigurationRequest request,CompletionCallback callback) { return impl_->configure_async(std::move(request),std::move(callback)); }
bool EoDeviceDriver::execute_async(ExecutionRequest request,CompletionCallback callback) { return impl_->execute_async(std::move(request),std::move(callback)); }
bool EoDeviceDriver::verify_residency_async(ReconfigurationRequest request,CompletionCallback callback) { return impl_->configure_async(std::move(request),std::move(callback),true); }
bool EoDeviceDriver::resident_configuration(const ExecutionTarget& target) const { return impl_->resident(target); }
bool EoDeviceDriver::is_callback_thread() const { return current_eo_driver==impl_.get(); }
void EoDeviceDriver::shutdown() { impl_->shutdown(); }
std::vector<DeviceWorkerStatistics> EoDeviceDriver::statistics() const { return impl_->statistics(); }
