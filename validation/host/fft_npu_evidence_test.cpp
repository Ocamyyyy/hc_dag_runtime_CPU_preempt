#include "applications/eo.h"
#include <iostream>
#include <stdexcept>

namespace {
void check(bool value,const char* message){if(!value)throw std::runtime_error(message);}
EoFftNpuProbeResult valid(){
    EoFftNpuProbeResult result;result.success=result.triggered=result.current_instance_verified=result.dma_busy_progress_verified=true;
    result.npu_run_ns=10;result.npu_complete_ns=50;result.layer_before_ns=20;result.mm2s_begin_ns=21;
    result.dma_complete_ns=40;result.layer_after_ns=41;result.layers_before=1;result.layers_after=4;result.expected_layers=72;
    result.timeline={{"job_epoch",2},{"clear_epoch",3},{"zero_verified",1},{"zero_layers",0},{"prepared_before_run",1},
        {"descriptor_prepare_end_ns",8},{"run_store_begin_ns",10},{"run_store_end_ns",11},
        {"callback_enter_ns",12},{"callback_acquired_ns",12},{"first_layer_read_begin_ns",13},
        {"first_layer_read_end_ns",14},{"mm2s_end_ns",22},
        {"fill_begin_ns",1},{"fill_end_ns",2},{"cache_device_begin_ns",3},{"cache_device_end_ns",4},
        {"dma_prepare_begin_ns",5},{"dma_prepare_end_ns",7}};
    result.busy_samples={{{"dma_before_ns",23},{"npu_begin_ns",24},{"npu_end_ns",25},{"dma_after_ns",26},
        {"status_before",0},{"status_after",0},{"layers",2}},
        {{"dma_before_ns",30},{"npu_begin_ns",31},{"npu_end_ns",32},{"dma_after_ns",33},
        {"status_before",0},{"status_after",0},{"layers",3}}};
    return result;
}
}
int main(){
    try{
        check(eo_probe_dma_busy_progress(valid()),"current cleared epoch and two busy-bracketed counter samples");
        auto result=valid();result.busy_samples.clear();check(!eo_probe_dma_busy_progress(result),"trusted flag or API overlap alone is insufficient");
        result=valid();result.busy_samples[1]["status_after"]=0x1002;check(!eo_probe_dma_busy_progress(result),"idle/completed DMA cannot witness compute progress");
        result=valid();result.busy_samples[1]["layers"]=2;check(!eo_probe_dma_busy_progress(result),"counter must advance");
        result=valid();result.busy_samples[1]["dma_after_ns"]=43;check(!eo_probe_dma_busy_progress(result),"sample outside DMA interval rejected");
        result=valid();result.timeline["zero_layers"]=72;check(!eo_probe_dma_busy_progress(result),"old inference counter rejected");
        result=valid();result.timeline["job_epoch"]=0;check(!eo_probe_dma_busy_progress(result),"missing epoch rejected");
        result=valid();result.current_instance_verified=false;check(!eo_probe_dma_busy_progress(result),"unverified current Run rejected");
        result=valid();result.timeline["descriptor_prepare_end_ns"]=15;check(!eo_probe_dma_busy_progress(result),"late preparation rejected");
        result=valid();result.timeline["run_store_begin_ns"]=9;check(!eo_probe_dma_busy_progress(result),"different Run identity rejected");
        result=valid();result.requested_frames=result.completed_frames=2;
        result.frames={{{"completed",1},{"mm2s_begin_ns",21},{"mm2s_end_ns",22},{"dma_complete_ns",27}},
                       {{"completed",1},{"mm2s_begin_ns",28},{"mm2s_end_ns",29},{"dma_complete_ns",40}}};
        result.busy_samples[0]["frame_index"]=0;result.busy_samples[1]["frame_index"]=1;
        check(eo_probe_dma_busy_progress(result),"whole train progress accepts different counts across individually constant short frames");
        result.busy_samples[1]["frame_index"]=0;
        check(!eo_probe_dma_busy_progress(result),"gap or wrong-frame evidence cannot masquerade as busy samples");
        result=valid();result.requested_frames=2;result.completed_frames=1;
        result.frames={{{"completed",1},{"mm2s_begin_ns",21},{"mm2s_end_ns",22},{"dma_complete_ns",40}}};
        check(!eo_probe_dma_busy_progress(result),"partial train cannot report success");
        std::cout<<"FFT_NPU_EVIDENCE_PASS synthetic records only; no hardware qualification\n";return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
