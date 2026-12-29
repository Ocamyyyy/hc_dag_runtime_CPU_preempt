#include "v2.h"
int fft_init(Protocol *p,unsigned mode){
    if(mode>3||dma_quiet(p))return -1;
    unsigned seq=p->shadow&0x80000000u;
    uint32_t high=p->shadow&~7u;
    if(p->bus.write(p->bus.opaque,2,0,0))return -1;
    p->shadow=high|mode;
    if(p->bus.write(p->bus.opaque,1,0,p->shadow)||wait_gpio(p,1,0))return -1;
    p->bus.delay(p->bus.opaque,20);
    if(p->bus.write(p->bus.opaque,2,0,2))return -1;
    p->bus.delay(p->bus.opaque,20);
    p->shadow|=4;
    if(p->bus.write(p->bus.opaque,1,0,p->shadow)||wait_gpio(p,1,1))return -1;
    p->shadow&=~4u;
    if(p->bus.write(p->bus.opaque,1,0,p->shadow))return -1;
    if((p->bus.read(p->bus.opaque,1,0)&7u)!=(mode&3u))return errorf("RP0 actual GPIO mode/request readback mismatch");
    if((p->shadow&0x80000000u)!=seq)return errorf("RP0 configuration corrupted RP1 sequence");
    return 0;
}
int writer_complete(uint32_t rm,uint32_t st,uint32_t err,uint32_t accepted,uint32_t done,uint32_t outstanding,uint32_t input,uint32_t pad,uint32_t expected,uint32_t transactions){
    const uint32_t on=0xebu,off=0x314u;
    /* 0,1,3,5,6,7 on; 2,4,8,9 off. */
    return (rm&0x37)==0x21&&(st&on)==on&&!(st&off)&&!err&&accepted==transactions&&done==transactions&&!outstanding&&input==450560&&pad==225280&&expected==225280;
}
