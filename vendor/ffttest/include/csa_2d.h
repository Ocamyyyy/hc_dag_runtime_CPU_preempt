#ifndef FFTTEST_CSA_2D_H
#define FFTTEST_CSA_2D_H
#include "fft_modes.h"

#define CSA_B1_S2_FRAMES 3000u
#define CSA_B1_S5_FRAMES 2048u
#define CSA_B1_COL_BYTES 8192u
#define CSA_B1_ROW_BYTES 16384u

struct csa_b1_options {
 const char *manifest,*output_dir,*stats,*fft_contract,*m2_contract;
 unsigned timeout;
 int require_deployment,skip_b0_goldens,aa9_fft_contract;
};
struct csa_b1_plan {
 char s2_input[1024],phase1[1024],b0_s3[1024],b0_s4[1024];
 char s2_output[1024],s3_output[1024],s4_output[1024],s5_output[1024],stats[1024];
 struct contract fft,m2;
};
int csa_b1_validate(const struct csa_b1_options *,struct csa_b1_plan *);
int csa_b1_execute(const struct csa_b1_options *,const struct csa_b1_plan *);

struct csa_b3_options {
 const char *base_manifest,*gain_manifest,*output_dir,*stats,*fft_contract,*m2_contract;
 unsigned timeout;
 int require_deployment;
};
struct csa_b3_plan {
 struct csa_b1_plan chain;
 char gain_output[1024];
 char gain_manifest_sha[65],reference_s2_sha[65],reference_gain_sha[65];
};
int csa_b3_validate(const struct csa_b3_options *,struct csa_b3_plan *);
int csa_b3_execute(const struct csa_b3_options *,const struct csa_b3_plan *);

struct csa_b4_options {
 const char *base_manifest,*prior_manifest,*gain_manifest,*output_dir,*stats,*fft_contract,*m2_contract;
 unsigned timeout;
 int require_deployment,aa9_fft_contract;
};
struct csa_b4_plan {
 struct csa_b1_plan chain;
 char gain_output[1024];
 char gain_manifest_sha[65],reference_s2_sha[65],reference_gain_sha[65];
};
int csa_b4_validate(const struct csa_b4_options *,struct csa_b4_plan *);
int csa_b4_execute(const struct csa_b4_options *,const struct csa_b4_plan *);

struct csa_b5_options {
 const char *base_manifest,*prior_manifest,*gain24_manifest,*b5_manifest;
 const char *output_dir,*stats,*fft_contract,*m2_contract;
 unsigned timeout;
 int require_deployment;
};
struct csa_b5_plan {
 struct csa_b4_plan b4;
 char phase2[1024],s6_output[1024],gain32_output[1024],s7_output[1024];
 char b5_manifest_sha[65],source_s5_sha[65],phase2_sha[65];
 char expected_s6_sha[65],expected_gain32_sha[65],expected_s7_sha[65];
};
int csa_b5_validate(const struct csa_b5_options *,struct csa_b5_plan *);
int csa_b5_execute(const struct csa_b5_options *,const struct csa_b5_plan *);

struct csa_b6_options {
 const char *base_manifest,*prior_manifest,*gain24_manifest,*b5_manifest,*b6_manifest;
 const char *output_dir,*stats,*fft_contract,*m2_contract;
 unsigned timeout;
 int require_deployment;
};
struct csa_b6_plan {
 struct csa_b5_plan b5;
 char phase3[1024],gain_table[1024],s8_output[1024],s9_output[1024];
 char gain_s10_output[1024],s10_output[1024];
 char b6_manifest_sha[65],source_s7_sha[65],phase3_sha[65],gain_table_sha[65];
 char expected_s8_sha[65],expected_s9_sha[65],expected_gain_s10_sha[65],expected_s10_sha[65];
 uint32_t gain_min,gain_max;
};
int csa_b6_validate(const struct csa_b6_options *,struct csa_b6_plan *);
int csa_b6_execute(const struct csa_b6_options *,const struct csa_b6_plan *);
int csa_pipeline_execute(const char *pipeline,const char *output_dir,unsigned timeout,const struct csa_b6_plan *);

/* Production long-session boundary. Tests wrap these calls with a software model. */
int csa_b1_hw_open(void **,const struct contract *,const struct contract *,unsigned);
int csa_b1_hw_route_fft(void *,unsigned,unsigned);
int csa_b1_hw_fft_frame(void *,const unsigned char *,unsigned char *,unsigned);
int csa_b1_hw_route_m2(void *);
int csa_b1_hw_m2_frame(void *,const unsigned char *,const unsigned char *,unsigned char *);
int csa_b1_hw_m2_frame_n(void *,const unsigned char *,const unsigned char *,unsigned char *,unsigned,uint32_t *);
int csa_b1_hw_close(void *,int);
#endif
