#include "../../vendor/dagtest/dag/shared_device.c"
#include <stdlib.h>

volatile sig_atomic_t interrupted=0;
static W3Context context;
W3Context *w3_current=&context;
static uint32_t gpio[0x41084/4];
static unsigned writes,loads,readmits;
static uint64_t ticks;
static void check(int value,const char *message){if(!value){fprintf(stderr,"FAIL: %s\n",message);exit(1);}}
int errorf(const char *format,...){(void)format;return -1;}
void json_quote(FILE *output,const char *value){fprintf(output,"\"%s\"",value);}
int w3_valid_lease(void *owner){return owner==&context?0:-1;}
int w3_lease(W3Context *owner,const char *state){(void)state;return owner==&context?0:-1;}
uint64_t w3_ns(void){return ++ticks;}
int dma_quiet(Protocol *protocol){return protocol->active?-1:0;}
int cfg_expect(Protocol *protocol,unsigned offset,uint32_t expected){(void)protocol;(void)offset;(void)expected;return 0;}
int cfg(Protocol *protocol,unsigned offset,int writing,uint32_t value,uint32_t *result){
 (void)protocol;(void)value;check(!writing,"peer mailbox only read");
 *result=offset==0x80?0x22:offset==0xc4?0x30:offset==0xe0?450560:offset==0xe8?225280:0;return 0;
}
int wait_gpio(Protocol *protocol,uint32_t mask,uint32_t value){(void)protocol;return mask==1&&!value?0:-1;}
static int write_bus(void *owner,unsigned space,unsigned offset,uint32_t value){
 (void)owner;check(offset==0,"no unrelated register write");
 if(space==2)check(value==0||value==2,"only target RP0 Guard isolate/reopen");
 else check(space==1&&value==0xa0,"non-target GPIO control bits preserved");
 ++writes;return 0;
}
int dag_shared_transfer_only(Hardware *hardware,const Bit *bit,const char *root){
 (void)root;check(hardware==&context.b.hw&&bit->rp==0,"same physical device and target");
 check(writes==2&&hardware->active&&hardware->cache_device,"Writer and range ownership retained through transfer");++loads;return 0;
}
int dag_nms_readmit(void){++readmits;return 0;}
static void reset(void){
 memset(&context,0,sizeof context);memset(gpio,0,sizeof gpio);gpio[0x80/4]=gpio[0x41080/4]=1;
 context.b.gp[1]=gpio;context.b.hw.p.bus.write=write_bus;
 context.b.hw.p.control=0x39;context.b.hw.p.shadow=0xa4;context.b.hw.active=context.b.hw.cache_device=1;
 strcpy(context.b.hw.loaded_sha[1],"peer immutable firmware");strcpy(resident[1],"imagemake");
 initialized=1;writes=loads=readmits=0;ticks=0;
}
int main(void){
 Bit bit={0};bit.rp=0;bit.bytes=1024;strcpy(bit.kind,"nms");memset(bit.sha,'a',64);strcpy(bit.filename,"nms.bin");
 operation_log=tmpfile();check(operation_log!=NULL,"host log");
 reset();DagLocalDpr state={0};check(!dag_shared_local_prepare(&bit,&state)&&writes==2,"target-local preparation");
 check(!dag_shared_local_transfer(&bit,"/unused",&state)&&loads==1,"loader has no extra GPIO or DMA operations");
 check(!dag_shared_local_restore(&bit,&state)&&readmits==1&&writes==3,"peer identity preserved and target restored");
 check(context.b.hw.active&&context.b.hw.cache_device&&context.b.hw.p.control==0x39&&
  !strcmp(resident[1],"imagemake")&&!strcmp(resident[0],"nms"),"source context remains owned; no global clean/reset");
 check(dag_shared_local_restore(&bit,&state)!=0&&dag_shared_local_transfer(&bit,"/unused",&state)!=0,"no duplicate commit/load");
 reset();memset(&state,0,sizeof state);context.b.npu_pending=1;
 check(dag_shared_local_prepare(&bit,&state)!=0&&!writes,"active NPU remains gated");
 reset();memset(&state,0,sizeof state);context.b.npu_core_initialized=1;
 check(dag_shared_local_prepare(&bit,&state)!=0&&!writes,"resident real SDK Session also gated for this unqualified probe");
 reset();memset(&state,0,sizeof state);context.b.hw.p.active=2;
 check(dag_shared_local_prepare(&bit,&state)!=0&&!writes,"pending RX context prevents local DPR");
 reset();memset(&state,0,sizeof state);check(!dag_shared_local_prepare(&bit,&state),"identity fixture");
 Bit other=bit;other.sha[0]='b';check(dag_shared_local_transfer(&other,"/unused",&state)!=0&&!loads,"target identity bound across phases");
 check(!dag_shared_local_transfer(&bit,"/unused",&state),"same target accepted");context.b.hw.p.control^=8;
 check(dag_shared_local_restore(&bit,&state)!=0&&!readmits,"peer control damage fails closed");
 fclose(operation_log);puts("LOCAL_DPR_PROTOCOL_PASS host-only; no board safety qualification");return 0;
}
