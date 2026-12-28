#ifndef CSA_CPU_GAIN_H
#define CSA_CPU_GAIN_H
#include <stddef.h>
#include <stdint.h>
struct csa_cpu_gain_choice {unsigned original,actual,positive_peak,negative_peak;};
/* Explicit opt-in CPU S10 policy. No sample is clipped or changed here. */
int csa_cpu_gain_choose(const uint8_t *iq_le,size_t samples,unsigned original,struct csa_cpu_gain_choice *choice);
#endif
