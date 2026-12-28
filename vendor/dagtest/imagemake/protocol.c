/* RPTest v2/src/protocol.c mailbox and Simple DMA primitives, unchanged.
 * RP0 helpers and the old 640x352 Writer predicate are omitted.
 */
#include "v2.h"
#include <inttypes.h>
static uint64_t tick(Protocol *p){
    return p->bus.clock(p->bus.opaque);
}
static uint32_t rd(Protocol *p,unsigned space,unsigned off){
    return p->bus.read(p->bus.opaque,space,off);
}
static int wr(Protocol *p,unsigned space,unsigned off,uint32_t val){
    return p->bus.write(p->bus.opaque,space,off,val);
}
void event(Protocol *p,const char *what,const char *name,uint64_t value){
    if(!p->log)return;
    fprintf(p->log,"{\"ms\":%" PRIu64 ",\"event\":",tick(p));
    json_quote(p->log,what);
    fputs(",\"name\":",p->log);
    json_quote(p->log,name);
    fprintf(p->log,",\"value\":%" PRIu64 "}\n",value);
    fflush(p->log);
}
int wait_gpio(Protocol *p,uint32_t mask,uint32_t value){
    uint64_t end=tick(p)+p->timeout;
    do{
        uint32_t s=rd(p,1,8);
        #ifdef RPTEST_MANUAL_STATIC
        if(s&8){p->fault=1;return errorf("Manual combined_error; stop without reset/retry");}
#endif
        if(s&0x40){
            p->fault=1;
            return errorf("route_error is sticky; full system recovery required (GPIO=0x%08x)",s);
        }
        if((s&mask)==value)return 0;
        if(interrupted)break;
        p->bus.delay(p->bus.opaque,50);
    }
    while(tick(p)<end);
    p->fault=1;
    return errorf("GPIO timeout/cancel mask=%08x want=%08x actual=%08x",mask,value,rd(p,1,8));
}
int emit(Protocol *p,unsigned opcode,uint32_t payload){
    if(opcode>15||payload>0xffffff)return errorf("mailbox opcode/payload out of range");
    p->shadow=(p->shadow&7u)|((payload&0xffffffu)<<3)|(opcode<<27)|((p->shadow^0x80000000u)&0x80000000u);
    if(wr(p,1,0,p->shadow))return -1;
    (void)rd(p,1,0);
    p->bus.delay(p->bus.opaque,1);
    event(p,"command","gpio_shadow",p->shadow);
    return 0;
}
int control(Protocol *p,unsigned route,int commit,int run,int stream,int writer,int q,int abort){
    if(route>1)return errorf("illegal route");
    uint32_t v=route|((unsigned)commit<<2)|((unsigned)run<<3)|((unsigned)stream<<4)|((unsigned)writer<<5)|((unsigned)q<<6)|((unsigned)abort<<7);
    if(emit(p,1,v))return -1;
    p->control=v&~(4u|128u);
    return 0;
}
int cfg(Protocol *p,unsigned address,int writing,uint32_t value,uint32_t *result){
    if(address>0xfc||address%4||p->fault)return errorf("mailbox unavailable or unaligned cfg address");
    if(wait_gpio(p,(1u<<13)|(1u<<12),(1u<<13)|(1u<<12)))return -1;
    uint32_t meta=(writing?1u:0u)|(address<<1)|(0xfu<<9);
    if(emit(p,2,meta)||emit(p,3,value&0xffffffu)||emit(p,4,value>>24))return -1;
    uint32_t old=rd(p,1,8)&(1u<<14);
    if(emit(p,5,0))return -1;
    if(wait_gpio(p,1u<<14,old^(1u<<14))||wait_gpio(p,(1u<<13)|(1u<<12),(1u<<13)|(1u<<12)))return -1;
    /* Page=2 captures low and high once; page=1 selects that same high half. */
    if(emit(p,7,2))return -1;
    uint32_t lo=rd(p,1,8)>>16;
    if(emit(p,7,1))return -1;
    uint32_t hi=rd(p,1,8)>>16;
    if(emit(p,7,4))return -1;
    *result=lo|(hi<<16);
    if(rd(p,1,8)&(1u<<15)){
        p->fault=1;
        return errorf("mailbox command_error at %02x",address);
    }
    if(p->log){
        fprintf(p->log,"{\"event\":\"%s\",\"address\":%u,\"request_value\":%u,\"value\":%u}\n",writing?"cfg_write_response":"cfg_read",address,value,*result);
        fflush(p->log);
    }
    return 0;
}
int cfg_write(Protocol *p,unsigned off,uint32_t value){
    uint32_t ack;
    if(cfg(p,off,1,value,&ack))return -1;
    /* Writer response is register data, not a uniform success/error code. */
    if(off<0xc0&&ack)return errorf("RM write %02x value=%08x response=%08x",off,value,ack);
    if(off==0xd8||off==0xdc)return cfg_expect(p,off,value);
    return 0;
}
int cfg_expect(Protocol *p,unsigned off,uint32_t expect){
    uint32_t v;
    if(cfg(p,off,0,0,&v))return -1;
    return v==expect?0:errorf("cfg %02x readback=%08x expected=%08x",off,v,expect);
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
int dma_prepare(Protocol *p,int rx){
    unsigned base=rx?0x30:0;
    unsigned bit=rx?2u:1u;
    if(p->active&bit)return errorf("DMA channel already active");
    uint32_t sr=rd(p,0,base+4);
    if(sr&(DMA_ERR|8)||!(sr&3))return errorf("DMA prepare refuses active/error channel: %08x",sr);
    if(wr(p,0,base+4,0x7000))return -1;
    sr=rd(p,0,base+4);
    if(sr&0x7000)return errorf("old DMA IRQ did not clear");
    if(wr(p,0,base,0x5001))return -1;
    uint64_t end=tick(p)+p->timeout;
    while(rd(p,0,base+4)&1){
        if(interrupted||tick(p)>=end)return errorf("DMA failed to leave halted");
        p->bus.delay(p->bus.opaque,50);
    }
    p->prepared|=bit;
    return 0;
}
int dma_submit(Protocol *p,int rx,uint32_t phys,size_t bytes){
    unsigned base=rx?0x30:0,bit=rx?2u:1u;
    if(interrupted)return errorf("DMA submission cancelled before LENGTH write");
    if(!bytes||bytes>DMA_LIMIT||bytes%4||phys%64||(uint64_t)phys+bytes>HP_LIMIT||!(p->prepared&bit)||(p->active&bit))return errorf("DMA invalid/unprepared submission");
    p->prepared&=~bit;
    p->active|=bit;
    if(wr(p,0,base+0x18,phys)||wr(p,0,base+0x28,(uint32_t)bytes))return -1;
    return 0;
}
int dma_wait(Protocol *p,int rx,size_t bytes){
    unsigned base=rx?0x30:0,bit=rx?2u:1u;
    if(!(p->active&bit))return errorf("DMA completion without own submission");
    uint64_t end=tick(p)+p->timeout;
    do{
        uint32_t s=rd(p,0,base+4);
        if(s&(DMA_ERR|8)||s&1)return errorf("DMA %s fault SR=%08x",rx?"S2MM":"MM2S",s);
        if((s&0x1002)==0x1002){
            uint32_t len=rd(p,0,base+0x28)&DMA_LIMIT;
            event(p,"dma_done",rx?"s2mm_length":"mm2s_length",len);
            if(len!=bytes)return errorf("DMA actual length %u expected %zu",len,bytes);
            p->active&=~bit;
            return 0;
        }
        if(interrupted)break;
        p->bus.delay(p->bus.opaque,50);
    }
    while(tick(p)<end);
    return errorf("DMA %s timeout/cancel SR=%08x",rx?"S2MM":"MM2S",rd(p,0,base+4));
}
