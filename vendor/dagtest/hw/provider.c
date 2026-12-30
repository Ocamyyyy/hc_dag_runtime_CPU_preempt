#include "eo.h"
unsigned eo_expected_layers;
extern uint64_t eo_submit_ns,eo_layer_ns;
extern uint64_t eo_submit_end_ns,eo_first_layer_read_begin_ns,eo_first_layer_read_end_ns;
extern unsigned eo_first_layer_value;
extern void eo_submitted(void);
#include "w3.h"
#include "npu_policy.h"
#include "shared_device.h"
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>
#include <inttypes.h>
#include <pthread.h>
static pthread_mutex_t provider_mutex=PTHREAD_MUTEX_INITIALIZER;
static int provider_read(void *p,uint64_t a,uint32_t *v){W3Context *c=p;int rc=b1_runtime_read(&c->b,a,v);if(!rc&&a==0xc&&w3_ns()-c->mig_check_ns>100000000u){uint32_t x,y,z;c->mig_check_ns=w3_ns();if(c->io.read(c,0x80,&x)||c->io.read(c,0x41080,&y)||c->io.read(c,0x84,&z)||!(x&1)||!(y&1)||((x^y)&1)||(z&W3_ERRORS))return errorf("calibration/controller error during NPU poll; retain buffers");}if(!rc&&a==0xc&&(*v&65535u)>eo_expected_layers)return errorf("unexpected NPU layer count above model limit");if(!rc&&a==4&&!*v&&c->clear_requested&&!c->clear_software_zero)c->clear_seen=1;return rc;}
static int provider_write(void *p,uint64_t a,uint32_t v){W3Context *c=p;B1 *b=&c->b;
 if(a==0x40008&&dag_shared_probe_before_descriptor(c))return -1;
 if(a==0x40010&&v&&dag_shared_probe_run_allowed(c))return -1;
 if(a==4&&v){c->clear_requested=1;c->clear_seen=0;c->clear_software_zero=0;c->clear_span=w3_span_begin(c,"W2_statistics_clear_ack","prepare",0);}
 if(a==4&&!v&&c->clear_requested){if(!c->clear_seen)return errorf("SDK clear-zero before hardware selfclear observed");c->clear_software_zero=1;c->clear_requested=0;c->clear_epoch++;c->last_clear_job=c->current_epoch;w3_span_end(c,c->clear_span,0);}
 if(a==0&&b->runtime_reset_phase==8){
#ifdef __aarch64__
 __asm__ volatile("dsb sy":::"memory");
#else
 __sync_synchronize();
#endif
 *(volatile uint32_t *)b->gp[0]=v;
#ifdef __aarch64__
 __asm__ volatile("dsb sy":::"memory");
#else
 __sync_synchronize();
#endif
 fprintf(b->hw.log,"{\"event\":\"W3_HOST_DEBUG_COMMIT\",\"value\":%u}\n",v);return 0;}
 if(a==0x40010&&v){if(c->last_clear_job!=c->current_epoch||!c->clear_seen)return -1;eo_submitted();c->run_start_ns=w3_ns();c->run_span=w3_span_begin(c,"NPU_RUN_to_ready","device_execution",0);w3_phase(c,"NPU_RUNNING");}
 const int result=b1_runtime_write(b,a,v);
 return result?result:(a==0x40010&&v?dag_shared_probe_after_run(c):0);
}
static int provider_alloc(void *p,size_t n,uint64_t *a){dag_shared_compute_phase(0);W3Context *c=p;if(dag_shared_probe_reserves_arena(c))return errorf("probe owns PS arena; no interleaved allocation");int rc=manual_npu_alloc(&c->b,n,a);return rc?rc:w3_lease(c,"MODEL_ALLOCATIONS_HELD");}
static int provider_mr(void *p,uint64_t a,void *d,size_t n){W3Context *c=p;if(dag_shared_probe_reserves_arena(c))return errorf("probe owns PS arena; no interleaved CDMA read");int s=w3_span_begin(c,"Runtime_PL_read_and_sync","transport",n);if(s<0)return -1;int rc=b1_pl_read(&c->b,a,d,n);w3_span_end(c,s,rc);return rc;}
static int provider_mw(void *p,uint64_t a,const void *d,size_t n){W3Context *c=p;if(dag_shared_probe_reserves_arena(c))return errorf("probe owns PS arena; no interleaved CDMA upload");int s=w3_span_begin(c,"Runtime_PL_upload_verify","transport",n);if(s<0)return -1;int rc=b1_pl_write(&c->b,a,d,n);w3_span_end(c,s,rc);return rc;}
static void provider_trace(void *p,const char *what,const char *detail){W3Context *c=p;dag_shared_record(what,detail);if(!strcmp(what,"L6_INPUT_VERIFIED"))c->input_verify_epoch=c->current_epoch;if(!strcmp(what,"NPU_OUTPUTS_READY")){c->run_ready_ns=w3_ns();c->b.npu_pending=0;w3_span_end(c,c->run_span,0);w3_phase(c,"RESULT_READY");}fprintf(c->b.hw.log,"{\"event\":");json_quote(c->b.hw.log,what);fprintf(c->b.hw.log,",\"ns\":%" PRIu64 ",\"job\":%" PRIu64 ",\"detail\":",w3_ns(),c->current_epoch);json_quote(c->b.hw.log,detail);fputs("}\n",c->b.hw.log);}
int w3_provider_read(void *p,uint64_t a,uint32_t *v){pthread_mutex_lock(&provider_mutex);int rc=a!=0xc?dag_shared_compute_phase(0):0;if(!rc)rc=provider_read(p,a,v);pthread_mutex_unlock(&provider_mutex);return rc;}
int w3_provider_write(void *p,uint64_t a,uint32_t v){pthread_mutex_lock(&provider_mutex);int rc=dag_shared_compute_phase(0);if(!rc)rc=provider_write(p,a,v);if(!rc&&a==0x40010&&v)rc=dag_shared_compute_phase(1);pthread_mutex_unlock(&provider_mutex);return rc;}
static int alloc(void *p,size_t n,uint64_t *a){pthread_mutex_lock(&provider_mutex);int rc=provider_alloc(p,n,a);pthread_mutex_unlock(&provider_mutex);return rc;}
static int mr(void *p,uint64_t a,void *d,size_t n){pthread_mutex_lock(&provider_mutex);int rc=dag_shared_compute_phase(0);if(!rc)rc=provider_mr(p,a,d,n);pthread_mutex_unlock(&provider_mutex);return rc;}
static int mw(void *p,uint64_t a,const void *d,size_t n){pthread_mutex_lock(&provider_mutex);int rc=dag_shared_compute_phase(0);if(!rc)rc=provider_mw(p,a,d,n);pthread_mutex_unlock(&provider_mutex);return rc;}
static void trace(void *p,const char *what,const char *detail){pthread_mutex_lock(&provider_mutex);int rc=!strcmp(what,"NPU_OUTPUTS_READY")?dag_shared_compute_phase(0):0;if(!rc){FILE *log=((W3Context*)p)->b.hw.log;flockfile(log);provider_trace(p,what,detail);funlockfile(log);}else ((W3Context*)p)->failed=1;pthread_mutex_unlock(&provider_mutex);}
static W3Context ctx;
void eo_device_timing(uint64_t *begin,uint64_t *end){
 pthread_mutex_lock(&provider_mutex);*begin=eo_submit_ns;*end=eo_layer_ns;pthread_mutex_unlock(&provider_mutex);
}
void eo_device_probe_observation(DagNpuRunObservation *out){
 pthread_mutex_lock(&provider_mutex);
 *out=(DagNpuRunObservation){eo_submit_ns,eo_submit_end_ns,eo_layer_ns,
     eo_first_layer_read_begin_ns,eo_first_layer_read_end_ns,
     w3_current?w3_current->current_epoch:0,w3_current?w3_current->clear_epoch:0,eo_first_layer_value};
 pthread_mutex_unlock(&provider_mutex);
}
int eo_open(const char *output,unsigned layers,ManualNpuPolicy *policy){
 W3Context *c=&ctx;
 c->timeout=c->b.opt.timeout=10000;c->samples=3;
 c->cold=c->experiment=c->b.opt.fresh=1;
 c->b.hw.memfd=c->b.hw.lockfd=-1;
 if(strlen(output)>=PATH_MAX||!getcwd(c->b.opt.root,PATH_MAX))return -1;
 strcpy(c->output,output);
 char path[PATH_MAX];
 if(path_join(path,sizeof path,output,"identity.jsonl")||!(c->b.hw.log=fopen(path,"wx")))return -1;
 if(w3_l0(c)||w3_open(c))return -1;
 eo_expected_layers=layers;
 B1RuntimeIO raw={c,w3_provider_read,w3_provider_write,mr,mw,alloc,trace,c->timeout,1,1};
 c->b.runtime_reset_phase=1;
 if(manual_npu_bind(policy,&raw,c->b.hw.log))return -1;
 policy->layers=layers;
 return w3_trace_flush(c);
}
int eo_begin(unsigned epoch){
 W3Context *c=&ctx;
 if(w3_valid_lease(c)||c->failed||c->b.npu_pending||c->command.active||c->command.error||epoch!=c->current_epoch+1)return -1;
 c->current_epoch=c->frame=epoch;c->run_start_ns=c->run_ready_ns=0;
 return w3_lease(c,"FRAME_ACTIVE");
}
int eo_done(uint64_t *run_ns){
 W3Context *c=&ctx;
 uint32_t status;
 if(!c->run_start_ns||c->run_ready_ns<=c->run_start_ns||c->input_verify_epoch!=c->current_epoch||
    c->failed||c->b.npu_pending||c->b.hw.cache_device||!c->command.completed||c->command.error||
    c->command.active||c->read_completed_gen!=c->command.generation||c->io.read(c,0x84,&status)||!w3_status_ok(status))return -1;
 if(!eo_submit_ns||eo_layer_ns<=eo_submit_ns)return errorf("missing RUN or layer timestamp");
 *run_ns=eo_layer_ns-eo_submit_ns;
 dag_shared_compute_completed();
 fprintf(c->b.hw.log,"{\"event\":\"NPU_MMIO_TIMING\",\"submit_ns\":%" PRIu64 ",\"layer_ns\":%" PRIu64 "}\n",eo_submit_ns,eo_layer_ns);
 return w3_trace_flush(c)||w3_lease(c,"OUTPUTS_CAPTURED_RETAINED");
}
