/* Preserve the functional trace. The performance target can stop per-frame
 * trace file writes while retaining spans' completion/error checks. */
#define w3_trace_flush dag_functional_trace_flush
#include "../hw/trace.c"
#undef w3_trace_flush
extern int dag_trace_light;
extern void dag_shared_operation(const char *,const char *,uint64_t,uint64_t,int) __attribute__((weak));
int w3_trace_flush(W3Context *c){
 uint64_t begin=w3_ns();int rc=0;
 if(!dag_trace_light)rc=dag_functional_trace_flush(c);
 else{for(unsigned i=0;i<c->span_count;i++)if(!c->spans[i].end||c->spans[i].rc){rc=-1;break;}
  if(!rc)c->span_count=0;}
 if(dag_shared_operation)dag_shared_operation("W3_TRACE_FLUSH",dag_trace_light?"light validation only":"functional archive",begin,w3_ns(),rc);
 return rc;
}
