#include "w3.h"
#include "image_hw.h"
#include <string.h>
#include <inttypes.h>

extern int im_linux_enable(Hardware *);
static Buffer source,dest,unused_b;
static unsigned tasks;
static int enabled;
int im_cdma_totals(uint64_t *upload,uint64_t *readback) {
    if(!w3_current||!upload||!readback)return -1;
    *upload=w3_current->upload_ns;*readback=w3_current->readback_ns;
    return 0;
}
static int gate(Hardware *h,int run,int stream,int writer,int q) {
    return control(&h->p,h->p.control&1u,0,run,stream,writer,q,0);
}
static int route(Hardware *h) {
    uint32_t c=h->p.control;
    if(!h->clean||!h->input_drained||h->active||dma_quiet(&h->p))return -1;
    return control(&h->p,1,1,!!(c&8),!!(c&16),!!(c&32),!!(c&64),0)
        || control(&h->p,1,0,!!(c&8),!!(c&16),!!(c&32),!!(c&64),0)
        || wait_gpio(&h->p,0x70,0x10);
}
int im_enable(void) {
    W3Context *c=w3_current;
    if(!c||enabled||w3_valid_lease(c)||c->b.npu_pending||c->command.active||c->command.error)return -1;
    Hardware *h=&c->b.hw;
    if(im_linux_enable(h)||dma_quiet(&h->p))return -1;
    /* Same one-time RP1 cold initialization as RPTest's w3_image_cold_init. */
    if(gate(h,0,0,0,1)||wait_gpio(&h->p,2,2))return -1;
    pause_us(20);
    if(gate(h,1,0,0,0))return -1;
    pause_us(20);
    if(wait_gpio(&h->p,0x380,0x280)||cfg_expect(&h->p,0x8c,IM_ID)
       ||cfg_expect(&h->p,0xec,WR_ID))return -1;
    uint32_t st,err;
    if(cfg(&h->p,0xc4,0,0,&st)||cfg(&h->p,0xc8,0,0,&err)
       ||err||(st&3)!=3||(st&0x314))return errorf("Writer not idle before ImageMake configuration");
    if(alloc_buffer(&h->arena,&source,"IM-input-max352",1802240)
       ||alloc_buffer(&h->arena,&dest,"IM-A-max352",901120)
       ||alloc_buffer(&h->arena,&unused_b,"IM-B-max352",901120))return -1;
    enabled=1;
    return w3_lease(c,"IMAGEMAKE_BUFFERS_RETAINED");
}
static int im_frame(const unsigned char *input,unsigned char *output,ImageTiming *t,int soft) {
    W3Context *c=w3_current;
    if(!c||!enabled||!input||!output||!t||w3_valid_lease(c)||c->failed||c->b.npu_pending
       ||c->command.active||c->command.error)return -1;
    Hardware *h=&c->b.hw;
    Buffer source_buffer=source,destination_buffer=dest,inactive_buffer=unused_b;
    const unsigned height=soft?352:IM_HEIGHT,pixels=640*height,input_bytes=pixels*8,output_bytes=pixels*4;
    source_buffer.bytes=source_buffer.rounded=input_bytes;
    destination_buffer.bytes=destination_buffer.rounded=inactive_buffer.bytes=inactive_buffer.rounded=output_bytes;
    Protocol *p=&h->p;
    if(!h->clean||h->active||!h->input_drained||dma_quiet(p))return -1;
    memset(t,0,sizeof *t);t->task=++tasks;
    uint64_t begin=w3_ns();
    if(cfg_expect(p,0x8c,IM_ID)||cfg_expect(p,0xec,WR_ID))return -1;
    const unsigned offsets[]={4,8,12,16,20,24,28,32,36,40,44,48,52,0xd8,0xdc};
    const uint32_t values[]={0x08,dest.phys,unused_b.phys,(height<<16)|IM_WIDTH,
        0,soft?(128u|(128u<<16)):0,soft?128u:0,
        soft?(1016u|(1016u<<16)):(563u|(563u<<16)),soft?1016u:(563u|(563u<<16)),0,0,0x104,pixels,
        dest.phys,unused_b.phys+output_bytes};
    for(unsigned i=0;i<sizeof offsets/sizeof offsets[0];i++)
        if(cfg_write(p,offsets[i],values[i])||cfg_expect(p,offsets[i],values[i]))return -1;
    if(cfg_expect(p,0xc8,0)||route(h)||dma_quiet(p))return -1;
    /* ImageMake returns via Writer HP2. S2MM stays halted. */
    if(p->bus.write(p->bus.opaque,0,0x30,0))return -1;
    uint64_t end=now_ms()+p->timeout;
    while(!(p->bus.read(p->bus.opaque,0,0x34)&1)) {
        if(interrupted||now_ms()>=end)return errorf("ImageMake S2MM halt timeout");
        pause_us(50);
    }
    t->config_ns=w3_ns()-begin;
    begin=w3_ns();
    if(h->cache_device&&cache_sync(h,1))return -1;
    if(buffer_upload(h,&source_buffer,input,0x51)||buffer_upload(h,&destination_buffer,NULL,0x92)
       ||buffer_upload(h,&inactive_buffer,NULL,0x6d)||cache_sync(h,0))return -1;
    t->stage_sync_ns=w3_ns()-begin;
    uint32_t ca,cd;
    if(cfg(p,0xcc,0,0,&ca)||cfg(p,0xd0,0,0,&cd)||ca!=cd
       ||gate(h,1,0,1,0)||dma_prepare(p,0))return -1;
    t->before_accepted=ca;t->before_done=cd;
    h->clean=0;h->input_drained=0;h->active=1;
    uint64_t submit=w3_ns();
    if(cfg_write(p,0,1))return -1;
    uint32_t active_status;
    if(cfg(p,0xc4,0,0,&active_status)||!(active_status&0x10))
        return errorf("Writer did not acknowledge a fresh active frame");
    if(gate(h,1,1,1,0))return -1;
    uint64_t dma_begin=w3_ns();
    if(dma_submit(p,0,source.phys,input_bytes)||dma_wait(p,0,input_bytes))return -1;
    t->dma_ns=w3_ns()-dma_begin;
    const unsigned ro[]={0x80,0xc4,0xc8,0xcc,0xd0,0xd4,0xe0,0xe4,0xe8,0xec};
    end=now_ms()+p->timeout;
    do {
        for(unsigned i=0;i<10;i++)if(cfg(p,ro[i],0,0,t->status+i))return -1;
        if(t->status[2]||(t->status[0]&4)||(p->bus.read(p->bus.opaque,1,8)&8))
            return errorf("ImageMake/Writer protocol error; stop and retain buffers");
        if(soft?(writer_complete(t->status[0],t->status[1],t->status[2],t->status[3]-ca,t->status[4]-cd,
                   t->status[5],t->status[6],t->status[7],t->status[8],14080)&&t->status[9]==WR_ID):
                 im_writer_complete(t->status,ca,cd))break;
        if(interrupted||now_ms()>=end)return errorf("ImageMake final Writer B timeout");
        pause_us(100);
    } while(1);
    t->image_writer_ns=w3_ns()-submit;
    if(gate(h,1,0,0,0))return -1;
    for(unsigned i=0;i<10;i++) {
        uint32_t stable;
        if(cfg(p,ro[i],0,0,&stable)||stable!=t->status[i])
            return errorf("ImageMake completion snapshot unstable");
    }
    h->active=0;h->input_drained=h->clean=1;
    begin=w3_ns();
    if(cache_sync(h,1)||buffer_canaries(h,&source_buffer,0)||buffer_download(h,&destination_buffer,output,0)
       ||buffer_canaries(h,&inactive_buffer,1))return -1;
    t->read_sync_ns=w3_ns()-begin;
    fprintf(h->log,"{\"event\":\"IM_FRAME_COMPLETE\",\"task\":%u,\"width\":640,\"height\":%u,"
        "\"input_bytes\":%u,\"output_bytes\":%u,\"accepted_delta\":%u,\"done_delta\":%u,"
        "\"outstanding\":%u,\"input_words\":%u,\"pad_groups\":%u,\"expected_groups\":%u,"
        "\"rm_status\":%u,\"writer_status\":%u,\"writer_error\":%u,\"last_B_complete\":true}\n",
        t->task,height,input_bytes,output_bytes,t->status[3]-ca,t->status[4]-cd,t->status[5],
        t->status[6],t->status[7],t->status[8],t->status[0],t->status[1],t->status[2]);
    return 0;
}
int im_half(const unsigned char *input,unsigned char *output,ImageTiming *timing){return im_frame(input,output,timing,0);}
int im_soft(const unsigned char *input,unsigned char *output,void *timing){return im_frame(input,output,(ImageTiming*)timing,1);}
