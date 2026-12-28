#include "w3.h"
#include "io.h"
static DagIoTotals totals;
uint64_t dag_source_verify_ns,dag_b_payload_verify_ns;
int __real_cache_sync(Hardware *,int);
int __real_dma_submit(Protocol *,int,uint32_t,size_t);
int __real_dma_wait(Protocol *,int,size_t);
int __wrap_cache_sync(Hardware *h,int cpu){
 uint64_t t=w3_ns();int rc=__real_cache_sync(h,cpu);
 if(cpu)totals.cache_cpu_ns+=w3_ns()-t;else totals.cache_device_ns+=w3_ns()-t;
 return rc;
}
int __wrap_dma_submit(Protocol *p,int rx,uint32_t phys,size_t bytes){
 uint64_t t=w3_ns();int rc=__real_dma_submit(p,rx,phys,bytes);
 if(rx)totals.s2mm_host_ns+=w3_ns()-t;else totals.mm2s_host_ns+=w3_ns()-t;return rc;
}
int __wrap_dma_wait(Protocol *p,int rx,size_t bytes){
 uint64_t t=w3_ns();int rc=__real_dma_wait(p,rx,bytes);
 if(rx)totals.s2mm_host_ns+=w3_ns()-t;else totals.mm2s_host_ns+=w3_ns()-t;return rc;
}
void dag_io_totals(DagIoTotals *out){
 *out=totals;
 out->source_verify_ns=dag_source_verify_ns;out->b_payload_verify_ns=dag_b_payload_verify_ns;
 if(w3_current){out->cdma_up_ns=w3_current->upload_ns;out->cdma_down_ns=w3_current->readback_ns;}
}
