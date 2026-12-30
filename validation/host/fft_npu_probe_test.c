#include "../../vendor/dagtest/dag/shared_device.c"
#include "../../vendor/dagtest/hw/provider.c"
#include <stdlib.h>

volatile sig_atomic_t interrupted;
unsigned eo_expected_layers=72;
uint64_t eo_submit_ns,eo_submit_end_ns,eo_layer_ns;
uint64_t eo_first_layer_read_begin_ns,eo_first_layer_read_end_ns;
unsigned eo_first_layer_value;
static W3Context context;
W3Context *w3_current=&context;
static uint32_t mirrors[0x41084/4];
static uint64_t ticks;
static unsigned reads,submits,fail_dma,completed_before_probe,fft_initializations,stale_zero;
static unsigned base_writes,size_writes,run_writes,device_syncs,cpu_syncs,uploads,transports,fail_prepare,frozen_layers;
static unsigned fail_after_submits,cancel_after_submits;
static pthread_mutex_t phase_mutex=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t phase_condition=PTHREAD_COND_INITIALIZER;
static int phase_opened,phase_closed,worker_entered,worker_completed,closing_requested;
static void check(int valid,const char *message){if(!valid){fprintf(stderr,"FAIL %s\n",message);exit(1);}}
int errorf(const char *format,...){(void)format;return -1;}
void json_quote(FILE *stream,const char *value){fputc('"',stream);for(const char *cursor=value;*cursor;++cursor){if(*cursor=='"'||*cursor=='\\')fputc('\\',stream);fputc(*cursor,stream);}fputc('"',stream);}
int w3_valid_lease(void *owner){return owner==&context?0:-1;}
uint64_t w3_ns(void){return ++ticks*1000;}
void pause_us(unsigned delay){(void)delay;}
static uint32_t read_bus(void *opaque,unsigned space,unsigned offset){
 (void)opaque;return !space&&offset==0x34&&reads>=5?0x1002:0;
}
static int write_bus(void *opaque,unsigned space,unsigned offset,uint32_t value){(void)opaque;(void)space;(void)offset;(void)value;return 0;}
int dma_quiet(Protocol *protocol){return protocol->active?-1:0;}
int wait_gpio(Protocol *protocol,uint32_t mask,uint32_t value){(void)protocol;(void)mask;(void)value;return 0;}
int control(Protocol *protocol,unsigned target,int reset,int run,int stream,int writer,int quiesce,int isolate){
 (void)reset;(void)run;(void)stream;(void)writer;(void)quiesce;(void)isolate;protocol->control=target;return 0;
}
int cfg(Protocol *protocol,unsigned offset,int write_value,uint32_t value,uint32_t *output){
 (void)protocol;(void)write_value;(void)value;*output=offset==0xc4?0xb:0;return 0;
}
int fft_init(Protocol *protocol,unsigned mode){(void)protocol;++fft_initializations;check(!context.b.npu_pending||generic_compute,"live NPU permits only admitted FFT scope");return mode? -1:0;}
int buffer_upload(Hardware *hardware,const Buffer *buffer,const unsigned char *input,int fill){
 (void)buffer;(void)input;(void)fill;check(!context.b.npu_pending||active_probe||generic_compute,"post-RUN fill restricted to admitted compute scope");++uploads;return hardware->cache_device?-1:0;
}
int cache_sync(Hardware *hardware,int cpu){
 if(cpu){check(!hardware->active&&!hardware->p.active,"no arena release before all DMA channels settle");++cpu_syncs;}
 else {check(!context.b.npu_pending||active_probe||generic_compute,"device sync requires admitted ownership");++device_syncs;}
 hardware->cache_device=!cpu;return 0;
}
int buffer_canaries(Hardware *hardware,const Buffer *buffer,int entire){(void)buffer;(void)entire;return hardware->cache_device?-1:0;}
int buffer_download(Hardware *hardware,const Buffer *buffer,unsigned char *output,int entire){
 (void)entire;check(!hardware->cache_device,"output synchronized before CPU access");memset(output,7,buffer->bytes);return 0;
}
int dma_prepare(Protocol *protocol,int receive){
 check((!context.b.npu_pending||active_probe||generic_compute)&&context.b.hw.cache_device,"DMA prepared under admitted device arena ownership");
 if(fail_prepare)return -1;protocol->prepared|=1u<<receive;return 0;
}
int dma_submit(Protocol *protocol,int receive,uint32_t physical,size_t bytes){
 (void)physical;check(bytes==8192&&context.b.hw.cache_device,"exact FFT Buffer extent and device ownership");
 check(protocol->prepared&(1u<<receive),"real prepare before submit");protocol->prepared&=~(1u<<receive);
 protocol->active|=1u<<receive;++submits;return 0;
}
int dma_wait(Protocol *protocol,int receive,size_t bytes){(void)bytes;if(generic_compute){pthread_mutex_lock(&phase_mutex);while(!closing_requested)pthread_cond_wait(&phase_condition,&phase_mutex);pthread_mutex_unlock(&phase_mutex);}if(fail_dma||(fail_after_submits&&submits>=fail_after_submits))return -1;protocol->active&=~(1u<<receive);if(receive&&cancel_after_submits&&submits>=cancel_after_submits)interrupted=1;return 0;}
int b1_runtime_read(void *owner,uint64_t address,uint32_t *value){
 check(owner==&context.b&&address==0xc,"only real layer register observed");
 if(context.b.npu_pending){++reads;*value=completed_before_probe?72:frozen_layers?1:reads;}
 else *value=stale_zero?72:0;
 if(context.b.npu_pending&&*value==72&&!eo_layer_ns)eo_layer_ns=w3_ns();return 0;
}
int b1_runtime_write(void *owner,uint64_t address,uint32_t value){
 check(owner==&context.b&&value,"real provider forwards descriptor identity");
 if(address==0x40008){check(!base_writes&&!size_writes&&!run_writes&&(prepared_probe||compute_callback),"FFT prepared or generic compute hook installed before BASE");++base_writes;}
 else if(address==0x4000c){check(base_writes==1&&!size_writes&&!run_writes,"BASE then SIZE");++size_writes;}
 else if(address==0x40010){
  check(base_writes==1&&size_writes==1&&!run_writes,"one unchanged BASE/SIZE/RUN sequence");++run_writes;
  eo_submit_ns=w3_ns();context.b.npu_pending=1;context.b.hw.clean=0;eo_submit_end_ns=w3_ns();
 }else return -1;
 return 0;
}
void eo_submitted(void){}
int w3_span_begin(W3Context *owner,const char *name,const char *category,size_t bytes){(void)owner;(void)name;(void)category;(void)bytes;return 0;}
int w3_span_end(W3Context *owner,int span,int status){(void)owner;(void)span;(void)status;return 0;}
void w3_phase(W3Context *owner,const char *phase){(void)owner;(void)phase;}
int w3_lease(W3Context *owner,const char *state){(void)owner;(void)state;return 0;}
int manual_npu_alloc(void *owner,size_t bytes,uint64_t *address){(void)owner;(void)bytes;*address=4096;++transports;return 0;}
int b1_pl_read(void *owner,uint64_t address,void *data,size_t bytes){(void)owner;(void)address;(void)data;(void)bytes;++transports;return 0;}
int b1_pl_write(void *owner,uint64_t address,const void *data,size_t bytes){(void)owner;(void)address;(void)data;(void)bytes;++transports;return 0;}
static int descriptor(void){return w3_provider_write(&context,0x40008,4096)||w3_provider_write(&context,0x4000c,64);}
static int run(void){return w3_provider_write(&context,0x40010,1);}
static void reset(void){
 memset(&context,0,sizeof context);memset(mirrors,0,sizeof mirrors);
 mirrors[0x80/4]=mirrors[0x41080/4]=1;context.b.gp[0]=context.b.gp[1]=mirrors;
 context.b.hw.p.bus.read=read_bus;context.b.hw.p.bus.write=write_bus;
 context.b.hw.clean=context.b.hw.input_drained=1;context.command.completed=1;context.timeout=10;
 context.current_epoch=context.last_clear_job=context.input_verify_epoch=1;
 context.clear_seen=context.clear_software_zero=1;context.clear_epoch=1;context.b.hw.arena.used=4194304;
 initialized=1;strcpy(resident[0],"fft");armed_probe=prepared_probe=NULL;active_probe=NULL;probe_quarantined=0;
 reads=submits=fail_dma=completed_before_probe=fft_initializations=0;fft_samples=0;ticks=0;interrupted=0;
 stale_zero=base_writes=size_writes=run_writes=device_syncs=cpu_syncs=uploads=transports=fail_prepare=frozen_layers=0;
 eo_submit_ns=eo_submit_end_ns=eo_layer_ns=0;
 fail_after_submits=cancel_after_submits=0;
 compute_callback=NULL;compute_callback_owner=NULL;compute_open=generic_compute=0;
}
static pthread_mutex_t simulated_session=PTHREAD_MUTEX_INITIALIZER;
static unsigned char generic_input[8192],generic_output[8192];
static void phase_callback(void *owner,int open){
 check(owner==&context,"compute window owner identity");
 if(open){
  check(context.b.npu_pending&&run_writes==1,"open only after real RUN");
  pthread_mutex_unlock(&simulated_session);
  pthread_mutex_lock(&phase_mutex);phase_opened=1;pthread_cond_broadcast(&phase_condition);pthread_mutex_unlock(&phase_mutex);
 }else{
  pthread_mutex_lock(&phase_mutex);closing_requested=1;pthread_cond_broadcast(&phase_condition);pthread_mutex_unlock(&phase_mutex);
  pthread_mutex_lock(&simulated_session);
  check(worker_completed&&!context.b.hw.active&&!context.b.hw.p.active&&!context.b.hw.cache_device,"NPU output waits for real DMA and cache recovery");
  phase_closed=1;
 }
}
static void *compute_worker(void *unused){
 (void)unused;
 pthread_mutex_lock(&phase_mutex);while(!phase_opened)pthread_cond_wait(&phase_condition,&phase_mutex);pthread_mutex_unlock(&phase_mutex);
 pthread_mutex_lock(&simulated_session);
 check(!dag_shared_compute_enter()&&!dag_shared_fft_route(0,2048),"generic RP Worker admitted during NPU compute");
 pthread_mutex_lock(&phase_mutex);worker_entered=1;pthread_cond_broadcast(&phase_condition);pthread_mutex_unlock(&phase_mutex);
 check(!dag_shared_fft_frame(generic_input,generic_output,8192),"generic frame checks both DMA waits and output sync");
 dag_shared_compute_leave();worker_completed=1;pthread_mutex_unlock(&simulated_session);return NULL;
}
static void *foreign_phase(void *unused){(void)unused;check(dag_shared_compute_phase(0)!=0,"foreign SDK callback cannot acquire owner-thread unique lock");return NULL;}
static void generic_window_case(void){
 reset();phase_opened=phase_closed=worker_entered=worker_completed=closing_requested=0;
 pthread_mutex_lock(&simulated_session);
 check(!dag_shared_compute_hook(phase_callback,&context),"install one NPU owner-thread hook");
 pthread_t worker;check(!pthread_create(&worker,NULL,compute_worker,NULL),"RP Worker thread");
 check(!descriptor()&&!run(),"original provider RUN opens generic compute window");
 pthread_mutex_lock(&phase_mutex);while(!worker_entered)pthread_cond_wait(&phase_condition,&phase_mutex);pthread_mutex_unlock(&phase_mutex);
 pthread_t foreign;check(!pthread_create(&foreign,NULL,foreign_phase,NULL)&&!pthread_join(foreign,NULL),"foreign callback test");
 check(!mw(&context,4096,generic_input,64),"output transfer closes compute window first");
 check(!pthread_join(worker,NULL)&&phase_closed&&worker_completed&&submits==2&&transports==1,"generic callback and RP Worker resource handoff settles");
 check(!dag_shared_compute_hook(NULL,NULL)&&dag_shared_compute_enter()==1,"removed hook cannot accept late RP work");
 pthread_mutex_unlock(&simulated_session);
}
int main(void){
 unsigned char input[8192]={0},output[8192]={0};
 DagFftNpuProbe probe={.input=input,.output=output,.bytes=8192,.samples=2048};
 operation_log=tmpfile();check(operation_log!=NULL,"local log");
 reset();check(!dag_shared_probe_fft(&probe)&&probe.completed&&submits==2,"serial reference uses both DMA directions");
 reset();DagFftNpuProbe alias=probe;alias.output=input+4;
 check(dag_shared_probe_arm(&alias)!=0,"overlapping input/output ranges rejected");
 reset();context.b.npu_pending=1;context.b.hw.clean=0;
 check(dag_shared_fft_route(0,2048)!=0&&!submits,"ordinary path remains protected while NPU pending");
 reset();check(!dag_shared_probe_arm(&probe),"arm before NPU start");
 check(fft_initializations==1,"prepare FFT mode once before RUN window");
 check(dag_shared_probe_arm(&probe)!=0,"only one held probe");
 check(dag_shared_probe_disarm(&alias)!=0,"wrong identity cannot retire another probe");
 check(dag_shared_probe_fft(&alias)!=0,"no serial transaction while a compute probe is armed");
 check(!descriptor()&&prepared_probe==&probe&&context.b.hw.cache_device&&!submits,"preparation completed before BASE/SIZE, no DMA LENGTH submitted");
 check(mw(&context,4096,input,64)!=0&&mr(&context,4096,output,64)!=0&&!transports,"CDMA cannot interleave with prepared arena");
 uint64_t allocation=0;check(alloc(&context,64,&allocation)!=0&&!transports,"allocation cannot interleave with prepared arena");
 check(!run()&&probe.triggered&&probe.completed,"real provider calls probe after actual RUN and before SDK poll");
 check(uploads==2&&device_syncs==1&&cpu_syncs==1,"no fill or device sync inside NPU execution window");
 check(context.b.npu_pending&&!context.b.hw.clean&&!context.failed,"NPU lease and dirty state retained");
 check(probe.layers_before==2&&probe.layers_after>probe.layers_before&&probe.busy_progress_verified&&probe.npu_run_ns==eo_submit_ns&&
       probe.layer_before_ns<probe.mm2s_begin_ns&&probe.mm2s_begin_ns<probe.dma_complete_ns&&
       probe.dma_complete_ns<probe.layer_after_ns,"timestamps bound hardware register events, not API start");
 check(probe.timeline.zero_verified&&probe.timeline.current_instance_verified&&probe.timeline.zero_layers==0&&
       probe.timeline.job_epoch==1&&probe.timeline.clear_epoch==1&&
       probe.timeline.fill_end_ns<probe.timeline.cache_device_begin_ns&&
       probe.timeline.cache_device_end_ns<probe.timeline.dma_prepare_begin_ns&&
       probe.timeline.dma_prepare_end_ns<probe.timeline.run_store_begin_ns&&
       probe.timeline.run_store_end_ns<probe.timeline.callback_enter_ns&&
       probe.timeline.first_layer_read_end_ns<probe.mm2s_begin_ns,"current cleared inference, all expensive preparation before actual RUN");
 check(dag_shared_ready()!=0,"exception does not escape compute-only scope");
 check(!dag_shared_probe_disarm(&probe)&&dag_shared_probe_disarm(&probe)!=0,"explicit single disarm");
 reset();check(!dag_shared_probe_arm(&probe)&&!descriptor(),"rearm isolated test");fail_dma=1;
 check(run()!=0&&context.failed&&context.b.hw.tainted&&!probe.completed&&context.b.hw.cache_device,"DMA failure quarantines without releasing device-owned arena");
 check(!dag_shared_probe_disarm(&probe),"failure safely releases host pointer only");
 reset();check(!dag_shared_probe_arm(&probe)&&!descriptor(),"missed window arm");completed_before_probe=1;
 check(!run()&&probe.missed_window&&!probe.triggered&&!submits&&!context.b.hw.cache_device&&!probe_quarantined,"finished NPU cannot prove overlap; idle prepared arena reclaimed by actual CPU sync");
 check(!dag_shared_probe_disarm(&probe),"missed window pointer retired");
 reset();check(!dag_shared_probe_arm(&probe)&&!descriptor(),"no-progress arm");frozen_layers=1;
 check(!run()&&probe.completed&&!probe.busy_progress_verified,"both APIs can succeed with no physical progress proof; must remain inconclusive");
 check(!dag_shared_probe_disarm(&probe),"no-progress pointer retired");
 reset();check(!dag_shared_probe_arm(&probe),"stale count arm");stale_zero=1;
 check(descriptor()!=0&&!base_writes&&!run_writes&&!submits&&probe_quarantined,"stale previous layer count rejects before BASE and real RUN");
 check(!dag_shared_probe_disarm(&probe),"stale failure host pointer retired");
 reset();check(!dag_shared_probe_arm(&probe),"wrong Job epoch arm");++context.current_epoch;
 check(descriptor()!=0&&!base_writes&&!submits,"wrong inference epoch cannot inherit zero witness");
 check(!dag_shared_probe_disarm(&probe),"epoch failure disarm");
 reset();check(!dag_shared_probe_arm(&probe),"missing clear arm");context.last_clear_job=0;
 check(descriptor()!=0&&!base_writes&&!run_writes,"previous Job clear acknowledgement cannot authorize current RUN");
 check(!dag_shared_probe_disarm(&probe),"clear failure disarm");
 reset();check(!dag_shared_probe_arm(&probe)&&!descriptor(),"resource identity arm");++context.command.generation;
 check(run()!=0&&!run_writes&&!submits,"interleaved transport generation rejects before RUN");
 check(!dag_shared_probe_disarm(&probe)&&dag_shared_probe_reserves_arena(&context),"failed transaction stays quarantined after dropping host pointer");
 reset();check(!dag_shared_probe_arm(&probe)&&!descriptor(),"changed clear generation arm");++context.clear_epoch;
 check(run()!=0&&!run_writes&&!submits,"clear generation cannot change after prepared witness");
 check(!dag_shared_probe_disarm(&probe),"changed clear failure disarm");
 reset();check(!dag_shared_probe_arm(&probe),"prepare failure arm");fail_prepare=1;
 check(descriptor()!=0&&!base_writes&&!submits&&context.b.hw.cache_device&&probe_quarantined,"partial prepare failure retains arena ownership");
 check(!dag_shared_probe_disarm(&probe),"prepare failure pointer retired");
 reset();check(!dag_shared_probe_arm(&probe)&&!descriptor(),"cancel prepared arm");
 check(!dag_shared_probe_disarm(&probe)&&context.b.hw.cache_device&&probe_quarantined,"disarm cannot falsely release a prepared device arena");
 reset();check(!dag_shared_probe_arm(&probe)&&!descriptor(),"cancel-before-run arm");interrupted=1;
 check(run()!=0&&!run_writes&&!submits&&probe_quarantined,"cancellation prevents a new actual NPU RUN");
 check(!dag_shared_probe_disarm(&probe),"cancelled pointer retired without releasing uncertain arena");
 reset();unsigned char multi_output[3*8192]={0};
 DagFftNpuProbe multi={.input=input,.output=multi_output,.bytes=8192,.samples=2048,.frame_count=3};
 check(!dag_shared_probe_fft(&multi)&&multi.completed_frames==3&&multi.recorded_frames==3&&submits==6,"serial train executes every real DMA pair");
 check(multi_output[0]==7&&multi_output[8192]==7&&multi_output[16384]==7,"independent per-frame output retained");
 reset();check(!dag_shared_probe_arm(&multi)&&!descriptor()&&!run(),"multi-frame admitted current inference");
 check(multi.completed&&multi.completed_frames==3&&submits==6&&cpu_syncs==3&&device_syncs==3,"each frame waits and synchronizes before reuse");
 check(multi.frames[0].dma_complete_ns<multi.frames[1].mm2s_begin_ns&&multi.frames[1].dma_complete_ns<multi.frames[2].mm2s_begin_ns,"no overlapping reuse of DMA buffers");
 check(!dag_shared_probe_disarm(&multi),"train disarm");
 reset();fail_after_submits=4;
 check(!dag_shared_probe_arm(&multi)&&!descriptor()&&run()!=0,"second frame hardware error propagated");
 check(multi.completed_frames==1&&multi.recorded_frames==2&&!multi.completed&&submits==4&&probe_quarantined,"partial train never completes or launches third frame; device quarantined");
 check(!dag_shared_probe_disarm(&multi),"failed train host pointer retired");
 reset();cancel_after_submits=2;
 check(!dag_shared_probe_arm(&multi)&&!descriptor()&&run()!=0&&submits==2&&multi.completed_frames==1,"cancel between frames stops new DMA and does not discard completed output");
 check(!dag_shared_probe_disarm(&multi),"cancelled train disarm");
 reset();multi.frame_count=33;check(dag_shared_probe_arm(&multi)!=0&&!submits,"bounded frame capacity rejects before hardware");
 generic_window_case();
 dag_shared_operation("W3_LEASE_FSYNC","test retained safety lease",10,20,0);
 dag_shared_npu_observation("NPU_RUN_STORE",30,31,30,0,72);
 dag_shared_npu_observation("NPU_LAYER_PROGRESS",32,33,30,2,72);
 check(!fflush(operation_log),"persistent operation log flush");
 rewind(operation_log);char persisted[2048];unsigned observations=0;
 while(fgets(persisted,sizeof persisted,operation_log))if(strstr(persisted,"NPU_RUN_STORE")||strstr(persisted,"NPU_LAYER_PROGRESS")||strstr(persisted,"W3_LEASE_FSYNC"))++observations;
 check(observations==3,"native operation/progress telemetry persists independently of light hardware logs");
 fclose(operation_log);puts("FFT_NPU_PROBE_PROTOCOL_PASS software only; no hardware overlap or numerical claim");return 0;
}
