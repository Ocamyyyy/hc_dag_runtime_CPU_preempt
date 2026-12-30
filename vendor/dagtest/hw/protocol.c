#include "v2.h"
#include <inttypes.h>
static uint64_t tick(Protocol *p){
    return p->bus.clock(p->bus.opaque);
}
static uint32_t rd(Protocol *p,unsigned space,unsigned off){
    return p->bus.read(p->bus.opaque,space,off);
}
void event(Protocol *p,const char *what,const char *name,uint64_t value){
    if(!p->log)return;
    flockfile(p->log);
    fprintf(p->log,"{\"ms\":%" PRIu64 ",\"event\":",tick(p));
    json_quote(p->log,what);
    fputs(",\"name\":",p->log);
    json_quote(p->log,name);
    fprintf(p->log,",\"value\":%" PRIu64 "}\n",value);
    fflush(p->log);
    funlockfile(p->log);
}
int dma_quiet(Protocol *p){
    if(p->active)return errorf("DMA software transaction still active");
    for(unsigned ch=0;ch<2;ch++){
        uint32_t s=rd(p,0,ch?0x34:0x04);
        if(s&DMA_ERR||s&8)return errorf("DMA error/SG status 0x%08x",s);
        if(!(s&3))return errorf("DMA channel %u neither idle nor halted",ch);
    }
    return 0;
}
