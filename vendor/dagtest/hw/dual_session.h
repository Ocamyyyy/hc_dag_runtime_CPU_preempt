#pragma once
#include "npu_policy.h"
#ifdef __cplusplus
extern "C" {
#endif
int dual_policy_derive(ManualNpuPolicy *,const ManualNpuPolicy *);
int dual_policy_resume(ManualNpuPolicy *);
int dual_policy_begin(ManualNpuPolicy *);
int dual_ranges_disjoint(uint64_t,uint64_t,uint64_t,uint64_t);
#ifdef __cplusplus
}
#endif
