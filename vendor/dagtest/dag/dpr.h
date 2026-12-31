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
typedef struct {
 uint32_t peer_control,writer_status_before,writer_status_after;
 char peer_sha[65];
 char target_sha[65];
 uint64_t target_bytes;
 uint64_t prepare_ns,load_begin_ns,load_end_ns,restore_ns;
 unsigned prepared,loaded,restored;
} DagLocalDpr;
#ifdef __cplusplus
}
#endif
