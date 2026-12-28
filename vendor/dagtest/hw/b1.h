#ifndef RPTEST_B1_H
#define RPTEST_B1_H
#include "v2.h"
#include "bridge.h"
#define EO_STAGE_BYTES (1u<<20)
#define B1_GP0 UINT32_C(0x40000000)
#define B1_GP1 UINT32_C(0x80000000)
#define B1_CDMA_RUNNING 0x55u
#define B1_CDMA_ERROR 0x44aau
#define B1_CDMA_EMPTY 0x2200u
#define B1_PL_LIMIT UINT64_C(0x80000000)
typedef struct {
    char root[PATH_MAX],output[PATH_MAX],platform[PATH_MAX],firmware[PATH_MAX];
    char input[PATH_MAX],head_reference[PATH_MAX],clock_evidence[PATH_MAX];
    char command[32];
    unsigned timeout,watchdog_ms;
    int execute,fresh,clock_trial;
}
B1Options;
typedef struct {
    uint64_t base,size,next;
    int exclusive;
    char boot[PATH_MAX],boot_sha[65],dtb_sha[65],clock_evidence[PATH_MAX];
}
B1Platform;
typedef struct {
    Hardware hw;
    void *gp[2];
    B1Platform platform;
    B1Options opt;
    Buffer stage_src,stage_dst;
    unsigned cdma_jobs;
    int npu_pending;
    unsigned runtime_reset_phase;
    int npu_core_initialized;
    uint64_t layer_poll_reads,layer_poll_last_ms;
    uint32_t layer_poll_last_value;
    struct {uint64_t begin,valid,capacity;} pl_allocations[64];
    unsigned pl_allocation_count;
    /* Optional G1/G2 authority hook for newly admitted CDMA probes only. */
    int (*cdma_authority)(void *,int);
    void *cdma_authority_ctx;
}
B1;
int b1_cdma_range(uint64_t,uint64_t,size_t,uint64_t,uint64_t,uint32_t *,uint32_t *);
int b1_cdma_status(uint32_t);
int b1_cdma_probe_health(B1 *,int);
int b1_pl_verified_roundtrip(B1 *,uint64_t,const unsigned char *,unsigned char *,size_t);
int b1_pl_read(void *,uint64_t,void *,size_t);
int b1_pl_write(void *,uint64_t,const void *,size_t);
int b1_pl_alloc(void *,size_t,uint64_t *);
int b1_pl_owned(const B1 *,uint64_t,size_t);
int b1_runtime_read(void *,uint64_t,uint32_t *);
int b1_runtime_write(void *,uint64_t,uint32_t);
#endif
