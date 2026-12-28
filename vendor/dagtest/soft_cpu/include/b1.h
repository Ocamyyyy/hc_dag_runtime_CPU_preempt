#ifndef RPTEST_B1_H
#define RPTEST_B1_H
#include "v2.h"
#include "bridge.h"
#ifndef B1_VERSION
#define B1_VERSION "1.0.0-dev3"
#endif
#ifndef B1_RELEASE
#define B1_RELEASE "20261210T120347Z_dualrp_npu_b1"
#endif
#ifndef B1_ASSET_MANIFEST
#define B1_ASSET_MANIFEST "b1/assets.json"
#endif
#define B1_GP0 UINT32_C(0x40000000)
#define B1_GP1 UINT32_C(0x80000000)
#define B1_NMS_MAX 8192u
#define B1_TENSOR 901120u
#define B1_WIDE 1802240u
#define B1_CDMA_RUNNING 0x55u
#define B1_CDMA_ERROR 0x44aau
#define B1_CDMA_EMPTY 0x2200u
#define B1_PL_LIMIT UINT64_C(0x80000000)
typedef struct {
    uint16_t x0,y0,x1,y1,cls;
}
B1Box;
typedef struct {
    B1Box box;
    float score;
    unsigned index;
}
B1Detection;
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
uint32_t b1_le32(const unsigned char *);
void b1_put32(unsigned char *,uint32_t);
int b1_nms_oracle(const B1Box *,size_t,unsigned,int,uint32_t *);
int b1_nms_encode(const B1Box *,size_t,unsigned,int,uint32_t,unsigned char *,size_t);
int b1_nms_validate(const unsigned char *,size_t,const B1Box *,size_t,unsigned,int,uint32_t,FILE *);
int b1_decode(const int8_t *const[3],B1Detection *,size_t,size_t *,float);
int b1_cdma_range(uint64_t,uint64_t,size_t,uint64_t,uint64_t,uint32_t *,uint32_t *);
int b1_cdma_status(uint32_t);
int b1_image_profile(const char *,unsigned[4],unsigned[4]);
int b1_verify(const B1Options *,FILE *);
int b1_platform_load(const B1Options *,B1Platform *);
int b1_static_open(B1 *);
void b1_static_close(B1 *);
int b1_snapshot(B1 *,const char *);
int b1_mig_wait(B1 *);
int b1_cdma_probe_health(B1 *,int);
int b1_pl_verified_roundtrip(B1 *,uint64_t,const unsigned char *,unsigned char *,size_t);
int b1_cdma_test(B1 *,const unsigned char *,size_t,const char *);
int b1_pl_read(void *,uint64_t,void *,size_t);
int b1_pl_write(void *,uint64_t,const void *,size_t);
int b1_pl_alloc(void *,size_t,uint64_t *);
int b1_pl_owned(const B1 *,uint64_t,size_t);
int b1_runtime_read(void *,uint64_t,uint32_t *);
int b1_runtime_write(void *,uint64_t,uint32_t);
void b1_trace(void *,const char *,const char *);
int b1_imagemake(B1 *,unsigned char **);
int b1_nms_test(B1 *,const B1Box *,size_t,unsigned,int,uint32_t,const char *);
int b1_nms_suite(B1 *);
int b1_eo(B1 *,int);
int b1_selftest(void);
#endif
