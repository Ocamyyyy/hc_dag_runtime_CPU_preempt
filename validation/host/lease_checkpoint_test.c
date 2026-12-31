#define fsync modeled_fsync
#include "../../vendor/dagtest/hw/core.c"
#undef fsync
#include <errno.h>
extern int fsync(int);
volatile sig_atomic_t interrupted=0;

static unsigned syncs,reuses;
static int fail_sync;
static uint64_t ticks;
static void check(int ok,const char *message){if(!ok){fprintf(stderr,"FAIL: %s\n",message);exit(1);}}
uint64_t w3_ns(void){return ++ticks;}
int errorf(const char *format,...){(void)format;return -1;}
void json_quote(FILE *output,const char *value){fprintf(output,"\"%s\"",value);}
int modeled_fsync(int descriptor){++syncs;if(fail_sync){errno=EIO;return -1;}return fsync(descriptor);}
int read_text(const char *path,char *output,size_t capacity){(void)path;snprintf(output,capacity,"host-boot");return 0;}
void dag_shared_operation(const char *operation,const char *state,uint64_t begin,uint64_t end,int rc){
 (void)state;(void)begin;(void)end;(void)rc;if(!strcmp(operation,"W3_LEASE_CONFIRMED_UNCHANGED"))++reuses;
}
int main(void){
 char directory[]="/tmp/hc-lease-XXXXXX";check(mkdtemp(directory)!=NULL,"private fixture");
 W3Context context={0};context.admitted=context.opened=1;context.b.hw.lockfd=1;
 strcpy(context.b.hw.bootid,"host-boot");contract="HOST_ONLY";
 snprintf(context.lease,sizeof context.lease,"%s/lease.json",directory);
 check(!w3_lease(&context,"ORIGINAL")&&!w3_lease(&context,"ORIGINAL"),"original durable mode unchanged");
 check(syncs==2&&!reuses,"default mode does not elide fsync");
 check(!w3_lease_checkpoint_enable(&context)&&syncs==3,"explicit mode first persists ownership");
 context.frame=12;submissions=4;
 check(!w3_lease(&context,"FRAME_ACTIVE")&&!w3_lease(&context,"OUTPUTS_CAPTURED_RETAINED")&&syncs==3&&reuses==2,
  "progress may reuse unchanged durable fail-closed ownership");
 context.b.hw.arena.used=4096;check(!w3_lease(&context,"PS_ALLOCATION")&&syncs==4,"PS footprint change persists before reuse");
 context.b.pl_allocation_count=1;context.b.pl_allocations[0].capacity=8192;
 check(!w3_lease(&context,"PL_ALLOCATION")&&syncs==5,"PL footprint change persists");
 fail_sync=1;context.b.stage_dst.phys=64;
 check(w3_lease(&context,"FAILED_PERSIST")!=0&&context.failed,"durability failure isolates owner");
 fail_sync=0;check(w3_lease(&context,"NO_RETRY")!=0,"no silent recovery after fsync failure");
 context.failed=0;
 check(unlink(context.lease)==0&&w3_lease(&context,"DELETED_RECEIPT")!=0&&context.failed,"deleted lease cannot be silently recreated");
 char temporary[PATH_MAX+8];snprintf(temporary,sizeof temporary,"%s.tmp",context.lease);unlink(temporary);rmdir(directory);
 puts("LEASE_CHECKPOINT_PASS host protocol only; unchanged ownership, allocation persistence, fsync failure and receipt loss");return 0;
}
