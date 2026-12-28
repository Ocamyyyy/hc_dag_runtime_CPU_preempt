#ifndef CSA_CPU_M2_H
#define CSA_CPU_M2_H

#include "csa_typed_dag.h"

#include <stddef.h>
#include <stdint.h>

struct csa_cpu_m2_stats {
 uint32_t samples;
 uint32_t saturation_i_count;
 uint32_t saturation_q_count;
 uint32_t input_peak_component;
 uint32_t output_peak_component;
};

struct csa_cpu_m2_backend {
 int opened;
 int active;
 uint64_t next_token;
 struct csa_backend_token token;
 struct csa_backend_request request;
 struct csa_backend_result result;
};

int64_t csa_cpu_m2_round_shift15_rne(int64_t accumulator);
int csa_cpu_m2_process(const uint8_t *input_le,const uint8_t *coeff_le,uint8_t *output_le,
                       size_t samples,struct csa_cpu_m2_stats *stats);
struct csa_execution_backend csa_cpu_m2_backend_create(struct csa_cpu_m2_backend *context);

#endif
