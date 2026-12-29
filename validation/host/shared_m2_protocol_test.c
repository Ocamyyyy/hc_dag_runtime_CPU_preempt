#include "../../vendor/dagtest/dag/shared_device.c"
#include <stdlib.h>

volatile sig_atomic_t interrupted=0;
static W3Context context;
W3Context *w3_current=&context;
static uint32_t mirrors[0x41084/4];
static uint32_t parameters;
static unsigned core_busy,stream_enabled,load_mode,starts,transmits,receives,full_idle_while_busy;
static unsigned fail_dma,hold_busy,bad_lease;
static uint64_t ticks;

static void check(int value,const char *message){if(!value){fprintf(stderr,"FAIL: %s\n",message);exit(1);}}
int errorf(const char *format,...){(void)format;return -1;}
int w3_valid_lease(void *owner){check(owner==&context,"same W3 owner");return bad_lease?-1:0;}
uint64_t now_ms(void){return ++ticks;}
uint64_t w3_ns(void){return ticks*1000000;}
void pause_us(unsigned delay){(void)delay;}
static uint32_t read_bus(void *opaque,unsigned space,unsigned offset){
 (void)opaque;check(space==1&&offset==8,"M2 guard read");
 return core_busy?0x7d15:0x7d95;
}
int wait_gpio(Protocol *protocol,uint32_t mask,uint32_t expected){
 uint32_t actual=protocol->bus.read(protocol->bus.opaque,1,8);
 if(core_busy&&(mask&0x80))++full_idle_while_busy;
 return (actual&mask)==expected?0:-1;
}
int dma_quiet(Protocol *protocol){return protocol->active?-1:0;}
int control(Protocol *protocol,unsigned target,int reset,int run,int stream,int writer,int quiesce,int isolate){
 check(target==1,"RP1 route retained");
 protocol->control=target|(reset?2:0)|(run?8:0)|(stream?16:0)|(writer?32:0)|(quiesce?64:0)|(isolate?128:0);
 stream_enabled=stream;return 0;
}
int cfg(Protocol *protocol,unsigned offset,int write_value,uint32_t value,uint32_t *result){
 (void)protocol;(void)value;check(!write_value,"read-only mailbox query");
 *result=offset==0x80?(core_busy?1:load_mode?2:4):offset==0xc4?0xb:offset==4?parameters:0;
 return 0;
}
int cfg_write(Protocol *protocol,unsigned offset,uint32_t value){
 (void)protocol;
 if(offset==4){check(!core_busy,"parameters only while idle");parameters=value;load_mode=value&1;return 0;}
 check(offset==0&&value==1&&!core_busy,"fresh M2 start");
 core_busy=1;++starts;return 0;
}
int cfg_expect(Protocol *protocol,unsigned offset,uint32_t expected){
 uint32_t value;return cfg(protocol,offset,0,0,&value)||value!=expected?-1:0;
}
int buffer_upload(Hardware *hardware,const Buffer *buffer,const unsigned char *input,int fill){
 (void)input;(void)fill;check(!hardware->cache_device&&buffer->bytes==((parameters>>1)*4),"owned CPU upload extent");return 0;
}
int buffer_canaries(Hardware *hardware,const Buffer *buffer,int entire){
 (void)buffer;(void)entire;check(!hardware->cache_device,"canaries after output synchronization");return 0;
}
int buffer_download(Hardware *hardware,const Buffer *buffer,unsigned char *output,int entire){
 (void)entire;check(!hardware->cache_device&&!core_busy,"download after real completion boundary");
 memset(output,0,buffer->bytes);return 0;
}
int cache_sync(Hardware *hardware,int to_cpu){hardware->cache_device=!to_cpu;return 0;}
int dma_prepare(Protocol *protocol,int receive){
 (void)protocol;check(core_busy,"DMA prepared after START while M2 awaits input");
 check(!receive||!load_mode,"no S2MM during coefficient load");return 0;
}
int dma_submit(Protocol *protocol,int receive,uint32_t address,size_t bytes){
 (void)address;check(core_busy&&stream_enabled&&bytes==((parameters>>1)*4),"DMA feeds current started M2 operation");
 if(receive){check(!load_mode,"coefficient path must be MM2S only");++receives;}
 else {check(load_mode||(protocol->active&2),"S2MM submitted before data MM2S");++transmits;}
 protocol->active|=1u<<receive;return 0;
}
int dma_wait(Protocol *protocol,int receive,size_t bytes){
 (void)bytes;if(fail_dma)return -1;
 protocol->active&=~(1u<<receive);
 if(!protocol->active&&!hold_busy)core_busy=0;
 return 0;
}
static void reset(void){
 memset(&context,0,sizeof context);memset(mirrors,0,sizeof mirrors);
 mirrors[0x80/4]=mirrors[0x41080/4]=1;context.b.gp[1]=mirrors;
 context.b.hw.p.bus.read=read_bus;context.b.hw.clean=context.b.hw.input_drained=1;context.timeout=5;
 initialized=1;strcpy(resident[1],"m2");fft_source.bytes=fft_destination.bytes=16384;
 parameters=core_busy=stream_enabled=load_mode=starts=transmits=receives=full_idle_while_busy=0;
 fail_dma=hold_busy=bad_lease=0;ticks=0;
}
int main(void){
 unsigned char input[16384]={0},coefficient[16384]={0},output[16384];uint32_t status=0;
 operation_log=tmpfile();check(operation_log!=NULL,"host-only log");
 reset();check(!dag_shared_m2_frame(input,coefficient,output,2048,&status),"2048 coefficient and data transactions complete without waiting for idle before DMA");
 check(starts==2&&transmits==2&&receives==1&&!full_idle_while_busy,"MM2S-only coefficient, then S2MM/MM2S, no circular idle check");
 check(!context.b.hw.cache_device&&context.b.hw.clean&&context.b.hw.input_drained&&!context.failed,"post-DMA global drain retained");
 check(!dag_shared_m2_frame(input,coefficient,output,4096,&status)&&starts==4&&transmits==4&&receives==2,"repeat at 4096 with fresh coefficient load");
 reset();bad_lease=1;check(dag_shared_m2_frame(input,coefficient,output,2048,&status)!=0&&!starts&&!transmits,"invalid lease rejected before start");
 reset();mirrors[0x80/4]=0;check(dag_shared_m2_frame(input,coefficient,output,2048,&status)!=0&&!starts&&!transmits,"MIG calibration guard retained");
 reset();context.b.npu_pending=1;check(dag_shared_m2_frame(input,coefficient,output,2048,&status)!=0&&!starts,"NPU ownership guard retained");
 reset();context.b.hw.cache_device=1;check(dag_shared_m2_frame(input,coefficient,output,2048,&status)!=0&&!starts,"cache ownership guard retained");
 reset();fail_dma=1;check(dag_shared_m2_frame(input,coefficient,output,2048,&status)!=0&&context.failed&&context.b.hw.tainted,"DMA failure quarantines transaction");
 unsigned submitted=transmits;check(dag_shared_m2_frame(input,coefficient,output,2048,&status)!=0&&transmits==submitted,"no automatic reuse after failure");
 reset();hold_busy=1;check(dag_shared_m2_frame(input,coefficient,output,2048,&status)!=0&&context.failed,"completion timeout still fails closed");
 fclose(operation_log);puts("SHARED_M2_PROTOCOL_PASS modeled bus only; no board/numerical validation");return 0;
}
