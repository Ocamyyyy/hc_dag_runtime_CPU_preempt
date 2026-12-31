#include "applications/eo.h"
#include "runtime/runtime_diagnostics.h"
#include "device/device_handoff.h"
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <iostream>
#include <cmath>
#include <chrono>
#include <atomic>
#include <set>
#include <sched.h>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <unistd.h>
#include <linux/memfd.h>
#include <sys/syscall.h>
#include "icraft-xir/utils/json.hpp"
extern "C" int sha256_fd(int,char[65]);
#include "runtime/cpu_worker.h"
extern "C" {
#include "csa_fpga_backend.h"
}
#ifdef _GNU_SOURCE
#undef _GNU_SOURCE
#endif
extern "C" {
#include "b1.h"
int soft_b1_decode(const int8_t* const[3], B1Detection*, size_t, size_t*, float);
int soft_b1_nms_oracle(const B1Box*, size_t, unsigned, int, uint32_t*);
int soft_b1_nms_encode(const B1Box*,size_t,unsigned,int,uint32_t,unsigned char*,size_t);
int soft_imagemake_quantize(int, unsigned, unsigned);
}
#ifdef HC_HAS_EO_SDK
#include "api.h"
#include "shared_device.h"
#include "nms.h"
#include "dual_rp_handoff.h"
#include "device/fpga_session_guard.h"
extern "C" void eo_device_timing(uint64_t*,uint64_t*);
#include <opencv2/imgcodecs.hpp>
#endif

bool eo_invocation_extent_valid(const ExecutionRequest& request, bool shared_device) {
    const auto payload = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
    if (!payload) return false;
    if (shared_device && request.target.node_type == NodeType::FPGA && payload->contract_version == "csa-typed-dag-v1")
        return payload->begin < payload->end;
    return payload->begin == 0 && payload->end == 1;
}

std::vector<std::string> eo_cpu_mapping_errors(const TaskTemplate& task){
    std::vector<const NodeTemplate*> shared;
    std::vector<std::string> errors;
    for(const auto& node:task.nodes)if(node.node_type==NodeType::CPU&&
        (node.function_id==300||node.function_id==310||node.function_id==321||node.function_id==340||node.function_id==350)){
        shared.push_back(&node);
        if(node.assigned_cpu_core<0)errors.push_back(node.node_id+": Hard EO CPU node requires an explicit physical core");
    }
    const auto ordered=[&](const std::string& from,const std::string& to){
        std::vector<std::string> pending{from};std::set<std::string> visited;
        while(!pending.empty()){
            const auto current=pending.back();pending.pop_back();
            if(!visited.insert(current).second)continue;
            for(const auto& edge:task.edges)if(edge.first==current){if(edge.second==to)return true;pending.push_back(edge.second);}
        }
        return false;
    };
    for(size_t first=0;first<shared.size();first++)for(size_t second=first+1;second<shared.size();second++){
        const auto& left=*shared[first];const auto& right=*shared[second];
        if(left.assigned_cpu_core!=right.assigned_cpu_core&&!ordered(left.node_id,right.node_id)&&!ordered(right.node_id,left.node_id))
            errors.push_back(left.node_id+" / "+right.node_id+": unordered cross-core access to one private Hard EO DagRuntime is unsupported");
    }
    return errors;
}

bool eo_probe_dma_busy_progress(const EoFftNpuProbeResult& result) {
    const auto field=[](const auto& values,const char* name){const auto found=values.find(name);return found==values.end()?uint64_t{0}:found->second;};
    if(!result.frames.empty()){
        if(result.requested_frames!=result.completed_frames||result.frames.size()!=result.completed_frames)return false;
        uint64_t previous_complete=0;
        for(const auto& frame:result.frames){
            if(field(frame,"completed")!=1||!field(frame,"mm2s_begin_ns")||
               field(frame,"mm2s_end_ns")<field(frame,"mm2s_begin_ns")||
               field(frame,"dma_complete_ns")<=field(frame,"mm2s_end_ns")||
               field(frame,"mm2s_begin_ns")<previous_complete)return false;
            previous_complete=field(frame,"dma_complete_ns");
        }
        for(const auto& sample:result.busy_samples){
            if(!sample.count("frame_index")||field(sample,"frame_index")>=result.frames.size())return false;
            const auto& frame=result.frames[field(sample,"frame_index")];
            if(field(sample,"dma_before_ns")<field(frame,"mm2s_end_ns")||
               field(sample,"dma_after_ns")>field(frame,"dma_complete_ns"))return false;
        }
    }
    const auto& timeline=result.timeline;
    constexpr uint64_t s2mm_busy_exclusion_mask=0x4770u|8u|0x1003u;
    if(!result.success||!result.triggered||!result.current_instance_verified||!result.dma_busy_progress_verified||
       !field(timeline,"job_epoch")||!field(timeline,"clear_epoch")||field(timeline,"zero_verified")!=1||
       field(timeline,"zero_layers")||field(timeline,"prepared_before_run")!=1||
       !field(timeline,"descriptor_prepare_end_ns")||field(timeline,"descriptor_prepare_end_ns")>=result.npu_run_ns||
       field(timeline,"run_store_begin_ns")!=result.npu_run_ns||
       field(timeline,"run_store_end_ns")<result.npu_run_ns||
       field(timeline,"callback_enter_ns")<field(timeline,"run_store_end_ns")||
       field(timeline,"callback_acquired_ns")<field(timeline,"callback_enter_ns")||
       field(timeline,"first_layer_read_begin_ns")<field(timeline,"callback_acquired_ns")||
       field(timeline,"first_layer_read_end_ns")<field(timeline,"first_layer_read_begin_ns")||
       field(timeline,"first_layer_read_end_ns")>result.layer_before_ns||
       !field(timeline,"fill_begin_ns")||field(timeline,"fill_end_ns")<field(timeline,"fill_begin_ns")||
       field(timeline,"cache_device_begin_ns")<field(timeline,"fill_end_ns")||
       field(timeline,"cache_device_end_ns")<field(timeline,"cache_device_begin_ns")||
       field(timeline,"dma_prepare_begin_ns")<field(timeline,"cache_device_end_ns")||
       field(timeline,"dma_prepare_end_ns")<field(timeline,"dma_prepare_begin_ns")||
       field(timeline,"descriptor_prepare_end_ns")<field(timeline,"dma_prepare_end_ns")||
       field(timeline,"mm2s_end_ns")<result.mm2s_begin_ns||field(timeline,"mm2s_end_ns")>=result.dma_complete_ns||
       !(result.npu_run_ns<result.layer_before_ns&&result.layer_before_ns<=result.mm2s_begin_ns&&
         result.mm2s_begin_ns<result.dma_complete_ns&&result.dma_complete_ns<=result.layer_after_ns&&
         result.npu_complete_ns>result.npu_run_ns&&result.layers_before>0&&
         result.layers_after>result.layers_before&&result.layers_after<=result.expected_layers))return false;
    bool previous_valid=false;uint64_t previous_layers=0,previous_end=0;
    for(const auto& sample:result.busy_samples){
        const auto before=field(sample,"dma_before_ns"),after=field(sample,"dma_after_ns");
        const auto read_begin=field(sample,"npu_begin_ns"),read_end=field(sample,"npu_end_ns");
        const auto layers=field(sample,"layers");
        if(!sample.count("dma_before_ns")||!sample.count("dma_after_ns")||!sample.count("npu_begin_ns")||
           !sample.count("npu_end_ns")||!sample.count("layers")||!sample.count("status_before")||!sample.count("status_after")||
           ((field(sample,"status_before")|field(sample,"status_after"))&s2mm_busy_exclusion_mask)||
           before<field(timeline,"mm2s_end_ns")||before<result.mm2s_begin_ns||
           !(before<=read_begin&&read_begin<=read_end&&read_end<=after&&after<=result.dma_complete_ns&&after<=result.npu_complete_ns)||
           layers<result.layers_before||layers>result.layers_after||layers>=result.expected_layers)continue;
        if(previous_valid&&(previous_end>before||previous_layers>layers))return false;
        if(previous_valid&&previous_end<=before&&previous_layers<layers)return true;
        previous_valid=true;previous_layers=layers;previous_end=after;
    }
    return false;
}

namespace {
int64_t execution_clock_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
constexpr const char* contract = "dagtest-eo-v2";
constexpr const char* rgb = "eo.rgb.u8.half";
constexpr const char* c4 = "eo.c4.i8.half";
constexpr const char* token = "eo.resident.input.token";
constexpr const char* detections = "eo.detections.abi1";
const std::array<const char*, 3> heads{{"eo.head.c32.80", "eo.head.c32.40", "eo.head.c32.20"}};
constexpr std::array<uint64_t, 3> head_bytes{{204800, 51200, 12800}};
ExecutionResult failure(const std::string& message, bool quarantine = false) {
    ExecutionResult result;
    result.error_code = static_cast<int>(ExecutionError::OPERATOR_FAILED);
    result.error_message = message;
    result.buffers_quarantined = quarantine;
    return result;
}
#ifdef HC_HAS_EO_SDK
struct EoCpuContext final : ApplicationExecutionContext {
    DagRuntime* runtime{nullptr};
    std::array<DagTicket,2> tickets{};
    std::atomic<bool> executing{false};
    ~EoCpuContext() override{if(runtime)dag_destroy(runtime);}
};
ExecutionResult execute_private_cpu(const ExecutionRequest& request){
    const auto payload=std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
    const auto context=payload?std::dynamic_pointer_cast<EoCpuContext>(payload->application_context):nullptr;
    if(!context||!context->runtime)return failure("private EO CPU Job context required");
    if(request.target.cpu_core<0||sched_getcpu()!=request.target.cpu_core)return failure("Hard EO CPU node affinity differs from its fixed mapping");
    if(context->executing.exchange(true,std::memory_order_acquire))return failure("concurrent access to one private Hard EO CPU context is not supported");
    struct ContextRelease {
        std::atomic<bool>& executing;
        ~ContextRelease(){executing.store(false,std::memory_order_release);}
    } release{context->executing};
    const auto checked=[&](int status){if(status)throw std::runtime_error(dag_error(context->runtime));};
    const auto read=[&](unsigned index){const auto& view=payload->inputs.at(index);std::vector<uint8_t> bytes(view.length);
        if(!view.storage->read(view.offset,bytes.data(),bytes.size()))throw std::runtime_error("EO CPU input read");return bytes;};
    const auto write=[&](unsigned index,const void* data,size_t bytes){const auto& view=payload->outputs.at(index);
        if(view.length!=bytes||!view.storage->write(view.offset,data,bytes))throw std::runtime_error("EO CPU output extent/write");};
    CpuWorker::checkpoint();
    switch(request.target.function_id){
    case 300:{const unsigned char* data=nullptr;size_t bytes=0;
        checked(dag_prepare(context->runtime,payload->parameters.at("image_index"),&data,&bytes));
        if(bytes!=1228800)return failure("EO CPU RGB extent");
        write(0,data,614400);write(1,data+614400,614400);break;}
    case 310:{auto input=read(0);unsigned half=payload->parameters.at("half");
        checked(dag_image_submit(context->runtime,half,DAG_CPU,1,input.data(),input.size(),&context->tickets.at(half)));
        checked(dag_execute(context->runtime,context->tickets.at(half)));const void* data=nullptr;size_t bytes=0;
        checked(dag_output(context->runtime,context->tickets.at(half),&data,&bytes));write(0,data,bytes);break;}
    case 321:{const unsigned char* data=nullptr;size_t bytes=0;
        auto upper=read(0),lower=read(1);
        checked(dag_join_actual_halves(context->runtime,upper.data(),upper.size(),lower.data(),lower.size(),&data,&bytes));
        write(0,data,bytes);break;}
    case 340:{std::array<std::vector<uint8_t>,3> raw{{read(0),read(1),read(2)}};
        const int8_t* heads[3]{};size_t sizes[3]{};
        for(unsigned index=0;index<3;++index){heads[index]=(const int8_t*)raw[index].data();sizes[index]=raw[index].size();}
        checked(dag_bind_actual_heads(context->runtime,heads,sizes));const DagDetection* boxes=nullptr;size_t count=0;
        checked(dag_decode(context->runtime,&boxes,&count));
        std::vector<uint8_t> output(1008008);uint64_t total=count;
        if(count>25200)return failure("EO CPU Decode capacity, no truncation");
        memcpy(output.data(),&total,8);if(count)memcpy(output.data()+8,boxes,count*sizeof(DagDetection));
        write(0,output.data(),output.size());break;}
    case 350:{auto input=read(0);uint64_t count=0;
        if(input.size()!=1008008)return failure("EO CPU NMS candidate extent");
        memcpy(&count,input.data(),8);if(count>25200)return failure("EO CPU NMS overflow, no truncation");
        std::vector<DagDetection> boxes(count);if(count)memcpy(boxes.data(),input.data()+8,count*sizeof(DagDetection));
        DagTicket ticket=0;checked(dag_nms_submit(context->runtime,DAG_CPU,boxes.data(),count,&ticket));
        checked(dag_execute(context->runtime,ticket));const void* data=nullptr;size_t bytes=0;
        checked(dag_output(context->runtime,ticket,&data,&bytes));
        std::vector<uint8_t> output(1008008);const uint64_t kept=bytes/sizeof(DagDetection);
        memcpy(output.data(),&kept,8);if(bytes)memcpy(output.data()+8,data,bytes);write(0,output.data(),output.size());break;}
    default:return failure("function not qualified for the private formal CPU path");
    }
    CpuWorker::checkpoint();ExecutionResult result;result.status=ExecutionStatus::SUCCEEDED;result.completed_frames=1;return result;
}
int shared_csa_open(void*){return dag_shared_ready();}
int shared_csa_route(void*,unsigned mode,unsigned samples){return dag_shared_fft_route(mode,samples);}
int shared_csa_frame(void*,const uint8_t* input,uint8_t* output,unsigned bytes){return dag_shared_fft_frame(input,output,bytes);}
int shared_csa_unavailable(void*){return -1;}
int shared_csa_m2_route(void*){return dag_shared_m2_route();}
int shared_csa_m2_frame(void*,const uint8_t* input,const uint8_t* coefficient,uint8_t* output,unsigned samples,uint32_t* status){
    return dag_shared_m2_frame(input,coefficient,output,samples,status);
}
int shared_csa_close(void*,int success){return success?0:-1;}
const csa_fpga_hw_ops shared_csa_ops{shared_csa_open,shared_csa_route,shared_csa_frame,shared_csa_m2_route,shared_csa_m2_frame,shared_csa_unavailable,shared_csa_close};
#endif
}

class EoSession::Impl {
public:
    Impl(std::string path, bool experimental) : output(std::move(path)), experimental_dpr(experimental) {}
    bool initialize() {
        hc_runtime_diagnostic("EO_SESSION_INITIALIZE_BEGIN","");
        std::lock_guard<std::mutex> lock(mutex);
        if (closed || poisoned) return false;
        if (ready) {hc_runtime_diagnostic("EO_SESSION_INITIALIZE_REUSE","already initialized; no new physical Device");return true;}
#ifdef HC_HAS_EO_SDK
        if (npu_timing?hc_fpga_only_session_claim():(experimental_dpr ? hc_experimental_eo_session_claim() : ffttest_session_claim())) return false;
        owns_hardware = true;
        char error[512]{};
        const DagConfig config{output.c_str(), 1, npu_timing?0:1};
        native = npu_timing||soft_json.empty()?dag_create(&config,error,sizeof(error)):
            dag_create_dual(&config,soft_json.c_str(),soft_raw.c_str(),error,sizeof(error));
        if (!native) {
            std::cerr << "[EO] native initialization failed: " << error << '\n';
            poisoned = true;
            ffttest_session_quarantine();
            ffttest_session_release();
            owns_hardware = false;
            return false;
        }
        if(shared_mode){
            if(dag_job_begin(native,0,0,0)){poisoned=true;ffttest_session_quarantine();return false;}
            if(dag_shared_initialize()){
                poisoned=true;ffttest_session_quarantine();return false;
            }
            csa_execution=csa_fpga_backend_create(&csa_context,&shared_csa_ops,nullptr);
            if(csa_execution.open(csa_execution.context)){poisoned=true;ffttest_session_quarantine();return false;}
        }
        initial_configuration_generation=hc_fpga_configuration_generation();
        if(rp_image_phases&&dag_dual_rp_reserve_fft_buffers()){
            poisoned=true;ffttest_session_quarantine();return false;
        }
        if(lease_checkpoints&&dag_shared_enable_lease_checkpoint()){
            poisoned=true;ffttest_session_quarantine();return false;
        }
        if ((experimental_dpr||npu_timing) && hc_experimental_eo_session_ready()) {
            poisoned = true;
            ffttest_session_quarantine();
            return false;
        }
        ready = true;
        hc_runtime_diagnostic("EO_SESSION_INITIALIZE_END","");
#endif
        return ready;
    }
    void shutdown() {
        hc_runtime_diagnostic("EO_SESSION_SHUTDOWN_BEGIN","");
        std::unique_lock<std::mutex> lock(mutex);
#ifdef HC_HAS_EO_SDK
        wait_window_owner(lock,true);
#endif
        if (closed) {hc_runtime_diagnostic("EO_SESSION_SHUTDOWN_END","already closed; no physical reuse");return;}
#ifdef HC_HAS_EO_SDK
        if (native) {
            if(shared_mode&&dag_shared_flush(1)){poisoned=true;std::cerr<<"[EO] native experiment log incomplete\n";}
            if (!poisoned && !experimental_dpr && !npu_timing && soft_json.empty()) dag_destroy(native);
            else if(npu_timing)std::cerr<<"[EO] FPGA-only context retained until process exit; no NPU Session created\n";
            else std::cerr << "[EO] quarantined native Session/context retained until process exit; no physical reuse\n";
            native = nullptr;
        }
        if (owns_hardware) {
            ffttest_session_quarantine();
            ffttest_session_release();
            owns_hardware = false;
        }
#endif
        ready = false;
        closed = true;
        hc_runtime_diagnostic("EO_SESSION_SHUTDOWN_END","native lease/context intentionally retained until process exit");
    }
    ExecutionResult execute(const ExecutionRequest& request, ExecutionTiming& timing) {
        const auto waiting=execution_clock_us();
        std::shared_ptr<PhaseOffer> phase_offer;
        std::shared_ptr<void> phase_registration;
        if(rp_phase_enabled&&request.target.node_type==NodeType::FPGA&&
           (request.target.function_id==310||(rp_image_phases&&request.target.function_id==410))) {
            if(!eo_invocation_extent_valid(request,shared_mode))return failure("invalid staged ImageMake extent");
            phase_offer=std::make_shared<PhaseOffer>();phase_offer->request=request;
            {std::lock_guard<std::mutex> guard(phase_mutex);phase_offers.emplace(request.request_id,phase_offer);}
            phase_registration=std::shared_ptr<void>(this,[this,identity=request.request_id](void*){
                {std::lock_guard<std::mutex> guard(phase_mutex);phase_offers.erase(identity);}
                phase_changed.notify_all();
            });
        }
        DeviceHandoff::NpuTurn npu_turn(handoff,window_enabled&&request.target.node_type==NodeType::NPU);
#ifdef HC_HAS_EO_SDK
        const auto turn_identity=request.job_id+"/"+request.node_id+"/request="+std::to_string(request.request_id);
        if(window_enabled&&request.target.node_type==NodeType::NPU)dag_shared_record("NPU_TURN_REQUESTED",turn_identity.c_str());
#endif
        std::unique_lock<std::mutex> lock(mutex);
        if(phase_offer&&phase_offer->completed) {
            if(poisoned)return failure("paired RP completion quarantined by peer failure",true);
            timing=phase_offer->timing;
            timing.shared_wait_us=std::max<int64_t>(0,timing.api_start_us-waiting);
            return phase_offer->result;
        }
#ifdef HC_HAS_EO_SDK
        const auto function_id=request.target.function_id;
        const bool eligible=request.target.node_type==NodeType::FPGA&&
            (function_id==100||function_id==120||function_id==140||function_id==160);
        wait_window_owner(lock,!eligible);
#endif
        npu_turn.acquired();
#ifdef HC_HAS_EO_SDK
        if(window_enabled&&request.target.node_type==NodeType::NPU)dag_shared_record("NPU_TURN_ACQUIRED",turn_identity.c_str());
#endif
        timing.api_start_us=execution_clock_us();
        timing.shared_wait_us=timing.api_start_us-waiting;
        timing.shared_domain="W3_GLOBAL_SESSION_LEASE_ENGINEERING_PROTECTION";
        if(request.on_progress){
            ExecutionProgress progress;progress.kind=ExecutionProgressKind::DEVICE_API_START;
            progress.request_id=request.request_id;progress.job_id=request.job_id;progress.node_id=request.node_id;
            progress.resource_id=request.target.resource_id;progress.monotonic_us=timing.api_start_us;
            try{request.on_progress(std::move(progress));}catch(...){}
        }
        if (!ready || closed || poisoned) return failure("EO SDK/session unavailable or quarantined", poisoned);
        if(npu_timing&&request.target.node_type==NodeType::NPU)return failure("real NPU invocation disabled in timer mode");
#ifdef HC_HAS_EO_SDK
        std::shared_ptr<void> completion_hook;
        if(request.target.node_type==NodeType::NPU&&(request.target.function_id==330||request.target.function_id==420)){
            dag_shared_completion_hook([](void* owner){
                const auto& original=*static_cast<const ExecutionRequest*>(owner);
                if(original.on_progress){ExecutionProgress progress;progress.kind=ExecutionProgressKind::COMPUTE_COMPLETE;
                    progress.request_id=original.request_id;progress.job_id=original.job_id;progress.node_id=original.node_id;
                    progress.resource_id=original.target.resource_id;progress.monotonic_us=execution_clock_us();
                    try{original.on_progress(std::move(progress));}catch(...){}
                }
            },const_cast<ExecutionRequest*>(&request));
            completion_hook=std::shared_ptr<void>(this,[](void*){dag_shared_completion_hook(nullptr,nullptr);});
        }
        if (ffttest_session_is_quarantined()) {
            poisoned = true;
            return failure("shared device quarantined; no further EO work admitted",true);
        }
        const auto payload = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
        if (!eo_invocation_extent_valid(request,shared_mode))
            return failure("invalid invocation extent: EO requires one image; shared CSA requires a nonempty Batch");
        std::shared_ptr<void> transaction;
        bool window_fft=false;
        if (experimental_dpr||npu_timing) {
            const bool npu_call=request.target.node_type==NodeType::NPU &&
                (request.target.function_id==330 || request.target.function_id==420);
            const auto function=request.target.function_id;
            const bool pure_cpu=request.target.node_type==NodeType::CPU &&
                (function==300 || function==310 || function==321 || function==340 || function==350);
            const int operation=npu_call?HC_EO_NPU_INVOCATION:pure_cpu?HC_EO_CPU_COMPUTATION:HC_EO_DEVICE_PREPARATION;
            if(window_enabled&&handoff.is_open()&&request.target.node_type==NodeType::FPGA&&
               (function==100||function==120||function==140||function==160)&&payload->contract_version=="csa-typed-dag-v1"){
                const int admission=dag_shared_compute_enter();
                if(admission==1)wait_window_owner(lock);
                else if(admission||hc_experimental_eo_fft_begin()){
                    dag_shared_compute_leave();return failure("FFT compute-window ownership rejected");
                }else window_fft=true;
            }
            if(window_fft)timing.shared_domain="RP0_DMA_ROUTER_ARENA_LEASE_DURING_NPU_COMPUTE";
            if (!window_fft&&hc_experimental_eo_operation_begin(operation))
                return failure("experimental EO transaction conflicts with CONFIG or device state");
            transaction=window_fft?std::shared_ptr<void>(this,[](void*){dag_shared_compute_leave();hc_experimental_eo_fft_end();}):
                std::shared_ptr<void>(this,[](void*){hc_experimental_eo_operation_end();});
            if (!shared_mode && request.target.node_type==NodeType::FPGA &&
                initial_configuration_generation!=hc_fpga_configuration_generation())
                return failure("resident-only EO FPGA binding invalidated by CONFIG; dynamic RP adapter required");
        }
        const auto read = [&](std::size_t index) {
            const auto started=execution_clock_us();
            const auto& view = payload->inputs.at(index);
            std::vector<uint8_t> data(view.length);
            const bool success=view.storage->read(view.offset, data.data(), data.size());
            if(payload->reference_driven)timing.components_us["reference_input_read"]+=execution_clock_us()-started;
            if (!success) throw std::runtime_error("EO input read");
            return data;
        };
        const auto write = [&](std::size_t index, const void* data, std::size_t bytes) {
            const auto started=execution_clock_us();
            const auto& view = payload->outputs.at(index);
            const bool success=view.length==bytes&&view.storage->write(view.offset,data,bytes);
            timing.components_us["output_buffer_write"]+=execution_clock_us()-started;
            if (!success)
                throw std::runtime_error("EO output extent/write");
        };
        const auto checked = [&](int result) { if (result) throw std::runtime_error(dag_error(native)); };
        const auto function = static_cast<EoFunction>(request.target.function_id);
        size_t native_sample_begin=0;
        if(request.target.function_id==330){const DagSample* samples=nullptr;checked(dag_samples(native,&samples,&native_sample_begin));}
        try {
            std::shared_ptr<void> nms_phase_hook;
            std::shared_ptr<void> fft_phase_hook;
            if(rp_image_phases&&request.target.node_type==NodeType::FPGA&&
               (request.target.function_id==100||request.target.function_id==120||request.target.function_id==140||request.target.function_id==160)){
                phase_source=&request;
                dag_shared_fft_phase_hook([](void* owner,const unsigned char* input,unsigned char* output,unsigned bytes){
                    auto* state=static_cast<Impl*>(owner);
                    try{return state->paired_rp(input,bytes,output,bytes,true,nullptr);}
                    catch(...){state->poisoned=true;ffttest_session_quarantine();return -1;}
                },this);
                fft_phase_hook=std::shared_ptr<void>(this,[](void* owner){dag_shared_fft_phase_hook(nullptr,nullptr);static_cast<Impl*>(owner)->phase_source=nullptr;});
            }
            if(rp_phase_enabled&&request.target.function_id==350&&request.target.node_type==NodeType::FPGA){
                phase_source=&request;
                dag_nms_phase_hook([](void* owner,const unsigned char* input,size_t ni,unsigned char* output,size_t no,DagNmsTiming* sample){
                    auto* state=static_cast<Impl*>(owner);
                    try{return state->paired_nms(input,ni,output,no,sample);}
                    catch(...){state->poisoned=true;ffttest_session_quarantine();return -1;}
                },this);
                nms_phase_hook=std::shared_ptr<void>(this,[](void* owner){
                    auto* state=static_cast<Impl*>(owner);dag_nms_phase_hook(nullptr,nullptr);state->phase_source=nullptr;
                });
            }
            if(shared_mode&&request.target.node_type==NodeType::FPGA&&payload->contract_version=="csa-typed-dag-v1"){
                csa_typed_dag graph{};if(csa_typed_dag_build_4batch(&graph))throw std::runtime_error("CSA graph build");
                const csa_dag_node* selected=nullptr;
                for(unsigned index=0;index<graph.node_count;++index){const auto& node=graph.nodes[index];
                    if(node.hardware_function_number==static_cast<unsigned>(request.target.function_id)&&
                       node.stage==payload->parameters.at("stage")&&payload->begin>=node.begin&&payload->end<=node.end)selected=&node;}
                if(!selected||(selected->type!=CSA_NODE_FFT_BATCH&&selected->type!=CSA_NODE_M2_BATCH)||payload->begin>=payload->end)throw std::runtime_error("CSA dynamic Batch contract");
                auto node=*selected;node.begin=payload->begin;node.end=payload->end;node.frames=node.end-node.begin;
                const size_t bytes=node.bytes_per_frame;const bool final=node.stage==CSA_STAGE_S10;
                const bool m2=node.type==CSA_NODE_M2_BATCH;
                int64_t reference_ns=0;timing.reference_read_us=0;
                const auto reference_read=[&](const BufferView& view,uint64_t offset,void* data,size_t length){
                    const auto started=std::chrono::steady_clock::now();
                    const bool success=view.storage->read(offset,data,length);
                    if(view.storage->read_only())reference_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now()-started).count();
                    timing.reference_read_us=reference_ns/1000;return success;
                };
                std::vector<uint32_t> input(bytes/4),output(bytes/4),coefficient(bytes/4);uint32_t gain=0;
                csa_context.routed_stage=static_cast<csa_stage>(0);ExecutionResult result;bool prefetched=false;
                for(uint32_t frame=node.begin;frame<node.end;++frame){
                    if(request.deadline_monotonic_us&&std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::steady_clock::now().time_since_epoch()).count()>=request.deadline_monotonic_us)
                        throw std::runtime_error("CSA request deadline before next real DMA frame");
                    size_t local=frame-node.begin;const auto& source=payload->inputs.at(0);const auto& destination=payload->outputs.at(0);
                    if(!prefetched){
                        if(!reference_read(source,source.offset+local*bytes,input.data(),bytes))throw std::runtime_error("CSA input Buffer read");
                        if(final){const auto& gains=payload->inputs.at(1);if(!reference_read(gains,gains.offset+4*local,&gain,4))throw std::runtime_error("CSA gain read");}
                    }
                    prefetched=false;
                    if(m2){const auto& coefficients=payload->inputs.at(1);
                        if(!reference_read(coefficients,coefficients.offset+local*bytes,coefficient.data(),bytes))throw std::runtime_error("CSA coefficient read");}
                    csa_backend_buffer inputs[2]={{nullptr,input.data(),bytes,CSA_OWNER_CPU},{nullptr,&gain,4,CSA_OWNER_CPU}};
                    if(m2)inputs[1]={nullptr,coefficient.data(),bytes,CSA_OWNER_CPU};
                    csa_backend_buffer target{nullptr,output.data(),bytes,CSA_OWNER_CPU};csa_backend_result completion{};
                    const auto identity=request.job_id+"/"+request.node_id+"/request="+std::to_string(request.request_id)+"/frame="+std::to_string(frame);
                    dag_shared_record("BACKEND_FRAME_BEGIN",identity.c_str());
                    if(csa_fpga_execute_frame(&csa_execution,&node,frame,inputs,(final||m2)?2:1,&target,&completion))throw std::runtime_error("shared CSA route/DMA/FFT/M2 or gain preparation failed");
                    dag_shared_record("BACKEND_FRAME_END",identity.c_str());
                    const auto output_begin=execution_clock_us();
                    if(!destination.storage->write(destination.offset+local*bytes,output.data(),bytes))throw std::runtime_error("CSA actual output write");
                    if(final){const auto& gains=payload->outputs.at(1);if(!gains.storage->write(gains.offset+4*local,&gain,4))throw std::runtime_error("CSA actual gain write");}
                    timing.components_us["output_buffer_write"]+=execution_clock_us()-output_begin;
                    ++result.completed_frames;
                    if(rp_image_phases&&!completed_phase_peers.empty()){
                        const auto peer=completed_phase_peers.front();completed_phase_peers.pop_front();
                        if(dag_shared_ready())throw std::runtime_error("paired frame/Writer not physically drained");
                        transaction.reset();const auto yielding=execution_clock_us();lock.unlock();bool retired=false;
                        {std::unique_lock<std::mutex> guard(phase_mutex);
                            retired=phase_changed.wait_for(guard,std::chrono::seconds(60),[&]{return !phase_offers.count(peer);});}
                        lock.lock();timing.components_us["frame_handoff_wait"]+=execution_clock_us()-yielding;
                        if(!retired||poisoned||dag_shared_fft_resume()||hc_experimental_eo_operation_begin(HC_EO_DEVICE_PREPARATION))
                            throw std::runtime_error("paired Writer completion delivery or frame ownership resume failed");
                        transaction=std::shared_ptr<void>(this,[](void*){hc_experimental_eo_operation_end();});
                    }
                    if(rp_phase_enabled&&!rp_image_phases&&!m2&&frame+1<node.end) {
                        const auto peer=phase_peer(request.priority);
                        if(peer) {
                            phase_progress(request,ExecutionProgressKind::TRANSFER_BOUNDARY);
                            if(dag_shared_ready())throw std::runtime_error("FFT frame not drained at RP handoff boundary");
                            phase_progress(request,ExecutionProgressKind::TRANSFER_RELEASED,0,"COMPLETED_FRAME_BOTH_DMA_CHANNELS_QUIET_RP0_RETAINED");
                            transaction.reset();
                            const auto yielded=execution_clock_us();
                            lock.unlock();
                            bool retired=false;
                            {std::unique_lock<std::mutex> guard(phase_mutex);
                                retired=phase_changed.wait_for(guard,std::chrono::seconds(60),[&]{return !phase_offers.count(peer->request.request_id);});}
                            lock.lock();
                            timing.components_us["frame_handoff_wait"]+=execution_clock_us()-yielded;
                            if(!retired||poisoned||dag_shared_fft_resume())throw std::runtime_error("FFT frame handoff resume failed; retain both RP contexts");
                            if(hc_experimental_eo_operation_begin(HC_EO_DEVICE_PREPARATION))throw std::runtime_error("FFT frame ownership reacquire failed");
                            transaction=std::shared_ptr<void>(this,[](void*){hc_experimental_eo_operation_end();});
                            phase_progress(request,ExecutionProgressKind::TRANSFER_ACQUIRED,0,"ROUTE_RESTORED_NO_FFT_REINITIALIZATION");
                        }
                    }
                    if(window_enabled&&!m2&&handoff.should_yield(window_fft)&&frame+1<node.end){
                        if(!reference_read(source,source.offset+(local+1)*bytes,input.data(),bytes))throw std::runtime_error("CSA next-frame prefetch");
                        if(final){const auto& gains=payload->inputs.at(1);if(!reference_read(gains,gains.offset+4*(local+1),&gain,4))throw std::runtime_error("CSA next-frame gain prefetch");}
                        prefetched=true;
                        const auto route_identity=dag_shared_fft_route_identity();
                        dag_shared_record("BACKEND_FRAME_HANDOFF_BEGIN",identity.c_str());
                        transaction.reset();window_fft=false;
                        const auto yielding=execution_clock_us();handoff.yield_to_npu(lock);
                        timing.components_us["nested_frame_handoff_wait"]+=execution_clock_us()-yielding;
                        if(handoff.is_open()){
                            const int admission=dag_shared_compute_enter();
                            if(admission==1)wait_window_owner(lock,true);
                            else if(admission||hc_experimental_eo_fft_begin()){
                                dag_shared_compute_leave();throw std::runtime_error("FFT reentry into NPU compute window failed");
                            }else window_fft=true;
                        }
                        if(window_fft)transaction=std::shared_ptr<void>(this,[](void*){dag_shared_compute_leave();hc_experimental_eo_fft_end();});
                        else{
                            if(hc_experimental_eo_operation_begin(HC_EO_DEVICE_PREPARATION))throw std::runtime_error("FFT resume ownership after NPU output");
                            transaction=std::shared_ptr<void>(this,[](void*){hc_experimental_eo_operation_end();});
                        }
                        if(!route_identity||route_identity!=dag_shared_fft_route_identity())csa_context.routed_stage=static_cast<csa_stage>(0);
                        dag_shared_record("BACKEND_FRAME_HANDOFF_END",identity.c_str());
                    }
                }
                const auto flushing=execution_clock_us();const int flushed=dag_shared_flush(0);
                timing.components_us["dag_shared_flush"]+=execution_clock_us()-flushing;
                if(flushed)throw std::runtime_error("actual FPGA operation log write failed");
                result.status=ExecutionStatus::SUCCEEDED;return result;
            }else if(shared_mode&&request.target.function_id==310){
                auto input=read(0);std::vector<uint8_t> output(819200);
                checked(dag_shared_hard_image(native,payload->parameters.at("half"),input.data(),input.size(),output.data(),output.size()));
                write(0,output.data(),output.size());
            }else if(shared_mode&&request.target.function_id==441){
                auto input=read(0);uint64_t count=0;
                if(input.size()!=8+8192*sizeof(B1Detection))throw std::runtime_error("Soft mask candidate extent");
                memcpy(&count,input.data(),8);
                if(!count||count>8192)throw std::runtime_error("RP0 Soft NMS requires 1..8192 real candidates; no fake empty execution");
                std::vector<B1Detection> candidates(count);memcpy(candidates.data(),input.data()+8,count*sizeof(B1Detection));
                std::vector<B1Box> boxes(count);
                for(size_t index=0;index<count;++index){
                    const auto& detection=candidates[index];
                    if(!std::isfinite(detection.score)||detection.score<.25f||detection.box.cls>=80||
                       (index&&(detection.score>candidates[index-1].score||
                        (detection.score==candidates[index-1].score&&detection.index<=candidates[index-1].index))))
                        throw std::runtime_error("Soft NMS score/class/index ordering contract");
                    boxes[index]=detection.box;
                }
                std::vector<uint8_t> packet(24+12*count),response(32+4*((count+31)/32));
                const auto sequence=dag_nms_next_sequence();DagNmsTiming timing{};
                if(!sequence||soft_b1_nms_encode(boxes.data(),count,16384,0,sequence,packet.data(),packet.size())||
                   dag_nms_run(packet.data(),packet.size(),response.data(),response.size(),&timing))
                    throw std::runtime_error("Soft class-aware RP0 NMS DMA/mask completion failed");
                std::vector<uint8_t> output(1032);memcpy(output.data(),&count,8);memcpy(output.data()+8,response.data()+32,response.size()-32);
                write(0,output.data(),output.size());
            }else if(shared_mode&&request.target.function_id==410){
                auto input=read(0);std::vector<uint8_t> output(901120);
                checked(dag_shared_soft_image(native,input.data(),input.size(),output.data(),output.size()));write(0,output.data(),output.size());
            }else if(shared_mode&&request.target.function_id==322){
                auto input=read(0);checked(dag_job_begin(native,++epoch,0,0));checked(dag_upload_input(native,input.data(),input.size()));
                timing.model_select_us=dag_model_select_ns(native)/1000;
                job=request.job_id;const uint64_t token[2]{epoch,input.size()};write(0,token,sizeof token);
            }else if(shared_mode&&request.target.function_id==330){
                auto input=read(0);uint64_t token[2]{};
                if(input.size()!=sizeof token)throw std::runtime_error("Hard INPUT token extent");memcpy(token,input.data(),sizeof token);
                if(job!=request.job_id||token[0]!=epoch||token[1]!=1638400)throw std::runtime_error("Hard INPUT lease identity");
                const auto compute_hook=install_window(lock,request);
                checked(dag_run_npu(native));const int8_t* raw[3]{};size_t sizes[3]{};checked(dag_heads(native,raw,sizes));
                for(unsigned index=0;index<3;++index)write(index,raw[index],sizes[index]);
            }else if(shared_mode&&request.target.function_id==350){
                auto input=read(0);uint64_t count=0;
                if(input.size()!=1008008)throw std::runtime_error("NMS candidate ABI extent");memcpy(&count,input.data(),8);
                if(!count||count>8192)throw std::runtime_error("RP0 NMS requires 1..8192 candidates; no truncation/no fake empty execution");
                std::vector<DagDetection> boxes(count);memcpy(boxes.data(),input.data()+8,count*sizeof(DagDetection));
                const DagDetection* kept=nullptr;size_t remaining=0;checked(dag_shared_hard_nms(native,boxes.data(),boxes.size(),&kept,&remaining));
                write_detections(*payload,kept,remaining);
            }else if (request.target.function_id==420) {
                auto input=read(0);const int8_t* raw[3]{};std::size_t sizes[3]{};
                const auto compute_hook=install_window(lock,request);
                checked(dag_soft_npu(native,input.data(),input.size(),raw,sizes));
                timing.model_select_us=dag_model_select_ns(native)/1000;
                for(unsigned index=0;index<3;++index)write(index,raw[index],sizes[index]);
            } else if (function == EoFunction::PREPARE) {
                if (!job.empty() && !finished) return failure("one EO image may own the persistent session at a time");
                job = request.job_id;
                finished = false;
                checked(dag_job_begin(native, ++epoch, 0, 0));
                const unsigned char* data = nullptr;
                std::size_t bytes = 0;
                checked(dag_prepare(native, static_cast<unsigned>(payload->parameters.at("image_index")), &data, &bytes));
                if (bytes != 1228800) throw std::runtime_error("EO RGB extent");
                write(0, data, 614400);
                write(1, data + 614400, 614400);
            } else {
                if (request.job_id != job || finished) return failure("EO job/session identity mismatch");
                if (function == EoFunction::IMAGE_MAKE) {
                    const auto half = static_cast<unsigned>(payload->parameters.at("half"));
                    auto input = read(0);
                    checked(dag_image_submit(native, half, request.target.node_type == NodeType::FPGA,
                                             epoch, input.data(), input.size(), &tickets.at(half)));
                    checked(dag_execute(native, tickets.at(half)));
                    const void* data = nullptr;
                    std::size_t bytes = 0;
                    checked(dag_output(native, tickets.at(half), &data, &bytes));
                    write(0, data, bytes);
                } else if (function == EoFunction::JOIN_TRANSFER || function == EoFunction::JOIN) {
                    const unsigned char* joined = nullptr;
                    std::size_t bytes = 0;
                    checked(dag_join(native, tickets[0], tickets[1], &joined, &bytes));
                    auto upper = read(0), lower = read(1);
                    if (upper.size() != 819200 || lower.size() != 819200 || bytes != 1638400 ||
                        std::memcmp(joined, upper.data(), upper.size()) ||
                        std::memcmp(joined + upper.size(), lower.data(), lower.size()))
                        throw std::runtime_error("EO join Buffer/ticket identity differs");
                    if (function == EoFunction::JOIN) write(0,joined,bytes);
                    else {
                        checked(dag_upload_input(native, joined, bytes));
                        const uint64_t resident[2]{epoch, bytes};
                        write(0, resident, sizeof(resident));
                    }
                } else if (function == EoFunction::INPUT_UPLOAD) {
                    auto joined = read(0);
                    if (joined.size() != 1638400) throw std::runtime_error("EO upload requires the complete joined PS input");
                    checked(dag_upload_input(native,joined.data(),joined.size()));
                    const uint64_t resident[2]{epoch,joined.size()};
                    write(0,resident,sizeof(resident));
                } else if (function == EoFunction::YOLOV5) {
                    auto input = read(0);
                    uint64_t resident[2]{};
                    if (input.size() != sizeof(resident)) throw std::runtime_error("EO resident token extent");
                    std::memcpy(resident, input.data(), sizeof(resident));
                    if (resident[0] != epoch || resident[1] != 1638400) throw std::runtime_error("EO resident token is stale");
                    checked(dag_run_npu(native));
                    const int8_t* raw[3]{};
                    std::size_t sizes[3]{};
                    checked(dag_heads(native, raw, sizes));
                    for (unsigned index = 0; index < 3; ++index) write(index, raw[index], sizes[index]);
                } else if (function == EoFunction::DECODE) {
                    const int8_t* raw[3]{};
                    std::size_t sizes[3]{};
                    checked(dag_heads(native, raw, sizes));
                    for (unsigned index = 0; index < 3; ++index) {
                        auto input = read(index);
                        if (input.size() != sizes[index] || std::memcmp(input.data(), raw[index], sizes[index]))
                            throw std::runtime_error("EO Decode Buffer differs from actual session output");
                    }
                    const DagDetection* boxes = nullptr;
                    std::size_t count = 0;
                    checked(dag_decode(native, &boxes, &count));
                    write_detections(*payload, boxes, count);
                } else if (function == EoFunction::NMS) {
                    auto input = read(0);
                    uint64_t count = 0;
                    if (input.size() < 8) throw std::runtime_error("EO candidates header");
                    std::memcpy(&count, input.data(), 8);
                    if (count > 25200 || input.size() != 8 + 25200 * sizeof(DagDetection))
                        throw std::runtime_error("EO candidate capacity");
                    std::vector<DagDetection> boxes(count);
                    if (count) std::memcpy(boxes.data(), input.data() + 8, count * sizeof(DagDetection));
                    DagTicket ticket = 0;
                    checked(dag_nms_submit(native, request.target.node_type == NodeType::FPGA,
                                          boxes.data(), boxes.size(), &ticket));
                    checked(dag_execute(native, ticket));
                    const void* data = nullptr;
                    std::size_t bytes = 0;
                    checked(dag_output(native, ticket, &data, &bytes));
                    write_detections(*payload, static_cast<const DagDetection*>(data), bytes / sizeof(DagDetection));
                    finished = true;
                } else return failure("unknown EO function");
            }
        } catch (const std::exception& error) {
            poisoned = true;
            ffttest_session_quarantine();
            return failure(error.what(), true);
        } catch (...) {
            poisoned = true;
            ffttest_session_quarantine();
            return failure("unexpected native EO operation failure; Session quarantined", true);
        }
        if(shared_mode){const auto flushing=execution_clock_us();const int flushed=dag_shared_flush(0);
            timing.components_us["dag_shared_flush"]+=execution_clock_us()-flushing;
            if(flushed){poisoned=true;ffttest_session_quarantine();return failure("native operation log flush failed",true);}}
        if(request.target.function_id==322||request.target.function_id==330||request.target.function_id==420){
            const DagSample* samples=nullptr;size_t count=0;
            if(!dag_samples(native,&samples,&count))for(size_t index=native_sample_begin;index<count;++index)
                timing.components_us[std::string(samples[index].additive?"stage_":"nested_")+samples[index].component]+=samples[index].duration_ns/1000;
            if(window_enabled){
                timing.components_us["nested_window_output_wait"]=window_wait_us;
                timing.shared_domain="NPU_CONTEXT_WITH_FFT_WINDOW_SHARED_IO_TOTALS_NOT_EXCLUSIVE";
            }
        }
        if (ffttest_session_is_quarantined()) {
            poisoned = true;
            return failure("concurrent device failure observed; outputs quarantined",true);
        }
        ExecutionResult result;
        result.status = ExecutionStatus::SUCCEEDED;
        result.completed_frames = 1;
        return result;
#else
        (void)request;
        return failure("EO SDK not compiled");
#endif
    }
#ifdef HC_HAS_EO_SDK
    static void phase_progress(const ExecutionRequest& request,ExecutionProgressKind kind,int64_t stamp=0,const std::string& detail={}){
        if(!request.on_progress)return;
        ExecutionProgress progress;progress.kind=kind;progress.request_id=request.request_id;progress.job_id=request.job_id;
        progress.node_id=request.node_id;progress.resource_id=request.target.resource_id;progress.monotonic_us=stamp?stamp:execution_clock_us();
        progress.phase_detail=detail;
        try{request.on_progress(std::move(progress));}catch(...){}
    }
    int paired_nms(const unsigned char* input,size_t ni,unsigned char* output,size_t no,DagNmsTiming* sample){
        return paired_rp(input,ni,output,no,false,sample);
    }
    int paired_rp(const unsigned char* input,size_t ni,unsigned char* output,size_t no,bool fft,DagNmsTiming* sample){
        const auto peer=phase_peer(phase_source->priority);
        if(!peer)return 1;
        const auto payload=std::dynamic_pointer_cast<const InvocationPayload>(peer->request.payload);
        if(!payload||payload->inputs.size()!=1||payload->outputs.size()!=1)return -1;
        const auto& source=payload->inputs[0];const auto& destination=payload->outputs[0];
        const bool soft=peer->request.target.function_id==410;
        std::vector<uint8_t> rgb(source.length),wide(soft?1802240:1638400),image(soft?901120:819200),response(no);
        DagDualRpTask task{};
        const auto start=execution_clock_us();
        peer->timing.api_start_us=start;peer->timing.shared_domain=fft?"RP1_WRITER_WITH_NEXT_COMPLETE_FFT_FRAME":"RP1_WRITER_WITH_PRESERVED_RP0_RX";
        phase_progress(peer->request,ExecutionProgressKind::DEVICE_API_START,start);
        int error=0;
        if(!source.storage->read(source.offset,rgb.data(),rgb.size()))error=-1;
        if(!error){
            if(soft){if(rgb.size()!=wide.size())error=-1;else wide=std::move(rgb);}
            else if(dag_dual_rp_pack_half(rgb.data(),rgb.size(),wide.data(),wide.size()))error=-1;
        }
        if(!error&&dag_dual_rp_prepare_runtime_image(&task,input,ni,wide.data(),soft,fft?dag_shared_fft_current_mode():-1))error=-1;
        const auto identity=phase_source->job_id+"/"+phase_source->node_id+"/request="+std::to_string(phase_source->request_id)+
            " peer="+peer->request.job_id+"/"+peer->request.node_id+"/request="+std::to_string(peer->request.request_id)+
            " generation="+std::to_string(task.generation);
        if(!error){
            dag_shared_record("RP_PHASE_PAIR_BOUND",identity.c_str());
            if(fft){
                phase_progress(*phase_source,ExecutionProgressKind::TRANSFER_BOUNDARY);
                if(dag_dual_rp_image_first_start(&task)||dag_dual_rp_image_input_done(&task))error=-1;
            }else if(dag_dual_rp_start(&task)||dag_dual_rp_wait_input(&task)||dag_dual_rp_park(&task))error=-1;
        }
        if(!error&&!fft){
            phase_progress(*phase_source,ExecutionProgressKind::RP_PARKED,task.guard2_ns/1000);
            phase_progress(*phase_source,ExecutionProgressKind::TRANSFER_RELEASED,task.guard2_ns/1000,"MM2S_ONLY_ORIGINAL_S2MM_RETAINED");
            if(dag_dual_rp_image_start(&task)||dag_dual_rp_image_input_done(&task))error=-1;
        }
        if(!error){
            phase_progress(peer->request,ExecutionProgressKind::TRANSFER_ACQUIRED,task.image_submit_ns/1000,fft?"MM2S_ROUTER_BETWEEN_COMPLETE_FFT_FRAMES":"MM2S_ROUTER_RP0_S2MM_RETAINED");
            phase_progress(peer->request,ExecutionProgressKind::TRANSFER_RELEASED,task.image_delivered_ns/1000,fft?"RP1_INPUT_DELIVERED_WRITER_RETAINED_NEXT_FFT_FRAME":"RP1_INPUT_DELIVERED_WRITER_AND_RP0_RX_RETAINED");
            if((fft?dag_dual_rp_fft_after_image(&task):dag_dual_rp_rp0_finish(&task))||dag_dual_rp_finish(&task,response.data(),image.data()))error=-1;
        }
        if(!error){
            if(!fft)phase_progress(*phase_source,ExecutionProgressKind::RP_RESUMED,task.guard3_ns/1000);
            phase_progress(peer->request,ExecutionProgressKind::WRITER_COMPLETE,task.writer_complete_ns/1000);
            if(destination.length!=image.size()||!destination.storage->write(destination.offset,image.data(),image.size()))error=-1;
            else std::memcpy(output,response.data(),no);
        }
        peer->completed=true;peer->result.status=error?ExecutionStatus::FAILED:ExecutionStatus::SUCCEEDED;
        peer->result.completed_frames=error?0:1;peer->result.buffers_quarantined=error!=0;
        peer->result.error_code=error?static_cast<int>(ExecutionError::OPERATOR_FAILED):0;
        peer->result.error_message=error?"paired RP0/ImageMake failure; retained physical contexts":"";
        peer->timing.api_end_us=execution_clock_us();
        if(fft&&!error)completed_phase_peers.push_back(peer->request.request_id);
        if(error){poisoned=true;ffttest_session_quarantine();}
        dag_shared_record(error?"RP_PHASE_PAIR_FAILED":"RP_PHASE_PAIR_COMPLETE",identity.c_str());
        if(sample){*sample={};sample->sequence=task.sequence;sample->input_bytes=ni;sample->output_bytes=no;
            sample->submitted=task.rp0_submit_ns!=0;sample->paired_handoff=1;
            sample->dma_compute_ns=task.complete_ns>=task.rp0_submit_ns?task.complete_ns-task.rp0_submit_ns:0;}
        return error;
    }
    void wait_window_owner(std::unique_lock<std::mutex>& lock,bool require_closed=false){
        handoff.wait_owner(lock,require_closed);
    }
    std::shared_ptr<void> install_window(std::unique_lock<std::mutex>& lock,const ExecutionRequest& request){
        if(!window_enabled)return {};
        window_lock=&lock;
        window_wait_us=0;
        window_identity=request.job_id+"/"+request.node_id+"/request="+std::to_string(request.request_id);
        if(dag_shared_compute_hook([](void* owner,int opening){static_cast<Impl*>(owner)->compute_phase(opening);},this))
            throw std::runtime_error("NPU compute hook installation failed");
        return std::shared_ptr<void>(this,[](void* owner){
            auto* self=static_cast<Impl*>(owner);dag_shared_compute_hook(nullptr,nullptr);self->window_lock=nullptr;
        });
    }
    void compute_phase(int opening){
        if(opening){
            handoff.open_compute();
            dag_shared_record("NPU_COMPUTE_WINDOW_OPEN",window_identity.c_str());
            window_lock->unlock();
        }else{
            handoff.request_close();
            const auto waiting=execution_clock_us();
            window_lock->lock();
            window_wait_us+=execution_clock_us()-waiting;
            dag_shared_record("NPU_COMPUTE_WINDOW_CLOSED",window_identity.c_str());
            handoff.closed_compute();
        }
    }
    void write_detections(const InvocationPayload& payload, const DagDetection* boxes, uint64_t count) {
        static_assert(sizeof(DagDetection) == 40, "EO AArch64 detection ABI");
        const auto& view = payload.outputs.at(0);
        std::vector<uint8_t> data(8 + 25200 * sizeof(DagDetection));
        if (count > 25200 || view.length != data.size()) throw std::runtime_error("EO detections extent");
        std::memcpy(data.data(), &count, 8);
        if (count) std::memcpy(data.data() + 8, boxes, count * sizeof(DagDetection));
        if (!view.storage->write(view.offset, data.data(), data.size())) throw std::runtime_error("EO detections write");
    }
    DagRuntime* native{nullptr};
    csa_fpga_backend csa_context{};
    csa_execution_backend csa_execution{};
    std::array<DagTicket, 2> tickets{};
#endif
    struct PhaseOffer {ExecutionRequest request;bool completed{false};ExecutionResult result;ExecutionTiming timing;};
    std::shared_ptr<PhaseOffer> phase_peer(int priority){
        std::lock_guard<std::mutex> guard(phase_mutex);
        for(const auto& offer:phase_offers)if(!offer.second->completed&&
            (offer.second->request.priority<=priority||offer.second->request.rp_transfer_granted))return offer.second;
        return {};
    }
    std::mutex phase_mutex;
    std::condition_variable phase_changed;
    std::map<uint64_t,std::shared_ptr<PhaseOffer>> phase_offers;
    std::deque<uint64_t> completed_phase_peers;
    const ExecutionRequest* phase_source{nullptr};
    bool rp_phase_enabled{false};
    bool rp_image_phases{false};
    bool lease_checkpoints{false};
    std::string output, job, soft_json, soft_raw,firmware_root;
    uint64_t epoch{0};
    mutable std::mutex mutex;
    bool ready{false}, closed{false}, poisoned{false}, owns_hardware{false}, finished{true};
    bool experimental_dpr{false};
    bool shared_mode{false};
    bool window_enabled{false};
    bool npu_timing{false};
    DeviceHandoff handoff;
    std::unique_lock<std::mutex>* window_lock{nullptr};
    std::string window_identity;
    int64_t window_wait_us{0};
    unsigned long long initial_configuration_generation{0};
};

EoSession::EoSession(std::string output, bool experimental_npu_dpr)
    : impl_(std::make_unique<Impl>(std::move(output),experimental_npu_dpr)) {}
EoSession::~EoSession() { shutdown(); }
EoLocalDprResult EoSession::image_local_dpr_probe(const std::vector<uint8_t>& input,std::vector<uint8_t>& baseline,
    std::vector<uint8_t>& output,const std::string& basename,uint64_t bytes,const std::string& sha){
    EoLocalDprResult result;std::unique_lock<std::mutex> lock(impl_->mutex);
#ifdef HC_HAS_EO_SDK
    if(!impl_->ready||impl_->closed||impl_->poisoned||!impl_->npu_timing||!impl_->shared_mode||
       input.size()!=1802240||baseline.size()!=901120||output.size()!=901120||basename.size()>=128||
       basename.empty()||basename.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")!=std::string::npos||sha.size()!=64){
        result.error="FPGA-only shared idle-session local DPR probe preconditions";return result;
    }
    DagDualRpTask task{};DagLocalDpr local{};Bit bit{};
    strcpy(bit.filename,basename.c_str());strcpy(bit.sha,sha.c_str());strcpy(bit.kind,"nms");bit.rp=0;bit.bytes=bytes;
    bool operation=false,configuration=false;
    const auto checked=[](int status){if(status)throw std::runtime_error("local DPR phase failed; retain Writer, buffers and lease");};
    try{
        checked(hc_experimental_eo_operation_begin(HC_EO_DEVICE_PREPARATION));operation=true;
        checked(dag_shared_soft_image(impl_->native,input.data(),input.size(),baseline.data(),baseline.size()));
        checked(dag_dual_rp_prepare_image_only(&task,input.data(),1));
        checked(dag_dual_rp_image_first_start(&task));checked(dag_dual_rp_image_input_done(&task));
        hc_experimental_eo_operation_end();operation=false;
        int npu_context=0;checked(hc_fpga_configuration_claim(1,&npu_context));configuration=true;
        checked(dag_shared_local_prepare(&bit,&local));
        lock.unlock();const int transferred=dag_shared_local_transfer(&bit,impl_->firmware_root.c_str(),&local);lock.lock();
        checked(transferred);checked(dag_shared_local_restore(&bit,&local));checked(hc_fpga_configuration_completed());
        hc_fpga_configuration_release();configuration=false;
        checked(hc_experimental_eo_operation_begin(HC_EO_DEVICE_PREPARATION));operation=true;
        uint8_t unused=0;checked(dag_dual_rp_finish(&task,&unused,output.data()));
        result.success=true;
    }catch(const std::exception& error){result.error=error.what();impl_->poisoned=true;ffttest_session_quarantine();}
    if(configuration)hc_fpga_configuration_release();if(operation)hc_experimental_eo_operation_end();
    result.timeline={{"image_submit_ns",task.image_submit_ns},{"image_input_done_ns",task.image_input_done_ns},
        {"receiver_delivered_ns",task.image_delivered_ns},{"local_prepare_ns",local.prepare_ns},
        {"configuration_load_api_begin_ns",local.load_begin_ns},{"configuration_load_api_end_ns",local.load_end_ns},
        {"local_restore_ns",local.restore_ns},{"writer_complete_observed_ns",task.writer_complete_ns},{"cpu_visible_ns",task.complete_ns}};
    result.writer_before=local.writer_status_before;result.writer_after=local.writer_status_after;
#else
    (void)input;(void)baseline;(void)output;(void)basename;(void)bytes;(void)sha;
    result.error="real EO adapter not built";
#endif
    return result;
}
EoDualRpProbeResult EoSession::dual_rp_probe(const std::vector<uint8_t>& input,std::vector<uint8_t>& output,
    const std::vector<uint8_t>& image,std::vector<uint8_t>& image_output,bool handoff,int fft_mode){
    EoDualRpProbeResult result;
    std::unique_lock<std::mutex> lock(impl_->mutex);
#ifdef HC_HAS_EO_SDK
    DagDualRpTask task{};
    if(!impl_->ready||impl_->closed||impl_->poisoned||!impl_->npu_timing||impl_->window_enabled||impl_->shared_mode||
       image.size()!=1638400||image_output.size()!=819200||input.size()<36||fft_mode>3||fft_mode< -1){
        result.error="fixed-RP exclusive FPGA-only probe requires valid buffers and initialized hardware";return result;
    }
    const size_t expected=fft_mode<0?32+4*((dag_le32(input.data()+8)+31)/32):input.size();
    if(output.size()!=expected){result.error="RP0 output capacity mismatch";return result;}
    const auto step=[&](int status){if(status)throw std::runtime_error("dual-RP phase failed; retain DMA contexts and all buffers");};
    bool acquired=false;
    try{
        step(hc_experimental_eo_operation_begin(HC_EO_DEVICE_PREPARATION));acquired=true;
        step(dag_dual_rp_prepare(&task,input.data(),input.size(),image.data(),fft_mode));
        step(dag_dual_rp_start(&task));step(dag_dual_rp_wait_input(&task));
        if(handoff)step(dag_dual_rp_park(&task));else step(dag_dual_rp_rp0_finish(&task));
        step(dag_dual_rp_image_start(&task));step(dag_dual_rp_image_input_done(&task));
        if(handoff)step(dag_dual_rp_rp0_finish(&task));
        step(dag_dual_rp_finish(&task,output.data(),image_output.data()));result.success=true;
    }catch(const std::exception& error){
        result.error=error.what();impl_->poisoned=true;ffttest_session_quarantine();
    }
    if(acquired)hc_experimental_eo_operation_end();
    result.phase=task.phase;result.generation=task.generation;
    result.rx_status_at_park=task.rx_status_at_park;result.rx_status_before_restore=task.rx_status_before_restore;
    result.timeline={{"rp0_input_submit_ns",task.rp0_submit_ns},{"rp0_input_dma_done_ns",task.rp0_input_done_ns},
        {"guard2_confirm_ns",task.guard2_ns},{"route1_ack_ns",task.route1_ns},
        {"image_input_submit_ns",task.image_submit_ns},{"image_input_dma_done_ns",task.image_input_done_ns},
        {"image_receiver_delivered_ns",task.image_delivered_ns},{"route0_ack_ns",task.route0_ns},
        {"guard3_confirm_ns",task.guard3_ns},{"rp0_result_dma_done_ns",task.rp0_complete_ns},
        {"writer_last_b_observed_ns",task.writer_complete_ns},{"both_cpu_visible_ns",task.complete_ns}};
    std::copy(task.writer,task.writer+10,result.writer.begin());
    std::copy(task.writer_at_delivery,task.writer_at_delivery+10,result.writer_at_delivery.begin());
#else
    (void)input;(void)output;(void)image;(void)image_output;(void)handoff;(void)fft_mode;
    result.error="real localized EO hardware adapter not compiled";
#endif
    return result;
}
EoFftNpuProbeResult EoSession::fft_npu_probe(const std::vector<uint8_t>& input,
                                            std::vector<uint8_t>& output,bool overlap,unsigned frames){
    std::lock_guard<std::mutex> lock(impl_->mutex);
    EoFftNpuProbeResult result;
    result.requested_frames=frames;
    if(!impl_->ready||impl_->closed||impl_->poisoned||!impl_->shared_mode||!impl_->experimental_dpr||
       impl_->window_enabled||!frames||frames>32||input.size()!=8192||output.size()!=8192ull*frames||&input==&output){
        result.error="probe requires a ready shared Session and independent 2048-point Buffers";return result;
    }
#ifdef HC_HAS_EO_SDK
    if(hc_experimental_eo_operation_begin(HC_EO_NPU_INVOCATION)){
        result.error="probe ownership conflicts with an active device operation";return result;
    }
    struct Guard{~Guard(){hc_experimental_eo_operation_end();}} guard;
    auto storage=std::make_unique<DagFftNpuProbe>();auto& probe=*storage;
    probe.input=input.data();probe.output=output.data();probe.bytes=8192;probe.samples=2048;probe.frame_count=frames;
    bool armed=false;
    try{
        const auto checked=[&](int status){if(status)throw std::runtime_error(dag_error(impl_->native));};
        if(!overlap&&dag_shared_probe_fft(&probe))throw std::runtime_error("serial FFT DMA/status/sync failed");
        checked(dag_job_begin(impl_->native,++impl_->epoch,1,0));
        const unsigned char* data=nullptr;size_t bytes=0;
        checked(dag_reference_input(impl_->native,0,&data,&bytes));
        checked(dag_upload_input(impl_->native,data,bytes));
        if(overlap){
            if(dag_shared_probe_arm(&probe))throw std::runtime_error("compute-only probe admission failed");
            armed=true;
        }
        checked(dag_run_npu(impl_->native));
        if(armed){if(dag_shared_probe_disarm(&probe))throw std::runtime_error("probe ownership changed");armed=false;}
        const int8_t* heads[3]{};size_t sizes[3]{};
        checked(dag_heads(impl_->native,heads,sizes));
        for(unsigned index=0;index<3;++index)result.heads[index].assign(heads[index],heads[index]+sizes[index]);
        eo_device_timing(&result.npu_run_ns,&result.npu_complete_ns);
        result.success=probe.completed&&probe.completed_frames==frames;
        if(!result.success)result.error="INCONCLUSIVE: NPU completed but no admitted FFT compute window was observed";
        if(dag_shared_flush(0))throw std::runtime_error("native probe log flush failed");
    }catch(const std::exception& error){
        if(armed)dag_shared_probe_disarm(&probe);
        impl_->poisoned=true;ffttest_session_quarantine();result.success=false;result.error=error.what();
    }
    result.triggered=probe.triggered;result.missed_window=probe.missed_window;
    result.layers_before=probe.layers_before;result.layers_after=probe.layers_after;result.expected_layers=probe.expected_layers;
    result.layer_before_ns=probe.layer_before_ns;result.mm2s_begin_ns=probe.mm2s_begin_ns;
    result.dma_complete_ns=probe.dma_complete_ns;result.layer_after_ns=probe.layer_after_ns;
    const auto& timeline=probe.timeline;
    if(overlap&&timeline.run_store_begin_ns){
        uint64_t submitted=0,completed=0;eo_device_timing(&submitted,&completed);
        result.npu_run_ns=timeline.run_store_begin_ns;
        result.npu_complete_ns=submitted==timeline.run_store_begin_ns?completed:0;
    }
    result.current_instance_verified=timeline.current_instance_verified!=0;
    result.failure_stage=timeline.failure_stage;
    result.dma_busy_progress_verified=probe.busy_progress_verified!=0;
    result.completed_frames=probe.completed_frames;
    bool previous_valid=false;uint64_t previous_layers=0;
    for(unsigned frame_index=0;frame_index<probe.recorded_frames;++frame_index){
      const auto& frame=probe.frames[frame_index];
      result.frames.push_back({{"frame_index",frame_index},{"completed",frame.completed},
        {"api_begin_ns",frame.api_begin_ns},{"api_end_ns",frame.api_end_ns},
        {"layers_before",frame.layers_before},{"layers_after",frame.layers_after},
        {"layer_before_ns",frame.layer_before_ns},{"layer_after_ns",frame.layer_after_ns},
        {"mm2s_begin_ns",frame.mm2s_begin_ns},{"mm2s_end_ns",frame.timeline.mm2s_end_ns},
        {"s2mm_begin_ns",frame.timeline.s2mm_begin_ns},{"s2mm_end_ns",frame.timeline.s2mm_end_ns},
        {"dma_complete_ns",frame.dma_complete_ns},{"fill_begin_ns",frame.timeline.fill_begin_ns},
        {"fill_end_ns",frame.timeline.fill_end_ns},{"cache_device_begin_ns",frame.timeline.cache_device_begin_ns},
        {"cache_device_end_ns",frame.timeline.cache_device_end_ns},
        {"cache_cpu_begin_ns",frame.timeline.cache_cpu_begin_ns},{"cache_cpu_end_ns",frame.timeline.cache_cpu_end_ns}});
      for(unsigned index=0;index<frame.busy_sample_count;++index){
        const auto& sample=frame.busy_samples[index];
        result.busy_samples.push_back({{"dma_before_ns",sample.dma_before_ns},{"npu_begin_ns",sample.npu_begin_ns},
            {"npu_end_ns",sample.npu_end_ns},{"dma_after_ns",sample.dma_after_ns},
            {"status_before",sample.status_before},{"status_after",sample.status_after},{"layers",sample.layers},
            {"frame_index",frame_index}});
        if(!((sample.status_before|sample.status_after)&(0x4770u|8u|0x1003u))&&sample.layers<probe.expected_layers){
            if(previous_valid&&previous_layers<sample.layers)result.dma_busy_progress_verified=true;
            previous_valid=true;previous_layers=sample.layers;
        }
      }
    }
    result.timeline={{"arm_begin_ns",timeline.arm_begin_ns},{"arm_ready_ns",timeline.arm_ready_ns},
        {"route_begin_ns",timeline.route_begin_ns},{"route_end_ns",timeline.route_end_ns},
        {"fill_begin_ns",timeline.fill_begin_ns},{"fill_end_ns",timeline.fill_end_ns},
        {"descriptor_prepare_begin_ns",timeline.descriptor_prepare_begin_ns},{"descriptor_prepare_end_ns",timeline.descriptor_prepare_end_ns},
        {"zero_read_begin_ns",timeline.zero_read_begin_ns},{"zero_read_end_ns",timeline.zero_read_end_ns},
        {"zero_layers",timeline.zero_layers},{"zero_verified",timeline.zero_verified},
        {"cache_device_begin_ns",timeline.cache_device_begin_ns},{"cache_device_end_ns",timeline.cache_device_end_ns},
        {"dma_prepare_begin_ns",timeline.dma_prepare_begin_ns},{"dma_prepare_end_ns",timeline.dma_prepare_end_ns},
        {"run_store_begin_ns",timeline.run_store_begin_ns},{"run_store_end_ns",timeline.run_store_end_ns},
        {"callback_enter_ns",timeline.callback_enter_ns},{"callback_acquired_ns",timeline.callback_acquired_ns},{"callback_exit_ns",timeline.callback_exit_ns},
        {"first_layer_read_begin_ns",timeline.first_layer_read_begin_ns},{"first_layer_read_end_ns",timeline.first_layer_read_end_ns},
        {"first_layers",timeline.first_layers},{"s2mm_begin_ns",timeline.s2mm_begin_ns},{"s2mm_end_ns",timeline.s2mm_end_ns},
        {"mm2s_end_ns",timeline.mm2s_end_ns},{"cache_cpu_begin_ns",timeline.cache_cpu_begin_ns},{"cache_cpu_end_ns",timeline.cache_cpu_end_ns},
        {"job_epoch",timeline.job_epoch},{"clear_epoch",timeline.clear_epoch},{"command_generation",timeline.command_generation},
        {"configuration_generation",timeline.configuration_generation},{"arena_bytes",timeline.arena_bytes},
        {"prepared_before_run",timeline.prepared_before_run}};
    if(!overlap){
        DagNpuRunObservation observation{};eo_device_probe_observation(&observation);
        result.timeline["run_store_begin_ns"]=observation.run_begin_ns;result.timeline["run_store_end_ns"]=observation.run_end_ns;
        result.timeline["first_layer_read_begin_ns"]=observation.first_read_begin_ns;
        result.timeline["first_layer_read_end_ns"]=observation.first_read_end_ns;result.timeline["first_layers"]=observation.first_layers;
        result.timeline["job_epoch"]=observation.job_epoch;result.timeline["clear_epoch"]=observation.clear_epoch;
    }
#else
    (void)overlap;result.error="real SDK not compiled";
#endif
    return result;
}
bool EoSession::initialize() { return impl_->initialize(); }
void EoSession::shutdown() { impl_->shutdown(); }
bool EoSession::healthy() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->ready && !impl_->poisoned && !impl_->closed;
}
bool EoSession::fpga_residency_known() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
#ifdef HC_HAS_EO_SDK
    return impl_->ready && !impl_->poisoned && !impl_->closed && !ffttest_session_is_quarantined() &&
        (!impl_->experimental_dpr || impl_->initial_configuration_generation==hc_fpga_configuration_generation());
#else
    return false;
#endif
}
bool EoSession::configure_soft_model(std::string json_path,std::string raw_path) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if(impl_->ready || impl_->closed || impl_->owns_hardware || json_path.empty() || raw_path.empty())return false;
    impl_->soft_json=std::move(json_path);impl_->soft_raw=std::move(raw_path);return true;
}
bool EoSession::configure_fft_npu_window(bool enabled){
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if(impl_->ready||impl_->closed||impl_->owns_hardware||(enabled&&(!impl_->experimental_dpr||impl_->npu_timing||impl_->rp_phase_enabled)))return false;
    impl_->window_enabled=enabled;return true;
}
bool EoSession::configure_rp_phase_handoff(bool enabled){
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if(impl_->ready||impl_->closed||(enabled&&impl_->window_enabled))return false;
    impl_->rp_phase_enabled=enabled;return true;
}
bool EoSession::configure_rp_image_phases(bool enabled){
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if(impl_->ready||impl_->closed||(enabled&&!impl_->rp_phase_enabled))return false;
    impl_->rp_image_phases=enabled;return true;
}
bool EoSession::configure_lease_checkpoints(bool enabled){
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if(impl_->ready||impl_->closed||impl_->owns_hardware)return false;
    impl_->lease_checkpoints=enabled;return true;
}
bool EoSession::configure_npu_timing(bool enabled){
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if(impl_->ready||impl_->closed||impl_->owns_hardware||(enabled&&impl_->window_enabled))return false;
    impl_->npu_timing=enabled;return true;
}
bool EoSession::supports_soft_model() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return !impl_->soft_json.empty()&&!impl_->soft_raw.empty();
}
bool EoSession::configure_shared_device(std::string firmware_root){
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if(impl_->ready||impl_->closed||impl_->owns_hardware||(!impl_->experimental_dpr&&!impl_->npu_timing)||firmware_root.empty())return false;
    impl_->shared_mode=true;impl_->firmware_root=std::move(firmware_root);return true;
}
bool EoSession::shared_device()const{std::lock_guard<std::mutex> lock(impl_->mutex);return impl_->shared_mode;}
FpgaDriverResult EoSession::configure(const ReconfigurationRequest& request,const std::string& basename,
                                    uint64_t bytes,const std::string& sha256,const std::string& rm){
    const auto waiting=execution_clock_us();
    std::unique_lock<std::mutex> lock(impl_->mutex);FpgaDriverResult result;
#ifdef HC_HAS_EO_SDK
    impl_->wait_window_owner(lock,true);
#endif
    const auto stamp=[](){return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();};
    result.start_time_us=stamp();result.error_code=static_cast<int>(FpgaErrorCode::DRIVER_CONFIG_FAILED);
    result.timing.api_start_us=result.start_time_us;result.timing.shared_wait_us=result.start_time_us-waiting;
    result.timing.shared_domain="W3_GLOBAL_SESSION_LEASE_ENGINEERING_PROTECTION";
#ifdef HC_HAS_EO_SDK
    if(!impl_->ready||impl_->closed||impl_->poisoned||!impl_->shared_mode||
       basename.empty()||basename.size()>=128||basename=="."||basename==".."||
       basename.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")!=std::string::npos||
       sha256.size()!=64||sha256.find_first_not_of("0123456789abcdef")!=std::string::npos||!bytes||request.rp_id<0||request.rp_id>1||
       request.resource_id!=10+request.rp_id){
        result.error_message="invalid shared CONFIG/session";
    }else{
        int npu_context=0;
        if(hc_fpga_configuration_claim(impl_->experimental_dpr,&npu_context))result.error_message="shared configuration ownership unavailable";
        else{
            struct ConfigurationGuard{~ConfigurationGuard(){hc_fpga_configuration_release();}} configuration_guard;
            Bit bit{};strcpy(bit.filename,basename.c_str());strcpy(bit.sha,sha256.c_str());bit.bytes=bytes;bit.rp=request.rp_id;
            const std::string kind=rm=="FFT"?"fft":rm=="NMS"?"nms":rm=="ImageMake"?"imagemake":rm=="M2"?"m2":rm=="Bypass"?"bypass":"invalid";
            strcpy(bit.kind,kind.c_str());DagDprTiming timing{};
            result.success=kind!="invalid"&&!dag_shared_configure(&bit,impl_->firmware_root.c_str(),&timing);
            result.timing.configuration_prepare_us=timing.precheck_ns/1000;
            result.timing.configuration_load_call_us=timing.request_complete_ns/1000;
            result.timing.configuration_restore_us=timing.restore_ready_ns/1000;
            if(result.success)result.success=!hc_fpga_configuration_completed();
            result.experimental_npu_dpr=true;result.npu_session_at_config_submit=npu_context!=0;
            result.npu_call_active_at_config_submit=(npu_context&2)!=0;
            if(result.success)result.error_code=0;
            else{result.error_message=last_error();impl_->poisoned=true;result.buffers_quarantined=true;ffttest_session_quarantine();}
        }
    }
#else
    (void)request;(void)basename;(void)bytes;(void)sha256;(void)rm;
    result.error_message="real shared FPGA/EO adapter not compiled";
#endif
    result.end_time_us=stamp();result.timing.api_end_us=result.end_time_us;return result;
}
ExecutionResult EoSession::execute(const ExecutionRequest& request) {
    ExecutionTiming timing;
    auto result=impl_->execute(request,timing);
    timing.api_end_us=execution_clock_us();result.timing=std::move(timing);
    return result;
}
FpgaDriverResult EoSession::verify_residency(const ReconfigurationRequest& request,const std::string& rm){
    const auto waiting=execution_clock_us();std::unique_lock<std::mutex> lock(impl_->mutex);FpgaDriverResult result;
#ifdef HC_HAS_EO_SDK
    impl_->wait_window_owner(lock,rm!="FFT");std::shared_ptr<void> compute_lease;
    if(impl_->window_enabled&&impl_->handoff.is_open()&&request.rp_id==0&&rm=="FFT"){
        const int admission=dag_shared_compute_enter();
        if(admission==1)impl_->wait_window_owner(lock);
        else if(admission||hc_experimental_eo_fft_begin()){
            dag_shared_compute_leave();result.error_message="residency compute-window ownership rejected";return result;
        }else compute_lease=std::shared_ptr<void>(impl_.get(),[](void*){dag_shared_compute_leave();hc_experimental_eo_fft_end();});
    }
#endif
    result.start_time_us=execution_clock_us();result.timing.api_start_us=result.start_time_us;
    result.timing.shared_wait_us=result.start_time_us-waiting;result.timing.shared_domain="W3_GLOBAL_SESSION_LEASE_ENGINEERING_PROTECTION";
#ifdef HC_HAS_EO_SDK
    const std::string kind=rm=="FFT"?"fft":rm=="NMS"?"nms":rm=="M2"?"m2":rm=="ImageMake"?"imagemake":rm=="Bypass"?"bypass":"invalid";
    result.success=impl_->ready&&!impl_->closed&&!impl_->poisoned&&request.resource_id==10+request.rp_id&&request.rp_id>=0&&request.rp_id<2&&
        kind!="invalid"&&!dag_shared_matches(request.rp_id,kind.c_str());
    if(!result.success){impl_->poisoned=true;result.buffers_quarantined=true;ffttest_session_quarantine();}
#else
    (void)request;(void)rm;
#endif
    result.error_code=result.success?0:static_cast<int>(FpgaErrorCode::CONFIGURATION_MISMATCH);
    if(!result.success)result.error_message="resident load identity or local drain verification failed; no DPR/retry";
    result.end_time_us=execution_clock_us();result.timing.api_end_us=result.end_time_us;return result;
}
bool eo_sdk_available() {
#ifdef HC_HAS_EO_SDK
    return true;
#else
    return false;
#endif
}

bool register_eo_functions(ExecutionRegistry& registry, const EoMapping& mapping,
                            std::shared_ptr<EoSession> session) {
    struct Definition { int function; const char* name; std::vector<std::string> inputs, outputs; };
    const std::vector<Definition> definitions{
        {300, "eo.prepare", {}, {rgb, rgb}}, {310, "eo.imagemake", {rgb}, {c4}},
        {320, "eo.join_transfer", {c4, c4}, {token}},
        {321, "eo.join", {c4,c4}, {"eo.c4.i8.full"}},
        {322, "eo.input_upload", {"eo.c4.i8.full"}, {token}},
        {330, "eo.yolov5s.rawheads", {token}, {heads[0], heads[1], heads[2]}},
        {340, "eo.decode", {heads[0], heads[1], heads[2]}, {detections}},
        {350, "eo.nms", {detections}, {detections}}};
    for (const auto& definition : definitions) {
        std::vector<ParameterConstraint> parameters;
        if (definition.function == 300) parameters.push_back({"image_index", 0, 1});
        if (definition.function == 310) parameters.push_back({"half", 0, 1});
        if (!registry.add_function({definition.function, definition.name, contract, parameters,
                                    definition.inputs, definition.outputs})) return false;
    }
    if (!eo_sdk_available() || !session) return true;
    for (int function : {300, 310, 320, 321, 340, 350}) {
        if(mapping.formal_shared_device&&function==320)continue;
        if (!registry.add_implementation({function, NodeType::CPU, "dagtest-real-node-api",
            [session,private_cpu=mapping.formal_shared_device](const ExecutionRequest& request) {
#ifdef HC_HAS_EO_SDK
                if(private_cpu)return execute_private_cpu(request);
#endif
                return session->execute(request);
            },mapping.formal_shared_device})) return false;
        for (unsigned index = 0; index < 2; ++index)
            if (!registry.add_capability({mapping.cpu_resources[index], ResourceKind::CPU,
                    mapping.cpu_cores[index], -1, function, -1, mapping.formal_shared_device?
                        "cpu:"+std::to_string(mapping.cpu_cores[index]):"eo.shared-session-dma-cdma-npu", {}})) return false;
    }
    for (const auto& entry : eo_resident_compatibility(mapping)) {
        const auto role=mapping.rp_phase_handoff?(entry.function_id==310?RpHandoffRole::INDEPENDENT_WRITER:
            entry.function_id==350?RpHandoffRole::PARKABLE_SOURCE:RpHandoffRole::NONE):RpHandoffRole::NONE;
        if (!registry.add_implementation({entry.function_id, NodeType::FPGA, "dagtest-resident-rp", {},false,false,role}) ||
            !registry.add_capability({entry.resource_id, ResourceKind::DFX_RP, -1, entry.rp_id,
                entry.function_id, entry.bitstream_id, mapping.rp_phase_handoff?"eo.rp:"+std::to_string(entry.rp_id):"eo.shared-session-dma-cdma-npu", {}})) return false;
    }
    if (!registry.add_implementation({322,NodeType::NPU,mapping.npu_timing?"timed-input-upload-reference":"icraft-owned-input-upload",{}}) ||
        !registry.add_capability({mapping.npu_resource,ResourceKind::STATIC_NPU,-1,-1,322,-1,
                                  mapping.npu_timing?"npu.timing:20":mapping.fft_npu_window?"eo.npu.context":"eo.shared-session-dma-cdma-npu",{}})) return false;
    return registry.add_implementation({330, NodeType::NPU, mapping.npu_timing?"timed-hard640-reference":"icraft-3.6.2-static-buyi", {}}) &&
        registry.add_capability({mapping.npu_resource, ResourceKind::STATIC_NPU, -1, -1,
            330, -1, mapping.npu_timing?"npu.timing:20":mapping.fft_npu_window?"eo.npu.context":"eo.shared-session-dma-cdma-npu", {}});
}

std::vector<RpCompatibilityEntry> eo_resident_compatibility(const EoMapping& mapping) {
    return {{mapping.image_resource, 1, 310, mapping.formal_shared_device?201:1},
            {mapping.nms_resource, 0, 350, mapping.formal_shared_device?101:1}};
}

TaskTemplate build_eo_task(const EoMapping& mapping) {
    TaskTemplate task{};
    task.task_id = "eo-yolov5s-seven-node-v2";
    task.task_priority = 2;
    task.criticality = Criticality::HI;
    task.period_us = mapping.period_us;
    task.deadline_us = mapping.deadline_us;
    task.offset_us = mapping.offset_us;
    task.max_active_jobs = 1;
    const std::array<const char*, 7> names{{"Prepare", "ImageMake_0", "ImageMake_1", "JoinTransfer", "NPU", "Decode", "NMS"}};
    const std::array<int, 7> functions{{300,310,310,320,330,340,350}};
    for (unsigned index = 0; index < names.size(); ++index) {
        NodeTemplate node{};
        node.task_id = task.task_id;
        node.node_id = names[index];
        node.function_id = functions[index];
        const unsigned worker = index == 2 ? 1 : 0;
        node.node_type = NodeType::CPU;
        node.assigned_resource_id = mapping.cpu_resources[worker];
        node.assigned_cpu_core = mapping.cpu_cores[worker];
        if (index == 4) { node.node_type = NodeType::NPU; node.assigned_resource_id = mapping.npu_resource; }
        else if ((index == 1 && mapping.fpga_image[0]) || (index == 2 && mapping.fpga_image[1])) {
            node.node_type = NodeType::FPGA; node.assigned_resource_id = mapping.image_resource;
            node.assigned_region_id = 1; node.configuration_id = 1;
        } else if (index == 6 && mapping.fpga_nms) {
            node.node_type = NodeType::FPGA; node.assigned_resource_id = mapping.nms_resource;
            node.assigned_region_id = 0; node.configuration_id = 1;
        }
        task.nodes.push_back(std::move(node));
    }
    for (const auto& edge : std::vector<std::pair<unsigned, unsigned>>{{0,1},{0,2},{1,3},{2,3},{3,4},{4,5},{5,6}}) {
        task.edges.emplace_back(names[edge.first], names[edge.second]);
        task.nodes[edge.first].successors.push_back(names[edge.second]);
        task.nodes[edge.second].predecessors.push_back(names[edge.first]);
    }
    return task;
}

std::unordered_map<std::string, std::shared_ptr<const ExecutionPayload>> bind_eo_payloads(unsigned image_index) {
    if (image_index > 1) throw std::invalid_argument("EO supports frozen image indices 0 and 1");
    std::unordered_map<std::string, std::shared_ptr<BufferStorage>> storage;
    const auto buffer = [&](const std::string& name, uint64_t bytes, const std::string& format, BufferAccess access) {
        auto& value = storage[name];
        if (!value) value = std::make_shared<BufferStorage>(bytes);
        return BufferView{name, format, value, 0, bytes, access};
    };
    const auto create = [&] {
        auto payload = std::make_shared<InvocationPayload>();
        payload->contract_version = contract;
        return payload;
    };
    std::unordered_map<std::string, std::shared_ptr<const ExecutionPayload>> result;
    auto prepare = create();
    prepare->parameters["image_index"] = image_index;
    for (unsigned half = 0; half < 2; ++half) {
        const auto name = "rgb" + std::to_string(half);
        prepare->outputs.push_back(buffer(name, 614400, rgb, BufferAccess::WRITE));
        auto image = create();
        image->parameters["half"] = half;
        image->inputs.push_back(buffer(name, 614400, rgb, BufferAccess::READ));
        image->outputs.push_back(buffer("c4-" + std::to_string(half), 819200, c4, BufferAccess::WRITE));
        result["ImageMake_" + std::to_string(half)] = image;
    }
    result["Prepare"] = prepare;
    auto join = create();
    for (unsigned half = 0; half < 2; ++half)
        join->inputs.push_back(buffer("c4-" + std::to_string(half), 819200, c4, BufferAccess::READ));
    join->outputs.push_back(buffer("resident", 16, token, BufferAccess::WRITE));
    result["JoinTransfer"] = join;
    auto npu = create(), decode = create(), nms = create();
    npu->inputs.push_back(buffer("resident", 16, token, BufferAccess::READ));
    for (unsigned index = 0; index < 3; ++index) {
        const auto name = "head" + std::to_string(index);
        npu->outputs.push_back(buffer(name, head_bytes[index], heads[index], BufferAccess::WRITE));
        decode->inputs.push_back(buffer(name, head_bytes[index], heads[index], BufferAccess::READ));
    }
    decode->outputs.push_back(buffer("candidates", 1008008, detections, BufferAccess::WRITE));
    nms->inputs.push_back(buffer("candidates", 1008008, detections, BufferAccess::READ));
    nms->outputs.push_back(buffer("kept", 1008008, detections, BufferAccess::WRITE));
    result["NPU"] = npu; result["Decode"] = decode; result["NMS"] = nms;
    return result;
}

TaskTemplate build_eo_formal_task(const EoMapping& mapping) {
    auto task = build_eo_task(mapping);
    const auto previous = task.edges;
    task.task_id = "hard_eo";
    task.edges.clear();
    for (auto& node : task.nodes) {
        node.task_id = task.task_id;
        node.predecessors.clear(); node.successors.clear();
        if (node.node_id == "JoinTransfer") { node.node_id = "Join"; node.function_id = 321; }
    }
    NodeTemplate upload{};
    upload.node_id = "InputUpload"; upload.task_id = task.task_id; upload.function_id = 322;
    upload.node_type = NodeType::NPU; upload.assigned_resource_id = mapping.npu_resource;
    upload.assigned_cpu_core = -1;
    task.nodes.push_back(upload);
    const auto connect = [&](std::string source,std::string target) {
        if (source == "JoinTransfer") source = "InputUpload";
        if (target == "JoinTransfer") target = "Join";
        task.edges.emplace_back(source,target);
        for (auto& node : task.nodes) {
            if (node.node_id == source) node.successors.push_back(target);
            if (node.node_id == target) node.predecessors.push_back(source);
        }
    };
    for (const auto& edge : previous) connect(edge.first,edge.second);
    connect("Join","InputUpload");
    return task;
}

std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>> bind_eo_formal_payloads(unsigned image) {
    auto payloads = bind_eo_payloads(image);
    const auto original = std::dynamic_pointer_cast<const InvocationPayload>(payloads.at("JoinTransfer"));
    auto join = std::make_shared<InvocationPayload>(*original);
    auto upload = std::make_shared<InvocationPayload>();
    upload->contract_version = contract;
    auto joined = std::make_shared<BufferStorage>(1638400);
    join->outputs = {{"joined-PS","eo.c4.i8.full",joined,0,1638400,BufferAccess::WRITE}};
    upload->inputs = {{"joined-PS","eo.c4.i8.full",joined,0,1638400,BufferAccess::READ}};
    upload->outputs = original->outputs;
    payloads.erase("JoinTransfer"); payloads["Join"] = join; payloads["InputUpload"] = upload;
    return payloads;
}

std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>
bind_eo_private_payloads(unsigned image,const std::string& output){
#ifdef HC_HAS_EO_SDK
    auto context=std::make_shared<EoCpuContext>();char error[512]{};const DagConfig config{output.c_str(),0,0};
    context->runtime=dag_create(&config,error,sizeof error);
    if(!context->runtime)throw std::runtime_error(error);
    if(dag_job_begin(context->runtime,1,0,0))throw std::runtime_error(dag_error(context->runtime));
    auto payloads=bind_eo_formal_payloads(image);
    for(auto& entry:payloads){auto payload=std::make_shared<InvocationPayload>(*std::dynamic_pointer_cast<const InvocationPayload>(entry.second));
        payload->application_context=context;
        payload->trace_tags["cpu_preemption"]="ROW_SAFEPOINTS_OPAQUE_OPENCV_CALLS_NOT_WCET_CERTIFIED";
        entry.second=payload;
    }
    return payloads;
#else
    (void)image;(void)output;throw std::runtime_error("real private EO CPU nodes require localized OpenCV/EO build");
#endif
}

namespace {
constexpr const char* soft_contract = "soft-eo-graph-v1";
constexpr const char* soft_detections = "soft-eo.b1.detections.abi1";
ExecutionResult soft_cpu_execute(const ExecutionRequest& request) {
    static_assert(sizeof(B1Detection)==20,"soft EO detection ABI");
    const auto data = std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
    if (!data || data->begin!=0 || data->end!=1) return failure("soft EO is a single image, not a hard-EO half or CSA Batch");
    const auto read = [&](unsigned index) {
        const auto& view=data->inputs.at(index);
        std::vector<uint8_t> bytes(view.length);
        if (!view.storage->read(view.offset,bytes.data(),bytes.size())) throw std::runtime_error("soft EO Buffer read");
        return bytes;
    };
    const auto write = [&](const void* bytes,std::size_t length) {
        const auto& view=data->outputs.at(0);
        if (view.length!=length || !view.storage->write(view.offset,bytes,length)) throw std::runtime_error("soft EO output extent/write");
    };
    if (request.target.function_id==400) {
#ifdef HC_HAS_EO_SDK
        CpuWorker::checkpoint();
        auto encoded=read(0);
        if (encoded.empty() || encoded.size()>8388608) return failure("soft JPEG extent outside frozen input contract");
        const auto pixels=cv::imdecode(encoded,cv::IMREAD_COLOR|cv::IMREAD_IGNORE_ORIENTATION);
        CpuWorker::checkpoint();
        if (pixels.cols!=1920 || pixels.rows!=1080 || pixels.type()!=CV_8UC3)
            return failure("soft EO requires a decoded 1920x1080 BGR image");
        std::vector<uint8_t> wide(1802240);
        for(unsigned row=0;row<352;++row) for(unsigned column=0;column<640;++column) {
            if(column==0)CpuWorker::checkpoint();
            const auto* source=pixels.data+(12+3*row)*pixels.step+9*column;
            auto* target=wide.data()+8*(640*row+column);
            target[0]=source[0];target[1]=0;target[2]=source[1];target[3]=0;
            target[4]=source[2];target[5]=0;target[6]=target[7]=0;
        }
        write(wide.data(),wide.size());
#else
        return failure("soft JPEG decoder requires the localized OpenCV package");
#endif
    } else if (request.target.function_id==410) {
        auto input=read(0);
        if (input.size()!=1802240) return failure("soft ImageMake requires 640x352 B/G/R/0 signed16, not 640x640 RGB halves");
        std::vector<uint8_t> tensor(901120);
        for (std::size_t index=0;index<tensor.size();++index) {
            if (index%2560==0) CpuWorker::checkpoint();
            const unsigned lane=index%4;
            const auto value=static_cast<int16_t>(input[2*index]|static_cast<unsigned>(input[2*index+1])<<8);
            tensor[index]=static_cast<uint8_t>(soft_imagemake_quantize(value,lane==3?0:128,lane==3?0:1016));
        }
        write(tensor.data(),tensor.size());
    } else if (request.target.function_id==441 || request.target.function_id==450) {
        auto input=read(0);
        if (input.size()!=8+8192*sizeof(B1Detection)) return failure("soft candidate ABI extent mismatch");
        uint64_t count=0;std::memcpy(&count,input.data(),8);
        if(count>8192)return failure("soft candidates overflow; truncation forbidden");
        std::vector<B1Detection> candidates(count);
        if(count)std::memcpy(candidates.data(),input.data()+8,count*sizeof(B1Detection));
        for(std::size_t index=0;index<count;++index)
            if(!std::isfinite(candidates[index].score) || candidates[index].score<.25f ||
               (index && (candidates[index].score>candidates[index-1].score ||
                (candidates[index].score==candidates[index-1].score && candidates[index].index<=candidates[index-1].index))))
                return failure("soft candidates do not satisfy frozen score/index ordering");
        if(request.target.function_id==441) {
            std::vector<B1Box> boxes(count);
            for(std::size_t index=0;index<count;++index)boxes[index]=candidates[index].box;
            std::array<uint32_t,256> mask{};
            if(count && soft_b1_nms_oracle(boxes.data(),count,16384,0,mask.data()))return failure("soft mask computation failed");
            std::vector<uint8_t> output(1032);std::memcpy(output.data(),&count,8);std::memcpy(output.data()+8,mask.data(),1024);
            write(output.data(),output.size());
        } else {
            const auto encoded_mask=read(1);
            uint64_t mask_count=0;
            if(encoded_mask.size()!=1032)return failure("soft mask ABI extent mismatch");
            std::memcpy(&mask_count,encoded_mask.data(),8);
            if(mask_count!=count)return failure("soft mask/candidate identity mismatch");
            struct Result {uint32_t original_index,cls;float score;uint16_t model[4];uint32_t source[4];};
            static_assert(sizeof(Result)==36,"frozen soft result ABI");
            std::array<uint32_t,256> mask{};std::memcpy(mask.data(),encoded_mask.data()+8,1024);
            for(std::size_t index=count;index<8192;++index)
                if(mask[index/32]&(1u<<(index%32)))return failure("soft mask selects an out-of-range candidate");
            std::vector<uint8_t> output(8+8192*sizeof(Result));uint64_t kept=0;
            for(std::size_t index=0;index<count;++index) {
                if(index%256==0)CpuWorker::checkpoint();
                if(!(mask[index/32]&(1u<<(index%32))))continue;
                const auto& detection=candidates[index];const auto& box=detection.box;
                const Result result{detection.index,box.cls,detection.score,{box.x0,box.y0,box.x1,box.y1},
                    {3u*box.x0,3u*box.y0+12,3u*box.x1,3u*box.y1+12}};
                std::memcpy(output.data()+8+kept*sizeof(Result),&result,sizeof(result));++kept;
            }
            std::memcpy(output.data(),&kept,8);write(output.data(),output.size());
        }
    } else {
        std::vector<B1Detection> boxes(8192);
        std::size_t count=0;
        if (request.target.function_id==430) {
            std::array<std::vector<uint8_t>,3> raw{{read(0),read(1),read(2)}};
            if (raw[0].size()!=1351680 || raw[1].size()!=337920 || raw[2].size()!=84480)
                return failure("soft EO requires the 80-class 384-channel C32 heads, not hard-EO heads");
            const int8_t* heads_in[3]{reinterpret_cast<const int8_t*>(raw[0].data()),
                reinterpret_cast<const int8_t*>(raw[1].data()),reinterpret_cast<const int8_t*>(raw[2].data())};
            if (soft_b1_decode(heads_in,boxes.data(),boxes.size(),&count,.25f))
                return failure("soft EO frozen decode failed");
        } else if (request.target.function_id==440) {
            auto input=read(0);
            uint64_t candidates=0;
            if (input.size()!=8+8192*sizeof(B1Detection)) return failure("soft EO candidates Buffer extent");
            std::memcpy(&candidates,input.data(),8);
            if (!candidates || candidates>8192) return failure("soft EO NMS requires 1..8192 candidates; no truncation");
            count=static_cast<std::size_t>(candidates);
            std::memcpy(boxes.data(),input.data()+8,count*sizeof(B1Detection));
            for (std::size_t index=0;index<count;++index)
                if (!std::isfinite(boxes[index].score) || boxes[index].score<.25f ||
                    (index && (boxes[index].score>boxes[index-1].score ||
                     (boxes[index].score==boxes[index-1].score && boxes[index].index<=boxes[index-1].index))))
                    return failure("soft EO candidates must retain frozen score/index ordering");
            std::vector<B1Box> geometry(count);
            for (std::size_t index=0;index<count;++index) geometry[index]=boxes[index].box;
            std::vector<uint32_t> mask((count+31)/32);
            if (soft_b1_nms_oracle(geometry.data(),count,16384,0,mask.data())) return failure("soft EO class-aware integer NMS failed");
            std::vector<B1Detection> kept;
            for (std::size_t index=0;index<count;++index) if (mask[index/32]&(1u<<(index%32))) kept.push_back(boxes[index]);
            boxes=std::move(kept);
            count=boxes.size();
        } else return failure("soft EO function is not a bound CPU implementation");
        std::vector<uint8_t> output(8+8192*sizeof(B1Detection));
        const uint64_t stored_count=count;
        std::memcpy(output.data(),&stored_count,8);
        if (count) std::memcpy(output.data()+8,boxes.data(),count*sizeof(B1Detection));
        write(output.data(),output.size());
    }
    ExecutionResult result;
    result.status=ExecutionStatus::SUCCEEDED;
    result.completed_frames=1;
    return result;
}
}

bool register_soft_eo_cpu_functions(ExecutionRegistry& registry,const EoMapping& mapping) {
    const std::vector<FunctionDefinition> definitions{
        {400,"soft-eo.prepare",soft_contract,{}, {"soft-eo.jpeg"},{"soft-eo.bgrx.s16"}},
        {410,"soft-eo.imagemake",soft_contract,{}, {"soft-eo.bgrx.s16"},{"soft-eo.c4.i8"}},
        {420,"soft-eo.yolov5s.352",soft_contract,{}, {"soft-eo.c4.i8"},
            {"soft-eo.c32.44x80","soft-eo.c32.22x40","soft-eo.c32.11x20"}},
        {430,"soft-eo.decode",soft_contract,{}, {"soft-eo.c32.44x80","soft-eo.c32.22x40","soft-eo.c32.11x20"},{soft_detections}},
        {440,"soft-eo.nms",soft_contract,{}, {soft_detections},{soft_detections}},
        {441,"soft-eo.nms-mask",soft_contract,{}, {soft_detections},{"soft-eo.keep-mask.u32"}},
        {450,"soft-eo.result",soft_contract,{}, {soft_detections,"soft-eo.keep-mask.u32"},{"soft-eo.results.abi1"}}};
    for (const auto& definition:definitions) if (!registry.add_function(definition)) return false;
    std::vector<int> implementations{410,430,440,441,450};
#ifdef HC_HAS_EO_SDK
    cv::setNumThreads(1);
    implementations.push_back(400);
#endif
    for (int function:implementations) {
        if (!registry.add_implementation({function,NodeType::CPU,"frozen-soft-eo-cpu",soft_cpu_execute,
            mapping.formal_shared_device||function==410||function==450})) return false;
        for (unsigned slot=0;slot<2;++slot)
            if (!registry.add_capability({mapping.cpu_resources[slot],ResourceKind::CPU,mapping.cpu_cores[slot],
                -1,function,-1,"cpu:"+std::to_string(mapping.cpu_cores[slot]),{}})) return false;
    }
    return true;
}

bool register_soft_eo_npu_function(ExecutionRegistry& registry,const EoMapping& mapping,
                                  std::shared_ptr<EoSession> session) {
    if(!eo_sdk_available() || !session || (!mapping.npu_timing&&!session->supports_soft_model()))return false;
    if(mapping.formal_shared_device&&(!registry.add_implementation({410,NodeType::FPGA,"rptest-real-352-Writer",{},false,false,
           mapping.rp_image_phases?RpHandoffRole::INDEPENDENT_WRITER:RpHandoffRole::NONE})||
       !registry.add_capability({mapping.image_resource,ResourceKind::DFX_RP,-1,1,410,201,
           mapping.rp_image_phases?"eo.rp:1":"eo.shared-session-dma-cdma-npu",{}})))return false;
    if(mapping.formal_shared_device&&(!registry.add_implementation({441,NodeType::FPGA,"rptest-class-aware-mask-q15-16384",{}})||
       !registry.add_capability({mapping.nms_resource,ResourceKind::DFX_RP,-1,0,441,101,"eo.shared-session-dma-cdma-npu",{}})))return false;
    return registry.add_implementation({420,NodeType::NPU,mapping.npu_timing?"timed-soft352-reference":"icraft-3.6.2-dual-resident-soft352",{}}) &&
        registry.add_capability({mapping.npu_resource,ResourceKind::STATIC_NPU,-1,-1,420,-1,
                                mapping.npu_timing?"npu.timing:20":mapping.fft_npu_window?"eo.npu.context":"eo.shared-session-dma-cdma-npu",{}});
}

TaskTemplate build_soft_eo_task(const EoMapping& mapping) {
    TaskTemplate task{};
    task.task_id="soft-eo-rptest-640x352-v1";
    task.task_priority=3;
    task.criticality=Criticality::LO;
    task.period_us=mapping.period_us;task.deadline_us=mapping.deadline_us;task.offset_us=mapping.offset_us;
    task.max_active_jobs=1;
    const std::array<const char*,5> names{{"E0_PREPARE","E1_IMAGEMake","E2_NPU","E3_DECODE","E4_NMS"}};
    for (unsigned index=0;index<names.size();++index) {
        NodeTemplate node{};
        node.node_id=names[index];node.task_id=task.task_id;node.function_id=400+10*static_cast<int>(index);
        const unsigned slot=index%2;
        node.node_type=NodeType::CPU;node.assigned_resource_id=mapping.cpu_resources[slot];node.assigned_cpu_core=mapping.cpu_cores[slot];
        if (index==2) { node.node_type=NodeType::NPU;node.assigned_resource_id=mapping.npu_resource; }
        else if ((index==1&&mapping.fpga_image[0])||(index==4&&mapping.fpga_nms)) {
            node.node_type=NodeType::FPGA;node.assigned_resource_id=index==1?mapping.image_resource:mapping.nms_resource;
            node.assigned_region_id=index==1?1:0;node.configuration_id=1;
        }
        if (index) { node.predecessors.push_back(names[index-1]);task.edges.emplace_back(names[index-1],names[index]); }
        if (index+1<names.size()) node.successors.push_back(names[index+1]);
        task.nodes.push_back(std::move(node));
    }
    return task;
}

TaskTemplate build_soft_eo_formal_task(const EoMapping& mapping) {
    auto task=build_soft_eo_task(mapping);task.task_id="soft_eo";
    for(auto& node:task.nodes) {
        node.task_id=task.task_id;
        if(node.node_id=="E4_NMS") {node.function_id=441;node.successors={"E5_RESULT"};}
    }
    NodeTemplate result{};result.node_id="E5_RESULT";result.task_id=task.task_id;
    result.node_type=NodeType::CPU;result.function_id=450;
    result.assigned_resource_id=mapping.cpu_resources[1];result.assigned_cpu_core=mapping.cpu_cores[1];
    result.predecessors={"E4_NMS"};task.nodes.push_back(result);
    task.edges.emplace_back("E4_NMS","E5_RESULT");return task;
}

std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>
bind_soft_eo_formal_payloads(std::shared_ptr<BufferStorage> encoded_image) {
    if(!encoded_image || !encoded_image->capacity() || encoded_image->capacity()>8388608)
        throw std::invalid_argument("soft EO requires an owned encoded image within the frozen extent");
    std::map<std::string,std::shared_ptr<BufferStorage>> buffers{{"jpeg",encoded_image}};
    const auto view=[&](std::string name,std::string format,uint64_t bytes,BufferAccess access) {
        auto& storage=buffers[name];if(!storage)storage=std::make_shared<BufferStorage>(bytes);
        return BufferView{name,format,storage,0,bytes,access};
    };
    std::vector<std::shared_ptr<InvocationPayload>> stages;
    for(unsigned index=0;index<6;++index) {
        auto payload=std::make_shared<InvocationPayload>();payload->contract_version=soft_contract;
        stages.push_back(std::move(payload));
    }
    stages[0]->inputs={view("jpeg","soft-eo.jpeg",encoded_image->capacity(),BufferAccess::READ)};
    const auto edge=[&](unsigned producer,unsigned consumer,std::string name,std::string format,uint64_t bytes) {
        stages[producer]->outputs.push_back(view(name,format,bytes,BufferAccess::WRITE));
        stages[consumer]->inputs.push_back(view(name,format,bytes,BufferAccess::READ));
    };
    edge(0,1,"wide","soft-eo.bgrx.s16",1802240);edge(1,2,"tensor","soft-eo.c4.i8",901120);
    edge(2,3,"head0","soft-eo.c32.44x80",1351680);
    edge(2,3,"head1","soft-eo.c32.22x40",337920);edge(2,3,"head2","soft-eo.c32.11x20",84480);
    edge(3,4,"candidates",soft_detections,163848);
    stages[5]->inputs.push_back(view("candidates",soft_detections,163848,BufferAccess::READ));
    edge(4,5,"mask","soft-eo.keep-mask.u32",1032);
    stages[5]->outputs.push_back(view("results","soft-eo.results.abi1",294920,BufferAccess::WRITE));
    const std::array<const char*,6> names{{"E0_PREPARE","E1_IMAGEMake","E2_NPU","E3_DECODE","E4_NMS","E5_RESULT"}};
    std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>> result;
    for(unsigned index=0;index<6;++index)result[names[index]]=stages[index];
    return result;
}

std::shared_ptr<EoReferenceData> EoReferenceData::load(const std::string& root_path,const std::string& manifest_path){
    const auto root=std::filesystem::canonical(root_path);
    std::ifstream stream(manifest_path);if(!stream)throw std::runtime_error("EO reference manifest missing");
    const auto document=nlohmann::json::parse(stream);
    if(document.at("schema")!="eo-reference-replay-v1"||document.at("batch")!=nlohmann::json::array({0,1}))
        throw std::runtime_error("EO reference version/Batch mismatch");
    auto data=std::make_shared<EoReferenceData>();
    const int manifest=open(manifest_path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);char hash[65]{};
    if(manifest<0)throw std::runtime_error("EO reference manifest access");
    const int hashed=sha256_fd(manifest,hash);close(manifest);if(hashed)throw std::runtime_error("EO reference manifest SHA");data->manifest_sha256=hash;
    for(const auto& item:document.at("assets").items()){
        const auto path=std::filesystem::canonical(root/item.value().at("path").get<std::string>());
        const auto relative=path.lexically_relative(root);if(relative.empty()||*relative.begin()=="..")throw std::runtime_error("EO reference path escape");
        const int descriptor=open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
        if(descriptor<0)throw std::runtime_error("EO reference asset unavailable");
        auto storage=BufferStorage::from_read_only_file(descriptor);
        const bool valid=storage&&storage->capacity()==item.value().at("bytes").get<uint64_t>()&&
            !sha256_fd(descriptor,hash)&&item.value().at("sha256")==hash&&storage->backing_unchanged();
        close(descriptor);if(!valid)throw std::runtime_error("EO reference identity/extent mismatch: "+item.key());
        storage->validity=BufferValidity::VALID;
        data->hashes_[item.key()]=hash;
        data->assets_.emplace(item.key(),std::move(storage));
    }
    return data;
}

void EoReferenceData::prepare(const std::string& output,bool preload_timing_outputs){
    if(prepared_)throw std::logic_error("EO references prepared once before experiment epoch");
#ifdef HC_HAS_EO_SDK
    const auto reference=[&](const std::string& node,const std::string& buffer,const std::string& key,uint64_t offset,uint64_t bytes){
        auto storage=assets_.at(key);if(offset>storage->capacity()||bytes>storage->capacity()-offset)throw std::runtime_error("EO reference slice outside asset");
        inputs_[node+"/"+buffer]={buffer,"",storage,offset,bytes,BufferAccess::READ};
    };
    for(unsigned half=0;half<2;++half){
        reference("ImageMake_"+std::to_string(half),"rgb"+std::to_string(half),"hard_rgb",half*614400,614400);
        reference("Join","c4-"+std::to_string(half),"hard_tensor",half*819200,819200);
    }
    reference("InputUpload","joined-PS","hard_tensor",0,1638400);
    for(unsigned index=0;index<3;++index){
        reference("Decode","head"+std::to_string(index),"hard_head"+std::to_string(index),0,head_bytes[index]);
        const uint64_t bytes=std::array<uint64_t,3>{{1351680,337920,84480}}[index];
        reference("E3_DECODE","head"+std::to_string(index),"soft_head"+std::to_string(index),0,bytes);
    }
    reference("E0_PREPARE","jpeg","soft_image",0,assets_.at("soft_image")->capacity());
    reference("E1_IMAGEMake","wide","soft_wide",0,1802240);
    reference("E2_NPU","tensor","soft_tensor",0,901120);
    const auto seal=[&](const std::string& name,const BufferView& view){
        const int descriptor=static_cast<int>(syscall(SYS_memfd_create,"eo-reference",MFD_CLOEXEC|MFD_ALLOW_SEALING));
        if(descriptor<0)throw std::runtime_error("EO reference memfd");
        std::vector<uint8_t> bytes(view.length);bool valid=view.storage->read(view.offset,bytes.data(),bytes.size());
        size_t written=0;while(valid&&written<bytes.size()){
            const auto count=::write(descriptor,bytes.data()+written,bytes.size()-written);
            if(count<0&&errno==EINTR)continue;if(count<=0){valid=false;break;}written+=count;
        }
        valid=valid&&!fcntl(descriptor,F_ADD_SEALS,F_SEAL_WRITE|F_SEAL_GROW|F_SEAL_SHRINK|F_SEAL_SEAL);
        char hash[65]{};valid=valid&&!sha256_fd(descriptor,hash);
        auto storage=valid?BufferStorage::from_sealed_file(descriptor):nullptr;close(descriptor);
        if(!storage)throw std::runtime_error("EO derived reference seal failed");storage->validity=BufferValidity::VALID;assets_[name]=storage;hashes_[name]=hash;return storage;
    };
    const auto execute=[&](std::shared_ptr<const ExecutionPayload> payload,int function,bool hard){
        ExecutionRequest request;request.payload=std::move(payload);request.target.function_id=function;request.target.cpu_core=sched_getcpu();
        const auto result=hard?execute_private_cpu(request):soft_cpu_execute(request);
        if(result.status!=ExecutionStatus::SUCCEEDED)throw std::runtime_error("EO reference CPU derivation failed: "+result.error_message);
    };
    if(preload_timing_outputs)for(const auto& model:std::vector<std::string>{"hard","soft"})for(unsigned head=0;head<3;++head){
        const auto key=model+"_head"+std::to_string(head);auto original=assets_.at(key);
        auto frozen=seal(key,{key,"",original,0,original->capacity(),BufferAccess::READ});
        for(auto& entry:inputs_)if(entry.second.storage==original)entry.second.storage=frozen;
    }
    auto hard=bind_eo_private_payloads(0,output);execute(hard.at("Prepare"),300,true);
    auto decode=std::make_shared<InvocationPayload>(*std::dynamic_pointer_cast<const InvocationPayload>(hard.at("Decode")));
    for(auto& view:decode->inputs){const auto& saved=inputs_.at("Decode/"+view.buffer_id);view.storage=saved.storage;view.offset=saved.offset;}
    execute(decode,340,true);seal("hard_candidates",decode->outputs.at(0));
    reference("NMS","candidates","hard_candidates",0,1008008);
    auto soft=bind_soft_eo_formal_payloads(assets_.at("soft_image"));
    auto soft_decode=std::make_shared<InvocationPayload>(*std::dynamic_pointer_cast<const InvocationPayload>(soft.at("E3_DECODE")));
    for(auto& view:soft_decode->inputs){const auto& saved=inputs_.at("E3_DECODE/"+view.buffer_id);view.storage=saved.storage;view.offset=saved.offset;}
    execute(soft_decode,430,false);seal("soft_candidates",soft_decode->outputs.at(0));
    reference("E4_NMS","candidates","soft_candidates",0,163848);
    reference("E5_RESULT","candidates","soft_candidates",0,163848);
    auto mask=std::make_shared<InvocationPayload>(*std::dynamic_pointer_cast<const InvocationPayload>(soft.at("E4_NMS")));
    mask->inputs[0].storage=assets_.at("soft_candidates");execute(mask,441,false);seal("soft_mask",mask->outputs.at(0));
    reference("E5_RESULT","mask","soft_mask",0,1032);
    prepared_=true;
#else
    (void)output;(void)preload_timing_outputs;throw std::runtime_error("real EO CPU reference preparation requires localized SDK/OpenCV");
#endif
}

void EoReferenceData::bind(int task,std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>& payloads) const{
    const auto started=execution_clock_us();
    if(!prepared_||(task!=0&&task!=2&&task!=3))throw std::logic_error("EO reference initialization/task mismatch");
    for(auto& entry:payloads){
        auto payload=std::make_shared<InvocationPayload>(*std::dynamic_pointer_cast<const InvocationPayload>(entry.second));
        nlohmann::json identities=nlohmann::json::array();
        if(payload->begin!=0||payload->end!=1||(task==0&&entry.first=="Prepare"&&payload->parameters.at("image_index")!=0))
            throw std::runtime_error("EO references apply only to the registered image and single-image Batch");
        for(auto& view:payload->inputs){
            const auto found=inputs_.find(entry.first+"/"+view.buffer_id);
            if(found==inputs_.end()){if(task==0&&entry.first=="NPU"&&view.format==token)continue;throw std::runtime_error("EO reference input binding missing: "+entry.first+"/"+view.buffer_id);}
            if(view.length!=found->second.length)throw std::runtime_error("EO reference input extent differs");
            view.storage=found->second.storage;view.offset=found->second.offset;
            for(const auto& asset:assets_)if(asset.second==view.storage){identities.push_back({{"buffer",view.buffer_id},{"asset",asset.first},{"sha256",hashes_.at(asset.first)},
                {"format",view.format},{"offset",view.offset},{"bytes",view.length},{"batch_begin",payload->begin},{"batch_end",payload->end}});break;}
        }
        payload->reference_driven=true;
        payload->trace_tags["eo_mode"]="ReferenceReplay";payload->trace_tags["input_source"]="VERIFIED_READ_ONLY_EO_REFERENCE_OR_LIVE_NPU_INPUT_LEASE";
        payload->trace_tags["eo_reference_manifest_sha256"]=manifest_sha256;
        payload->trace_tags["eo_reference_inputs"]=identities.dump();
        payload->trace_tags["numerical_acceptance"]="NOT_END_TO_END_VALIDATION";
        entry.second=std::move(payload);
    }
    const auto root=task==0?"Prepare":"E0_PREPARE";
    auto initial=std::make_shared<InvocationPayload>(*std::dynamic_pointer_cast<const InvocationPayload>(payloads.at(root)));
    initial->trace_tags["eo_job_reference_binding_us"]=std::to_string(execution_clock_us()-started);
    payloads[root]=std::move(initial);
}

std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>> EoReferenceData::instantiate(int task,const std::string& output) const{
    auto payloads=task==0?bind_eo_private_payloads(0,output):bind_soft_eo_formal_payloads(assets_.at("soft_image"));
    bind(task,payloads);return payloads;
}

namespace {
struct EoTimingContext final:ApplicationExecutionContext {
    std::mutex mutex;std::string job;uint64_t upload_id{0};bool consumed{false};
};
}
void EoReferenceData::attach_timing_context(int task,std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>& payloads) const{
    if(!prepared_||(task!=0&&task!=2&&task!=3))throw std::logic_error("timer reference context not prepared");
    auto context=std::make_shared<EoTimingContext>();
    for(auto& entry:payloads){
        const auto data=std::dynamic_pointer_cast<const InvocationPayload>(entry.second);
        if((task==0&&(entry.first=="InputUpload"||entry.first=="NPU"))||(task!=0&&entry.first=="E2_NPU")){
            auto copy=std::make_shared<InvocationPayload>(*data);copy->application_context=context;entry.second=std::move(copy);
        }
    }
}
ExecutionResult EoReferenceData::timing_output(const ExecutionRequest& request) const{
    const auto data=std::dynamic_pointer_cast<const InvocationPayload>(request.payload);
    const auto context=data?std::dynamic_pointer_cast<EoTimingContext>(data->application_context):nullptr;
    if(!prepared_||!data||!context||data->begin!=0||data->end!=1)return failure("NPU timer reference context/Batch mismatch");
    const auto stream=data->trace_tags.find("task_stream_id");
    const bool hard=request.target.function_id==322||request.target.function_id==330;
    if(stream==data->trace_tags.end()||(hard?stream->second!="0":(stream->second!="2"&&stream->second!="3"))||
       data->contract_version!=(hard?contract:soft_contract))return failure("NPU timer model/task/input contract mismatch");
    std::lock_guard<std::mutex> lock(context->mutex);
    if(context->consumed||(!context->job.empty()&&context->job!=request.job_id))return failure("NPU timing context cannot cross Jobs or consume twice");
    const auto write=[&](size_t index,const void* bytes,size_t length){const auto& view=data->outputs.at(index);
        if(view.length!=length||!view.storage->write(view.offset,bytes,length))throw std::runtime_error("NPU timer output extent/write");};
    if(request.target.function_id==322&&request.node_id=="InputUpload"){
        if(context->upload_id||data->inputs.at(0).length!=1638400||data->outputs.size()!=1)return failure("NPU timing upload token contract");
        const uint64_t token_value[2]{request.request_id,1638400};write(0,token_value,sizeof token_value);
        context->job=request.job_id;context->upload_id=request.request_id;
    }else if((request.target.function_id==330&&request.node_id=="NPU")||(request.target.function_id==420&&request.node_id=="E2_NPU")){
        if(data->outputs.size()!=3)return failure("NPU timer expected three reference heads");
        if(hard){uint64_t token_value[2]{};const auto& view=data->inputs.at(0);
            if(!context->upload_id||view.length!=sizeof token_value||!view.storage->read(view.offset,token_value,sizeof token_value)||
               token_value[0]!=context->upload_id||token_value[1]!=1638400)return failure("NPU timer upload lease identity mismatch");
        }else if(data->inputs.at(0).length!=901120)return failure("Soft timer input extent");
        for(unsigned head=0;head<3;++head){const auto reference=assets_.at(std::string(hard?"hard":"soft")+"_head"+std::to_string(head));
            std::vector<uint8_t> bytes(reference->capacity());if(!reference->read(0,bytes.data(),bytes.size()))throw std::runtime_error("NPU timer reference unavailable");
            write(head,bytes.data(),bytes.size());
        }
        context->job=request.job_id;context->consumed=true;
    }else return failure("unregistered NPU timing node/function");
    ExecutionResult result;result.status=ExecutionStatus::SUCCEEDED;result.completed_frames=1;return result;
}
