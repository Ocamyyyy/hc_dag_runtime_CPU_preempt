#define _POSIX_C_SOURCE 200809L
#include "csa_fpga_backend.h"
#include "csa_gain16.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define M2_SATURATION_MASK UINT32_C(0x180)

static uint64_t now_us(void){
 struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return 0;
 return (uint64_t)t.tv_sec*UINT64_C(1000000)+(uint64_t)t.tv_nsec/1000u;
}
static int supported_stage(enum csa_stage s){
 return s==CSA_STAGE_S2||s==CSA_STAGE_S3||s==CSA_STAGE_S5||s==CSA_STAGE_S6||
        s==CSA_STAGE_S7||s==CSA_STAGE_S9||s==CSA_STAGE_S10;
}
static int mode_for_stage(enum csa_stage s,unsigned *mode,unsigned *samples){
 switch(s){
  case CSA_STAGE_S2:*mode=1;*samples=2048;return 0;
  case CSA_STAGE_S5:*mode=3;*samples=4096;return 0;
  case CSA_STAGE_S7:*mode=2;*samples=4096;return 0;
  case CSA_STAGE_S10:*mode=0;*samples=2048;return 0;
  default:return -1;
 }
}
static int probe(void *v){struct csa_fpga_backend *c=v;return c&&c->ops&&!c->quarantined?0:-1;}
static int supports(void *v,const struct csa_dag_node *n){
 struct csa_fpga_backend *c=v;
 return c&&n&&n->fpga_capability==CSA_CAP_AVAILABLE&&supported_stage(n->stage)&&
        n->frames==1&&(n->bytes_per_frame==8192||n->bytes_per_frame==16384)&&!c->quarantined;
}
static int open_backend(void *v){
 struct csa_fpga_backend *c=v;if(!c||c->opened||!c->ops||!c->ops->open||c->ops->open(c->ops_context))return -1;
 c->opened=1;c->routed_stage=0;return 0;
}
static int route(struct csa_fpga_backend *c,const struct csa_dag_node *n,uint64_t *elapsed){
 if(c->routed_stage==n->stage){*elapsed=0;return 0;}
 uint64_t t=now_us();int rc;
 if(n->type==CSA_NODE_FFT_BATCH){unsigned mode,samples;if(mode_for_stage(n->stage,&mode,&samples))return -1;rc=c->ops->route_fft(c->ops_context,mode,samples);}
 else rc=c->ops->route_m2(c->ops_context);
 *elapsed=now_us()-t;if(!rc)c->routed_stage=n->stage;return rc;
}
static int validate_request(const struct csa_backend_request *r){
 if(!r||!r->node||r->output_count!=1||!r->outputs||r->node->frames!=1||
    r->outputs[0].bytes!=r->node->bytes_per_frame||!r->outputs[0].address)return -1;
 if(r->node->type==CSA_NODE_FFT_BATCH){
  size_t expected=r->node->stage==CSA_STAGE_S10?2u:1u;if(r->input_count!=expected)return -1;
 }else if(r->node->type==CSA_NODE_M2_BATCH&&r->input_count!=2)return -1;
 for(size_t i=0;i<r->input_count;i++)if(!r->inputs[i].address)return -1;
 if(r->inputs[0].bytes!=r->node->bytes_per_frame)return -1;
 if((r->node->type==CSA_NODE_M2_BATCH&&r->inputs[1].bytes!=r->node->bytes_per_frame)||
    (r->node->stage==CSA_STAGE_S10&&r->inputs[1].bytes!=4))return -1;
 return 0;
}
static uint32_t get_le32(const uint8_t *p){return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static int submit(void *v,const struct csa_backend_request *r,struct csa_backend_token *token){
 struct csa_fpga_backend *c=v;if(!c||!c->opened||c->in_flight||c->quarantined||!supports(c,r?r->node:NULL)||validate_request(r)||!token)return -1;
 memset(&c->pending_result,0,sizeof c->pending_result);c->pending_result.status=CSA_EXEC_FAILED;
 uint8_t *prepared=NULL;uint64_t start=now_us(),route_us=0;if(route(c,r->node,&route_us))goto hardware_fail;
 size_t bytes=r->node->bytes_per_frame;const uint8_t *input=r->inputs[0].address;
 struct csa_gain16_stats gain={0};unsigned gain_factor=0;
 if(r->node->fused_prepare==CSA_PREP_GAIN24_SAT16)gain_factor=24;
 else if(r->node->fused_prepare==CSA_PREP_GAIN32_SAT16)gain_factor=32;
 else if(r->node->fused_prepare==CSA_PREP_GAIN_PER_COLUMN_SAT16){gain_factor=get_le32(r->inputs[1].address);if(gain_factor<32||gain_factor>8192)goto fail;}
 if(gain_factor){
  uint64_t t=now_us();prepared=malloc(bytes);if(!prepared)goto fail;
  csa_gain_packed_iq32((const uint32_t *)input,(uint32_t *)prepared,bytes/4,gain_factor,&gain);
  c->pending_result.input_prepare_us=now_us()-t;
  c->pending_result.saturation_i_count=(uint32_t)gain.saturation_i_count;
  c->pending_result.saturation_q_count=(uint32_t)gain.saturation_q_count;
  if(gain.saturation_i_count||gain.saturation_q_count)goto fail;
  input=prepared;
 }
 for(size_t i=0;i<r->input_count;i++)r->inputs[i].owner=CSA_OWNER_BACKEND;
 r->outputs[0].owner=CSA_OWNER_BACKEND;uint64_t t=now_us();int rc;uint32_t status=0;
 if(r->node->type==CSA_NODE_FFT_BATCH)rc=c->ops->fft_frame(c->ops_context,input,r->outputs[0].address,(unsigned)bytes);
 else rc=c->ops->m2_frame(c->ops_context,input,r->inputs[1].address,r->outputs[0].address,r->node->samples_per_frame,&status);
 c->pending_result.execution_us=now_us()-t;
 if(rc||(status&M2_SATURATION_MASK))goto hardware_fail;
 for(size_t i=0;i<r->input_count;i++)r->inputs[i].owner=CSA_OWNER_CPU;
 r->outputs[0].owner=CSA_OWNER_CPU;c->pending_result.status=CSA_EXEC_OK;c->pending_result.completed_frames=1;
 snprintf(c->pending_result.detail,sizeof c->pending_result.detail,"route_us=%llu adapter_us=%llu not_core_latency",
          (unsigned long long)route_us,(unsigned long long)c->pending_result.execution_us);
 free(prepared);c->pending_result.submit_us=now_us()-start;c->pending_token=++c->next_token;c->in_flight=1;token->value=c->pending_token;return 0;
hardware_fail:
 for(size_t i=0;i<r->input_count;i++)r->inputs[i].owner=CSA_OWNER_QUARANTINED;
 r->outputs[0].owner=CSA_OWNER_QUARANTINED;c->quarantined=1;c->pending_result.status=CSA_EXEC_QUARANTINED;
fail:
 free(prepared);c->pending_result.submit_us=now_us()-start;return -1;
}
static int wait_backend(void *v,struct csa_backend_token token,uint64_t deadline,struct csa_backend_result *result){
 (void)deadline;struct csa_fpga_backend *c=v;if(!c||!result||!c->in_flight||token.value!=c->pending_token)return -1;
 *result=c->pending_result;c->in_flight=0;return result->status==CSA_EXEC_OK?0:-1;
}
static int cancel_backend(void *v,struct csa_backend_token token,uint64_t deadline,struct csa_backend_result *result){
 (void)deadline;struct csa_fpga_backend *c=v;if(!c||!result||!c->opened)return -1;
 memset(result,0,sizeof *result);if(c->in_flight&&token.value!=c->pending_token)return -1;
 int rc=c->ops->abort?c->ops->abort(c->ops_context):-1;c->in_flight=0;c->quarantined=rc!=0;
 result->status=rc?CSA_EXEC_QUARANTINED:CSA_EXEC_CANCELLED;return rc;
}
static void close_backend(void *v){
 struct csa_fpga_backend *c=v;if(!c||!c->opened)return;
 int success=!c->quarantined&&!c->in_flight;if(c->ops->close(c->ops_context,success))c->quarantined=1;
 c->opened=0;c->in_flight=0;
}
struct csa_execution_backend csa_fpga_backend_create(struct csa_fpga_backend *c,const struct csa_fpga_hw_ops *ops,void *ops_context){
 if(c){memset(c,0,sizeof *c);c->ops=ops;c->ops_context=ops_context;}
 return (struct csa_execution_backend){"formal-csa-fpga-adapter",CSA_BACKEND_FPGA,c,probe,supports,open_backend,submit,wait_backend,cancel_backend,close_backend};
}
int csa_fpga_execute_frame(struct csa_execution_backend *b,const struct csa_dag_node *batch,uint32_t global,
 struct csa_backend_buffer *inputs,size_t input_count,struct csa_backend_buffer *output,struct csa_backend_result *result){
 if(!b||!batch||global<batch->begin||global>=batch->end||!inputs||!output||!result)return -1;
 struct csa_dag_node frame=*batch;frame.begin=global;frame.end=global+1;frame.frames=1;
 for(unsigned i=0;i<frame.input_count;i++){frame.inputs[i].begin=global;frame.inputs[i].end=global+1;frame.inputs[i].byte_offset=(uint64_t)global*(i==1&&frame.stage==CSA_STAGE_S10?4u:frame.bytes_per_frame);frame.inputs[i].byte_length=i==1&&frame.stage==CSA_STAGE_S10?4u:frame.bytes_per_frame;inputs[i].slice=&frame.inputs[i];}
 frame.outputs[0].begin=global;frame.outputs[0].end=global+1;frame.outputs[0].byte_offset=(uint64_t)global*frame.bytes_per_frame;frame.outputs[0].byte_length=frame.bytes_per_frame;output->slice=&frame.outputs[0];
 struct csa_backend_request req={&frame,inputs,input_count,output,1,UINT64_MAX};struct csa_backend_token token;
 return b->submit(b->context,&req,&token)||b->wait(b->context,token,UINT64_MAX,result)||result->status!=CSA_EXEC_OK?-1:0;
}
