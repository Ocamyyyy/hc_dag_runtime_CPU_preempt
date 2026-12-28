#ifndef MANUAL_NPU_POLICY_H
#define MANUAL_NPU_POLICY_H
#include "b1.h"
#define MANUAL_MMU UINT64_C(0x100002000)
typedef struct {
 B1RuntimeIO raw,io;FILE *log;uint32_t table[128],bank,mode;
 unsigned layers,segments; struct {uint64_t logical,physical,bytes;} binding[31];
 unsigned reset_step,clears;int applied,input_verified,submitted,count_reached,outputs_read;
 uint64_t input,run_base,run_size;
 struct {uint64_t begin,bytes;} ranges[64];unsigned range_count;int clear_verified,failed;unsigned descriptor_step;
} ManualNpuPolicy;
int manual_npu_bind(ManualNpuPolicy *,const B1RuntimeIO *,FILE *);
int manual_npu_confirm(ManualNpuPolicy *);
int manual_npu_preserve_ps(Allocator *,uint64_t,uint64_t,size_t);
int manual_npu_alloc(void *,size_t,uint64_t *);
#endif
