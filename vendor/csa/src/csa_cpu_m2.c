#define _POSIX_C_SOURCE 200809L
#include "csa_cpu_m2.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static uint16_t load_u16le(const uint8_t *p){return (uint16_t)p[0]|(uint16_t)((uint16_t)p[1]<<8);}
static void store_u16le(uint8_t *p,uint16_t v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);}
static uint32_t magnitude16(int16_t v){return v==INT16_MIN?32768u:(uint32_t)(v<0?-v:v);}
static uint64_t monotonic_us(void){
 struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return 0;
 return (uint64_t)t.tv_sec*UINT64_C(1000000)+(uint64_t)t.tv_nsec/1000u;
}

int64_t csa_cpu_m2_round_shift15_rne(int64_t accumulator){
 int64_t quotient=accumulator/INT64_C(32768);
 int64_t remainder=accumulator%INT64_C(32768);
 int64_t magnitude=remainder<0?-remainder:remainder;
 if(magnitude>INT64_C(16384)||(magnitude==INT64_C(16384)&&quotient%2!=0))
  quotient+=accumulator<0?-1:1;
 return quotient;
}

static int16_t sat16(int64_t value,uint32_t *count){
 if(value>INT16_MAX){(*count)++;return INT16_MAX;}
 if(value<INT16_MIN){(*count)++;return INT16_MIN;}
 return (int16_t)value;
}

int csa_cpu_m2_process(const uint8_t *input_le,const uint8_t *coeff_le,uint8_t *output_le,
                       size_t samples,struct csa_cpu_m2_stats *stats){
 if(!input_le||!coeff_le||!output_le||!stats||samples==0||samples>4096)return -1;
 memset(stats,0,sizeof *stats);stats->samples=(uint32_t)samples;
 for(size_t i=0;i<samples;i++){
  const uint8_t *d=input_le+4*i,*c=coeff_le+4*i;uint8_t *o=output_le+4*i;
  int16_t di=(int16_t)load_u16le(d),dq=(int16_t)load_u16le(d+2);
  int16_t ci=(int16_t)load_u16le(c),cq=(int16_t)load_u16le(c+2);
  uint32_t peak=magnitude16(di);if(magnitude16(dq)>peak)peak=magnitude16(dq);
  if(peak>stats->input_peak_component)stats->input_peak_component=peak;
  int64_t real=(int64_t)di*ci-(int64_t)dq*cq;
  int64_t imag=(int64_t)di*cq+(int64_t)dq*ci;
  int16_t ri=sat16(csa_cpu_m2_round_shift15_rne(real),&stats->saturation_i_count);
  int16_t rq=sat16(csa_cpu_m2_round_shift15_rne(imag),&stats->saturation_q_count);
  peak=magnitude16(ri);if(magnitude16(rq)>peak)peak=magnitude16(rq);
  if(peak>stats->output_peak_component)stats->output_peak_component=peak;
  store_u16le(o,(uint16_t)ri);store_u16le(o+2,(uint16_t)rq);
 }
 return 0;
}

static int cpu_probe(void *context){return context?0:-1;}
static int cpu_supports(void *context,const struct csa_dag_node *node){
 (void)context;return node&&node->type==CSA_NODE_M2_BATCH&&node->fused_prepare==CSA_PREP_NONE&&
  (node->stage==CSA_STAGE_S3||node->stage==CSA_STAGE_S6||node->stage==CSA_STAGE_S9)&&
  (node->samples_per_frame==2048||node->samples_per_frame==4096);
}
static int cpu_open(void *context){
 struct csa_cpu_m2_backend *c=context;if(!c||c->opened)return -1;
 memset(c,0,sizeof *c);c->opened=1;return 0;
}
static int formats_match(const struct csa_backend_request *r){
 enum csa_data_format data=CSA_FMT_COLUMN_2048_IQ16,coeff=CSA_FMT_PHASE_Q15_COLUMN_2048;
 if(r->node->stage==CSA_STAGE_S6){data=CSA_FMT_ROW_4096_IQ16;coeff=CSA_FMT_PHASE_Q15_ROW_4096;}
 return r->inputs[0].slice&&r->inputs[1].slice&&r->outputs[0].slice&&
  r->inputs[0].slice->format==data&&r->inputs[1].slice->format==coeff&&
  r->outputs[0].slice->format==data;
}
static void quarantine(struct csa_cpu_m2_backend *c){
 for(size_t i=0;i<c->request.input_count;i++)c->request.inputs[i].owner=CSA_OWNER_QUARANTINED;
 for(size_t i=0;i<c->request.output_count;i++)c->request.outputs[i].owner=CSA_OWNER_QUARANTINED;
}
static int cpu_submit(void *context,const struct csa_backend_request *request,
                      struct csa_backend_token *token){
 struct csa_cpu_m2_backend *c=context;struct csa_cpu_m2_stats stats;
 if(!c||!c->opened||c->active||!request||!token||!cpu_supports(c,request->node)||
    request->input_count!=2||request->output_count!=1||!formats_match(request))return -1;
 size_t bytes=(size_t)request->node->samples_per_frame*4u;
 if(!request->inputs[0].address||!request->inputs[1].address||!request->outputs[0].address||
    request->inputs[0].bytes!=bytes||request->inputs[1].bytes!=bytes||request->outputs[0].bytes!=bytes||
    (request->inputs[0].owner!=CSA_OWNER_CPU&&request->inputs[0].owner!=CSA_OWNER_FILE)||
    (request->inputs[1].owner!=CSA_OWNER_CPU&&request->inputs[1].owner!=CSA_OWNER_FILE)||
    request->outputs[0].owner!=CSA_OWNER_CPU)return -1;
 c->request=*request;c->token.value=++c->next_token;*token=c->token;c->active=1;
 for(size_t i=0;i<request->input_count;i++)request->inputs[i].owner=CSA_OWNER_BACKEND;
 request->outputs[0].owner=CSA_OWNER_BACKEND;
 memset(&c->result,0,sizeof c->result);uint64_t start=monotonic_us();
 if(csa_cpu_m2_process(request->inputs[0].address,request->inputs[1].address,
                       request->outputs[0].address,request->node->samples_per_frame,&stats)){
  c->result.status=CSA_EXEC_FAILED;snprintf(c->result.detail,sizeof c->result.detail,"CPU M2 arithmetic failed");
  quarantine(c);return 0;
 }
 c->result.execution_us=monotonic_us()-start;c->result.status=CSA_EXEC_OK;
 c->result.completed_frames=request->node->frames;
 c->result.saturation_i_count=stats.saturation_i_count;c->result.saturation_q_count=stats.saturation_q_count;
 snprintf(c->result.detail,sizeof c->result.detail,"CPU M2 %u samples bit-exact integer path",stats.samples);
 return 0;
}
static int valid_token(const struct csa_cpu_m2_backend *c,struct csa_backend_token token){
 return c&&c->opened&&c->active&&token.value==c->token.value;
}
static int cpu_cancel(void *context,struct csa_backend_token token,uint64_t deadline,
                      struct csa_backend_result *result){
 struct csa_cpu_m2_backend *c=context;(void)deadline;if(!result||!valid_token(c,token))return -1;
 quarantine(c);c->result.status=CSA_EXEC_CANCELLED;
 snprintf(c->result.detail,sizeof c->result.detail,"CPU M2 result cancelled before ownership release");
 *result=c->result;c->active=0;return 0;
}
static int cpu_wait(void *context,struct csa_backend_token token,uint64_t deadline,
                    struct csa_backend_result *result){
 struct csa_cpu_m2_backend *c=context;if(!result||!valid_token(c,token))return -1;
 if(deadline&&monotonic_us()>deadline){
  quarantine(c);c->result.status=CSA_EXEC_TIMEOUT;
  snprintf(c->result.detail,sizeof c->result.detail,"CPU M2 deadline expired before completion collection");
 }else if(c->result.status==CSA_EXEC_OK){
  for(size_t i=0;i<c->request.input_count;i++)c->request.inputs[i].owner=CSA_OWNER_CPU;
  for(size_t i=0;i<c->request.output_count;i++)c->request.outputs[i].owner=CSA_OWNER_CPU;
 }
 *result=c->result;c->active=0;return 0;
}
static void cpu_close(void *context){
 struct csa_cpu_m2_backend *c=context;if(!c)return;if(c->active)quarantine(c);c->active=0;c->opened=0;
}

struct csa_execution_backend csa_cpu_m2_backend_create(struct csa_cpu_m2_backend *context){
 struct csa_execution_backend b={"cpu-m2-bitexact",CSA_BACKEND_CPU,context,cpu_probe,cpu_supports,
  cpu_open,cpu_submit,cpu_wait,cpu_cancel,cpu_close};return b;
}
