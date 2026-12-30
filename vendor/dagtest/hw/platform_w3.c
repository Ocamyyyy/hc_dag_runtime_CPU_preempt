#include "b1.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <glob.h>
#include <inttypes.h>
static void barrier(void){
#if defined(__aarch64__)
    __asm__ volatile("dsb sy":::"memory");
#else
    __sync_synchronize();
#endif
}
static uint32_t rd(B1 *b,unsigned win,unsigned off){
    if(win>1||off%4||off>=0x100000||!b->gp[win]){
        errorf("B1 MMIO out of range");
        return UINT32_MAX;
    }
    barrier();
    uint32_t v=*(volatile uint32_t *)((unsigned char *)b->gp[win]+off);
    barrier();
    fprintf(b->hw.log,"{\"event\":\"b1_mmio_read\",\"physical\":%" PRIu64 ",\"value\":%u}\n",(uint64_t)(win?B1_GP1:B1_GP0)+off,v);
    return v;
}
extern uint64_t w3_ns(void);
// Clock the actual RUN store and first observed completion, before logging.
uint64_t eo_submit_ns,eo_submit_end_ns,eo_layer_ns;
uint64_t eo_first_layer_read_begin_ns,eo_first_layer_read_end_ns;
unsigned eo_first_layer_value;
extern unsigned eo_expected_layers;
extern void dag_shared_npu_observation(const char *,uint64_t,uint64_t,uint64_t,unsigned,unsigned) __attribute__((weak));
static int wr(B1 *b,unsigned win,unsigned off,uint32_t v){
    if(win>1||off%4||off>=0x100000||!b->gp[win])return errorf("B1 MMIO write range");
    barrier();
    if(!win&&off==0x40010&&v){
        eo_layer_ns=eo_submit_end_ns=eo_first_layer_read_begin_ns=eo_first_layer_read_end_ns=0;
        eo_first_layer_value=0;eo_submit_ns=w3_ns();
    }
    *(volatile uint32_t *)((unsigned char *)b->gp[win]+off)=v;
    barrier();
    if(!win&&off==0x40010&&v)eo_submit_end_ns=w3_ns();
    if(!win&&off==0x40010&&v&&dag_shared_npu_observation)dag_shared_npu_observation("NPU_RUN_STORE",eo_submit_ns,eo_submit_end_ns,eo_submit_ns,0,eo_expected_layers);
    if(!win&&off==0x40010&&v)fprintf(b->hw.log,"{\"event\":\"NPU_RUN_STORE\",\"begin_ns\":%" PRIu64 ",\"end_ns\":%" PRIu64 ",\"scope\":\"PS_VOLATILE_STORE_AND_BARRIER_NOT_RUN_ACCEPTED\"}\n",eo_submit_ns,eo_submit_end_ns);
    fprintf(b->hw.log,"{\"event\":\"b1_mmio_write\",\"physical\":%" PRIu64 ",\"value\":%u}\n",(uint64_t)(win?B1_GP1:B1_GP0)+off,v);
    return 0;
}
int b1_cdma_probe_health(B1 *b,int in_flight){
    if(!b)return errorf("CDMA probe context missing");
    if(!b->cdma_authority||b->cdma_authority(b->cdma_authority_ctx,in_flight)){
        b->hw.clean=0;return errorf("CDMA admission lease/session/deadline rejected");
    }
    uint32_t a=rd(b,1,0x80),m=rd(b,1,0x41080),s=rd(b,1,0x84);
    if(!(a&1)||!(m&1)||((a^m)&1)){b->hw.clean=0;return errorf("MIG calibration lost or mirror mismatch; no further CDMA command");}
    if(s&B1_CDMA_ERROR||(!in_flight&&b1_cdma_status(s)!=1)){b->hw.clean=0;return errorf("CDMA controller/FIFO unavailable");}
    if(rd(b,1,0x41084)&15||rd(b,0,0x20)||rd(b,0,0x50)&1||rd(b,1,0x808)&1){b->hw.clean=0;return errorf("unrelated PLDDR engine/event activity; stop probe");}
    // These status checks supplement admitted maintenance/ownership evidence;
    // they do not independently prove RA/DTC/global Native MIG drain.
    return 0;
}
extern int w3_transport(B1 *,int,uint64_t,size_t);
static int transfer(B1 *b,int upload,uint64_t pl,size_t n){return w3_transport(b,upload,pl,n);}
static Buffer slice(Buffer a,size_t n){
    a.bytes=n;
    a.rounded=(n+63)&~(size_t)63;
    return a;
}
static int roundtrip(B1 *b,uint64_t pl,const unsigned char *src,unsigned char *out,size_t n,const char *label,int upload){
    Buffer s=slice(b->stage_src,n),d=slice(b->stage_dst,n);
    if(b->hw.cache_device&&cache_sync(&b->hw,1))return -1;
    if(buffer_upload(&b->hw,&s,src,0x55)||buffer_upload(&b->hw,&d,NULL,0x96)||cache_sync(&b->hw,0))return -1;
    if((upload&&transfer(b,1,pl,n))||transfer(b,0,pl,n)||cache_sync(&b->hw,1))return -1;
    if(buffer_canaries(&b->hw,&s,0)||buffer_download(&b->hw,&d,out,0))return -1;
    if(upload&&compare_bytes(out,src,n,0,b->hw.log))return errorf("PSDDR-to-PLDDR readback differs: %s",label);
    b->hw.clean=1;
    char sh[65];
    sha256_bytes(out,n,sh);
    fprintf(b->hw.log,"{\"event\":\"%s\",\"label\":",upload?"PLDDR_READBACK_BIT_EXACT":"PLDDR_READ_COMPLETE");
    json_quote(b->hw.log,label);
    fprintf(b->hw.log,",\"bytes\":%zu,\"pl_addr\":%" PRIu64 ",\"sha256\":\"%s\"}\n",n,pl,sh);
    return 0;
}
int b1_pl_verified_roundtrip(B1 *b,uint64_t pl,const unsigned char *src,unsigned char *out,size_t n){
    if(!b||!b->cdma_authority||!src||!out)return errorf("verified probe requires admitted live authority");
    return roundtrip(b,pl,src,out,n,"admitted-probe",1);
}
int b1_pl_alloc(void *ctx,size_t n,uint64_t *addr){
    B1 *b=ctx;
    uint64_t need=((uint64_t)n+63)&~UINT64_C(63);
    if(!n||need<n||!b->platform.exclusive||b->platform.next<b->platform.base||b->platform.next-b->platform.base>b->platform.size||need>b->platform.size-(b->platform.next-b->platform.base))return errorf("owned PLDDR extent exhausted/unverified");
    if(!addr||b->pl_allocation_count>=64)return errorf("PLDDR allocation ledger full/invalid");
    *addr=b->platform.next;
    b->pl_allocations[b->pl_allocation_count].begin=*addr;
    b->pl_allocations[b->pl_allocation_count].valid=n;
    b->pl_allocations[b->pl_allocation_count].capacity=need;
    b->pl_allocation_count++;
    b->platform.next+=need;
    fprintf(b->hw.log,"{\"event\":\"PLDDR_ALLOC\",\"address\":%" PRIu64 ",\"valid_bytes\":%zu,\"capacity\":%" PRIu64 "}\n",*addr,n,need);
    return 0;
}
int b1_pl_owned(const B1 *b,uint64_t pl,size_t n){
    if(!b||!n||pl>=B1_PL_LIMIT||n>B1_PL_LIMIT-pl)return errorf("PLDDR transfer range invalid");
    for(unsigned i=0;i<b->pl_allocation_count;i++){
        uint64_t start=b->pl_allocations[i].begin,cap=b->pl_allocations[i].capacity;
        if(pl>=start&&pl-start<=cap&&n<=cap-(pl-start))return 0;
    }
    return errorf("PLDDR access is not inside a held allocation");
}
int b1_pl_read(void *ctx,uint64_t pl,void *data,size_t n){
    if(!data||b1_pl_owned(ctx,pl,n))return -1;
    B1 *b=ctx;
    unsigned char *p=data;
    size_t left=n;
    uint64_t base=pl&~UINT64_C(63);
    size_t offset=(size_t)(pl-base);
    while(left){
        size_t chunk=left+offset;
        if(chunk>EO_STAGE_BYTES)chunk=EO_STAGE_BYTES;
        chunk=(chunk+63)&~(size_t)63;
        unsigned char *tmp=malloc(chunk);
        if(!tmp)return errorf("PL read staging allocation");
        int rc=roundtrip(b,base,NULL,tmp,chunk,"runtime-read",0);
        if(rc){
            free(tmp);
            return rc;
        }
        size_t take=chunk-offset;
        if(take>left)take=left;
        memcpy(p,tmp+offset,take);
        free(tmp);
        p+=take;
        left-=take;
        base+=chunk;
        offset=0;
    }
    return 0;
}
int b1_pl_write(void *ctx,uint64_t pl,const void *data,size_t n){
    if(!data||b1_pl_owned(ctx,pl,n))return -1;
    B1 *b=ctx;
    const unsigned char *p=data;
    size_t left=n;
    uint64_t base=pl&~UINT64_C(63);
    size_t off=(size_t)(pl-base);
    while(left){
        size_t take=left;
        if(take>EO_STAGE_BYTES-off)take=EO_STAGE_BYTES-off;
        size_t chunk=(take+off+63)&~(size_t)63;
        unsigned char *tmp=malloc(chunk),*out=malloc(chunk);
        if(!tmp||!out){
            free(tmp);
            free(out);
            return errorf("PL write staging allocation");
        }
        int rc=0;
        if(off||take+off<chunk)rc=roundtrip(b,base,NULL,tmp,chunk,"runtime-preserve-edge",0);
        else memset(tmp,0,chunk);
        if(!rc){
            memcpy(tmp+off,p,take);
            rc=roundtrip(b,base,tmp,out,chunk,"runtime-upload",1);
        }
        free(tmp);
        free(out);
        if(rc)return -1;
        p+=take;
        left-=take;
        base+=chunk;
        off=0;
    }
    return 0;
}
/* Only Runtime-documented relative register namespaces are translated. RFU access
 * fails before MMIO, rather than fabricating a response or waiting forever. */
static int runtime_addr(uint64_t a,unsigned *win,unsigned *off,int writing){
    if(a%4)return errorf("unaligned Runtime register");
    if(a<0x100000){
        *win=0;
        *off=(unsigned)a;
        /* B1-MIGB-r3: RA word0 broadcast write, verified in the formal
         * dtype audit (GP0 ASP19=0/ASP18=1, RA broadcast bit15).
         * Do not turn the full RA window or broadcast reads into a whitelist. */
        if(a==0x60000&&writing)return 0;
        if(a>=0x40000&&a<0x50000){
            if(writing&&(a==0x40008||a==0x4000c||a==0x40010))return 0;
            return errorf("unverified RA register/reset access rejected at %llx",(unsigned long long)a);
        }
        if(a<0xe0){
            if(writing&&(a==0x28||a==0x34||a==0x48||a==0x4c||a==0x50))return errorf("Runtime attempted unsupported reset/clock/debug side effect at %llx",(unsigned long long)a);
            return 0;
        }
        if(a==0x20004&&!writing)return 0;
        return errorf("Runtime AI clock programming/unverified GP0 access blocked at %llx",(unsigned long long)a);
    }
    if(a>=UINT64_C(0x100002000)&&a<UINT64_C(0x100002220)){
        *win=1;
        *off=(unsigned)(a-UINT64_C(0x100000000));
        return 0;
    }
    return errorf("Runtime requests B1-disabled/unverified service %llx (static ImageMake/NMS or other RFU)",(unsigned long long)a);
}
int b1_runtime_read(void *ctx,uint64_t a,uint32_t *v){
    B1 *b=ctx;
    unsigned win=0,off=0;
    if(runtime_addr(a,&win,&off,0))return -1;
    if(win==0&&off==0xc&&b->npu_pending){
        const uint64_t reading=w3_ns();
        barrier();*v=*(volatile const uint32_t *)((unsigned char *)b->gp[0]+off);barrier();
        const uint64_t observed=w3_ns();
        if(!eo_first_layer_read_begin_ns){eo_first_layer_read_begin_ns=reading;eo_first_layer_read_end_ns=observed;eo_first_layer_value=*v&65535u;}
        extern unsigned eo_expected_layers;
        if(!eo_layer_ns&&(*v&65535u)==eo_expected_layers)eo_layer_ns=w3_ns();
        uint64_t ms=now_ms();b->layer_poll_reads++;
        if(b->layer_poll_reads==1||*v!=b->layer_poll_last_value||ms-b->layer_poll_last_ms>=100){
            if(dag_shared_npu_observation)dag_shared_npu_observation("NPU_LAYER_PROGRESS",reading,observed,eo_submit_ns,*v&65535u,eo_expected_layers);
            fprintf(b->hw.log,"{\"event\":\"NPU_LAYER_PROGRESS\",\"read_begin_ns\":%" PRIu64 ",\"read_end_ns\":%" PRIu64 ",\"run_begin_ns\":%" PRIu64 ",\"monotonic_ms\":%llu,\"reads\":%llu,\"layers\":%u}\n",reading,observed,eo_submit_ns,(unsigned long long)ms,(unsigned long long)b->layer_poll_reads,*v);
            b->layer_poll_last_ms=ms;b->layer_poll_last_value=*v;
        }
        return 0;
    }
    *v=rd(b,win,off);
    return 0;
}
int b1_runtime_write(void *ctx,uint64_t a,uint32_t v){
    B1 *b=ctx;
    unsigned win=0,off=0;
    fprintf(b->hw.log,"{\"event\":\"RUNTIME_REG_WRITE_REQUEST\",\"relative\":%llu,\"value\":%u}\n",(unsigned long long)a,v);
    if(b->runtime_reset_phase){
        /* Exact observed BuyiDeviceNode::reset(0) sequence, no guessed core
         * register programming. Only the fresh full-BOOT runner can arm it. */
        static const uint64_t addresses[]={0x34,0x401dc,UINT64_C(0x100002018),0x34,0x401dc,UINT64_C(0x100002018),4,4};
        static const uint32_t values[]={1,1,1,0,0,0,1,0};
        unsigned i=b->runtime_reset_phase-1;
        if(i>=8||b->npu_pending||!b->opt.fresh||b->hw.resumed||a!=addresses[i]||v!=values[i])return errorf("cold Runtime reset sequence/admission rejected at phase%u",b->runtime_reset_phase);
        win=a>=UINT64_C(0x100000000);off=(unsigned)(win?a-UINT64_C(0x100000000):a);
        if(wr(b,win,off,v))return -1;
        if(++b->runtime_reset_phase==9){b->runtime_reset_phase=0;b->npu_core_initialized=1;event(&b->hw.p,"NPU_COLD_RESET_SEQUENCE_SUBMITTED","original reset(0); eight exact writes; not core liveness/numeric proof",8);}
        return 0;
    }
    if(runtime_addr(a,&win,&off,1))return -1;
    if(win==1&&off==0x2018)return errorf("MMU reset outside admitted cold Runtime sequence rejected");
    if(win==0&&off==0x2c){
        /* Fixed model rows=4/cols=4: setEnabledMPE(4,4) writes0. This CSR
         * controls row/col disables and bit8 clock-disable, not PLL frequency.
         * Permit only the already-all-enabled zero state before submission. */
        if(v||b->npu_pending)return errorf("MPE profile change/pending NPU refused: requested=%08x",v);
        uint32_t before=rd(b,0,0x2c);
        if(before)return errorf("MPE/clock state is not the known enabled baseline: %08x",before);
        if(wr(b,0,0x2c,0)||rd(b,0,0x2c))return errorf("MPE zero configuration readback mismatch");
        event(&b->hw.p,"RUNTIME_MPE_CONFIG_ACCEPTED","4x4; before=requested=after=0; clock-disable bit unchanged",0);
        return 0;
    }
    if(win==0&&off==0x60000){
        if(v||b->npu_pending)return errorf("fixed8 dtype/pending NPU rejected: requested=%08x",v);
        /* Broadcast READ is not a supported readback contract. A completed
         * store is configuration submission only, not dtype/numeric proof. */
        if(wr(b,0,0x60000,0))return -1;
        event(&b->hw.p,"RUNTIME_DTYPE8_WRITE_SUBMITTED","CPU 0x40060000; RA word0 broadcast; no internal dtype acknowledgement inferred",0);
        return 0;
    }
    if(win==0&&off==0xd8&&(v&1))return errorf("Runtime IRQ mode1 rejected: PS IRQ is not connected");
    if(win==0&&off==4&&b->npu_pending)return errorf("state clear forbidden while NPU pending");
    int rc=wr(b,win,off,v);
    if(!rc&&win==0&&off==0x40010&&v){
        b->npu_pending=1;
        b->hw.clean=0;
    }
    return rc;
}
void b1_trace(void *ctx,const char *what,const char *detail){
    B1 *b=ctx;
    if(!strcmp(what,"NPU_OUTPUTS_READY"))b->npu_pending=0;
    fprintf(b->hw.log,"{\"event\":");
    json_quote(b->hw.log,what);
    fputs(",\"detail\":",b->hw.log);
    json_quote(b->hw.log,detail);
    fputs("}\n",b->hw.log);
}
int b1_cdma_range(uint64_t ps,uint64_t pl,size_t n,uint64_t base,uint64_t size,uint32_t *pslast,uint32_t *pllast){
    if(!n||n%64||ps%64||pl%64||base%64||!size||base>=B1_PL_LIMIT||size>B1_PL_LIMIT-base||ps>=HP_LIMIT||n>HP_LIMIT-ps||pl<base||pl-base>size||n>size-(pl-base))return errorf("CDMA invalid PS/PL owned range or 64-byte alignment");
    *pslast=(uint32_t)(ps+n-64);
    *pllast=(uint32_t)(pl+n-64);
    return 0;
}
int b1_cdma_status(uint32_t v){
    if(v&B1_CDMA_ERROR)return -1;
    return !(v&B1_CDMA_RUNNING)&&(v&B1_CDMA_EMPTY)==B1_CDMA_EMPTY?1:0;
}
