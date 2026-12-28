/* A separate transport object for the new DAG. The accepted baseline object
 * and all its source files remain unchanged. Memory ownership, volatile word
 * access, barriers and canaries follow the original RPTest implementation. */
#define buffer_upload dag_original_upload
#define buffer_canaries dag_original_canaries
#define buffer_download dag_original_download
#include "../imagemake/linux.c"
#undef buffer_upload
#undef buffer_canaries
#undef buffer_download
#include "io.h"
extern int dag_trace_light;
extern uint64_t w3_ns(void);

int buffer_upload(Hardware *h,const Buffer *b,const unsigned char *data,int fill){
 if(h->cache_device||buffer_range(h,b))return errorf("DAG buffer upload ownership/range");
 write_words(h,b->off-64,NULL,64,0xa55ac33c);
 if(!dag_trace_light)write_words(h,b->off,NULL,b->rounded,(uint32_t)fill*0x01010101u);
 if(data){
  write_words(h,b->off,data,b->bytes,0);
  if(!dag_trace_light){
   uint64_t begin=w3_ns();
   const volatile uint32_t *verify=(const volatile uint32_t*)((unsigned char*)h->dma_mem+b->off);
   for(size_t i=0;i<b->bytes/4;i++){uint32_t expected;memcpy(&expected,data+4*i,4);if(verify[i]!=expected)return errorf("DAG source CPU readback");}
   dag_source_verify_ns+=w3_ns()-begin;
  }
 }
 write_words(h,b->off+b->rounded,NULL,64,0xa55ac33c);
 return 0;
}
int buffer_canaries(Hardware *h,const Buffer *b,int entire){
 if(h->cache_device||buffer_range(h,b))return errorf("DAG buffer read ownership/range");
 unsigned char guard[64];
 for(unsigned side=0;side<2;side++){
  read_words(h,side?b->off+b->rounded:b->off-64,guard,64);
  for(unsigned i=0;i<64;i+=4){uint32_t v;memcpy(&v,guard+i,4);if(v!=0xa55ac33c){h->tainted=1;return errorf("DAG canary modified");}}
 }
 if(entire&&!dag_trace_light){
  uint64_t begin=w3_ns();
  const volatile uint32_t *p=(const volatile uint32_t*)((unsigned char*)h->dma_mem+b->off);
  for(size_t i=0;i<b->rounded/4;i++)if(p[i]!=0x6d6d6d6d){h->tainted=1;return errorf("DAG inactive B payload modified");}
  dag_b_payload_verify_ns+=w3_ns()-begin;
 }
 return 0;
}
int buffer_download(Hardware *h,const Buffer *b,unsigned char *data,int entire){
 if(buffer_canaries(h,b,entire))return -1;read_words(h,b->off,data,b->bytes);return 0;
}
