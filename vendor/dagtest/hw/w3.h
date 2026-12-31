#ifndef W3_FULLRM_H
#define W3_FULLRM_H
#include "b1.h"
int manual_mig_pair(uint32_t,uint32_t);
#include "control.h"
#include <sys/stat.h>
#define W3_SPANS 512
typedef struct {char name[64],category[32];uint64_t begin,end,epoch,generation;size_t bytes;int rc;} W3Span;
typedef struct {
 B1 b; W3Command command; W3IO io;
 char boot[PATH_MAX],output[PATH_MAX],lease[PATH_MAX];
 unsigned timeout,samples,frame,clear_seen,clear_epoch;
 int cold,experiment,opened,admitted,failed;
 uint64_t input_verify_epoch,read_completed_gen,run_start_ns,run_ready_ns;
 uint64_t current_epoch,last_clear_job,upload_ns,readback_ns,mig_check_ns;
 int clear_requested,clear_software_zero;
 W3Span spans[W3_SPANS]; unsigned span_count; int run_span,clear_span;
 uint64_t stage_ns[1];
 int lease_ownership_mode,lease_receipt_valid;
 uint64_t lease_footprint[198];
 struct stat lease_receipt;
} W3Context;
#ifdef __cplusplus
extern "C" {
#endif
extern W3Context *w3_current;
uint64_t w3_ns(void);
int w3_span_begin(W3Context *,const char *,const char *,size_t);
int w3_span_end(W3Context *,int,int);
void w3_phase(W3Context *,const char *);
int w3_trace_flush(W3Context *);
int w3_identity(W3Context *);
int w3_l0(W3Context *);
int w3_open(W3Context *);
int w3_lease(W3Context *,const char *);
int w3_lease_checkpoint_enable(W3Context *);
int w3_valid_lease(void *);
void w3_transport_bind(W3Context *);
int w3_transport(B1 *,int,uint64_t,size_t);
int w3_hw_driver_clients(FILE *);
#ifdef __cplusplus
}
#endif
#endif
