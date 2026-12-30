#define _GNU_SOURCE
#include <spawn.h>
#include <pthread.h>
#include <time.h>
#include <stdarg.h>
#include <stdlib.h>
static int tested_spawn(pid_t *,const char *,const posix_spawn_file_actions_t *,const posix_spawnattr_t *,char *const[],char *const[]);
#define posix_spawn tested_spawn
#include "../../vendor/dagtest/dag/shared_dfx_transport.c"
#undef posix_spawn

volatile sig_atomic_t interrupted=0;
static int prepares,events,fail_spawn,timings;
static char output[]="/tmp/hc-firmware-store-XXXXXX";
static void check(int condition){if(!condition)exit(1);}
static void prepare(void){++prepares;}
int errorf(const char *format,...){(void)format;return -1;}
uint64_t now_ms(void){struct timespec value;clock_gettime(CLOCK_MONOTONIC,&value);return value.tv_sec*1000ULL+value.tv_nsec/1000000;}
void pause_us(unsigned delay){usleep(delay);}
int read_text(const char *path,char *buffer,size_t size){(void)path;snprintf(buffer,size,"operating");return 0;}
void dag_shared_record(const char *name,const char *detail){(void)name;(void)detail;++events;}
void dag_shared_operation(const char *name,const char *detail,uint64_t begin,uint64_t end,int rc){(void)name;(void)detail;(void)rc;check(begin&&end>=begin);++timings;}
static int tested_spawn(pid_t *pid,const char *file,const posix_spawn_file_actions_t *actions,const posix_spawnattr_t *attributes,char *const arguments[],char *const environment[]){
    if(fail_spawn)return ENOENT;
    char *replacement[]={arguments[0],output,arguments[2],arguments[3],NULL};
    return posix_spawn(pid,file,actions,attributes,replacement,environment);
}
int main(void){
    int descriptor=mkstemp(output);check(descriptor>=0);check(!pthread_atfork(prepare,NULL,NULL));
    Hardware hardware={0};hardware.p.timeout=2000;
    check(!await_manager(&hardware,"rp0_inst_rm_nms_partial.bin"));
    char result[128]={0};check(read(descriptor,result,sizeof result-1)>0);
    check(!strcmp(result,"rp0_inst_rm_nms_partial.bin")&&!prepares&&events==3&&timings==5);
    check(await_manager(&hardware,"../invalid.bin")!=0);
    fail_spawn=1;check(await_manager(&hardware,"valid.bin")!=0);
    close(descriptor);unlink(output);puts("SPAWN_PASS: native manager path, no atfork, exact firmware, invalid request and spawn rejection");return 0;
}
