#pragma once
#include "v2.h"
#ifdef __cplusplus
extern "C" {
#endif
enum DagHandoffPhase { DAG_HANDOFF_EMPTY, DAG_HANDOFF_PREPARED, DAG_HANDOFF_RP0_INPUT,
 DAG_HANDOFF_RP0_LOADED, DAG_HANDOFF_PARKED, DAG_HANDOFF_IMAGE_INPUT,
 DAG_HANDOFF_IMAGE_DELIVERED, DAG_HANDOFF_RP0_COMPLETE, DAG_HANDOFF_COMPLETE, DAG_HANDOFF_FAILED };
typedef struct {
 unsigned phase,sequence,boxes,fft_mode,is_fft,parked,rp0_done,image_done,soft,image_first,image_only;
 uint64_t generation;
 Buffer rp0_input,rp0_output,image_input,image_output,image_inactive;
 uint32_t before_accepted,before_done,writer[10],writer_at_delivery[10];
 uint32_t rx_status_latest,rx_status_at_park,rx_status_before_restore;
 uint64_t writer_snapshot_ns;
 uint64_t rp0_submit_ns,rp0_input_done_ns,guard2_ns,route1_ns,image_submit_ns,
  image_input_done_ns,image_delivered_ns,route0_ns,guard3_ns,rp0_complete_ns,writer_complete_ns,complete_ns;
} DagDualRpTask;
int dag_nms_handoff_prepare(DagDualRpTask *,const unsigned char *,size_t,size_t);
int dag_dual_rp_reserve_fft_buffers(void);
int dag_dual_rp_prepare(DagDualRpTask *,const unsigned char *,size_t,const unsigned char *,int);
int dag_dual_rp_prepare_runtime(DagDualRpTask *,const unsigned char *,size_t,const unsigned char *);
int dag_dual_rp_prepare_runtime_image(DagDualRpTask *,const unsigned char *,size_t,const unsigned char *,int,int);
int dag_dual_rp_image_first_start(DagDualRpTask *);
int dag_dual_rp_fft_after_image(DagDualRpTask *);
int dag_dual_rp_prepare_image_only(DagDualRpTask *,const unsigned char *,int);
int dag_dual_rp_pack_half(const unsigned char *,size_t,unsigned char *,size_t);
int dag_dual_rp_start(DagDualRpTask *);
int dag_dual_rp_wait_input(DagDualRpTask *);
int dag_dual_rp_park(DagDualRpTask *);
int dag_dual_rp_image_start(DagDualRpTask *);
int dag_dual_rp_image_input_done(DagDualRpTask *);
int dag_dual_rp_rp0_finish(DagDualRpTask *);
int dag_dual_rp_finish(DagDualRpTask *,unsigned char *,unsigned char *);
#ifdef __cplusplus
}
#endif
