#pragma once
#include "npu_policy.h"
int eo_open(const char *output,unsigned layers,ManualNpuPolicy *policy);
int eo_begin(unsigned epoch);
int eo_done(uint64_t *run_ns);
void eo_device_timing(uint64_t *,uint64_t *);
uint64_t w3_ns(void);
