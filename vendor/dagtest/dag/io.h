#pragma once
#include <stdint.h>
#include <stddef.h>
typedef struct {
 uint64_t cache_cpu_ns,cache_device_ns,mm2s_host_ns,s2mm_host_ns,cdma_up_ns,cdma_down_ns;
 uint64_t source_verify_ns,b_payload_verify_ns;
} DagIoTotals;
extern uint64_t dag_source_verify_ns,dag_b_payload_verify_ns;
#ifdef __cplusplus
extern "C" {
#endif
void dag_io_totals(DagIoTotals *);
#ifdef __cplusplus
}
#endif
