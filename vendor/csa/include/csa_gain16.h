#ifndef FFTTEST_CSA_GAIN16_H
#define FFTTEST_CSA_GAIN16_H

#include <stddef.h>
#include <stdint.h>

/* Derived from the reviewed B3 gain16 reference and parameterized for the
 * B4 gain24 and B5 post-S6 gain32 modes. The algorithm is integer-only: signed
 * int16 components are multiplied in int32 and saturated back to int16. */
struct csa_gain16_stats {
 uint64_t sample_count;
 uint64_t saturation_i_count;
 uint64_t saturation_q_count;
 uint32_t input_peak_component;
 uint32_t output_peak_component;
};

int16_t csa_gain16_component(int16_t,uint64_t *);
int16_t csa_gain_component(int16_t,unsigned,uint64_t *);
void csa_gain16_iq(const int16_t *,const int16_t *,int16_t *,int16_t *,size_t,
                   struct csa_gain16_stats *);
void csa_gain16_packed_iq32(const uint32_t *,uint32_t *,size_t,
                            struct csa_gain16_stats *);
void csa_gain_packed_iq32(const uint32_t *,uint32_t *,size_t,unsigned,
                          struct csa_gain16_stats *);

#endif
