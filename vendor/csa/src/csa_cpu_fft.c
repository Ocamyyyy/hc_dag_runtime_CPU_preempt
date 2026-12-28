#define _POSIX_C_SOURCE 200809L
#include "csa_cpu_fft.h"
#define kiss_fft_scalar double
#include "../vendor/kissfft/kiss_fft.h"
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
static uint64_t now_us(void){struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))return 0;return (uint64_t)t.tv_sec*1000000u+(uint64_t)t.tv_nsec/1000u;}
static int16_t load16(const uint8_t *p){uint16_t x=(uint16_t)p[0]|(uint16_t)((uint16_t)p[1]<<8);return x<=32767?(int16_t)x:(int16_t)((int32_t)x-65536);}
static void put16(uint8_t *p,int16_t x){uint16_t u=(uint16_t)x;p[0]=(uint8_t)u;p[1]=(uint8_t)(u>>8);}
static uint32_t mag(int16_t x){return x<0?(uint32_t)-(int32_t)x:(uint32_t)x;}
static int mode(enum csa_stage stage,size_t n,int *inverse,double *divisor){
 *inverse=stage==CSA_STAGE_S7||stage==CSA_STAGE_S10;
 if((stage==CSA_STAGE_S2||stage==CSA_STAGE_S10)&&n==2048){*divisor=2048;return 0;}
 if((stage==CSA_STAGE_S5||stage==CSA_STAGE_S7)&&n==4096){*divisor=stage==CSA_STAGE_S5?4096:2048;return 0;}return -1;
}
static int16_t quantize(double x,uint32_t *sat){
 /* Explicit ties-to-even independent of process floating rounding mode. */
 double base=floor(x),fraction=x-base;
 double rounded=base+(fraction>0.5||(fraction==0.5&&fmod(fabs(base),2.0)==1.0));
 if(rounded>32767){(*sat)++;return INT16_MAX;}
 if(rounded< -32768){(*sat)++;return INT16_MIN;}
 return (int16_t)rounded;
}
int csa_cpu_fft_process(enum csa_stage stage,const uint8_t *input,uint8_t *output,size_t n,struct csa_cpu_fft_stats *stats){
 int inverse;double divisor;if(!input||!output||!stats||mode(stage,n,&inverse,&divisor))return -1;
 memset(stats,0,sizeof *stats);stats->samples=(uint32_t)n;
 kiss_fft_cfg cfg=kiss_fft_alloc((int)n,inverse,NULL,NULL);
 kiss_fft_cpx *a=malloc(n*sizeof *a),*o=malloc(n*sizeof *o);
 if(!cfg||!a||!o){free(cfg);free(a);free(o);return -1;}
 for(size_t i=0;i<n;i++){int16_t r=load16(input+4*i),q=load16(input+4*i+2);a[i].r=r;a[i].i=q;if(mag(r)>stats->input_peak_component)stats->input_peak_component=mag(r);if(mag(q)>stats->input_peak_component)stats->input_peak_component=mag(q);}
 kiss_fft(cfg,a,o);
 for(size_t i=0;i<n;i++){int16_t r=quantize(o[i].r/divisor,&stats->saturation_i_count),q=quantize(o[i].i/divisor,&stats->saturation_q_count);put16(output+4*i,r);put16(output+4*i+2,q);if(mag(r)>stats->output_peak_component)stats->output_peak_component=mag(r);if(mag(q)>stats->output_peak_component)stats->output_peak_component=mag(q);}
 free(o);free(a);free(cfg);return 0;
}
static int probe(void *v){return v?0:-1;}
static int supports(void *v,const struct csa_dag_node *n){(void)v;int inverse;double divisor;return n&&n->type==CSA_NODE_FFT_BATCH&&n->fused_prepare==CSA_PREP_NONE&&!mode(n->stage,n->samples_per_frame,&inverse,&divisor);}
static int open_cpu(void *v){struct csa_cpu_fft_backend *c=v;if(!c||c->opened)return -1;memset(c,0,sizeof *c);c->opened=1;return 0;}
static void quarantine(struct csa_cpu_fft_backend *c){for(size_t i=0;i<c->request.input_count;i++)c->request.inputs[i].owner=CSA_OWNER_QUARANTINED;for(size_t i=0;i<c->request.output_count;i++)c->request.outputs[i].owner=CSA_OWNER_QUARANTINED;}
static int submit(void *v,const struct csa_backend_request *r,struct csa_backend_token *token){
 struct csa_cpu_fft_backend *c=v;if(!c||!c->opened||c->active||!r||!token||!supports(c,r->node)||r->input_count!=1||r->output_count!=1||!r->inputs||!r->outputs)return -1;
 struct csa_backend_buffer *a=&r->inputs[0],*o=&r->outputs[0];size_t bytes=r->node->samples_per_frame*4u;
 enum csa_data_format fmt=bytes==8192?CSA_FMT_COLUMN_2048_IQ16:CSA_FMT_ROW_4096_IQ16;
 if(!a->address||!o->address||a->bytes!=bytes||o->bytes!=bytes||!a->slice||!o->slice||a->slice->format!=fmt||o->slice->format!=fmt||(a->owner!=CSA_OWNER_CPU&&a->owner!=CSA_OWNER_FILE)||o->owner!=CSA_OWNER_CPU)return -1;
 c->request=*r;c->token.value=++c->next_token;*token=c->token;c->active=1;memset(&c->result,0,sizeof c->result);a->owner=o->owner=CSA_OWNER_BACKEND;
 uint64_t t=now_us();struct csa_cpu_fft_stats s;
 int z=csa_cpu_fft_process(r->node->stage,a->address,o->address,r->node->samples_per_frame,&s);
 c->result.execution_us=now_us()-t;c->result.submit_us=c->result.execution_us;c->result.status=z?CSA_EXEC_FAILED:CSA_EXEC_OK;
 if(!z){c->result.completed_frames=1;c->result.saturation_i_count=s.saturation_i_count;c->result.saturation_q_count=s.saturation_q_count;}else quarantine(c);
 snprintf(c->result.detail,sizeof c->result.detail,"CPU KISS FFT double mathematical-scale RNE/sat16");return 0;
}
static int valid(struct csa_cpu_fft_backend *c,struct csa_backend_token t){return c&&c->opened&&c->active&&c->token.value==t.value;}
static int wait_cpu(void *v,struct csa_backend_token t,uint64_t deadline,struct csa_backend_result *out){struct csa_cpu_fft_backend *c=v;if(!out||!valid(c,t))return -1;if((deadline&&now_us()>deadline)||(c->request.deadline_monotonic_us&&now_us()>c->request.deadline_monotonic_us)){c->result.status=CSA_EXEC_TIMEOUT;quarantine(c);}else if(c->result.status==CSA_EXEC_OK){c->request.inputs[0].owner=CSA_OWNER_CPU;c->request.outputs[0].owner=CSA_OWNER_CPU;}*out=c->result;c->active=0;return 0;}
static int cancel(void *v,struct csa_backend_token t,uint64_t deadline,struct csa_backend_result *out){(void)deadline;struct csa_cpu_fft_backend *c=v;if(!out||!valid(c,t))return -1;quarantine(c);c->result.status=CSA_EXEC_CANCELLED;*out=c->result;c->active=0;return 0;}
static void close_cpu(void *v){struct csa_cpu_fft_backend *c=v;if(c){if(c->active)quarantine(c);c->opened=c->active=0;}}
struct csa_execution_backend csa_cpu_fft_backend_create(struct csa_cpu_fft_backend *c){if(c)memset(c,0,sizeof *c);struct csa_execution_backend b={"cpu-fft-kiss-double",CSA_BACKEND_CPU,c,probe,supports,open_cpu,submit,wait_cpu,cancel,close_cpu};return b;}
