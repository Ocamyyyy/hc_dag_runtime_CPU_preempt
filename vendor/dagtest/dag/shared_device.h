#pragma once
#include "v2.h"
#include "dpr.h"
#ifdef __cplusplus
extern "C" {
#endif
int dag_shared_initialize(void);
int dag_shared_enable_lease_checkpoint(void);
int dag_shared_configure(const Bit *,const char *,DagDprTiming *);
int dag_shared_local_prepare(const Bit *,DagLocalDpr *);
int dag_shared_local_transfer(const Bit *,const char *,DagLocalDpr *);
int dag_shared_local_restore(const Bit *,DagLocalDpr *);
int dag_shared_fft_route(unsigned,unsigned);
int dag_shared_fft_resume(void);
int dag_shared_fft_current_mode(void);
typedef int (*DagFftPhaseHook)(void *,const unsigned char *,unsigned char *,unsigned);
void dag_shared_fft_phase_hook(DagFftPhaseHook,void *);
int dag_shared_fft_frame(const unsigned char *,unsigned char *,unsigned);
int dag_shared_m2_route(void);
int dag_shared_m2_frame(const unsigned char *,const unsigned char *,unsigned char *,unsigned,uint32_t *);
int dag_shared_ready(void);
int dag_shared_matches(unsigned,const char *);
void dag_shared_record(const char *,const char *);
int dag_shared_flush(int);
typedef struct {
 uint64_t dma_before_ns,npu_begin_ns,npu_end_ns,dma_after_ns;
 unsigned status_before,status_after,layers;
} DagFftNpuBusySample;
typedef struct {
 uint64_t run_begin_ns,run_end_ns,complete_ns,first_read_begin_ns,first_read_end_ns,job_epoch,clear_epoch;
 unsigned first_layers;
} DagNpuRunObservation;
void eo_device_probe_observation(DagNpuRunObservation *);
typedef struct {
 uint64_t arm_begin_ns,arm_ready_ns,route_begin_ns,route_end_ns,fill_begin_ns,fill_end_ns;
 uint64_t descriptor_prepare_begin_ns,descriptor_prepare_end_ns,zero_read_begin_ns,zero_read_end_ns;
 uint64_t cache_device_begin_ns,cache_device_end_ns,dma_prepare_begin_ns,dma_prepare_end_ns;
 uint64_t run_store_begin_ns,run_store_end_ns,callback_enter_ns,callback_acquired_ns,callback_exit_ns;
 uint64_t first_layer_read_begin_ns,first_layer_read_end_ns,s2mm_begin_ns,s2mm_end_ns,mm2s_end_ns;
 uint64_t cache_cpu_begin_ns,cache_cpu_end_ns,job_epoch,clear_epoch,arena_bytes,command_generation,configuration_generation;
 unsigned zero_layers,first_layers,zero_verified,prepared_before_run,current_instance_verified;
 char failure_stage[96];
} DagFftNpuProbeTimeline;
#define DAG_FFT_NPU_MAX_FRAMES 32
typedef struct {
 unsigned completed,layers_before,layers_after,busy_sample_count;
 uint64_t layer_before_ns,mm2s_begin_ns,dma_complete_ns,layer_after_ns,api_begin_ns,api_end_ns;
 DagFftNpuProbeTimeline timeline;
 DagFftNpuBusySample busy_samples[128];
} DagFftNpuFrame;
typedef struct {
 const unsigned char *input;
 unsigned char *output;
 unsigned bytes,mode,samples;
 unsigned triggered,completed,missed_window,layers_before,layers_after,expected_layers;
 uint64_t npu_run_ns,layer_before_ns,mm2s_begin_ns,dma_complete_ns,layer_after_ns;
 DagFftNpuProbeTimeline timeline;
 unsigned busy_sample_count,busy_progress_verified;
 DagFftNpuBusySample busy_samples[128];
 unsigned frame_count,completed_frames,recorded_frames;
 DagFftNpuFrame frames[DAG_FFT_NPU_MAX_FRAMES];
} DagFftNpuProbe;
int dag_shared_probe_fft(DagFftNpuProbe *);
int dag_shared_probe_arm(DagFftNpuProbe *);
int dag_shared_probe_disarm(DagFftNpuProbe *);
int dag_shared_probe_after_run(void *);
int dag_shared_probe_before_descriptor(void *);
int dag_shared_probe_run_allowed(void *);
int dag_shared_probe_reserves_arena(void *);
typedef void (*DagComputePhaseCallback)(void *,int);
int dag_shared_compute_hook(DagComputePhaseCallback,void *);
int dag_shared_compute_phase(int);
int dag_shared_compute_enter(void);
void dag_shared_compute_leave(void);
uint64_t dag_shared_fft_route_identity(void);
void dag_shared_operation(const char *,const char *,uint64_t,uint64_t,int);
void dag_shared_npu_observation(const char *,uint64_t,uint64_t,uint64_t,unsigned,unsigned);
typedef void (*DagCompletionObservation)(void *);
void dag_shared_completion_hook(DagCompletionObservation,void *);
void dag_shared_compute_completed(void);
int im_soft(const unsigned char *,unsigned char *,void *);
#ifdef __cplusplus
}
#endif
