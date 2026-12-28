/* Preserve the functional trace. The performance target can stop per-frame
 * trace file writes while retaining spans' completion/error checks. */
#define w3_trace_flush dag_functional_trace_flush
#include "../hw/trace.c"
#undef w3_trace_flush
extern int dag_trace_light;
int w3_trace_flush(W3Context *c){
 if(!dag_trace_light)return dag_functional_trace_flush(c);
 for(unsigned i=0;i<c->span_count;i++)if(!c->spans[i].end||c->spans[i].rc)return -1;
 c->span_count=0;return 0;
}
