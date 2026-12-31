#include "../../vendor/dagtest/dag/nms_hw.c"
#include "../../vendor/dagtest/dag/image_hw.c"
#define fft_init unused_hardware_fft_init
#include "../../vendor/dagtest/dag/shared_rp_protocol.c"
#undef fft_init
#include <stdlib.h>

volatile sig_atomic_t interrupted=0;
static W3Context context;
W3Context *w3_current=&context;
static unsigned char memory[8*1024*1024];
static uint32_t registers[64],guard_value,rx_address,rx_bytes;
static unsigned image_delivered,rp0_finished,prepare_rx,prepare_tx,range_device,range_cpu,arm_count;
static int fail_dma,corrupt_rx,bad_receiver,rx_already_complete;
static unsigned soft_case,image_only_case,fft_initializations;
static uint64_t ticks;
static void check(int good,const char *message){if(!good){fprintf(stderr,"FAIL: %s\n",message);exit(1);}}
int errorf(const char *format,...){(void)format;return -1;}
void dag_shared_record(const char *event,const char *detail){check(event&&detail,"critical phase evidence survives light trace mode");}
int w3_valid_lease(void *owner){return owner==&context?0:-1;}
int dag_shared_matches(unsigned partition,const char *kind){return partition>1||!kind?-1:0;}
int dag_shared_fft_current_mode(void){return 1;}
int w3_lease(W3Context *owner,const char *state){(void)owner;(void)state;return 0;}
uint64_t now_ms(void){return ++ticks;}
uint64_t w3_ns(void){return ++ticks*1000;}
void pause_us(unsigned delay){(void)delay;}
void error_sink(FILE *file){(void)file;}
int path_join(char *out,size_t cap,const char *first,const char *second){return snprintf(out,cap,"%s/%s",first,second)>=(int)cap?-1:0;}
static uint32_t read_bus(void *owner,unsigned space,unsigned offset){
 (void)owner;
 if(space==2)return guard_value;
 if(space==1)return 0;
 if(offset==0x48)return rx_address+(corrupt_rx?64:0);
 if(offset==0x34)return rx_already_complete||rp0_finished?0x1002:0;
 if(offset==4)return 0x1002;
 return 0;
}
static int write_bus(void *owner,unsigned space,unsigned offset,uint32_t value){
 (void)owner;(void)offset;
 if(space==2){check(value==2||value==3||!context.b.hw.p.active,"no reset while either DMA context active");guard_value=value;}
 if(space==1&&(value&4u)){check(!context.b.hw.p.active,"no NMS re-ARM in a live packet");++arm_count;}
 if(space==0)check(!(value&4u),"no DMA reset");
 return 0;
}
int wait_gpio(Protocol *protocol,uint32_t mask,uint32_t value){(void)protocol;(void)mask;(void)value;return 0;}
int dma_quiet(Protocol *protocol){return protocol->active?-1:0;}
int fft_init(Protocol *protocol,unsigned mode){check(mode<=3&&!protocol->active,"FFT mode only before DMA, never while parked");++fft_initializations;return 0;}
int control(Protocol *protocol,unsigned target,int commit,int run,int stream,int writer,int quiet,int abort){
 (void)commit;
 if(handoff_owner&&handoff_owner->phase>=DAG_HANDOFF_RP0_INPUT&&!handoff_owner->writer_complete_ns)
  check(run&&stream&&writer&&!quiet&&!abort,"route handoff preserves RP1 run/stream/writer");
 if(protocol->active&2u)check(guard_value==2,"change route only with RP0 isolated");
 protocol->control=target|8u|16u|32u;return 0;
}
int cfg_write(Protocol *protocol,unsigned offset,uint32_t value){
 (void)protocol;registers[offset/4]=value;
 if(offset==0&&value==1){image_delivered=0;registers[0xc4/4]=0x10;}
 return 0;
}
int cfg(Protocol *protocol,unsigned offset,int writing,uint32_t value,uint32_t *result){
 (void)protocol;(void)value;check(!writing,"reads use existing mailbox");
 if(offset==0x80)*result=image_delivered?(rp0_finished?0x21:0x22):0;
 else if(offset==0xc4)*result=image_delivered?(rp0_finished?0xeb:0x30):registers[offset/4];
 else if(offset==0xcc||offset==0xd0)*result=image_delivered&&rp0_finished?(soft_case?14080:IM_TRANSACTIONS):0;
 else if(offset==0xe0)*result=image_delivered?640u*(soft_case?352u:320u)*2u-(bad_receiver?1:0):0;
 else if(offset==0xe4||offset==0xe8)*result=image_delivered?640u*(soft_case?352u:320u):0;
 else *result=registers[offset/4];
 return 0;
}
int cfg_expect(Protocol *protocol,unsigned offset,uint32_t expected){
 if(offset==0x8c||offset==0xec||offset==0xc8)return 0;
 uint32_t actual;return cfg(protocol,offset,0,0,&actual)||actual!=expected?-1:0;
}
int alloc_buffer(Allocator *arena,Buffer *buffer,const char *name,size_t bytes){
 memset(buffer,0,sizeof *buffer);buffer->off=arena->used+64;buffer->bytes=bytes;buffer->rounded=(bytes+63)&~63u;
 buffer->phys=arena->phys+buffer->off;snprintf(buffer->name,sizeof buffer->name,"%s",name);
 arena->used=buffer->off+buffer->rounded+64;return arena->used>sizeof memory?-1:0;
}
int check_allocator(const Allocator *arena,const Buffer *buffers,size_t count){
 for(size_t index=0;index<count;index++){
  check(buffers[index].phys==arena->phys+buffers[index].off,"physical/virtual binding");
  for(size_t previous=0;previous<index;previous++)check(buffers[index].off-64>=buffers[previous].off+buffers[previous].rounded+64||
    buffers[previous].off-64>=buffers[index].off+buffers[index].rounded+64,"cache-line plus guards are disjoint");
 }return 0;
}
int buffer_upload(Hardware *hardware,const Buffer *buffer,const unsigned char *data,int fill){
 check(!hardware->cache_device,"all CPU fills precede active DMA");
 memset(memory+buffer->off,fill,buffer->rounded);if(data)memcpy(memory+buffer->off,data,buffer->bytes);return 0;
}
int buffer_canaries(Hardware *hardware,const Buffer *buffer,int entire){(void)buffer;(void)entire;check(!hardware->cache_device,"CPU canary after both devices release");return 0;}
int buffer_download(Hardware *hardware,const Buffer *buffer,unsigned char *data,int entire){
 (void)entire;check(!hardware->cache_device&&!hardware->p.active&&rp0_finished&&image_delivered,"download only after physical completions");
 memcpy(data,memory+buffer->off,buffer->bytes);return 0;
}
int cache_sync(Hardware *hardware,int cpu){(void)hardware;(void)cpu;check(0,"no whole-arena sync in phased path");return -1;}
int cache_sync_buffer(Hardware *hardware,const Buffer *buffer,int cpu){
 check(buffer->off%64==0&&buffer->rounded%64==0,"cache-line alignment");
 if(cpu){check(!hardware->p.active&&rp0_finished&&image_delivered,"range ownership not released early");++range_cpu;}
 else{check(!hardware->p.active,"preparation before DMA");++range_device;}
 return 0;
}
int dma_prepare(Protocol *protocol,int rx){
 if(rx){check(!protocol->active,"S2MM configured exactly once before RP0 input");++prepare_rx;}
 else{check(!(protocol->active&1u),"no second live MM2S");++prepare_tx;}
 protocol->prepared|=1u<<rx;return 0;
}
int dma_submit(Protocol *protocol,int rx,uint32_t address,size_t bytes){
 check(protocol->prepared&(1u<<rx),"prepared channel required");protocol->prepared&=~(1u<<rx);
 if(rx){check(!protocol->active,"RX first");rx_address=address;rx_bytes=bytes;}
 protocol->active|=1u<<rx;return 0;
}
static void word(unsigned char *destination,unsigned value){for(unsigned byte=0;byte<4;byte++)destination[byte]=value>>(8*byte);}
int dma_wait(Protocol *protocol,int rx,size_t bytes){
 if(fail_dma)return -1;
 check(protocol->active&(1u<<rx),"same live channel required");
 if(rx){
  check(bytes==rx_bytes,"original RX requested length retained");rp0_finished=1;
  unsigned char *destination=memory+(rx_address-context.b.hw.arena.phys);
  const unsigned header[]={0x4e4d5231,1,0,1,1,9,0x4e4d1001,0,1};
  for(unsigned index=0;index<9;index++)word(destination+4*index,header[index]);
 }else if(bytes==640u*(soft_case?352u:320u)*8u){image_delivered=1;if(image_only_case)rp0_finished=1;}
 protocol->active&=~(1u<<rx);return 0;
}
static void reset(void){
 memset(&context,0,sizeof context);memset(registers,0,sizeof registers);memset(memory,0,sizeof memory);
 context.b.hw.arena=(Allocator){0x30000000,sizeof memory,0};
 context.b.hw.clean=context.b.hw.input_drained=1;context.b.hw.p.timeout=1000;
 context.b.hw.p.bus.read=read_bus;context.b.hw.p.bus.write=write_bus;
 context.b.hw.log=tmpfile();check(context.b.hw.log!=NULL,"host trace");
 enabled=initialized=1;armed_once=last_sequence=0;handoff_owner=NULL;handoff_fft_allocated=0;handoff_fft_mode=-1;
 handoff_generation=0;
 registers[0xec/4]=WR_ID;
 check(!alloc_buffer(&context.b.hw.arena,&source,"image source",1802240)&&
  !alloc_buffer(&context.b.hw.arena,&dest,"image output",901120)&&!alloc_buffer(&context.b.hw.arena,&unused_b,"inactive",901120)&&
  !alloc_buffer(&context.b.hw.arena,&input_buffer,"nms source",24+12*DAG_NMS_MAX)&&
  !alloc_buffer(&context.b.hw.arena,&output_buffer,"nms output",32+4*((DAG_NMS_MAX+31)/32)),"private buffer allocation");
 guard_value=2;rx_address=rx_bytes=image_delivered=rp0_finished=prepare_rx=prepare_tx=range_device=range_cpu=arm_count=0;
 fail_dma=corrupt_rx=bad_receiver=rx_already_complete=0;soft_case=image_only_case=fft_initializations=0;ticks=0;interrupted=0;
}
int main(void){
 unsigned char *image=calloc(1,IM_INPUT_BYTES),*image_output=calloc(1,IM_OUTPUT_BYTES);
 unsigned char packet[36],result[36];DagNmsBox box={0,0,8,8,0};
 check(image&&image_output&&!dag_nms_encode(&box,1,1,packet,sizeof packet),"input fixtures");
 for(unsigned parked=0;parked<4;parked++){
  reset();DagDualRpTask task={0};
  check(dag_dual_rp_start(&task)!=0,"cannot start without preparation");
  if(parked==3){
   context.b.npu_core_initialized=1;
   check(dag_dual_rp_prepare(&task,packet,sizeof packet,image,-1)!=0,"standalone probe still forbids resident SDK sessions");
   check(!dag_dual_rp_prepare_runtime(&task,packet,sizeof packet,image),"runtime reuses idle sessions under shared-device exclusion");
  }else check(!dag_dual_rp_prepare(&task,packet,sizeof packet,image,-1),"prepare once");
  DagDualRpTask second={0};check(dag_dual_rp_prepare(&second,packet,sizeof packet,image,-1)!=0,"exclusive phase owner");
  check(!dag_dual_rp_start(&task)&&!dag_dual_rp_wait_input(&task),"RX retained while TX completes");
  check(context.b.hw.p.active==2,"pending RX is not released with MM2S");
  check(dag_dual_rp_image_start(&task)!=0,"cannot reuse input slot without required Guard/phase transition");
  if(parked==2)rx_already_complete=1;
  check(parked?!dag_dual_rp_park(&task):!dag_dual_rp_rp0_finish(&task),"park or serial completion");
  check(!dag_dual_rp_image_start(&task)&&!dag_dual_rp_image_input_done(&task),"receiver-side input proof");
  if(parked)check(!dag_dual_rp_rp0_finish(&task),"restore same result without re-ARM");
  check(!dag_dual_rp_finish(&task,result,image_output),"physical completion and cache visibility");
  check(task.phase==DAG_HANDOFF_COMPLETE&&prepare_rx==1&&prepare_tx==2&&arm_count==1,"one ARM, one RX context, two TX generations");
  check(range_device==5&&range_cpu==5&&!context.b.hw.cache_device&&!context.b.hw.active,"bounded separate range ownership release");
  check(!dag_nms_header(result,sizeof result,1,1)&&dag_le32(result+32)==1,"same packet identity delivered");
  check(dag_dual_rp_finish(&task,result,image_output)!=0,"duplicate finish rejected");fclose(context.b.hw.log);
 }
 reset();DagDualRpTask task={0};check(!dag_dual_rp_prepare(&task,packet,sizeof packet,image,-1)&&!dag_dual_rp_start(&task),"failure setup");
 fail_dma=1;check(dag_dual_rp_wait_input(&task)!=0&&context.failed&&context.b.hw.tainted&&context.b.hw.cache_device,"DMA failure retains ownership/quarantine");fclose(context.b.hw.log);
 reset();memset(&task,0,sizeof task);check(!dag_dual_rp_prepare(&task,packet,sizeof packet,image,-1)&&!dag_dual_rp_start(&task)&&!dag_dual_rp_wait_input(&task),"RX identity setup");
 corrupt_rx=1;check(dag_dual_rp_park(&task)!=0&&context.failed,"changed RX descriptor rejected");fclose(context.b.hw.log);
 reset();memset(&task,0,sizeof task);unsigned char fft[8192]={0},fft_output[8192];
 check(!dag_dual_rp_prepare(&task,fft,sizeof fft,image,1)&&!dag_dual_rp_start(&task)&&!dag_dual_rp_wait_input(&task)&&
  !dag_dual_rp_park(&task)&&!dag_dual_rp_image_start(&task)&&!dag_dual_rp_image_input_done(&task)&&
  !dag_dual_rp_rp0_finish(&task)&&!dag_dual_rp_finish(&task,fft_output,image_output),"FFT uses the same bounded RX preservation protocol, not a new DMA implementation");
 check(!arm_count&&prepare_rx==1&&prepare_tx==2,"FFT mode not reinitialized after parking");fclose(context.b.hw.log);
 reset();memset(&task,0,sizeof task);check(!dag_dual_rp_prepare(&task,packet,sizeof packet,image,-1)&&!dag_dual_rp_start(&task)&&
  !dag_dual_rp_wait_input(&task)&&!dag_dual_rp_park(&task)&&!dag_dual_rp_image_start(&task),"receiver failure setup");
 bad_receiver=1;check(dag_dual_rp_image_input_done(&task)!=0&&context.failed&&context.b.hw.p.active==2&&context.b.hw.cache_device,
  "MM2S IOC alone never substitutes receiver delivery; unknown RX retained on bounded timeout");fclose(context.b.hw.log);
 unsigned char *soft_input=calloc(1,1802240),*soft_output=calloc(1,901120);
 check(soft_input&&soft_output,"Soft352 fixtures");
 reset();soft_case=1;memset(&task,0,sizeof task);
 check(!dag_dual_rp_prepare_runtime_image(&task,packet,sizeof packet,soft_input,1,-1)&&
  !dag_dual_rp_start(&task)&&!dag_dual_rp_wait_input(&task)&&!dag_dual_rp_park(&task)&&
  !dag_dual_rp_image_start(&task)&&!dag_dual_rp_image_input_done(&task)&&
  !dag_dual_rp_rp0_finish(&task)&&!dag_dual_rp_finish(&task,result,soft_output),"Soft352 preserves NMS RX and independent Writer");
 check(task.image_input.bytes==1802240&&task.image_output.bytes==901120&&prepare_rx==1&&arm_count==1,"Soft352 exact geometry and no rearm");fclose(context.b.hw.log);
 reset();soft_case=1;memset(&task,0,sizeof task);
 check(!dag_dual_rp_prepare_runtime_image(&task,fft,sizeof fft,soft_input,1,1)&&
  !dag_dual_rp_image_first_start(&task)&&!dag_dual_rp_image_input_done(&task)&&
  !dag_dual_rp_fft_after_image(&task)&&!dag_dual_rp_finish(&task,fft_output,soft_output),"Soft Writer ownership survives next complete FFT frame");
 check(!fft_initializations&&!arm_count&&prepare_rx==1&&prepare_tx==2&&!task.parked,"frame handoff does not park/reinitialize an unfinished FFT");fclose(context.b.hw.log);
 reset();soft_case=image_only_case=1;memset(&task,0,sizeof task);
 check(!dag_dual_rp_prepare_image_only(&task,soft_input,1)&&!dag_dual_rp_image_first_start(&task)&&
  !dag_dual_rp_image_input_done(&task)&&!dag_dual_rp_finish(&task,result,soft_output),"Image-only context retained through result sync");
 check(range_device==3&&range_cpu==3&&!prepare_rx&&!arm_count,"Image-only never resets/prepares RP0 receive context");fclose(context.b.hw.log);
 free(soft_input);free(soft_output);free(image);free(image_output);puts("DUAL_RP_HANDOFF_PROTOCOL_PASS host-only: no reset/rearm/RX overwrite/early ownership release");return 0;
}
