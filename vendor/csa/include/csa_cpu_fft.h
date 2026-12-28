#ifndef CSA_CPU_FFT_H
#define CSA_CPU_FFT_H
#include "csa_typed_dag.h"
struct csa_cpu_fft_stats {
 uint32_t samples, saturation_i_count, saturation_q_count;
 uint32_t input_peak_component, output_peak_component;
};
struct csa_cpu_fft_backend {
 int opened, active;
 uint64_t next_token;
 struct csa_backend_token token;
 struct csa_backend_request request;
 struct csa_backend_result result;
};
/* One raw LE signed16 frame; mathematical FFT then output RNE/sat16.
 * No input gain is applied here; orchestration owns fused input preparation. */
int csa_cpu_fft_process(enum csa_stage stage,const uint8_t *input_le,
 uint8_t *output_le,size_t samples,struct csa_cpu_fft_stats *stats);
struct csa_execution_backend csa_cpu_fft_backend_create(struct csa_cpu_fft_backend *context);
#endif
