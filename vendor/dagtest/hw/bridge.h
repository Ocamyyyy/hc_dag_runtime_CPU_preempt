#ifndef RPTEST_B1_BRIDGE_H
#define RPTEST_B1_BRIDGE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
    /* Callbacks return errors; no C++ exception crosses this ABI. PL addresses are bytes. */
    typedef struct {
        void *ctx;
        int (*read32)(void *,uint64_t,uint32_t *);
        int (*write32)(void *,uint64_t,uint32_t);
        int (*pl_read)(void *,uint64_t,void *,size_t);
        int (*pl_write)(void *,uint64_t,const void *,size_t);
        int (*pl_alloc)(void *,size_t,uint64_t *);
        void (*trace)(void *,const char *,const char *);
        unsigned timeout_ms;
        int real_hardware;
        int cold_core_init; /* Original reset(0) only in an admitted fresh full-BOOT epoch. */
    }
    B1RuntimeIO;
    /* Allocator API only: no Device init, model load or Session::apply.
     * pl_alloc must be backed by an already admitted exclusive extent. */
    int b1_runtime_with_scratch(const B1RuntimeIO *,size_t,
        int (*use)(void *,uint64_t,size_t),void *,char *,size_t);
    int b1_runtime_model(const char *root,const char *out,char *error,size_t cap);
    int b1_runtime_run(const char *root,const char *out,const void *tensor,size_t bytes, const B1RuntimeIO *,char *error,size_t cap);
#ifdef __cplusplus
}
#endif
#endif
