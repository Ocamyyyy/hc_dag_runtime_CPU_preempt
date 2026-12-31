#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define DAG_NMS_MAX 8192u
#define DAG_NMS_Q15 14746u
typedef struct { uint16_t x0,y0,x1,y1,cls; } DagNmsBox;
int dag_nms_encode(const DagNmsBox *,size_t,uint32_t,unsigned char *,size_t);
int dag_nms_oracle(const DagNmsBox *,size_t,uint32_t *);
int dag_nms_header(const unsigned char *,size_t,size_t,uint32_t);
uint32_t dag_le32(const unsigned char *);

typedef struct {
 uint64_t arm_route_ns,stage_sync_ns,dma_compute_ns,output_sync_ns;
 unsigned sequence,submitted;
 size_t input_bytes,output_bytes;
 unsigned paired_handoff;
} DagNmsTiming;
int dag_nms_init(void);
int dag_nms_run(const unsigned char *,size_t,unsigned char *,size_t,DagNmsTiming *);
typedef int (*DagNmsPhaseHook)(void *,const unsigned char *,size_t,unsigned char *,size_t,DagNmsTiming *);
void dag_nms_phase_hook(DagNmsPhaseHook,void *);
uint32_t dag_nms_next_sequence(void);
int dag_log_mode(int light);
#ifdef __cplusplus
}
#endif
