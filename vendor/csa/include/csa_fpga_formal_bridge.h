#ifndef CSA_FPGA_FORMAL_BRIDGE_H
#define CSA_FPGA_FORMAL_BRIDGE_H

#include "csa_fpga_backend.h"
#include "csa_2d.h"

struct csa_fpga_formal_bridge {
 const struct contract *fft_contract;
 const struct contract *m2_contract;
 unsigned timeout_ms;
 void *session;
 int closed;
};

const struct csa_fpga_hw_ops *csa_fpga_formal_ops(void);

#endif
