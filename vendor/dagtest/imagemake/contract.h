#pragma once
#include <stdint.h>
#include <stddef.h>

#define IM_WIDTH 640u
#define IM_HEIGHT 320u
#define IM_PIXELS (IM_WIDTH * IM_HEIGHT)
#define IM_INPUT_BYTES (IM_PIXELS * 8u)
#define IM_OUTPUT_BYTES (IM_PIXELS * 4u)
#define IM_TRANSACTIONS (IM_OUTPUT_BYTES / 64u)

/* RPTest cut_fixed CUT=10, positive input, mean=0, scale=563. */
static inline unsigned im_q10(unsigned value) {
    unsigned q = (value * 563u + 512u) / 1024u;
    return q > 127u ? 127u : q;
}
static inline unsigned im_lut(unsigned value) {
    switch (value) {
    case 141: case 161: case 181: case 201: case 221: return value - 1;
    default: return value;
    }
}
static inline int im_writer_complete(const uint32_t v[10],uint32_t ca,uint32_t cd) {
    /* RPTest writer_complete adapted only for this task's dimensions. */
    return (v[0]&0x37u)==0x21u && (v[1]&0xebu)==0xebu && !(v[1]&0x314u)
        && !v[2] && (uint32_t)(v[3]-ca)==IM_TRANSACTIONS
        && (uint32_t)(v[4]-cd)==IM_TRANSACTIONS && !v[5]
        && v[6]==IM_INPUT_BYTES/4u && v[7]==IM_PIXELS && v[8]==IM_PIXELS
        && v[9]==0x57520002u;
}
