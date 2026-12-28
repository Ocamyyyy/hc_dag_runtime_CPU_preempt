#ifndef CSA_LAYOUT_H
#define CSA_LAYOUT_H

#include <stdint.h>

#define CSA_LAYOUT_N_AZ 2048u
#define CSA_LAYOUT_N_RG 3000u
#define CSA_LAYOUT_N_RG_HW 4096u
#define CSA_LAYOUT_PAD 548u
#define CSA_LAYOUT_TILE 32u

struct csa_layout_geometry {
 uint32_t n_az, n_rg, n_rg_hw, left_pad, right_pad;
};

struct csa_layout_options {
 const char *input;
 const char *output;
 const char *manifest;
 int inverse;
};

/* Transform already-open regular files.  The output is truncated first. */
int csa_layout_transform_fds(int input_fd, int output_fd,
 const struct csa_layout_geometry *geometry, int inverse);

/* Validate the fixed CSA manifest and perform a no-overwrite atomic file job. */
int csa_layout_run(const struct csa_layout_options *options);

#endif
