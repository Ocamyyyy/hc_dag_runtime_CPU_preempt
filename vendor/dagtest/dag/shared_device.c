#include "shared_device.h"
#include "w3.h"
#include "nms.h"
#include <string.h>
#include <inttypes.h>
#include <unistd.h>
#include <pthread.h>

int dag_shared_load_partial(Hardware *,const Bit *,const Options *);
int dag_shared_transfer_only(Hardware *,const Bit *,const char *);
static Buffer fft_source,fft_destination;
static unsigned fft_samples;
static int fft_mode=-1;
static _Thread_local DagFftPhaseHook fft_phase_hook;
static _Thread_local void *fft_phase_owner;
void dag_shared_fft_phase_hook(DagFftPhaseHook callback,void *owner){fft_phase_hook=callback;fft_phase_owner=owner;}
int dag_shared_fft_current_mode(void){return fft_samples?fft_mode:-1;}
static int initialized;
static unsigned generations[2];
static char resident[2][16];
static FILE *operation_log;
static pthread_mutex_t probe_mutex=PTHREAD_MUTEX_INITIALIZER;
static DagFftNpuProbe *armed_probe;
static DagFftNpuProbe *prepared_probe;
static int probe_quarantined;
static _Thread_local DagFftNpuProbe *active_probe;
static _Thread_local int generic_compute;
static _Thread_local DagCompletionObservation completion_observer;
static _Thread_local void *completion_owner;
void dag_shared_completion_hook(DagCompletionObservation callback,void *owner){completion_observer=callback;completion_owner=owner;}
void dag_shared_compute_completed(void){if(completion_observer)completion_observer(completion_owner);}
static DagComputePhaseCallback compute_callback;
static void *compute_callback_owner;
static int compute_open;
static pthread_t compute_thread;
int dag_shared_compute_hook(DagComputePhaseCallback callback,void *owner){
 if(callback&&(armed_probe||compute_callback||!w3_current||w3_current->b.npu_pending))return -1;
 if(!callback&&dag_shared_compute_phase(0))return -1;
 compute_callback=callback;compute_callback_owner=owner;compute_thread=pthread_self();return 0;
}
int dag_shared_compute_phase(int open){
 if(!compute_callback)return 0;
 if(!pthread_equal(pthread_self(),compute_thread))return -1;
 if(open){
  if(__atomic_load_n(&compute_open,__ATOMIC_ACQUIRE))return 0;
  if(!w3_current||!w3_current->b.npu_pending||!w3_current->current_epoch||
     w3_current->last_clear_job!=w3_current->current_epoch||!w3_current->clear_software_zero||
     w3_current->input_verify_epoch!=w3_current->current_epoch)return -1;
  __atomic_store_n(&compute_open,1,__ATOMIC_RELEASE);compute_callback(compute_callback_owner,1);
 }else if(__atomic_load_n(&compute_open,__ATOMIC_ACQUIRE)){
  compute_callback(compute_callback_owner,0);__atomic_store_n(&compute_open,0,__ATOMIC_RELEASE);
 }
 return 0;
}
int dag_shared_compute_enter(void){
 if(!__atomic_load_n(&compute_open,__ATOMIC_ACQUIRE))return 1;
 if(generic_compute||armed_probe||probe_quarantined||!w3_current||!w3_current->b.npu_pending)return -1;
 generic_compute=1;
 if(dag_shared_ready()){generic_compute=0;return -1;}
 return 0;
}
void dag_shared_compute_leave(void){generic_compute=0;}
uint64_t dag_shared_fft_route_identity(void){
 if(!initialized||!fft_samples||!w3_current||strcmp(resident[0],"fft"))return 0;
 return ((uint64_t)generations[0]<<32)|((uint64_t)fft_samples<<16)|(w3_current->b.hw.p.control&65535u);
}
void dag_shared_record(const char *event_name,const char *detail){
 if(!operation_log)return;
 if(strncmp(event_name,"CONFIG_",7)&&strncmp(event_name,"RP_PHASE_",9)&&strncmp(event_name,"BACKEND_FRAME_",14)&&strncmp(event_name,"NPU_COMPUTE_WINDOW_",19)&&strncmp(event_name,"NPU_TURN_",9)&&strcmp(event_name,"MODEL_SELECTED")&&strcmp(event_name,"NPU_OUTPUTS_READY")&&strcmp(event_name,"L6_INPUT_VERIFIED")&&strcmp(event_name,"L6_OUTPUTS_CAPTURED"))return;
 flockfile(operation_log);
 fputs("{\"event\":",operation_log);json_quote(operation_log,event_name);
 fprintf(operation_log,",\"ns\":%" PRIu64 ",\"detail\":",w3_ns());json_quote(operation_log,detail);fputs("}\n",operation_log);
 if(!strncmp(event_name,"CONFIG_",7)){fflush(operation_log);fprintf(stderr,"%s %s\n",event_name,detail);fflush(stderr);}
 funlockfile(operation_log);
}
void dag_shared_operation(const char *name,const char *detail,uint64_t begin,uint64_t end,int rc){
 if(!operation_log)return;
 flockfile(operation_log);
 fputs("{\"event\":\"DEVICE_OPERATION_TIMING\",\"operation\":",operation_log);json_quote(operation_log,name);
 fputs(",\"detail\":",operation_log);json_quote(operation_log,detail);
 fprintf(operation_log,",\"begin_ns\":%" PRIu64 ",\"end_ns\":%" PRIu64 ",\"duration_ns\":%" PRIu64 ",\"rc\":%d}\n",begin,end,end>=begin?end-begin:0,rc);
 funlockfile(operation_log);
}
void dag_shared_npu_observation(const char *event,uint64_t begin,uint64_t end,uint64_t run,unsigned layers,unsigned expected){
 if(!operation_log)return;
 flockfile(operation_log);
 fprintf(operation_log,"{\"event\":\"%s\",\"begin_ns\":%" PRIu64 ",\"end_ns\":%" PRIu64 ",\"run_begin_ns\":%" PRIu64 ",\"layers\":%u,\"expected_layers\":%u,\"scope\":\"PS_STORE_OR_COUNTER_OBSERVATION_NOT_PURE_IP_BUSY\"}\n",event,begin,end,run,layers,expected);
 funlockfile(operation_log);
}
int dag_shared_flush(int final){
 if(!operation_log)return 0;
 if(final)fputs("{\"event\":\"FORMAL_DEVICE_LOG_FINAL\",\"complete\":true}\n",operation_log);
 int result=fflush(operation_log)||ferror(operation_log);
 if(final){if(fclose(operation_log))result=-1;operation_log=NULL;}
 return result?-1:0;
}

static int live(void){
 W3Context *context=w3_current;
 if(!context||context->failed||w3_valid_lease(context))return -1;
#if defined(__aarch64__)
 __asm__ volatile("dsb sy":::"memory");
#else
 __sync_synchronize();
#endif
 volatile uint32_t *gpio=context->b.gp[1];
 uint32_t first=gpio[0x80/4];
 if(!(first&1u))return errorf("shared MIG A calibration invalid");
 uint32_t second=gpio[0x41080/4];
#if defined(__aarch64__)
 __asm__ volatile("dsb sy":::"memory");
#else
 __sync_synchronize();
#endif
 return first==second&&(second&1u)?0:errorf("shared MIG mirrors differ or calibration invalid");
}
int dag_shared_ready(void){
 if(probe_quarantined||(armed_probe&&active_probe!=armed_probe))return -1;
 if(live())return -1;
 W3Context *context=w3_current;Hardware *hardware=&context->b.hw;
 const int compute_only=(active_probe||generic_compute)&&context->b.npu_pending;
 if((context->b.npu_pending&&!compute_only)||context->command.active||context->command.error||
    hardware->cache_device||(!hardware->clean&&!compute_only)||!hardware->input_drained||hardware->active||hardware->tainted||hardware->p.fault)return -1;
 uint32_t status,error,accepted,done,outstanding;
 if(dma_quiet(&hardware->p)||wait_gpio(&hardware->p,0x3c84,0x3c84)||
    cfg(&hardware->p,0xc4,0,0,&status)||cfg(&hardware->p,0xc8,0,0,&error)||
    cfg(&hardware->p,0xcc,0,0,&accepted)||cfg(&hardware->p,0xd0,0,0,&done)||cfg(&hardware->p,0xd4,0,0,&outstanding))return -1;
 return (status&0xb)==0xb&&!(status&0x314)&&!error&&!outstanding&&accepted==done?0:errorf("shared Writer/mailbox/CDC not locally drained");
}
int dag_shared_matches(unsigned partition,const char *kind){
 return initialized&&partition<2&&kind&&!strcmp(resident[partition],kind)&&!dag_shared_ready()?0:-1;
}
int dag_shared_local_prepare(const Bit *bit,DagLocalDpr *state){
 if(!initialized||!bit||!state||bit->rp!=0||strcmp(bit->kind,"nms")||strlen(bit->sha)!=64||!bit->bytes||state->prepared||live()||w3_current->b.npu_pending||
    w3_current->b.npu_core_initialized||strcmp(resident[1],"imagemake"))return -1;
 Hardware *hardware=&w3_current->b.hw;Protocol *protocol=&hardware->p;
 if(hardware->tainted||!hardware->active||!hardware->cache_device||protocol->active||(protocol->control&0xfbu)!=0x39u||dma_quiet(protocol)||
    cfg_expect(protocol,0x8c,IM_ID)||cfg_expect(protocol,0xec,WR_ID)||cfg_expect(protocol,0xc8,0))return -1;
 uint32_t rm,words,groups;
 if(cfg(protocol,0x80,0,0,&rm)||cfg(protocol,0xc4,0,0,&state->writer_status_before)||cfg(protocol,0xe0,0,0,&words)||
    cfg(protocol,0xe8,0,0,&groups)||(rm&0x30u)!=0x20u||!(state->writer_status_before&0x20u)||
    !((words==409600&&groups==204800)||(words==450560&&groups==225280)))return -1;
 state->peer_control=protocol->control;strcpy(state->peer_sha,hardware->loaded_sha[1]);
 strcpy(state->target_sha,bit->sha);state->target_bytes=bit->bytes;
 if(protocol->bus.write(protocol->bus.opaque,2,0,0))return -1;
 protocol->shadow&=~4u;
 if(protocol->bus.write(protocol->bus.opaque,1,0,protocol->shadow)||wait_gpio(protocol,1,0))return -1;
 state->prepare_ns=w3_ns();state->prepared=1;
 dag_shared_record("RP_PHASE_LOCAL_DPR_PREPARED_RP0_RP1_INPUT_DELIVERED",bit->filename);return 0;
}
int dag_shared_local_transfer(const Bit *bit,const char *firmware,DagLocalDpr *state){
 if(!state||!state->prepared||state->loaded||!bit||bit->rp!=0||strcmp(bit->kind,"nms")||
    strcmp(bit->sha,state->target_sha)||bit->bytes!=state->target_bytes)return -1;
 state->load_begin_ns=w3_ns();const int result=dag_shared_transfer_only(&w3_current->b.hw,bit,firmware);
 state->load_end_ns=w3_ns();if(result)return result;
 state->loaded=1;return 0;
}
int dag_shared_local_restore(const Bit *bit,DagLocalDpr *state){
 if(!state||!state->loaded||state->restored||!bit||bit->rp!=0||strcmp(bit->kind,"nms")||
    strcmp(bit->sha,state->target_sha)||bit->bytes!=state->target_bytes)return -1;
 Hardware *hardware=&w3_current->b.hw;Protocol *protocol=&hardware->p;
 if(protocol->control!=state->peer_control||strcmp(hardware->loaded_sha[1],state->peer_sha)||
    cfg_expect(protocol,0x8c,IM_ID)||cfg_expect(protocol,0xec,WR_ID)||cfg_expect(protocol,0xc8,0)||
    cfg(protocol,0xc4,0,0,&state->writer_status_after)||protocol->bus.write(protocol->bus.opaque,2,0,2)||
    wait_gpio(protocol,1,0)||dag_nms_readmit())return -1;
 hardware->loaded[0]=1;strcpy(hardware->loaded_sha[0],bit->sha);hardware->rp0_kind=!strcmp(bit->kind,"fft");
 strcpy(resident[0],bit->kind);++generations[0];fft_samples=0;
 state->restore_ns=w3_ns();state->restored=1;
 dag_shared_record("RP_PHASE_LOCAL_DPR_RESTORED_PEER_IDENTITY_PRESERVED",bit->filename);
 return w3_lease(w3_current,"LOCAL_RP0_DPR_RP1_WRITER_CONTEXT_RETAINED");
}
static int route(unsigned target){
 if(target>1||dag_shared_ready())return -1;
 Protocol *protocol=&w3_current->b.hw.p;uint32_t previous=protocol->control;
 return control(protocol,target,1,!!(previous&8),!!(previous&16),!!(previous&32),!!(previous&64),0)||
        control(protocol,target,0,!!(previous&8),!!(previous&16),!!(previous&32),!!(previous&64),0)||wait_gpio(protocol,0x70,target<<4);
}
int dag_shared_initialize(void){
 if(initialized||dag_shared_ready())return -1;
 Hardware *hardware=&w3_current->b.hw;
 if(alloc_buffer(&hardware->arena,&fft_source,"shared-FFT-input",16384)||
    alloc_buffer(&hardware->arena,&fft_destination,"shared-FFT-output",16384))return -1;
 char flags[32];
 if(read_text("/sys/class/fpga_manager/fpga0/flags",flags,sizeof flags)||
    (strcmp(flags,"1")&&strcmp(flags,"0x1")&&strcmp(flags,"00000001")))return errorf("partial flags readback failed");
 char path[PATH_MAX];
 if(path_join(path,sizeof path,w3_current->output,"formal_device.jsonl")||!(operation_log=fopen(path,"wx")))return -1;
 if(setvbuf(operation_log,NULL,_IOFBF,1048576)||dag_log_mode(1))return -1;
 initialized=1;
 return w3_lease(w3_current,"FORMAL_SHARED_DEVICE_BUFFERS_HELD_FLAGS_CONFIRMED_READ_ONLY");
}
int dag_shared_enable_lease_checkpoint(void){
 if(!initialized||dag_shared_ready())return -1;
 return w3_lease_checkpoint_enable(w3_current);
}
int dag_shared_configure(const Bit *bit,const char *firmware,DagDprTiming *timing){
 dag_shared_record("CONFIG_READY_CHECK_BEGIN",bit?bit->kind:"invalid");
 if(!initialized||!bit||!firmware||!timing||bit->rp<0||bit->rp>1||strlen(firmware)>=PATH_MAX||dag_shared_ready())return -1;
 memset(timing,0,sizeof *timing);uint64_t start=w3_ns();
 Options options={0};strcpy(options.bitstreams,firmware);strcpy(options.firmware,firmware);
 Hardware *hardware=&w3_current->b.hw;unsigned partition=(unsigned)bit->rp;
 timing->rp=partition;timing->precheck_ns=w3_ns()-start;
 uint64_t loading=w3_ns();
 dag_shared_record("CONFIG_READY_CHECK_COMPLETE",bit->kind);
 if(dag_shared_load_partial(hardware,bit,&options))goto failed;
 timing->request_complete_ns=w3_ns()-loading;timing->actual_loads=1;
 uint64_t restoring=w3_ns();
 dag_shared_record("CONFIG_RESTORE_BEGIN",bit->kind);
 if(partition){
  unsigned kind=!strcmp(bit->kind,"imagemake")?2:!strcmp(bit->kind,"m2")?1:0;
  if(control(&hardware->p,hardware->p.control&1,0,1,0,0,0,0)||
     wait_gpio(&hardware->p,0x380,0x80|(kind<<8))||cfg_expect(&hardware->p,0xec,WR_ID)||cfg_expect(&hardware->p,0xc8,0))goto failed;
  if(kind&&cfg_expect(&hardware->p,0x8c,kind==1?M2_ID:IM_ID))goto failed;
 }else{
  fft_samples=0;
  if(hardware->p.bus.write(hardware->p.bus.opaque,2,0,2)||wait_gpio(&hardware->p,1,0)||dag_nms_readmit())goto failed;
 }
 dag_shared_record("CONFIG_FINAL_READY_BEGIN",bit->kind);
 if(dag_shared_ready())goto failed;
 strcpy(resident[partition],bit->kind);timing->generation=++generations[partition];
 timing->restore_ready_ns=w3_ns()-restoring;timing->total_ns=w3_ns()-start;
 fprintf(operation_log,"{\"event\":\"FORMAL_CONFIG_RESTORED\",\"ns\":%" PRIu64 ",\"rp\":%u,\"rm\":\"%s\",\"sha256\":\"%s\",\"generation\":%u,\"total_ns\":%" PRIu64 ",\"independent_live_RM_ID\":false}\n",w3_ns(),partition,bit->kind,bit->sha,generations[partition],timing->total_ns);
 if(dag_shared_flush(0))goto failed;
 return w3_lease(w3_current,"FORMAL_CONFIG_RESTORED_BUFFERS_HELD");
failed:
 dag_shared_record("CONFIG_FAILED",bit->kind);
 resident[partition][0]=0;hardware->tainted=1;w3_current->failed=1;
 return errorf("CONFIG or target restore failed; isolation/lease/buffers retained; no automatic retry");
}
int dag_shared_fft_route(unsigned mode,unsigned samples){
 if(!initialized||mode>3||samples!=((mode&2)?4096u:2048u)||strcmp(resident[0],"fft")||route(0))return -1;
 Protocol *protocol=&w3_current->b.hw.p;
 if(fft_init(protocol,mode)||protocol->bus.write(protocol->bus.opaque,2,0,3))return -1;
 fft_samples=samples;fft_mode=(int)mode;return 0;
}
int dag_shared_fft_resume(void){
 if(!initialized||!fft_samples||strcmp(resident[0],"fft")||route(0))return -1;
 Protocol *protocol=&w3_current->b.hw.p;
 return protocol->bus.write(protocol->bus.opaque,2,0,3)||protocol->bus.read(protocol->bus.opaque,2,0)!=3;
}
static int fft_prepare_frame(const unsigned char *input,unsigned bytes){
 Hardware *hardware=&w3_current->b.hw;Protocol *protocol=&hardware->p;
 DagFftNpuProbeTimeline *timeline=active_probe?&active_probe->timeline:NULL;
 Buffer source=fft_source,destination=fft_destination;
 source.bytes=source.rounded=destination.bytes=destination.rounded=bytes;
 if(timeline)timeline->fill_begin_ns=w3_ns();
 if(buffer_upload(hardware,&source,input,0x51)||buffer_upload(hardware,&destination,NULL,0x96))return -1;
 if(timeline){timeline->fill_end_ns=w3_ns();timeline->cache_device_begin_ns=w3_ns();}
 if(cache_sync(hardware,0))return -1;
 if(timeline){timeline->cache_device_end_ns=w3_ns();timeline->dma_prepare_begin_ns=w3_ns();}
 if(dma_prepare(protocol,1)||dma_prepare(protocol,0))return -1;
 if(timeline)timeline->dma_prepare_end_ns=w3_ns();
 return 0;
}
static int probe_busy_samples(Protocol *protocol){
 DagFftNpuProbe *probe=active_probe;
 if(!probe||!w3_current->b.npu_pending)return 0;
 const uint64_t deadline=w3_ns()+(uint64_t)w3_current->timeout*1000000u;
 while(probe->busy_sample_count<128&&w3_ns()<deadline){
  DagFftNpuBusySample *sample=&probe->busy_samples[probe->busy_sample_count];
  sample->dma_before_ns=w3_ns();sample->status_before=protocol->bus.read(protocol->bus.opaque,0,0x34);
  if(sample->status_before&(DMA_ERR|8u|1u))return -1;
  if(sample->status_before&0x1002u)break;
  sample->npu_begin_ns=w3_ns();uint32_t layers;
  if(b1_runtime_read(&w3_current->b,0xc,&layers))return -1;
  sample->npu_end_ns=w3_ns();sample->layers=layers&65535u;
  sample->status_after=protocol->bus.read(protocol->bus.opaque,0,0x34);sample->dma_after_ns=w3_ns();
  if(sample->status_after&(DMA_ERR|8u|1u)||sample->layers>probe->expected_layers)return -1;
  ++probe->busy_sample_count;
  if(sample->status_after&0x1002u)break;
  for(unsigned index=0;index+1<probe->busy_sample_count;++index){
   const DagFftNpuBusySample *previous=&probe->busy_samples[index];
   if(!((previous->status_before|previous->status_after)&(DMA_ERR|8u|0x1003u))&&
      previous->layers<sample->layers&&sample->layers<probe->expected_layers){probe->busy_progress_verified=1;break;}
  }
  if(probe->busy_progress_verified)break;
  if(interrupted)return -1;
 }
 return 0;
}
static void generic_busy_sample(Protocol *protocol){
 if(!generic_compute)return;
 extern uint64_t eo_submit_ns;
 extern unsigned eo_expected_layers;
 const uint64_t before=w3_ns();
 const uint32_t status_before=protocol->bus.read(protocol->bus.opaque,0,0x34);
 __sync_synchronize();
 const uint64_t reading=w3_ns();
 const uint32_t layers=*(volatile uint32_t *)((unsigned char *)w3_current->b.gp[0]+0xc)&65535u;
 __sync_synchronize();
 const uint64_t observed=w3_ns();
 const uint32_t status_after=protocol->bus.read(protocol->bus.opaque,0,0x34);
 fprintf(operation_log,"{\"event\":\"NPU_COUNTER_DURING_FFT_DMA\",\"run_begin_ns\":%" PRIu64 ",\"dma_before_ns\":%" PRIu64 ",\"read_begin_ns\":%" PRIu64 ",\"read_end_ns\":%" PRIu64 ",\"dma_after_ns\":%" PRIu64 ",\"status_before\":%u,\"status_after\":%u,\"layers\":%u,\"expected_layers\":%u,\"scope\":\"RAW_READ_NO_SDK_COUNTER_STATE_MUTATION\"}\n",eo_submit_ns,before,reading,observed,w3_ns(),status_before,status_after,layers,eo_expected_layers);
}
static int fft_execute_prepared(unsigned char *output,unsigned bytes,int clean_after){
 Hardware *hardware=&w3_current->b.hw;Protocol *protocol=&hardware->p;
 DagFftNpuProbeTimeline *timeline=active_probe?&active_probe->timeline:NULL;
 Buffer source=fft_source,destination=fft_destination;
 source.bytes=source.rounded=destination.bytes=destination.rounded=bytes;
 if(!hardware->cache_device||hardware->active||protocol->active||(protocol->prepared&3u)!=3u)return -1;
 hardware->clean=hardware->input_drained=0;hardware->active=1;
 uint64_t started=w3_ns();
 if(timeline)timeline->s2mm_begin_ns=w3_ns();
 if(dma_submit(protocol,1,destination.phys,bytes))goto failed;
 if(timeline)timeline->s2mm_end_ns=w3_ns();
 if(active_probe&&w3_current->b.npu_pending){
  uint32_t layers;
  if(b1_runtime_read(&w3_current->b,0xc,&layers))goto failed;
  active_probe->layers_before=layers&65535u;active_probe->layer_before_ns=w3_ns();
 }
 if(active_probe)active_probe->mm2s_begin_ns=w3_ns();
 const uint64_t mm2s_begin=w3_ns();
 if(dma_submit(protocol,0,source.phys,bytes))goto failed;
 const uint64_t mm2s_end=w3_ns();
 if(timeline)timeline->mm2s_end_ns=w3_ns();
 generic_busy_sample(protocol);
 generic_busy_sample(protocol);
 if(probe_busy_samples(protocol))goto failed;
 if(dma_wait(protocol,0,bytes)||dma_wait(protocol,1,bytes))goto failed;
 const uint64_t completion=w3_ns();
 if(active_probe)active_probe->dma_complete_ns=w3_ns();
 if(active_probe&&w3_current->b.npu_pending){
  uint32_t layers;
  if(b1_runtime_read(&w3_current->b,0xc,&layers))goto failed;
  active_probe->layers_after=layers&65535u;active_probe->layer_after_ns=w3_ns();
 }
 hardware->active=0;hardware->input_drained=1;
 if(timeline)timeline->cache_cpu_begin_ns=w3_ns();
 if(cache_sync(hardware,1))goto failed;
 if(timeline)timeline->cache_cpu_end_ns=w3_ns();
 if(buffer_canaries(hardware,&source,0)||buffer_download(hardware,&destination,output,0))goto failed;
 hardware->clean=clean_after;
 if(dag_shared_ready())goto failed;
 fprintf(operation_log,"{\"event\":\"FORMAL_FFT_TRANSACTION\",\"job_epoch\":%" PRIu64 ",\"mm2s_begin_ns\":%" PRIu64 ",\"mm2s_end_ns\":%" PRIu64 ",\"dma_complete_ns\":%" PRIu64 ",\"output_available_ns\":%" PRIu64 ",\"npu_pending\":%s,\"scope\":\"DMA_TRANSACTION_NOT_PURE_FFT_IP\"}\n",w3_current->current_epoch,mm2s_begin,mm2s_end,completion,w3_ns(),w3_current->b.npu_pending?"true":"false");
 fprintf(operation_log,"{\"event\":\"FORMAL_FFT_DMA_COMPLETE\",\"start_ns\":%" PRIu64 ",\"end_ns\":%" PRIu64 ",\"bytes\":%u,\"scope\":\"DMA_FFT_AND_OUTPUT_SYNC_NOT_PURE_IP\"}\n",started,w3_ns(),bytes);
 return 0;
failed:
 hardware->tainted=1;w3_current->failed=1;return -1;
}
int dag_shared_fft_frame(const unsigned char *input,unsigned char *output,unsigned bytes){
 if(!input||!output||bytes!=fft_samples*4||!fft_samples||dag_shared_ready())return -1;
 if(fft_phase_hook){const int handled=fft_phase_hook(fft_phase_owner,input,output,bytes);if(handled!=1)return handled;}
 if(fft_prepare_frame(input,bytes))return -1;
 return fft_execute_prepared(output,bytes,generic_compute?0:1);
}

static int probe_valid(const DagFftNpuProbe *probe){
 return probe&&probe->input&&probe->output&&probe->input!=probe->output&&
        probe->mode==0&&probe->samples==2048&&probe->bytes==8192&&probe->frame_count<=DAG_FFT_NPU_MAX_FRAMES&&
        (uintptr_t)probe->input<=UINTPTR_MAX-probe->bytes&&(uintptr_t)probe->output<=UINTPTR_MAX-probe->bytes*(probe->frame_count?probe->frame_count:1)&&
        ((uintptr_t)probe->input+probe->bytes<=(uintptr_t)probe->output||
         (uintptr_t)probe->output+probe->bytes*(probe->frame_count?probe->frame_count:1)<=(uintptr_t)probe->input);
}
static void probe_record_frame(DagFftNpuProbe *probe,int completed){
 DagFftNpuFrame *frame=&probe->frames[probe->recorded_frames++];
 frame->completed=completed;frame->layers_before=probe->layers_before;frame->layers_after=probe->layers_after;
 frame->layer_before_ns=probe->layer_before_ns;frame->mm2s_begin_ns=probe->mm2s_begin_ns;
 frame->dma_complete_ns=probe->dma_complete_ns;frame->layer_after_ns=probe->layer_after_ns;
 frame->timeline=probe->timeline;frame->busy_sample_count=probe->busy_sample_count;
 memcpy(frame->busy_samples,probe->busy_samples,sizeof frame->busy_samples);
 if(completed)++probe->completed_frames;
}
int dag_shared_probe_fft(DagFftNpuProbe *probe){
 pthread_mutex_lock(&probe_mutex);
 if(!probe_valid(probe)||armed_probe||active_probe||dag_shared_ready()){
  pthread_mutex_unlock(&probe_mutex);return -1;
 }
 active_probe=probe;
 probe->completed_frames=probe->recorded_frames=0;
 int result=dag_shared_fft_route(probe->mode,probe->samples);
 for(unsigned frame=0;!result&&frame<(probe->frame_count?probe->frame_count:1);++frame){
  if(interrupted){result=-1;break;}
  const uint64_t beginning=w3_ns();
  result=dag_shared_fft_frame(probe->input,probe->output+frame*probe->bytes,probe->bytes);
  probe_record_frame(probe,!result);
  probe->frames[frame].api_begin_ns=beginning;probe->frames[frame].api_end_ns=w3_ns();
 }
 active_probe=NULL;probe->completed=!result;pthread_mutex_unlock(&probe_mutex);return result?-1:0;
}
int dag_shared_probe_arm(DagFftNpuProbe *probe){
 const uint64_t started=w3_ns();
 pthread_mutex_lock(&probe_mutex);
 int result=-1;
 if(probe_valid(probe)&&!armed_probe&&!active_probe&&!dag_shared_ready()){
  probe->triggered=probe->completed=probe->missed_window=0;
  probe->layers_before=probe->layers_after=probe->expected_layers=0;
  probe->busy_sample_count=probe->busy_progress_verified=0;memset(probe->busy_samples,0,sizeof probe->busy_samples);
  probe->completed_frames=probe->recorded_frames=0;
  probe->npu_run_ns=probe->layer_before_ns=probe->mm2s_begin_ns=probe->dma_complete_ns=probe->layer_after_ns=0;
  memset(&probe->timeline,0,sizeof probe->timeline);
  probe->timeline.arm_begin_ns=started;probe->timeline.job_epoch=w3_current->current_epoch;
  probe->timeline.configuration_generation=generations[0];
  probe->timeline.route_begin_ns=w3_ns();
  const int routed=dag_shared_fft_route(probe->mode,probe->samples);
  probe->timeline.route_end_ns=w3_ns();
  if(routed){snprintf(probe->timeline.failure_stage,sizeof probe->timeline.failure_stage,"arm_route");goto done;}
  fprintf(operation_log,"{\"event\":\"FFT_PROBE_ROUTE_READY_BEFORE_NPU_RUN\",\"ns\":%" PRIu64 ",\"samples\":%u,\"mode\":%u}\n",w3_ns(),probe->samples,probe->mode);
  probe->timeline.arm_ready_ns=w3_ns();armed_probe=probe;result=0;
 }
done:
 pthread_mutex_unlock(&probe_mutex);return result;
}
int dag_shared_probe_disarm(DagFftNpuProbe *probe){
 pthread_mutex_lock(&probe_mutex);
 const int result=armed_probe==probe?0:-1;
 if(!result){
  if(prepared_probe==probe){
   prepared_probe=NULL;probe_quarantined=1;w3_current->failed=1;w3_current->b.hw.tainted=1;
   if(!probe->timeline.failure_stage[0])snprintf(probe->timeline.failure_stage,sizeof probe->timeline.failure_stage,"disarm_with_unsettled_prepared_arena");
  }
  armed_probe=NULL;
 }
 pthread_mutex_unlock(&probe_mutex);return result;
}
static int probe_failure(DagFftNpuProbe *probe,const char *stage){
 snprintf(probe->timeline.failure_stage,sizeof probe->timeline.failure_stage,"%s",stage);
 probe_quarantined=1;w3_current->failed=1;w3_current->b.hw.tainted=1;
 return -1;
}
static int prepared_identity(W3Context *context,DagFftNpuProbe *probe){
 return context==w3_current&&prepared_probe==probe&&probe->timeline.prepared_before_run&&
        context->current_epoch==probe->timeline.job_epoch&&context->clear_epoch==probe->timeline.clear_epoch&&
        context->last_clear_job==context->current_epoch&&context->clear_seen&&context->clear_software_zero&&
        context->command.completed&&!context->command.active&&!context->command.error&&
        context->command.generation==probe->timeline.command_generation&&
        context->b.hw.arena.used==probe->timeline.arena_bytes&&context->b.hw.cache_device&&
        context->b.hw.input_drained&&!context->b.hw.active&&!context->b.hw.p.active&&(context->b.hw.p.prepared&3u)==3u&&
        generations[0]==probe->timeline.configuration_generation&&!strcmp(resident[0],"fft")&&
        !context->failed&&!context->b.hw.tainted&&!context->b.hw.p.fault;
}
int dag_shared_probe_reserves_arena(void *opaque){
 pthread_mutex_lock(&probe_mutex);
 const int reserved=opaque==w3_current&&(prepared_probe||probe_quarantined);
 pthread_mutex_unlock(&probe_mutex);return reserved;
}
int dag_shared_probe_before_descriptor(void *opaque){
 pthread_mutex_lock(&probe_mutex);
 DagFftNpuProbe *probe=armed_probe;W3Context *context=opaque;int result=0;
 if(probe_quarantined){result=-1;goto done;}
 if(!probe)goto done;
 probe->timeline.descriptor_prepare_begin_ns=w3_ns();
 if(context!=w3_current||interrupted||prepared_probe||context->b.npu_pending||!context->current_epoch||
    context->current_epoch!=probe->timeline.job_epoch||context->last_clear_job!=context->current_epoch||
    !context->clear_seen||!context->clear_software_zero||!context->clear_epoch||
    context->input_verify_epoch!=context->current_epoch||!context->command.completed){
  result=probe_failure(probe,"pre_descriptor_epoch_or_clear");goto done;
 }
 active_probe=probe;
 if(dag_shared_ready()){result=probe_failure(probe,"pre_descriptor_not_drained");goto done;}
 probe->timeline.clear_epoch=context->clear_epoch;
 probe->timeline.zero_read_begin_ns=w3_ns();
 uint32_t layers;
 if(b1_runtime_read(&context->b,0xc,&layers)){result=probe_failure(probe,"pre_descriptor_zero_read");goto done;}
 probe->timeline.zero_read_end_ns=w3_ns();probe->timeline.zero_layers=layers&65535u;
 if(probe->timeline.zero_layers){result=probe_failure(probe,"stale_layer_count_before_run");goto done;}
 probe->timeline.zero_verified=1;
 if(fft_prepare_frame(probe->input,probe->bytes)){result=probe_failure(probe,"buffer_cache_or_dma_prepare");goto done;}
 probe->timeline.arena_bytes=context->b.hw.arena.used;
 probe->timeline.command_generation=context->command.generation;
 probe->timeline.prepared_before_run=1;prepared_probe=probe;
 probe->timeline.descriptor_prepare_end_ns=w3_ns();
done:
 active_probe=NULL;pthread_mutex_unlock(&probe_mutex);return result;
}
int dag_shared_probe_run_allowed(void *opaque){
 pthread_mutex_lock(&probe_mutex);
 DagFftNpuProbe *probe=armed_probe;int result=0;
 if(probe_quarantined)result=-1;
 else if(probe&&interrupted)result=probe_failure(probe,"cancelled_before_run");
 else if(probe&&(!prepared_identity(opaque,probe)||w3_current->b.npu_pending))
  result=probe_failure(probe,"prepared_ownership_changed_before_run");
 pthread_mutex_unlock(&probe_mutex);return result;
}
int dag_shared_probe_after_run(void *opaque){
 const uint64_t entered=w3_ns();
 if(!opaque||opaque!=w3_current)return -1;
 pthread_mutex_lock(&probe_mutex);
 DagFftNpuProbe *probe=armed_probe;
 if(!probe){pthread_mutex_unlock(&probe_mutex);return 0;}
 W3Context *context=opaque;
 int result=-1;
 probe->timeline.callback_enter_ns=entered;probe->timeline.callback_acquired_ns=w3_ns();
 if(!prepared_identity(context,probe)||!context->b.npu_pending||probe->triggered||!probe->timeline.zero_verified){
  probe_failure(probe,"post_run_epoch_or_ownership");goto done;
 }
 extern unsigned eo_expected_layers;
 extern uint64_t eo_submit_ns,eo_submit_end_ns;
 probe->timeline.run_store_begin_ns=eo_submit_ns;probe->timeline.run_store_end_ns=eo_submit_end_ns;
 if(!eo_expected_layers||eo_expected_layers>65535u||eo_submit_ns<=probe->timeline.descriptor_prepare_end_ns||
    eo_submit_end_ns<eo_submit_ns||eo_submit_end_ns>entered){
  probe_failure(probe,"run_store_boundary_invalid");goto done;
 }
 probe->timeline.current_instance_verified=1;
 probe->npu_run_ns=eo_submit_ns;probe->expected_layers=eo_expected_layers;
 const uint64_t until=w3_ns()+(uint64_t)context->timeout*1000000u;
 for(;;){
  uint32_t value;
  const uint64_t reading=w3_ns();
  if(interrupted||reading>=until){
   probe_failure(probe,"current_run_layer_poll");goto done;
  }
  const int first_read=!probe->timeline.first_layer_read_begin_ns;
  if(first_read)probe->timeline.first_layer_read_begin_ns=reading;
  const int read_status=b1_runtime_read(&context->b,0xc,&value);
  if(first_read)probe->timeline.first_layer_read_end_ns=w3_ns();
  if(read_status){probe_failure(probe,"current_run_layer_read");goto done;}
  value&=65535u;
  if(first_read)probe->timeline.first_layers=value;
  if(value>=eo_expected_layers){
   probe->missed_window=1;
   if(value!=eo_expected_layers){probe_failure(probe,"layer_count_above_model");goto done;}
   probe->timeline.cache_cpu_begin_ns=w3_ns();
   if(cache_sync(&context->b.hw,1)){probe_failure(probe,"missed_window_arena_restore");goto done;}
   probe->timeline.cache_cpu_end_ns=w3_ns();prepared_probe=NULL;result=0;goto done;
  }
  if(value)break;
  pause_us(50);
 }
 probe->triggered=1;
 const int previous_clean=context->b.hw.clean;
 active_probe=probe;
 for(unsigned frame=0;frame<(probe->frame_count?probe->frame_count:1);++frame){
  const uint64_t beginning=w3_ns();
  probe->busy_sample_count=probe->busy_progress_verified=0;
  probe->mm2s_begin_ns=probe->dma_complete_ns=probe->layer_before_ns=probe->layer_after_ns=0;
  if(interrupted){result=probe_failure(probe,"cancelled_between_frames");break;}
  if(frame&&fft_prepare_frame(probe->input,probe->bytes)){
   result=probe_failure(probe,"next_frame_prepare");probe_record_frame(probe,0);
   probe->frames[frame].api_begin_ns=beginning;probe->frames[frame].api_end_ns=w3_ns();break;
  }
  result=fft_execute_prepared(probe->output+frame*probe->bytes,probe->bytes,previous_clean);
  probe_record_frame(probe,!result);
  probe->frames[frame].api_begin_ns=beginning;probe->frames[frame].api_end_ns=w3_ns();
  if(result)break;
 }
 if(probe->recorded_frames){
  DagFftNpuFrame *first=&probe->frames[0],*last=&probe->frames[probe->recorded_frames-1];
  char failure_stage[sizeof probe->timeline.failure_stage];memcpy(failure_stage,probe->timeline.failure_stage,sizeof failure_stage);
  probe->timeline=first->timeline;
  if(result)memcpy(probe->timeline.failure_stage,failure_stage,sizeof failure_stage);
  probe->layers_before=first->layers_before;probe->layer_before_ns=first->layer_before_ns;
  probe->mm2s_begin_ns=first->mm2s_begin_ns;probe->layers_after=last->layers_after;
  probe->layer_after_ns=last->layer_after_ns;probe->dma_complete_ns=last->dma_complete_ns;
 }
 if(!result)prepared_probe=NULL;
 active_probe=NULL;
 context->b.hw.clean=previous_clean;
 probe->completed=!result;
done:
 if(result&&!probe->timeline.failure_stage[0])probe_failure(probe,"fft_dma_completion_or_output_recovery");
 probe->timeline.callback_exit_ns=w3_ns();
 pthread_mutex_unlock(&probe_mutex);return result?-1:0;
}

static int shared_m2_gate(int stream){
 Protocol *protocol=&w3_current->b.hw.p;
 return control(protocol,protocol->control&1,0,1,stream,0,0,0);
}
static int shared_m2_idle(uint32_t *status){
 Protocol *protocol=&w3_current->b.hw.p;
 uint64_t until=now_ms()+w3_current->timeout;uint32_t value=0;
 do{
  if(cfg(protocol,0x80,0,0,&value))return -1;
  if(value&8)return errorf("M2 core error status=%08x",value);
  if(!(value&1)&&(protocol->bus.read(protocol->bus.opaque,1,8)&0x80)){
   if(status)*status=value;return 0;
  }
  if(interrupted)break;
  pause_us(50);
 }while(now_ms()<until);
 return errorf("M2 completion timeout; no automatic retry");
}
int dag_shared_m2_route(void){
 if(!initialized||strcmp(resident[1],"m2")||route(1)||shared_m2_gate(0)||shared_m2_idle(NULL))return -1;
 return 0;
}
static int shared_m2_packet(const unsigned char *input,unsigned char *output,unsigned bytes){
 if(!input||!bytes||bytes>16384||bytes%4||live())return -1;
 W3Context *context=w3_current;Hardware *hardware=&context->b.hw;Protocol *protocol=&hardware->p;
 if(context->b.npu_pending||context->command.active||context->command.error||hardware->cache_device||
    !hardware->clean||!hardware->input_drained||hardware->active||hardware->tainted||protocol->fault||dma_quiet(protocol))
  return errorf("M2 packet transport ownership/drain precheck failed");
 Buffer source=fft_source,destination=fft_destination;
 source.bytes=source.rounded=destination.bytes=destination.rounded=bytes;
 if(buffer_upload(hardware,&source,input,0x51)||(output&&buffer_upload(hardware,&destination,NULL,0x96))||
    cache_sync(hardware,0)||(output&&dma_prepare(protocol,1))||dma_prepare(protocol,0))return -1;
 hardware->clean=hardware->input_drained=0;hardware->active=1;
 if(shared_m2_gate(1)||(output&&dma_submit(protocol,1,destination.phys,bytes))||
    dma_submit(protocol,0,source.phys,bytes)||dma_wait(protocol,0,bytes)||
    (output&&dma_wait(protocol,1,bytes))||shared_m2_idle(NULL))goto failed;
 hardware->active=0;hardware->input_drained=1;
 if(shared_m2_gate(0)||cache_sync(hardware,1)||buffer_canaries(hardware,&source,0)||
    (output&&(buffer_canaries(hardware,&destination,0)||buffer_download(hardware,&destination,output,0))))goto failed;
 hardware->clean=1;
 if(dag_shared_ready())goto failed;
 return 0;
failed:
 hardware->tainted=1;w3_current->failed=1;return -1;
}
int dag_shared_m2_frame(const unsigned char *input,const unsigned char *coefficient,unsigned char *output,unsigned samples,uint32_t *status){
 if(!input||!coefficient||!output||(samples!=2048&&samples!=4096)||dag_shared_m2_route())return -1;
 Protocol *protocol=&w3_current->b.hw.p;uint32_t actual=0,saturation_i=0,saturation_q=0;
 if(shared_m2_gate(0)||cfg_write(protocol,4,(samples<<1)|1)||cfg_expect(protocol,4,(samples<<1)|1)||
    cfg_write(protocol,0,1)||shared_m2_packet(coefficient,NULL,samples*4)||
    cfg_write(protocol,4,samples<<1)||cfg_expect(protocol,4,samples<<1)||route(1)||
    cfg_write(protocol,0,1)||shared_m2_packet(input,output,samples*4)||shared_m2_idle(&actual)||
    cfg(protocol,0x84,0,0,&saturation_i)||cfg(protocol,0x88,0,0,&saturation_q))goto failed;
 if(status)*status=actual;
 if((actual&384u)||saturation_i||saturation_q)goto failed;
 fprintf(operation_log,"{\"event\":\"FORMAL_M2_COEFFICIENT_AND_FRAME_COMPLETE\",\"ns\":%" PRIu64 ",\"samples\":%u,\"status\":%u}\n",w3_ns(),samples,actual);
 return 0;
failed:
 w3_current->b.hw.tainted=1;w3_current->failed=1;
 return errorf("M2 coefficient/DMA/status failure; buffers quarantined");
}
