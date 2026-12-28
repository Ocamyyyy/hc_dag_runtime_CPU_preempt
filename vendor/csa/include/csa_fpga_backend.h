#ifndef CSA_FPGA_BACKEND_H
#define CSA_FPGA_BACKEND_H

#include "csa_typed_dag.h"

#include <stdint.h>

/* The adapter deliberately depends on the already validated formal CSA
 * session boundary through callbacks.  Tests inject a software model; the
 * board bridge binds these callbacks to csa_b1_hw_* without duplicating DMA. */
struct csa_fpga_hw_ops {
 int (*open)(void *opaque);
 int (*route_fft)(void *opaque,unsigned mode,unsigned samples);
 int (*fft_frame)(void *opaque,const uint8_t *input,uint8_t *output,unsigned bytes);
 int (*route_m2)(void *opaque);
 int (*m2_frame)(void *opaque,const uint8_t *input,const uint8_t *coefficient,
                 uint8_t *output,unsigned samples,uint32_t *status);
 int (*abort)(void *opaque);
 int (*close)(void *opaque,int success);
};

struct csa_fpga_backend {
 const struct csa_fpga_hw_ops *ops;
 void *ops_context;
 uint64_t next_token;
 struct csa_backend_result pending_result;
 uint64_t pending_token;
 enum csa_stage routed_stage;
 int opened;
 int in_flight;
 int quarantined;
};

struct csa_execution_backend csa_fpga_backend_create(struct csa_fpga_backend *context,
 const struct csa_fpga_hw_ops *ops,void *ops_context);

/* Builds a one-frame request from a Batch node while retaining its global
 * frame index.  The caller supplies one frame of data/coefficient/gain. */
int csa_fpga_execute_frame(struct csa_execution_backend *backend,
 const struct csa_dag_node *batch_node,uint32_t global_frame,
 struct csa_backend_buffer *inputs,size_t input_count,
 struct csa_backend_buffer *output,struct csa_backend_result *result);

#endif
