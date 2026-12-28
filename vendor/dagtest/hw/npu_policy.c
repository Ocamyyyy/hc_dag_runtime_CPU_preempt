#include "npu_policy.h"
#include <string.h>
#include <stdlib.h>
static int fail(ManualNpuPolicy *p,const char *s){p->failed=1;return errorf("L6 %s; retain all buffers, no retry/reset",s);}
static void note(ManualNpuPolicy *p,const char *s){if(p->log)fprintf(p->log,"{\"event\":\"L6_POLICY\",\"message\":\"%s\",\"run_submitted\":%s}\n",s,p->submitted?"true":"false");}
static int readraw(ManualNpuPolicy *p,uint64_t a,uint32_t *v){if(interrupted||p->raw.read32(p->raw.ctx,a,v))return fail(p,"public read failed");return 0;}
static int level(ManualNpuPolicy *p,uint64_t a,uint32_t want){uint64_t start=now_ms();for(unsigned i=0;i<4096;i++){uint32_t v;if(readraw(p,a,&v))return -1;if(v==want)return 0;if(now_ms()-start>=p->io.timeout_ms)break;pause_us(20);}return fail(p,"public configuration readback timeout");}
static int read32(void *ctx,uint64_t a,uint32_t *v){ManualNpuPolicy *p=ctx;
 int mmu=a>=MANUAL_MMU+0x20&&a<MANUAL_MMU+0x220;
 if(a%4||(!mmu&&a!=MANUAL_MMU+4&&a!=MANUAL_MMU+0xc&&a!=MANUAL_MMU+0x18&&a!=MANUAL_MMU+0x1c&&a!=0xc&&a!=0x10&&a!=0x14&&a!=0xd0&&a!=4&&a!=0x1c&&a!=0x2c&&a!=0x34&&a!=0xcc)){errorf("L6 rejected Runtime read offset=0x%llx",(unsigned long long)a);return fail(p,"read outside Runtime public whitelist");}
 return readraw(p,a,v);
}
static int clear_request(ManualNpuPolicy *p,int already_submitted){
 uint32_t before,debug,status,stats[3];if(readraw(p,4,&before)||before>1||(!already_submitted&&before)||readraw(p,0,&debug)||readraw(p,8,&status))return fail(p,"clear initial request/state unavailable");
 for(unsigned i=0;i<3;i++)if(readraw(p,0xc+4*i,&stats[i]))return -1;
 if(!already_submitted&&p->raw.write32(p->raw.ctx,4,1))return fail(p,"clear write failed");
 uint32_t want=debug^0x80000001u;
 if(p->raw.write32(p->raw.ctx,0,want)||level(p,0,want)||p->raw.write32(p->raw.ctx,0,debug)||level(p,0,debug))return fail(p,"same-host DEBUG ordered commit witness failed");
 int saw_one=0;uint64_t start=now_ms();uint32_t v=1;
 for(unsigned i=0;i<4096;i++){if(readraw(p,4,&v))return -1;if(v&1)saw_one=1;else break;if(now_ms()-start>=p->io.timeout_ms)break;pause_us(20);}
 if(v)return fail(p,"clear acknowledgement timeout");
 for(unsigned i=0;i<3;i++)if(level(p,0xc+4*i,0))return -1;
 uint32_t after;if(readraw(p,8,&after))return -1;
 p->clear_verified=1;p->clears++;
 if(p->log)fprintf(p->log,"{\"event\":\"L6_CLEAR_CONFIRMED\",\"epoch\":%u,\"request_one_observed\":%s,\"ddr_state_before\":%u,\"ddr_state_after\":%u,\"prior_layer_count\":%u,\"known_initial_handshake\":true,\"same_host_debug_commit\":true,\"global_drain\":false}\n",p->clears,saw_one?"true":"false",status,after,stats[0]);
 return 0;
}
int manual_npu_confirm(ManualNpuPolicy *p){
 if(p->failed||p->submitted||!p->applied||!p->input_verified||!p->clear_verified||p->reset_step!=8||p->bank>1||p->mode!=1)return fail(p,"RUN configuration or input/clear epoch incomplete");
 uint32_t v,observed[128];unsigned mismatches=0;
 /* The raw MMIO provider logs its own complete JSON lines. Finish every read
  * before serializing this snapshot, so nested logging cannot corrupt JSONL. */
 for(unsigned i=0;i<128;i++){if(readraw(p,MANUAL_MMU+0x20+4*i,&v))return -1;observed[i]=v;mismatches+=v!=p->table[i];}
 if(p->log){
  fputs("{\"event\":\"L6_MMU_COMPLETE_READBACK\",\"expected\":[",p->log);
  for(unsigned i=0;i<128;i++)fprintf(p->log,"%s%u",i?",":"",p->table[i]);
  fputs("],\"observed\":[",p->log);
  for(unsigned i=0;i<128;i++)fprintf(p->log,"%s%u",i?",":"",observed[i]);
  fprintf(p->log,"],\"mismatches\":%u,\"bank\":%u,\"mode\":%u}\n",mismatches,p->bank,p->mode);
 }
 if(mismatches||level(p,MANUAL_MMU+4,p->bank)||level(p,MANUAL_MMU+0x1c,p->mode)||level(p,0x34,0)||level(p,MANUAL_MMU+0x18,0)||level(p,0x2c,0)||level(p,0xcc,p->layers)||level(p,0xc,0))return fail(p,"MMU or host configuration mismatch before RUN");

 unsigned found=0;
 for(unsigned i=0;i<32;i++){
  uint32_t l=p->table[p->bank*32+i],d=p->table[64+p->bank*32+i];
  if((l==UINT32_MAX||!l)&&!d)continue;
  unsigned j=0;
  for(;j<p->segments;j++)
   if(l==p->binding[j].logical&&(uint32_t)(l+d)==p->binding[j].physical)break;
  if(j==p->segments||(found&(1u<<j)))return fail(p,"MMU inconsistent with SDK mapping");
  found|=1u<<j;
 }
 if(!p->segments||found!=(1u<<p->segments)-1)return fail(p,"incomplete MMU");
 note(p,"public configuration committed; no internal RUN_ACCEPTED claim");return 0;
}
static int write32(void *ctx,uint64_t a,uint32_t v){
 ManualNpuPolicy *p=ctx;if(p->failed||a%4||p->submitted)return fail(p,"write after RUN or invalid policy state");
 if(p->descriptor_step&&a!=(p->descriptor_step==1?0x4000c:0x40010))return fail(p,"configuration write interleaved with sealed RUN descriptor");
 static const uint64_t ra[]={0x34,0x401dc,MANUAL_MMU+0x18,0x34,0x401dc,MANUAL_MMU+0x18,4,4};
 static const uint32_t rv[]={1,1,1,0,0,0,1,0};
 if(p->reset_step<8){unsigned i=p->reset_step;if(a!=ra[i]||v!=rv[i])return fail(p,"original SDK reset(0) sequence mismatch");
  /* C policy enforces exact original sequence; private reset has no probe/readback. */
  if(p->raw.write32(p->raw.ctx,a,v))return fail(p,"original cold reset write failed");
  if(a==4&&v&&clear_request(p,1))return -1;
  p->reset_step++;return 0;
 }
 if(a==4){if(v>1)return fail(p,"clear reserved bits");if(v)return clear_request(p,0);if(p->raw.write32(p->raw.ctx,4,0))return fail(p,"original SDK clear deassert write failed");return level(p,4,0);}
 if(a>=MANUAL_MMU+0x20&&a<MANUAL_MMU+0x220){unsigned i=(unsigned)((a-MANUAL_MMU-0x20)/4);if(p->raw.write32(p->raw.ctx,a,v))return -1;p->table[i]=v;return 0;}
 if(a==MANUAL_MMU+4||a==MANUAL_MMU+0x1c){if(v>1||p->raw.write32(p->raw.ctx,a,v)||level(p,a,v))return fail(p,"MMU bank/mode submission");if(a==MANUAL_MMU+4)p->bank=v;else p->mode=v;return 0;}
 if(a==0x2c||a==0x60000||a==0xcc){if((a==0xcc&&v!=p->layers)||(a!=0xcc&&v))return fail(p,"fixed SDK MPE/dtype/CC profile mismatch");if(p->raw.write32(p->raw.ctx,a,v))return -1;return a==0x60000?0:level(p,a,v);}
 /* Confirm the public configuration BEFORE the original SDK RA triplet.
  * No additional MMIO is inserted between BASE, SIZE and VALID. */
 if(a==0x40008){if(!v||p->descriptor_step||manual_npu_confirm(p))return fail(p,"RUN_BASE before confirmed configuration");if(p->raw.write32(p->raw.ctx,a,v))return -1;p->run_base=v;p->descriptor_step=1;return 0;}
 if(a==0x4000c){if(!v||p->descriptor_step!=1)return fail(p,"RUN_SIZE out of order");if(p->raw.write32(p->raw.ctx,a,v))return -1;p->run_size=v;p->descriptor_step=2;return 0;}
 if(a==0x40010){if(v!=1||p->descriptor_step!=2||!p->run_base||!p->run_size)return fail(p,"RUN requested before valid configuration");
  p->submitted=1;note(p,"one original SDK RUN submitted; retain every allocation");return p->raw.write32(p->raw.ctx,a,v);
 }
 return fail(p,"write outside fixed original SDK sequence");
}
static int memread(void *ctx,uint64_t a,void *d,size_t n){ManualNpuPolicy *p=ctx;if(p->failed||(p->submitted&&!p->count_reached))return fail(p,"PL read before Runtime readiness");return p->raw.pl_read(p->raw.ctx,a,d,n);}
static int memwrite(void *ctx,uint64_t a,const void *d,size_t n){ManualNpuPolicy *p=ctx;if(p->failed||p->submitted)return fail(p,"PL upload after RUN");return p->raw.pl_write(p->raw.ctx,a,d,n);}
static int allocate(void *ctx,size_t n,uint64_t *a){ManualNpuPolicy *p=ctx;if(p->failed||p->submitted)return fail(p,"allocation after RUN");if(!n||!a||n>B1_PL_LIMIT||p->range_count>=64)return fail(p,"invalid model allocation");
 int rc=p->raw.pl_alloc(p->raw.ctx,n,a);uint64_t cap=((uint64_t)n+63)&~UINT64_C(63);
 if(rc||*a%64||*a<4096||*a>=B1_PL_LIMIT||cap>B1_PL_LIMIT-*a||(*a<0x01100000&&*a+cap>0x01000000))return fail(p,"allocator outside permitted Runtime extent");
 for(unsigned i=0;i<p->range_count;i++)if(*a<p->ranges[i].begin+p->ranges[i].bytes&&p->ranges[i].begin<*a+cap)return fail(p,"Runtime allocation overlap");
 p->ranges[p->range_count].begin=*a;p->ranges[p->range_count++].bytes=cap;return 0;}
static void trace(void *ctx,const char *what,const char *detail){ManualNpuPolicy *p=ctx;
 if(!strcmp(what,"RUNTIME_APPLY_COMPLETE"))p->applied=1;
 if(!strcmp(what,"NPU_OUTPUTS_READY"))p->count_reached=1;
 if(!strcmp(what,"L6_INPUT_VERIFIED")){p->input_verified=1;/* physical address is established by bridge via dedicated input callback trace below */}
 if(!strcmp(what,"L6_INPUT_ADDRESS"))p->input=strtoull(detail,NULL,10);
 if(!strcmp(what,"L6_OUTPUTS_CAPTURED"))p->outputs_read=1;
 if(p->raw.trace)p->raw.trace(p->raw.ctx,what,detail);
}
int manual_npu_bind(ManualNpuPolicy *p,const B1RuntimeIO *raw,FILE *log){
 if(!p||!raw||!raw->read32||!raw->write32||!raw->pl_alloc||!raw->pl_read||!raw->pl_write||!raw->trace||!raw->timeout_ms||!raw->cold_core_init)return -1;
 memset(p,0,sizeof *p);p->raw=*raw;p->log=log;p->io=(B1RuntimeIO){p,read32,write32,memread,memwrite,allocate,trace,raw->timeout_ms,raw->real_hardware,1};
 for(unsigned i=0;i<128;i++)if(readraw(p,MANUAL_MMU+0x20+4*i,&p->table[i]))return -1;
 if(readraw(p,MANUAL_MMU+4,&p->bank)||readraw(p,MANUAL_MMU+0x1c,&p->mode)||p->bank!=1||p->mode)return fail(p,"first Runtime requires known cold MMU baseline");
 for(unsigned i=0;i<128;i++)if(p->table[i])return fail(p,"MMU already configured before first model");
 return 0;
}
int manual_npu_alloc(void *ctx,size_t n,uint64_t *a){B1 *b=ctx;uint64_t cap=((uint64_t)n+63)&~UINT64_C(63);if(!n||n>B1_PL_LIMIT||cap<n||b->platform.next>B1_PL_LIMIT||cap>B1_PL_LIMIT-b->platform.next)return -1;
 if(b->platform.next<0x01100000&&b->platform.next+cap>0x01000000)b->platform.next=0x01100000;
 return b1_pl_alloc(b,n,a);
}

int manual_npu_preserve_ps(Allocator *a,uint64_t src,uint64_t dst,size_t n){
 if(!a||!n||n%64||src%64||dst%64||a->phys%64||a->size<128||a->size>UINT64_MAX-a->phys||n>a->size-128||src<a->phys+64||dst<a->phys+64)return errorf("invalid held maintenance PS geometry");
 if(src-a->phys>a->size-n-64||dst-a->phys>a->size-n-64||(src-64<dst+n+64&&dst-64<src+n+64))return errorf("held maintenance PS overlap/outside current u-dma-buf");
 uint64_t end=src>dst?src+n+64:dst+n+64;
 if(a->used>end-a->phys)return 0;
 a->used=(size_t)(end-a->phys);return 0;
}
