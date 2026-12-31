/* Separate translation unit: accepted baseline ImageMake source stays intact. */
#include "../imagemake/image_hw.c"
#include "dual_rp_handoff.h"
#include "nms.h"
#include "shared_device.h"
int dag_im_readmit(void){
 W3Context *c=w3_current;
 if(!c||!enabled||w3_valid_lease(c)||c->b.npu_pending||c->b.npu_core_initialized
    ||c->command.active||c->command.error)return -1;
 Hardware *h=&c->b.hw;
 /* RPTest fc_rp1_init(kind=ImageMake), no new reset or allocation. */
 if(dma_quiet(&h->p)||gate(h,1,0,0,0)||wait_gpio(&h->p,0x380,0x280)
    ||cfg_expect(&h->p,0x8c,IM_ID)||cfg_expect(&h->p,0xec,WR_ID)
    ||cfg_expect(&h->p,0xc8,0))return -1;
 fprintf(h->log,"{\"event\":\"DAG_RP1_READMIT_BUFFERS_RETAINED\",\"source\":%u,\"A\":%u,\"B\":%u,\"no_allocation\":true}\n",source.phys,dest.phys,unused_b.phys);
 return 0;
}

static Buffer handoff_fft_input,handoff_fft_output;
static int handoff_fft_allocated;
static int handoff_fft_mode=-1;
static DagDualRpTask *handoff_owner;
static uint64_t handoff_generation;
int dag_dual_rp_reserve_fft_buffers(void){
 if(handoff_fft_allocated)return 0;
 if(!w3_current||w3_current->b.hw.active||w3_current->b.hw.cache_device||w3_valid_lease(w3_current)||dma_quiet(&w3_current->b.hw.p))return -1;
 if(alloc_buffer(&w3_current->b.hw.arena,&handoff_fft_input,"handoff-FFT-in",16384)||
    alloc_buffer(&w3_current->b.hw.arena,&handoff_fft_output,"handoff-FFT-out",16384))return -1;
 handoff_fft_allocated=1;return 0;
}
static int handoff_fail(DagDualRpTask *task){
 if(task)task->phase=DAG_HANDOFF_FAILED;
 if(w3_current){w3_current->failed=1;w3_current->b.hw.tainted=1;}
 return -1;
}
static int handoff_check(DagDualRpTask *task,unsigned phase){
 return !task||task!=handoff_owner||task->phase!=phase||!w3_current||w3_valid_lease(w3_current)||
     w3_current->failed||w3_current->b.npu_pending||w3_current->command.active||w3_current->command.error;
}
static void handoff_event(DagDualRpTask *task,const char *name){
 Hardware *hardware=&w3_current->b.hw;
 fprintf(hardware->log,"{\"event\":\"DUAL_RP_PHASE\",\"phase\":\"%s\",\"ns\":%" PRIu64
  ",\"generation\":%" PRIu64 ",\"sequence\":%u,\"dma_active\":%u,\"rp0_rx_address\":%u,\"rp0_rx_bytes\":%zu,\"rx_status_latest\":%u,\"rx_status_at_park\":%u,\"rx_status_before_restore\":%u,\"writer_snapshot_ns\":%" PRIu64
  ",\"rm_status\":%u,\"writer_status\":%u,\"input_words\":%u,\"expected_groups\":%u,\"writer_outstanding\":%u,\"soft352\":%u,\"fft_frame\":%u,\"image_first\":%u,\"image_only\":%u,\"arithmetic_overlap_proven\":false}\n",
  name,w3_ns(),task->generation,task->sequence,hardware->p.active,task->rp0_output.phys,task->rp0_output.bytes,
  task->rx_status_latest,task->rx_status_at_park,task->rx_status_before_restore,task->writer_snapshot_ns,
  task->writer[0],task->writer[1],task->writer[6],task->writer[8],task->writer[5],task->soft,task->is_fft,task->image_first,task->image_only);
 fflush(hardware->log);
 char detail[768];
 snprintf(detail,sizeof detail,"{\"phase\":\"%s\",\"generation\":%" PRIu64 ",\"ns\":%" PRIu64
  ",\"dma_active\":%u,\"rp0_rx_address\":%u,\"rp0_rx_bytes\":%zu,\"writer_status\":%u,\"writer_outstanding\":%u,\"input_words\":%u,\"expected_groups\":%u,\"soft352\":%u,\"compute_overlap_proven\":false}",
  name,task->generation,w3_ns(),hardware->p.active,task->rp0_output.phys,task->rp0_output.bytes,
  task->writer[1],task->writer[5],task->writer[6],task->writer[8],task->soft);
 dag_shared_record("RP_PHASE_HARDWARE",detail);
}
static int handoff_guard(unsigned value){
 Protocol *protocol=&w3_current->b.hw.p;
 return protocol->bus.write(protocol->bus.opaque,2,0,value)||protocol->bus.read(protocol->bus.opaque,2,0)!=value;
}
static int handoff_route(unsigned target){
 Protocol *protocol=&w3_current->b.hw.p;
 if(control(protocol,target,1,1,1,1,0,0)||control(protocol,target,0,1,1,1,0,0)||wait_gpio(protocol,0x70,target<<4))return -1;
 return protocol->bus.read(protocol->bus.opaque,1,8)&((1u<<15)|8u)?-1:0;
}
static int handoff_rx_preserved(DagDualRpTask *task){
 Protocol *protocol=&w3_current->b.hw.p;
 task->rx_status_latest=protocol->bus.read(protocol->bus.opaque,0,0x34);
 return !(protocol->active&2u)||protocol->bus.read(protocol->bus.opaque,0,0x48)!=task->rp0_output.phys||
   (protocol->bus.read(protocol->bus.opaque,0,0x30)&4u)||
   (task->rx_status_latest&(DMA_ERR|8u|1u));
}
static int handoff_writer_snapshot(DagDualRpTask *task){
 const unsigned offsets[]={0x80,0xc4,0xc8,0xcc,0xd0,0xd4,0xe0,0xe4,0xe8,0xec};
 for(unsigned index=0;index<10;index++)if(cfg(&w3_current->b.hw.p,offsets[index],0,0,task->writer+index))return -1;
 task->writer_snapshot_ns=w3_ns();
 return task->writer[2]||(task->writer[0]&4u)||(task->writer[1]&0x304u)?-1:0;
}
static int handoff_prepare(DagDualRpTask *task,const unsigned char *rp0,size_t bytes,const unsigned char *image,int fft_mode,int idle_sessions){
 W3Context *context=w3_current;
 if(!task||task->phase!=DAG_HANDOFF_EMPTY||(!rp0&&!task->image_only)||!image||!context||!enabled||handoff_owner||interrupted||
    context->failed||context->b.npu_pending||(!idle_sessions&&context->b.npu_core_initialized)||handoff_generation==UINT64_MAX||w3_valid_lease(context))return -1;
 Hardware *hardware=&context->b.hw;Protocol *protocol=&hardware->p;
 if(hardware->active||hardware->cache_device||!hardware->clean||!hardware->input_drained||dma_quiet(protocol))return -1;
 handoff_owner=task;task->generation=++handoff_generation;
 const unsigned pixels=640u*(task->soft?352u:320u);
 task->image_input=source;task->image_input.bytes=pixels*8u;
 task->image_output=dest;task->image_output.bytes=pixels*4u;
 task->image_inactive=unused_b;task->image_inactive.bytes=pixels*4u;
 const unsigned offsets[]={4,8,12,16,20,24,28,32,36,40,44,48,52,0xd8,0xdc};
 const uint32_t values[]={0x08,dest.phys,unused_b.phys,((task->soft?352u:320u)<<16)|IM_WIDTH,0,
    task->soft?(128u|(128u<<16)):0,task->soft?128u:0,
    task->soft?(1016u|(1016u<<16)):(563u|(563u<<16)),task->soft?1016u:(563u|(563u<<16)),
    0,0,0x104,pixels,dest.phys,unused_b.phys+pixels*4u};
 if(cfg_expect(protocol,0x8c,IM_ID)||cfg_expect(protocol,0xec,WR_ID)||cfg_expect(protocol,0xc8,0))return handoff_fail(task);
 for(unsigned index=0;index<15;index++)if(cfg_write(protocol,offsets[index],values[index])||cfg_expect(protocol,offsets[index],values[index]))return handoff_fail(task);
 if(buffer_upload(hardware,&task->image_input,image,0x51)||buffer_upload(hardware,&task->image_output,NULL,0x92)||
    buffer_upload(hardware,&task->image_inactive,NULL,0x6d))return handoff_fail(task);
 if(task->image_only)task->rp0_done=1;
 else if(fft_mode<0){
  if(bytes<36||dag_nms_handoff_prepare(task,rp0,bytes,32+4*((dag_le32(rp0+8)+31)/32)))return handoff_fail(task);
 }else{
  if(fft_mode>3||bytes!=((fft_mode&2)?16384u:8192u))return handoff_fail(task);
  if(dag_dual_rp_reserve_fft_buffers())return handoff_fail(task);
  task->is_fft=1;task->fft_mode=(unsigned)fft_mode;
  task->rp0_input=handoff_fft_input;task->rp0_input.bytes=bytes;
  task->rp0_output=handoff_fft_output;task->rp0_output.bytes=bytes;
  if(handoff_route(0)||(!task->image_first&&handoff_fft_mode!=fft_mode&&fft_init(protocol,(unsigned)fft_mode))||
     buffer_upload(hardware,&task->rp0_input,rp0,0x51)||buffer_upload(hardware,&task->rp0_output,NULL,0x92))return handoff_fail(task);
  handoff_fft_mode=fft_mode;
 }
 if(cfg(protocol,0xcc,0,0,&task->before_accepted)||cfg(protocol,0xd0,0,0,&task->before_done)||
    task->before_accepted!=task->before_done)return handoff_fail(task);
 const Buffer buffers[]={task->rp0_input,task->rp0_output,task->image_input,task->image_output,task->image_inactive};
 if(check_allocator(&hardware->arena,buffers+(task->image_only?2:0),task->image_only?3:5))return handoff_fail(task);
 task->phase=DAG_HANDOFF_PREPARED;handoff_event(task,"PREPARED_PRIVATE_RANGES");return 0;
}
int dag_dual_rp_prepare(DagDualRpTask *task,const unsigned char *rp0,size_t bytes,const unsigned char *image,int fft_mode){
 return handoff_prepare(task,rp0,bytes,image,fft_mode,0);
}
int dag_dual_rp_prepare_runtime(DagDualRpTask *task,const unsigned char *rp0,size_t bytes,const unsigned char *image){
 if(dag_shared_matches(0,"nms")||dag_shared_matches(1,"imagemake"))return -1;
 return handoff_prepare(task,rp0,bytes,image,-1,1);
}
int dag_dual_rp_prepare_runtime_image(DagDualRpTask *task,const unsigned char *rp0,size_t bytes,const unsigned char *image,int soft,int mode){
 if(!task||(soft!=0&&soft!=1)||mode< -1||mode>3||dag_shared_matches(0,mode<0?"nms":"fft")||
    dag_shared_matches(1,"imagemake"))return -1;
 if(mode>=0&&dag_shared_fft_current_mode()!=mode)return -1;
 task->soft=(unsigned)soft;task->image_first=mode>=0;
 return handoff_prepare(task,rp0,bytes,image,mode,1);
}
int dag_dual_rp_prepare_image_only(DagDualRpTask *task,const unsigned char *image,int soft){
 if(!task||(soft!=0&&soft!=1)||dag_shared_matches(1,"imagemake"))return -1;
 task->soft=(unsigned)soft;task->image_first=task->image_only=1;
 return handoff_prepare(task,NULL,0,image,-1,0);
}
int dag_dual_rp_image_first_start(DagDualRpTask *task){
 if(!task||!task->image_first||handoff_check(task,DAG_HANDOFF_PREPARED))return -1;
 Hardware *hardware=&w3_current->b.hw;
 const Buffer *ranges[]={&task->rp0_input,&task->rp0_output,&task->image_input,&task->image_output,&task->image_inactive};
 for(unsigned index=task->image_only?2:0;index<5;++index)if(cache_sync_buffer(hardware,ranges[index],0))return handoff_fail(task);
 hardware->cache_device=1;hardware->active=1;hardware->clean=hardware->input_drained=0;
 task->phase=task->image_only?DAG_HANDOFF_RP0_COMPLETE:DAG_HANDOFF_PARKED;
 return dag_dual_rp_image_start(task);
}
int dag_dual_rp_fft_after_image(DagDualRpTask *task){
 if(!task||!task->is_fft||!task->image_first||handoff_check(task,DAG_HANDOFF_IMAGE_DELIVERED))return -1;
 Protocol *protocol=&w3_current->b.hw.p;
 if(protocol->active||handoff_route(0)||handoff_guard(3)||dma_prepare(protocol,1)||dma_prepare(protocol,0))return handoff_fail(task);
 task->route0_ns=w3_ns();task->rp0_submit_ns=w3_ns();
 if(dma_submit(protocol,1,task->rp0_output.phys,task->rp0_output.bytes)||
    dma_submit(protocol,0,task->rp0_input.phys,task->rp0_input.bytes)||
    dma_wait(protocol,0,task->rp0_input.bytes))return handoff_fail(task);
 task->rp0_input_done_ns=w3_ns();handoff_event(task,"FFT_MM2S_THIS_FRAME_COMPLETE");
 if(dma_wait(protocol,1,task->rp0_output.bytes))return handoff_fail(task);
 task->rp0_complete_ns=w3_ns();task->rp0_done=1;task->phase=DAG_HANDOFF_RP0_COMPLETE;
 handoff_event(task,"FFT_COMPLETE_FRAME_AFTER_RP1_INPUT_WRITER_RETAINED");return 0;
}
int dag_dual_rp_pack_half(const unsigned char *rgb,size_t bytes,unsigned char *wide,size_t capacity){
 if(!rgb||!wide||bytes!=IM_PIXELS*3||capacity!=IM_INPUT_BYTES)return -1;
 for(size_t pixel=0;pixel<IM_PIXELS;++pixel)for(unsigned channel=0;channel<4;++channel){
  wide[pixel*8+channel*2]=channel<3?im_lut(rgb[pixel*3+channel]):0;
  wide[pixel*8+channel*2+1]=0;
 }
 return 0;
}
int dag_dual_rp_start(DagDualRpTask *task){
 if(handoff_check(task,DAG_HANDOFF_PREPARED))return -1;
 Hardware *hardware=&w3_current->b.hw;Protocol *protocol=&hardware->p;
 const Buffer *ranges[]={&task->rp0_input,&task->rp0_output,&task->image_input,&task->image_output,&task->image_inactive};
 for(unsigned index=0;index<5;index++)if(cache_sync_buffer(hardware,ranges[index],0))return handoff_fail(task);
 hardware->cache_device=1;
 if(dma_prepare(protocol,1)||dma_prepare(protocol,0)||handoff_guard(3))return handoff_fail(task);
 hardware->active=1;hardware->input_drained=hardware->clean=0;
 task->rp0_submit_ns=w3_ns();
 if(dma_submit(protocol,1,task->rp0_output.phys,task->rp0_output.bytes)||
    dma_submit(protocol,0,task->rp0_input.phys,task->rp0_input.bytes))return handoff_fail(task);
 task->phase=DAG_HANDOFF_RP0_INPUT;handoff_event(task,"RP0_INPUT_SUBMITTED_SAME_RX");return 0;
}
int dag_dual_rp_wait_input(DagDualRpTask *task){
 if(handoff_check(task,DAG_HANDOFF_RP0_INPUT))return -1;
 if(dma_wait(&w3_current->b.hw.p,0,task->rp0_input.bytes))return handoff_fail(task);
 task->rp0_input_done_ns=w3_ns();task->phase=DAG_HANDOFF_RP0_LOADED;handoff_event(task,"RP0_MM2S_GENERATION_COMPLETE");return 0;
}
int dag_dual_rp_park(DagDualRpTask *task){
 if(handoff_check(task,DAG_HANDOFF_RP0_LOADED))return -1;
 if(handoff_guard(2)||handoff_rx_preserved(task))return handoff_fail(task);
 task->rx_status_at_park=task->rx_status_latest;
 task->parked=1;task->guard2_ns=w3_ns();task->phase=DAG_HANDOFF_PARKED;
 handoff_event(task,"GUARD2_LIVE_PARKED_NOT_COMPUTE_PROOF");return 0;
}
int dag_dual_rp_image_start(DagDualRpTask *task){
 if(!task||handoff_check(task,task->rp0_done?DAG_HANDOFF_RP0_COMPLETE:DAG_HANDOFF_PARKED))return -1;
 Protocol *protocol=&w3_current->b.hw.p;
 if((task->parked&&handoff_rx_preserved(task))||handoff_route(1))return handoff_fail(task);
 task->route1_ns=w3_ns();handoff_event(task,"ROUTE1_ACK_PRESERVE_RP1_111");
 if(cfg_write(protocol,0,1))return handoff_fail(task);
 uint32_t status;
 if(cfg(protocol,0xc4,0,0,&status)||!(status&0x10)||dma_prepare(protocol,0))return handoff_fail(task);
 task->image_submit_ns=w3_ns();
 if(dma_submit(protocol,0,task->image_input.phys,task->image_input.bytes))return handoff_fail(task);
 task->phase=DAG_HANDOFF_IMAGE_INPUT;handoff_event(task,"IMAGEMake_MM2S_ONLY_SUBMITTED");return 0;
}
int dag_dual_rp_image_input_done(DagDualRpTask *task){
 if(handoff_check(task,DAG_HANDOFF_IMAGE_INPUT))return -1;
 Protocol *protocol=&w3_current->b.hw.p;
 if(dma_wait(protocol,0,task->image_input.bytes))return handoff_fail(task);
 task->image_input_done_ns=w3_ns();handoff_event(task,"IMAGEMake_MM2S_GENERATION_COMPLETE");
 const uint64_t deadline=now_ms()+protocol->timeout;
 do{
  if(handoff_writer_snapshot(task))return handoff_fail(task);
  if((task->writer[0]&0x30u)==0x20u&&(task->writer[1]&0x20u)&&
     task->writer[6]==task->image_input.bytes/4&&task->writer[8]==task->image_output.bytes/4)break;
  if(interrupted||now_ms()>=deadline)return handoff_fail(task);
  pause_us(100);
 }while(1);
 task->image_delivered_ns=w3_ns();task->phase=DAG_HANDOFF_IMAGE_DELIVERED;
 memcpy(task->writer_at_delivery,task->writer,sizeof task->writer);
 handoff_event(task,"IMAGEMake_RP1_INPUT_RECEIVED_WORDS_VERIFIED");return 0;
}
int dag_dual_rp_rp0_finish(DagDualRpTask *task){
 if(!task||handoff_check(task,task->parked?DAG_HANDOFF_IMAGE_DELIVERED:DAG_HANDOFF_RP0_LOADED))return -1;
 Protocol *protocol=&w3_current->b.hw.p;
 if(task->parked){
  if(handoff_rx_preserved(task)||handoff_route(0))return handoff_fail(task);
  task->rx_status_before_restore=task->rx_status_latest;
  task->route0_ns=w3_ns();handoff_event(task,"ROUTE0_ACK_RP0_STILL_GUARD2");
  if(handoff_guard(3))return handoff_fail(task);
  task->guard3_ns=w3_ns();handoff_event(task,"GUARD3_RESUME_SAME_RX_NO_REARM");
 }
 if(dma_wait(protocol,1,task->rp0_output.bytes)||(!task->is_fft&&wait_gpio(protocol,1,0)))return handoff_fail(task);
 task->rp0_done=1;task->rp0_complete_ns=w3_ns();task->phase=DAG_HANDOFF_RP0_COMPLETE;
 handoff_event(task,"RP0_SAME_RESULT_DMA_COMPLETE");return 0;
}
int dag_dual_rp_finish(DagDualRpTask *task,unsigned char *rp0,unsigned char *image){
 if(!task||!rp0||!image||(task->phase!=DAG_HANDOFF_RP0_COMPLETE&&task->phase!=DAG_HANDOFF_IMAGE_DELIVERED)||
    handoff_check(task,task->phase)||!task->rp0_done||!task->image_delivered_ns)return -1;
 Hardware *hardware=&w3_current->b.hw;Protocol *protocol=&hardware->p;
 const uint64_t deadline=now_ms()+protocol->timeout;
 do{
  if(handoff_writer_snapshot(task))return handoff_fail(task);
  if(task->soft?writer_complete(task->writer[0],task->writer[1],task->writer[2],task->writer[3]-task->before_accepted,
     task->writer[4]-task->before_done,task->writer[5],task->writer[6],task->writer[7],task->writer[8],14080):
     im_writer_complete(task->writer,task->before_accepted,task->before_done))break;
  if(interrupted||now_ms()>=deadline)return handoff_fail(task);
  pause_us(100);
 }while(1);
 task->image_done=1;task->writer_complete_ns=w3_ns();handoff_event(task,"WRITER_FRAME_LAST_B_AND_COUNTS_COMPLETE");
 uint32_t previous[10];memcpy(previous,task->writer,sizeof previous);
 if(handoff_writer_snapshot(task)||memcmp(previous,task->writer,sizeof previous))return handoff_fail(task);
 if(gate(hardware,1,0,0,0)||dma_quiet(protocol))return handoff_fail(task);
 const Buffer *ranges[]={&task->rp0_input,&task->rp0_output,&task->image_input,&task->image_output,&task->image_inactive};
 for(unsigned index=task->image_only?2:0;index<5;index++)if(cache_sync_buffer(hardware,ranges[index],1))return handoff_fail(task);
 hardware->cache_device=0;hardware->active=0;hardware->input_drained=hardware->clean=1;
 for(unsigned index=task->image_only?2:0;index<5;index++)if(buffer_canaries(hardware,ranges[index],index==4))return handoff_fail(task);
 if((!task->image_only&&buffer_download(hardware,&task->rp0_output,rp0,0))||buffer_download(hardware,&task->image_output,image,0)||
    (!task->image_only&&!task->is_fft&&dag_nms_header(rp0,task->rp0_output.bytes,task->boxes,task->sequence)))return handoff_fail(task);
 task->complete_ns=w3_ns();task->phase=DAG_HANDOFF_COMPLETE;handoff_event(task,"BOTH_RESULTS_CPU_VISIBLE_RELEASE");
 handoff_owner=NULL;return 0;
}
