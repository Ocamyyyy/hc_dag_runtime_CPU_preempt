#pragma once
#include "v2.h"
#include "dpr.h"
#ifdef __cplusplus
extern "C" {
#endif
int dag_shared_initialize(void);
int dag_shared_configure(const Bit *,const char *,DagDprTiming *);
int dag_shared_fft_route(unsigned,unsigned);
int dag_shared_fft_frame(const unsigned char *,unsigned char *,unsigned);
int dag_shared_m2_route(void);
int dag_shared_m2_frame(const unsigned char *,const unsigned char *,unsigned char *,unsigned,uint32_t *);
int dag_shared_ready(void);
int dag_shared_matches(unsigned,const char *);
void dag_shared_record(const char *,const char *);
int dag_shared_flush(int);
int im_soft(const unsigned char *,unsigned char *,void *);
#ifdef __cplusplus
}
#endif
