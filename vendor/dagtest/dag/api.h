#pragma once
#include <stddef.h>
#include <stdint.h>
#include "dpr.h"
#define DAG_ABI_VERSION 1
#ifdef __cplusplus
extern "C" {
#endif
typedef struct DagRuntime DagRuntime;
typedef uint64_t DagTicket;
enum { DAG_CPU=0,DAG_FPGA=1 };
enum { DAG_PENDING=1,DAG_RUNNING=2,DAG_DONE=3,DAG_FAILED=4 };
/* 40 bytes under the deployed AArch64 ABI: row u32, score f32, xyxy f64. */
typedef struct { uint32_t row;float score;double x0,y0,x1,y1; } DagDetection;
typedef struct {
 const char *output;int hardware,npu;
} DagConfig;
typedef struct {
 uint64_t job,duration_ns;int additive;
 char node[24],resource[16],component[40],phase[16],parent[40];
} DagSample;
/* Creation opens hardware only if hardware/npu is selected. All returned memory
 * belongs to the runtime. Creation itself never performs DPR. */
DagRuntime *dag_create(const DagConfig *,char *error,size_t error_cap);
DagRuntime *dag_create_dual(const DagConfig *,const char *soft_json,const char *soft_raw,char *error,size_t error_cap);
void dag_destroy(DagRuntime *);
const char *dag_error(DagRuntime *);
int dag_job_begin(DagRuntime *,uint64_t job,int verify,int warmup);
int dag_set_light(DagRuntime *); /* one-way, after optional verified warmup */
int dag_prepare(DagRuntime *,unsigned image_id,const unsigned char **rgb,size_t *bytes);
/* Submit copies a half-frame RGB into its own reusable task storage. It does not
 * execute hardware. execute() is synchronous; poll/output remain explicit. */
int dag_image_submit(DagRuntime *,unsigned node,int backend,uint64_t job,
                     const unsigned char *rgb,size_t bytes,DagTicket *);
int dag_nms_submit(DagRuntime *,int backend,const DagDetection *,size_t,DagTicket *);
int dag_execute(DagRuntime *,DagTicket);
int dag_poll(DagRuntime *,DagTicket,int *state);
int dag_output(DagRuntime *,DagTicket,const void **data,size_t *bytes);
int dag_join(DagRuntime *,DagTicket half0,DagTicket half1,const unsigned char **c4,size_t *bytes);
int dag_join_actual_halves(DagRuntime *,const void *,size_t,const void *,size_t,const unsigned char **,size_t *);
int dag_shared_hard_image(DagRuntime *,unsigned,const void *,size_t,void *,size_t);
int dag_npu(DagRuntime *,const unsigned char *c4,size_t bytes);
int dag_upload_input(DagRuntime *,const unsigned char *c4,size_t bytes);
int dag_run_npu(DagRuntime *);
int dag_soft_npu(DagRuntime *,const void *input,size_t bytes,const int8_t **heads,size_t sizes[3]);
uint64_t dag_model_select_ns(DagRuntime *);
int dag_bind_actual_heads(DagRuntime *,const int8_t *const heads[3],const size_t sizes[3]);
int dag_shared_soft_image(DagRuntime *,const void *,size_t,void *,size_t);
int dag_shared_hard_nms(DagRuntime *,const DagDetection *,size_t,const DagDetection **,size_t *);
int dag_transfer_probe(DagRuntime *,const unsigned char *c4,size_t bytes);
int dag_reference_input(DagRuntime *,unsigned image_id,const unsigned char **,size_t *);
int dag_reference_heads(DagRuntime *,unsigned image_id); /* setup, no device access */
int dag_decode(DagRuntime *,const DagDetection **detections,size_t *count);
int dag_heads(DagRuntime *,const int8_t **heads,size_t sizes[3]);
int dag_validate_save(DagRuntime *,DagTicket nms,const char *prefix);
int dag_samples(DagRuntime *,const DagSample **samples,size_t *count);
int dag_identity_json(DagRuntime *,const char **json_text);
/* Only non-NPU runtimes may load existing pinned D_native RMs. All completed
 * outputs stay owned by their slots; affected pending tickets are cancelled.
 * Loading the same RM still issues a real FPGA Manager request. */
int dag_reconfigure(DagRuntime *,unsigned rp,const char *firmware,DagDprTiming *);
int dag_validate_task(DagRuntime *,DagTicket); /* extra verification, outside node */
int dag_save_task(DagRuntime *,DagTicket,const char *prefix); /* outside timing */
/* External schedulers must invalidate tickets before DPR. It is refused while
 * tasks are active. This runtime then disallows FPGA work until a new context
 * is admitted. DPR duration is external and never synthesized as zero. */
int dag_invalidate_fpga(DagRuntime *);
#ifdef __cplusplus
}
#endif
