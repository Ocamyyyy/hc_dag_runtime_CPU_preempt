#include "shared_device.h"
#include "w3.h"
#include "nms.h"
#include <string.h>
#include <inttypes.h>
#include <unistd.h>
#include <pthread.h>

int dag_shared_load_partial(Hardware *,const Bit *,const Options *);
static Buffer fft_source,fft_destination;
static unsigned fft_samples;
static int initialized;
static unsigned generations[2];
static char resident[2][16];
static FILE *operation_log;
static pthread_mutex_t probe_mutex=PTHREAD_MUTEX_INITIALIZER;
static DagFftNpuProbe *armed_probe;
static _Thread_local DagFftNpuProbe *active_probe;
void dag_shared_record(const char *event_name,const char *detail){
 if(!operation_log)return;
 if(strncmp(event_name,"CONFIG_",7)&&strcmp(event_name,"MODEL_SELECTED")&&strcmp(event_name,"NPU_OUTPUTS_READY")&&strcmp(event_name,"L6_INPUT_VERIFIED")&&strcmp(event_name,"L6_OUTPUTS_CAPTURED"))return;
 fputs("{\"event\":",operation_log);json_quote(operation_log,event_name);
 fprintf(operation_log,",\"ns\":%" PRIu64 ",\"detail\":",w3_ns());json_quote(operation_log,detail);fputs("}\n",operation_log);
 if(!strncmp(event_name,"CONFIG_",7)){fflush(operation_log);fsync(fileno(operation_log));fprintf(stderr,"%s %s\n",event_name,detail);fflush(stderr);}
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
 if(live())return -1;
 W3Context *context=w3_current;Hardware *hardware=&context->b.hw;
 const int compute_only=active_probe&&context->b.npu_pending;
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
 fft_samples=samples;return 0;
}
int dag_shared_fft_frame(const unsigned char *input,unsigned char *output,unsigned bytes){
 if(!input||!output||bytes!=fft_samples*4||!fft_samples||dag_shared_ready())return -1;
 Hardware *hardware=&w3_current->b.hw;Protocol *protocol=&hardware->p;
 Buffer source=fft_source,destination=fft_destination;
 source.bytes=source.rounded=destination.bytes=destination.rounded=bytes;
 if(buffer_upload(hardware,&source,input,0x51)||buffer_upload(hardware,&destination,NULL,0x96)||cache_sync(hardware,0)||
    dma_prepare(protocol,1)||dma_prepare(protocol,0))return -1;
 hardware->clean=hardware->input_drained=0;hardware->active=1;
 uint64_t started=w3_ns();
 if(dma_submit(protocol,1,destination.phys,bytes))goto failed;
 if(active_probe&&w3_current->b.npu_pending){
  uint32_t layers;
  if(b1_runtime_read(&w3_current->b,0xc,&layers))goto failed;
  active_probe->layers_before=layers&65535u;active_probe->layer_before_ns=w3_ns();
 }
 if(active_probe)active_probe->mm2s_begin_ns=w3_ns();
 if(dma_submit(protocol,0,source.phys,bytes)||dma_wait(protocol,0,bytes)||dma_wait(protocol,1,bytes))goto failed;
 if(active_probe)active_probe->dma_complete_ns=w3_ns();
 if(active_probe&&w3_current->b.npu_pending){
  uint32_t layers;
  if(b1_runtime_read(&w3_current->b,0xc,&layers))goto failed;
  active_probe->layers_after=layers&65535u;active_probe->layer_after_ns=w3_ns();
 }
 hardware->active=0;hardware->input_drained=1;
 if(cache_sync(hardware,1)||buffer_canaries(hardware,&source,0)||buffer_download(hardware,&destination,output,0))goto failed;
 hardware->clean=1;
 if(dag_shared_ready())goto failed;
 fprintf(operation_log,"{\"event\":\"FORMAL_FFT_DMA_COMPLETE\",\"start_ns\":%" PRIu64 ",\"end_ns\":%" PRIu64 ",\"bytes\":%u,\"scope\":\"DMA_FFT_AND_OUTPUT_SYNC_NOT_PURE_IP\"}\n",started,w3_ns(),bytes);
 return 0;
failed:
 hardware->tainted=1;w3_current->failed=1;return -1;
}

static int probe_valid(const DagFftNpuProbe *probe){
 return probe&&probe->input&&probe->output&&probe->input!=probe->output&&
        probe->mode==0&&probe->samples==2048&&probe->bytes==8192&&
        (uintptr_t)probe->input<=UINTPTR_MAX-probe->bytes&&(uintptr_t)probe->output<=UINTPTR_MAX-probe->bytes&&
        ((uintptr_t)probe->input+probe->bytes<=(uintptr_t)probe->output||
         (uintptr_t)probe->output+probe->bytes<=(uintptr_t)probe->input);
}
int dag_shared_probe_fft(DagFftNpuProbe *probe){
 pthread_mutex_lock(&probe_mutex);
 if(!probe_valid(probe)||armed_probe||active_probe||dag_shared_ready()){
  pthread_mutex_unlock(&probe_mutex);return -1;
 }
 active_probe=probe;
 const int result=dag_shared_fft_route(probe->mode,probe->samples)||
     dag_shared_fft_frame(probe->input,probe->output,probe->bytes);
 active_probe=NULL;probe->completed=!result;pthread_mutex_unlock(&probe_mutex);return result?-1:0;
}
int dag_shared_probe_arm(DagFftNpuProbe *probe){
 pthread_mutex_lock(&probe_mutex);
 int result=-1;
 if(probe_valid(probe)&&!armed_probe&&!active_probe&&!dag_shared_ready()&&
    !dag_shared_fft_route(probe->mode,probe->samples)){
  probe->triggered=probe->completed=probe->missed_window=0;
  probe->layers_before=probe->layers_after=probe->expected_layers=0;
  probe->npu_run_ns=probe->layer_before_ns=probe->mm2s_begin_ns=probe->dma_complete_ns=probe->layer_after_ns=0;
  fprintf(operation_log,"{\"event\":\"FFT_PROBE_ROUTE_READY_BEFORE_NPU_RUN\",\"ns\":%" PRIu64 ",\"samples\":%u,\"mode\":%u}\n",w3_ns(),probe->samples,probe->mode);
  armed_probe=probe;result=0;
 }
 pthread_mutex_unlock(&probe_mutex);return result;
}
int dag_shared_probe_disarm(DagFftNpuProbe *probe){
 pthread_mutex_lock(&probe_mutex);
 const int result=armed_probe==probe?0:-1;
 if(!result)armed_probe=NULL;
 pthread_mutex_unlock(&probe_mutex);return result;
}
int dag_shared_probe_after_run(void *opaque){
 if(!opaque||opaque!=w3_current)return -1;
 pthread_mutex_lock(&probe_mutex);
 DagFftNpuProbe *probe=armed_probe;
 if(!probe){pthread_mutex_unlock(&probe_mutex);return 0;}
 W3Context *context=opaque;
 int result=-1;
 if(context!=w3_current||!context->b.npu_pending||probe->triggered||context->b.hw.cache_device||
    context->command.active||context->command.error||!context->command.completed)goto done;
 extern unsigned eo_expected_layers;
 extern uint64_t eo_submit_ns;
 probe->npu_run_ns=eo_submit_ns;probe->expected_layers=eo_expected_layers;
 const uint64_t until=w3_ns()+(uint64_t)context->timeout*1000000u;
 for(;;){
  uint32_t value;
  if(interrupted||w3_ns()>=until||b1_runtime_read(&context->b,0xc,&value))goto done;
  value&=65535u;
  if(value>=eo_expected_layers){probe->missed_window=1;result=value==eo_expected_layers?0:-1;goto done;}
  if(value)break;
  pause_us(50);
 }
 probe->triggered=1;
 const int previous_clean=context->b.hw.clean;
 active_probe=probe;
 result=dag_shared_fft_frame(probe->input,probe->output,probe->bytes);
 active_probe=NULL;
 context->b.hw.clean=previous_clean;
 probe->completed=!result;
done:
 if(result){context->failed=1;context->b.hw.tainted=1;}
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
