#include "w3.h"
#include "nms.h"
#include "dual_rp_handoff.h"
#include <string.h>
#include <inttypes.h>
static Buffer input_buffer,output_buffer;
static int initialized,armed_once;
static uint32_t last_sequence;
static _Thread_local DagNmsPhaseHook phase_hook;
static _Thread_local void *phase_owner;
void dag_nms_phase_hook(DagNmsPhaseHook hook,void *owner){phase_hook=hook;phase_owner=owner;}
uint32_t dag_nms_next_sequence(void){return last_sequence==UINT32_MAX?0:last_sequence+1;}
int dag_nms_readmit(void){
 if(!initialized||!w3_current||w3_current->b.npu_pending)return -1;
 armed_once=0;
 fprintf(w3_current->b.hw.log,"{\"event\":\"DAG_RP0_READMIT_BUFFERS_RETAINED\",\"input\":%u,\"output\":%u,\"no_allocation\":true}\n",input_buffer.phys,output_buffer.phys);
 return 0;
}
int dag_trace_light;
static int route0(Hardware *h){
 uint32_t v=h->p.control;
 if(!h->clean||!h->input_drained||h->active||dma_quiet(&h->p))return -1;
 return control(&h->p,0,1,!!(v&8),!!(v&16),0,!!(v&64),0)
     ||control(&h->p,0,0,!!(v&8),!!(v&16),0,!!(v&64),0)||wait_gpio(&h->p,0x70,0);
}
static int arm(Protocol *p){
 if(dma_quiet(p))return -1;
 if(!armed_once){
  /* RPTest fft_init(p,0), used by its NMS as a request/ack ARM. */
  if(p->bus.write(p->bus.opaque,2,0,0))return -1;
  p->shadow&=~7u;
  if(p->bus.write(p->bus.opaque,1,0,p->shadow)||wait_gpio(p,1,0))return -1;
  pause_us(20);
  if(p->bus.write(p->bus.opaque,2,0,2))return -1;
  pause_us(20);
 }else if(p->bus.write(p->bus.opaque,2,0,2))return -1;
 p->shadow&=~7u;
 if(p->bus.write(p->bus.opaque,1,0,p->shadow)||wait_gpio(p,1,0))return -1;
 p->shadow|=4;
 if(p->bus.write(p->bus.opaque,1,0,p->shadow)||wait_gpio(p,1,1))return -1;
 p->shadow&=~4u;
 if(p->bus.write(p->bus.opaque,1,0,p->shadow))return -1;
 armed_once=1;return 0;
}
int dag_nms_init(void){
 W3Context *c=w3_current;
 if(!c||initialized||w3_valid_lease(c)||!c->b.hw.p.bus.write)return -1;
 if(alloc_buffer(&c->b.hw.arena,&input_buffer,"DAG-NMS-in",24+12*DAG_NMS_MAX)
    ||alloc_buffer(&c->b.hw.arena,&output_buffer,"DAG-NMS-out",32+4*((DAG_NMS_MAX+31)/32)))return -1;
 initialized=1;return w3_lease(c,"DAG_NMS_BUFFERS_RETAINED");
}
int dag_nms_run(const unsigned char *input,size_t ni,unsigned char *output,size_t no,DagNmsTiming *t){
 if(phase_hook){const int handled=phase_hook(phase_owner,input,ni,output,no,t);if(handled!=1)return handled;}
 W3Context *c=w3_current;
 if(!c||!initialized||!input||!output||!t||w3_valid_lease(c)||c->failed||c->b.npu_pending)return -1;
 if(ni<36||ni>input_buffer.bytes||no>output_buffer.bytes)return errorf("NMS packet capacity");
 unsigned n=dag_le32(input+8),seq=dag_le32(input+4);
 if(!n||n>DAG_NMS_MAX||ni!=24+12*n||no!=32+4*((n+31)/32)||!seq||seq<=last_sequence
    ||dag_le32(input)!=0x4e4d5331||(dag_le32(input+12)!=DAG_NMS_Q15&&dag_le32(input+12)!=16384u)
    ||dag_le32(input+16)||dag_le32(input+20))return errorf("NMS packet header/sequence");
 memset(t,0,sizeof *t);t->sequence=seq;t->input_bytes=ni;t->output_bytes=no;
 Hardware *h=&c->b.hw;Protocol *p=&h->p;
 if(h->active||!h->clean||!h->input_drained||c->command.active||c->command.error)return -1;
 uint64_t begin=w3_ns();
 if(route0(h)||arm(p))return errorf("RP0 route or NMS ARM");
 t->arm_route_ns=w3_ns()-begin;begin=w3_ns();
 /* Allocate once at maximum capacity. Upload/download only the current packet. */
 Buffer in=input_buffer,out=output_buffer;in.bytes=ni;out.bytes=no;
 if(h->cache_device&&cache_sync(h,1))return -1;
 if(buffer_upload(h,&in,input,0x51)||buffer_upload(h,&out,NULL,0x92)||cache_sync(h,0)
    ||dma_prepare(p,1)||dma_prepare(p,0)||p->bus.write(p->bus.opaque,2,0,3))return -1;
 t->stage_sync_ns=w3_ns()-begin;
 h->active=1;h->input_drained=h->clean=0;last_sequence=seq;t->submitted=1;
 begin=w3_ns();
 if(dma_submit(p,1,out.phys,no)||dma_submit(p,0,in.phys,ni)
    ||dma_wait(p,0,ni)||dma_wait(p,1,no)||wait_gpio(p,1,0))
    return errorf("NMS DMA/compute incomplete; retain buffers");
 t->dma_compute_ns=w3_ns()-begin;
 h->active=0;h->input_drained=h->clean=1;
 if(p->bus.write(p->bus.opaque,2,0,2))return -1;
 begin=w3_ns();
 if(cache_sync(h,1)||buffer_canaries(h,&in,0)||buffer_download(h,&out,output,0))return -1;
 t->output_sync_ns=w3_ns()-begin;
 if(dag_nms_header(output,no,n,seq))return errorf("NMS returned malformed header/seq/errors/mask");
 fprintf(h->log,"{\"event\":\"DAG_NMS_COMPLETE\",\"seq\":%u,\"n\":%u,\"q15\":%u,\"input_bytes\":%zu,\"output_bytes\":%zu,\"dma_compute_ns\":%" PRIu64 "}\n",
         seq,n,dag_le32(input+12),ni,no,t->dma_compute_ns);
 return 0;
}
int dag_nms_handoff_prepare(DagDualRpTask *task,const unsigned char *input,size_t bytes,size_t output_bytes){
 if(!task||!input||!initialized||!w3_current||bytes<36)return -1;
 const unsigned count=dag_le32(input+8),sequence=dag_le32(input+4);
 if(!count||count>DAG_NMS_MAX||bytes!=24+12*count||output_bytes!=32+4*((count+31)/32)||
    !sequence||sequence<=last_sequence||dag_le32(input)!=0x4e4d5331||dag_le32(input+12)!=DAG_NMS_Q15||
    dag_le32(input+16)||dag_le32(input+20))return -1;
 Hardware *hardware=&w3_current->b.hw;
 if(route0(hardware)||arm(&hardware->p))return -1;
 task->rp0_input=input_buffer;task->rp0_input.bytes=bytes;
 task->rp0_output=output_buffer;task->rp0_output.bytes=output_bytes;
 task->sequence=sequence;task->boxes=count;
 if(buffer_upload(hardware,&task->rp0_input,input,0x51)||buffer_upload(hardware,&task->rp0_output,NULL,0x92))return -1;
 last_sequence=sequence;return 0;
}
int dag_log_mode(int light){
 if(!w3_current||(light!=0&&light!=1))return -1;
 if(dag_trace_light==light)return 0;
 char path[PATH_MAX];
 if(!light&&path_join(path,sizeof path,w3_current->output,"hardware/run.jsonl"))return -1;
 FILE *f=freopen(light?"/dev/null":path,light?"w":"a",w3_current->b.hw.log);
 if(!f)return -1;
 w3_current->b.hw.log=w3_current->b.hw.p.log=f;
 error_sink(f);dag_trace_light=light;return 0;
}
