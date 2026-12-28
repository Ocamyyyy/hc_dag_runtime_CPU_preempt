#include "w3.h"
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <inttypes.h>
W3Context *w3_current;
static void fence(void){
#ifdef __aarch64__
 __asm__ volatile("dsb sy":::"memory");
#else
 __sync_synchronize();
#endif
}
uint64_t w3_ns(void){struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return 0;return (uint64_t)t.tv_sec*1000000000u+(uint64_t)t.tv_nsec;}
static int r(void *p,unsigned off,uint32_t *v){W3Context *c=p;if(!c||!c->b.gp[1]||off%4||!(off==4||(off>=8&&off<=0x24)||off==0x2c||off==0x80||off==0x84||off==0x41080))return -1;fence();*v=*(volatile uint32_t *)((char *)c->b.gp[1]+off);fence();fprintf(c->b.hw.log,"{\"event\":\"W3_CDMA_READ\",\"ns\":%" PRIu64 ",\"generation\":%" PRIu64 ",\"address\":%u,\"value\":%u}\n",w3_ns(),c->command.generation,0x80000000u+off,*v);return 0;}
static int w(void *p,unsigned off,uint32_t v){W3Context *c=p;if(!c||!c->b.gp[1]||off%4||!(off==4||(off>=8&&off<=0x24)||off==0x2c))return -1;fence();*(volatile uint32_t *)((char *)c->b.gp[1]+off)=v;fence();fprintf(c->b.hw.log,"{\"event\":\"W3_CDMA_WRITE\",\"ns\":%" PRIu64 ",\"generation\":%" PRIu64 ",\"address\":%u,\"value\":%u}\n",w3_ns(),c->command.generation,0x80000000u+off,v);return 0;}
static uint64_t clk(void *p){(void)p;return now_ms();}
static int wait_us(void *p,unsigned us){W3Context *c=p;if(interrupted||w3_valid_lease(c))return -1;uint32_t a,m; if(r(c,0x80,&a)||r(c,0x41080,&m)||!(a&1)||!(m&1)||((a^m)&1))return -1;pause_us(us);return 0;}
void w3_transport_bind(W3Context *c){c->io=(W3IO){c,r,w,clk,wait_us};w3_current=c;}
int w3_transport(B1 *b,int upload,uint64_t pl,size_t n){W3Context *c=w3_current;uint32_t lastps,lastpl,v;
 if(!c||&c->b!=b||w3_valid_lease(c)||!b->hw.cache_device||b->npu_pending||b1_cdma_probe_health(b,0))return errorf("W3 CDMA identity/ownership/engine precondition failed");
 uint32_t ps=(upload?b->stage_src:b->stage_dst).phys;
 if(b1_cdma_range(ps,pl,n,b->platform.base,b->platform.size,&lastps,&lastpl)||n>b->stage_src.rounded||n>b->stage_dst.rounded)return -1;
 if(w(c,4,0)||w3_target_commit(&c->io,c->timeout)||r(c,4,&v)||v)return errorf("W3 command0 not committed");
 unsigned hp=upload?8:0x10,ddr=upload?0x20:0x18;
 if(w(c,hp,ps)||w(c,hp+4,lastps)||w(c,ddr,(uint32_t)pl)||w(c,ddr+4,lastpl)||w3_target_commit(&c->io,c->timeout))return -1;
 const unsigned offsets[]={hp,hp+4,ddr,ddr+4};const uint32_t vals[]={ps,lastps,(uint32_t)pl,lastpl};
 for(unsigned i=0;i<4;i++)if(r(c,offsets[i],&v)||v!=vals[i])return errorf("W3 CDMA address readback mismatch");
 int span=w3_span_begin(c,upload?"CDMA_PS_to_PL_local":"CDMA_PL_to_PS_last_B","transport",n);if(span<0)return -1;
 b->hw.clean=0;uint64_t begin=w3_ns();
 if(w3_command_start(&c->command,&c->io,upload?1:2,c->timeout))return errorf("W3 command refused; no repeated submission");
 c->spans[span].generation=c->command.generation;
 int rc=w3_command_wait(&c->command,&c->io,c->timeout);w3_span_end(c,span,rc);
 fprintf(b->hw.log,"{\"event\":\"W3_CDMA_LOCAL_COMPLETION\",\"generation\":%" PRIu64 ",\"direction\":\"%s\",\"PS_byte\":%u,\"PL_byte\":%" PRIu64 ",\"bytes\":%zu,\"bursts\":%zu,\"status\":%u,\"HP_write_bit2\":%u,\"HP_write_bit3\":%u,\"duration_ns\":%" PRIu64 ",\"last_B_by_W3_contract\":%s,\"internal_AW_B_observed\":false,\"Native_global_drain\":false,\"rc\":%d}\n",c->command.generation,upload?"PS_TO_PL":"PL_TO_PS",ps,pl,n,n/64,c->command.last_status,!!(c->command.last_status&4),!!(c->command.last_status&8),w3_ns()-begin,!upload&&!rc?"true":"false",rc);
 if(upload)c->upload_ns+=w3_ns()-begin;else c->readback_ns+=w3_ns()-begin;
 if(rc){c->failed=1;return errorf("W3 CDMA error/timeout; retained buffers, no clear/retry/reset");}
 b->cdma_jobs++;if(!upload)c->read_completed_gen=c->command.generation;return 0;
}
