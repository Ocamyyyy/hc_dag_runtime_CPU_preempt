#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
 uint64_t precheck_ns,request_complete_ns,restore_ready_ns,total_ns;
 uint64_t generation;unsigned rp,actual_loads;
} DagDprTiming;
int dag_dpr_load(unsigned rp,const char *firmware,DagDprTiming *);
int dag_im_readmit(void);
int dag_nms_readmit(void);
int dag_live_identity(char *output,size_t capacity);
#ifdef __cplusplus
}
#endif
