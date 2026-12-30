#ifndef RPTEST_V2_H
#define RPTEST_V2_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <limits.h>
#include <signal.h>
#define V2_VERSION "2.0.0-rc3"
#define MAX_CASES 25
#define HP_LIMIT UINT64_C(0x40000000)
#define DMA_LIMIT 0x1fffffu
#define ARENA (8u*1024u*1024u)
#define DMA_ERR 0x4770u
#define GPIO_BASE 0x41200000u
#define GUARD_BASE 0x41210000u
#define DMA_BASE 0x40400000u
#define SYSUB "/sys/class/u-dma-buf/udmabuf0"
#ifndef DTROOT
#define DTROOT "/sys/firmware/devicetree/base"
#endif
#define WR_ID 0x57520002u
#define IM_ID 0x494d0001u
#define M2_ID 0x4d320001u
extern volatile sig_atomic_t interrupted;
int errorf(const char *,...) __attribute__((format(printf,1,2)));
const char *last_error(void);
void error_sink(FILE *);
uint64_t now_ms(void);
void pause_us(unsigned);
int read_text(const char *,char *,size_t);
int read_num(const char *,uint64_t *);
int write_text(const char *,const char *);
int file_read(const char *,unsigned char **,size_t *);
int file_save(const char *,const void *,size_t);
int path_join(char *,size_t,const char *,const char *);
int safe_relative(const char *);
int sha256_fd(int,char[65]);
int sha256_file(const char *,char[65],uint64_t *);
void sha256_bytes(const void *,size_t,char[65]);
int check_file(const char *,uint64_t,const char *);
/* JSON token tree: keys and values are direct children of an object. */
typedef struct {
    int start,end,next,count;
    char type;
}
Jtok;
typedef struct {
    char *s;
    Jtok *t;
    int n,cap;
}
Json;
int json_load(Json *,const char *);
int json_parse(Json *,const char *);
void json_free(Json *);
int jget(const Json *,int,const char *);
int jat(const Json *,int,int);
int jstr(const Json *,int,char *,size_t);
int jint(const Json *,int,int64_t *);
int jnum(const Json *,int,const char *,int64_t *);
int jbool(const Json *,int);
void json_quote(FILE *,const char *);
typedef struct {
    char name[128],dir[PATH_MAX],kind[16];
    unsigned n,mode,config;
    unsigned sat_i,sat_q;
    char input[PATH_MAX],reference[PATH_MAX],coeff[PATH_MAX];
    char input_sha[65], reference_sha[65], coeff_sha[65];
    size_t bytes;
}
Case;
typedef struct {
    char filename[128],sha[65];
    uint64_t bytes;
    int rp;
    char kind[16];
}
Bit;
typedef struct {
    Case cases[MAX_CASES];
    size_t count;
    Bit bits[5];
    unsigned mean[4],scale[4],fill[4],padding;
    char gold_input[PATH_MAX],gold_output[PATH_MAX];
    char input_sha[65],output_sha[65];
}
Dataset;
int dataset_load(const char *,Dataset *,FILE *);
int dataset_bits(const char *,Dataset *,int,FILE *);
int m2_reference(const unsigned char *,const unsigned char *,size_t,unsigned char *,unsigned *,unsigned *);
int64_t round_even15(int64_t);
int imagemake_quantize(int, unsigned, unsigned);
int compare_bytes(const unsigned char *,const unsigned char *,size_t,int,FILE *);
/* MMIO and mailbox primitives are transport-independent for unit/mock testing. */
typedef struct {
    void *opaque;
    uint32_t (*read)(void *,unsigned,unsigned);
    int (*write)(void *,unsigned,unsigned,uint32_t);
    void (*delay)(void *,unsigned);
    uint64_t (*clock)(void *);
}
Bus;
typedef struct {
    Bus bus;
    uint32_t shadow,control;
    unsigned timeout;
    FILE *log;
    int fault;
    unsigned prepared,active;
}
Protocol;
int emit(Protocol *,unsigned,uint32_t);
int control(Protocol *,unsigned,int,int,int,int,int,int);
int cfg(Protocol *,unsigned,int,uint32_t,uint32_t *);
int cfg_write(Protocol *,unsigned,uint32_t);
int cfg_expect(Protocol *,unsigned,uint32_t);
int wait_gpio(Protocol *,uint32_t,uint32_t);
int dma_prepare(Protocol *,int);
int dma_submit(Protocol *,int,uint32_t,size_t);
int dma_wait(Protocol *,int,size_t);
int dma_quiet(Protocol *);
int fft_init(Protocol *,unsigned);
int writer_complete(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
void event(Protocol *,const char *,const char *,uint64_t);
/* The allocator is independent of hardware; all regions include two cache-line guards. */
typedef struct {
    size_t off,bytes,rounded;
    uint32_t phys;
    char name[32];
}
Buffer;
typedef struct {
    uint64_t phys,size;
    size_t used;
}
Allocator;
int alloc_buffer(Allocator *,Buffer *,const char *,size_t);
int check_allocator(const Allocator *,const Buffer *,size_t);
typedef struct {
    Protocol p;
    int memfd,ubfd,lockfd;
    int gpio_out,gpio_in,guard_out;
    void *maps[3];
    void *dma_mem;
    uint64_t ubphys,ubsize,coherent,syncmode;
    Allocator arena;
    Buffer in,out,b;
    char root[PATH_MAX],outdir[PATH_MAX],firmware[PATH_MAX];
    FILE *log;
    int hardware,tainted,clean,active,input_drained,cache_device,resumed;
    int loaded[2];
    char loaded_sha[2][65];
    int rp0_kind,rp1_kind;
    char bootid[128];
    char quarantine[PATH_MAX];
}
Hardware;
typedef struct {
    char root[PATH_MAX],output[PATH_MAX],bitstreams[PATH_MAX],firmware[PATH_MAX];
    char command[32],testcase[256],rp0[16],rp1[16],target[8],to[16];
    unsigned timeout;
    int execute,fresh,all_vectors,firmware_explicit;
}
Options;
int dma_dt_status(const char *,int);
int env_inspect(FILE *,int);
int hardware_open(Hardware *,const Options *);
int hardware_finish(Hardware *);
void hardware_close(Hardware *);
int cache_sync(Hardware *,int);
int cache_sync_buffer(Hardware *,const Buffer *,int);
int buffer_upload(Hardware *,const Buffer *,const unsigned char *,int);
int buffer_download(Hardware *,const Buffer *,unsigned char *,int);
int buffer_canaries(Hardware *,const Buffer *,int);
int hardware_snapshot(Hardware *,const char *);
int firmware_request_name(const char *,const char *,char *,size_t);
int firmware_precheck(const Dataset *,const char *,FILE *);
int load_partial(Hardware *,const Bit *,const Options *);
int run_suite(Hardware *,Dataset *,const Options *);
int recover_writer(Hardware *);
int run_selftest(void);
#endif
