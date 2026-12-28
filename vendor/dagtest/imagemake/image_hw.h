#pragma once
#include "contract.h"
typedef struct {
    uint64_t config_ns,stage_sync_ns,dma_ns,image_writer_ns,read_sync_ns;
    uint32_t before_accepted,before_done,status[10];
    unsigned task;
} ImageTiming;
int im_enable(void);
int im_half(const unsigned char *input,unsigned char *output,ImageTiming *timing);
int im_cdma_totals(uint64_t *ps_to_pl_ns,uint64_t *pl_to_ps_ns);
