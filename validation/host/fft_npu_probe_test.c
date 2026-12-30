#include "../../vendor/dagtest/dag/shared_device.c"
#include <stdlib.h>

volatile sig_atomic_t interrupted;
unsigned eo_expected_layers=72;
uint64_t eo_submit_ns=1;
static W3Context context;
W3Context *w3_current=&context;
static uint32_t mirrors[0x41084/4];
static uint64_t ticks;
static unsigned reads,submits,fail_dma,completed_before_probe,fft_initializations;
static void check(int valid,const char *message){if(!valid){fprintf(stderr,"FAIL %s\n",message);exit(1);}}
int errorf(const char *format,...){(void)format;return -1;}
int w3_valid_lease(void *owner){return owner==&context?0:-1;}
uint64_t w3_ns(void){return ++ticks*1000;}
void pause_us(unsigned delay){(void)delay;}
static uint32_t read_bus(void *opaque,unsigned space,unsigned offset){(void)opaque;(void)space;(void)offset;return 0;}
static int write_bus(void *opaque,unsigned space,unsigned offset,uint32_t value){(void)opaque;(void)space;(void)offset;(void)value;return 0;}
int dma_quiet(Protocol *protocol){return protocol->active?-1:0;}
int wait_gpio(Protocol *protocol,uint32_t mask,uint32_t value){(void)protocol;(void)mask;(void)value;return 0;}
int control(Protocol *protocol,unsigned target,int reset,int run,int stream,int writer,int quiesce,int isolate){
 (void)reset;(void)run;(void)stream;(void)writer;(void)quiesce;(void)isolate;protocol->control=target;return 0;
}
int cfg(Protocol *protocol,unsigned offset,int write_value,uint32_t value,uint32_t *output){
 (void)protocol;(void)write_value;(void)value;*output=offset==0xc4?0xb:0;return 0;
}
int fft_init(Protocol *protocol,unsigned mode){(void)protocol;++fft_initializations;check(!context.b.npu_pending,"FFT route/mode prepared before NPU RUN");return mode? -1:0;}
int buffer_upload(Hardware *hardware,const Buffer *buffer,const unsigned char *input,int fill){
 (void)buffer;(void)input;(void)fill;return hardware->cache_device?-1:0;
}
int cache_sync(Hardware *hardware,int cpu){hardware->cache_device=!cpu;return 0;}
int buffer_canaries(Hardware *hardware,const Buffer *buffer,int entire){(void)buffer;(void)entire;return hardware->cache_device?-1:0;}
int buffer_download(Hardware *hardware,const Buffer *buffer,unsigned char *output,int entire){
 (void)entire;check(!hardware->cache_device,"output synchronized before CPU access");memset(output,7,buffer->bytes);return 0;
}
int dma_prepare(Protocol *protocol,int receive){(void)protocol;(void)receive;return 0;}
int dma_submit(Protocol *protocol,int receive,uint32_t physical,size_t bytes){
 (void)physical;check(bytes==8192,"exact FFT Buffer extent");protocol->active|=1u<<receive;++submits;return 0;
}
int dma_wait(Protocol *protocol,int receive,size_t bytes){(void)bytes;if(fail_dma)return -1;protocol->active&=~(1u<<receive);return 0;}
int b1_runtime_read(void *owner,uint64_t address,uint32_t *value){
 check(owner==&context.b&&address==0xc,"only real layer register observed");
 *value=completed_before_probe?72:++reads;return 0;
}
static void reset(void){
 memset(&context,0,sizeof context);memset(mirrors,0,sizeof mirrors);
 mirrors[0x80/4]=mirrors[0x41080/4]=1;context.b.gp[1]=mirrors;
 context.b.hw.p.bus.read=read_bus;context.b.hw.p.bus.write=write_bus;
 context.b.hw.clean=context.b.hw.input_drained=1;context.command.completed=1;context.timeout=10;
 initialized=1;strcpy(resident[0],"fft");armed_probe=NULL;active_probe=NULL;
 reads=submits=fail_dma=completed_before_probe=fft_initializations=0;fft_samples=0;ticks=0;interrupted=0;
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
 context.b.npu_pending=1;context.b.hw.clean=0;
 check(!dag_shared_probe_after_run(&context)&&probe.triggered&&probe.completed,"explicit compute-only FFT executes");
 check(context.b.npu_pending&&!context.b.hw.clean&&!context.failed,"NPU lease and dirty state retained");
 check(probe.layers_before==2&&probe.layers_after==3&&probe.npu_run_ns==1&&
       probe.layer_before_ns<probe.mm2s_begin_ns&&probe.mm2s_begin_ns<probe.dma_complete_ns&&
       probe.dma_complete_ns<probe.layer_after_ns,"timestamps bound hardware register events, not API start");
 check(dag_shared_ready()!=0,"exception does not escape compute-only scope");
 check(!dag_shared_probe_disarm(&probe)&&dag_shared_probe_disarm(&probe)!=0,"explicit single disarm");
 reset();check(!dag_shared_probe_arm(&probe),"rearm isolated test");context.b.npu_pending=1;context.b.hw.clean=0;fail_dma=1;
 check(dag_shared_probe_after_run(&context)!=0&&context.failed&&context.b.hw.tainted&&!probe.completed,"DMA failure quarantines, no success");
 check(!dag_shared_probe_disarm(&probe),"failure safely releases host pointer only");
 reset();check(!dag_shared_probe_arm(&probe),"missed window arm");context.b.npu_pending=1;context.b.hw.clean=0;completed_before_probe=1;
 check(!dag_shared_probe_after_run(&context)&&probe.missed_window&&!probe.triggered&&!submits,"finished NPU cannot prove overlap or trigger fake FFT");
 check(!dag_shared_probe_disarm(&probe),"missed window pointer retired");
 fclose(operation_log);puts("FFT_NPU_PROBE_PROTOCOL_PASS software only; no hardware overlap or numerical claim");return 0;
}
