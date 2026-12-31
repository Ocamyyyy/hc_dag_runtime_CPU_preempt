#include "w3.h"
#include <string.h>
static const char *contract;
static uint64_t submissions;
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <glob.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <inttypes.h>
extern void dag_shared_operation(const char *,const char *,uint64_t,uint64_t,int) __attribute__((weak));
const char *w3_recovery_relative;
static char recovery_path[256];
static void barrier(void){
#ifdef __aarch64__
 __asm__ volatile("dsb sy":::"memory");
#else
 __sync_synchronize();
#endif
}
static uint32_t gp(W3Context *c,unsigned win,unsigned off){barrier();uint32_t v=*(volatile const uint32_t *)((char *)c->b.gp[win]+off);barrier();fprintf(c->b.hw.log,"{\"event\":\"W3_PUBLIC_READ\",\"ns\":%" PRIu64 ",\"address\":%u,\"value\":%u}\n",w3_ns(),(win?B1_GP1:B1_GP0)+off,v);return v;}

int w3_identity(W3Context *c){
 char h[65],id[128],path[PATH_MAX];uint64_t n;
 if(read_text("/proc/sys/kernel/random/boot_id",id,sizeof id))return -1;
 contract=W3_CONTRACT;
 strcpy(c->b.hw.bootid,id);
 if(sha256_file("/sys/firmware/fdt",h,&n))return -1;
 snprintf(c->b.platform.dtb_sha,65,"%s",h);
 snprintf(path,sizeof path,"w3-state/%s",id);char dir[PATH_MAX];if(path_join(dir,sizeof dir,c->b.opt.root,"w3-state"))return -1;if(mkdir(dir,0755)&&access(dir,F_OK))return -1;if(path_join(dir,sizeof dir,c->b.opt.root,path))return -1;if(mkdir(dir,0755)&&access(dir,F_OK))return -1;
 char rel[256];snprintf(rel,sizeof rel,"w3-state/%s/lease.json",id);if(path_join(c->lease,sizeof c->lease,c->b.opt.root,rel))return -1;
 snprintf(recovery_path,sizeof recovery_path,"w3-state/%s/recovery-required.json",id);w3_recovery_relative=recovery_path;
 fprintf(c->b.hw.log,"{\"event\":\"EO_BOOT_IDENTITY\",\"boot_sha256\":\"%s\",\"running_fdt_sha256\":\"%s\",\"active_payload_binding\":\"OPERATOR_DECLARED_CURRENT_FULL_BOOT\",\"independent_live_shell_ID\":false,\"Procise_MPD_review\":\"PENDING_LOG_ANOMALY_REVIEW\"}\n","NOT_CHECKED",h);return 0;
}
int w3_hw_driver_clients(FILE *log){extern int b1_maintenance_clients(FILE *);if(b1_maintenance_clients(log))return -1;glob_t g={0};int rc=0;if(!glob("/sys/bus/platform/devices/*/driver",0,NULL,&g))for(size_t i=0;i<g.gl_pathc;i++){const char *p=g.gl_pathv[i];if(strstr(p,"40000000.")||strstr(p,"80000000.")||strstr(p,"80000800.")||strstr(p,"80001000.")||strstr(p,"80002000.")||strstr(p,"80041000.")){rc=errorf("W3 engine bound to kernel driver: %s; no unbind",p);break;}}globfree(&g);return rc;}
int w3_l0(W3Context *c){B1 *b=&c->b;Hardware *h=&b->hw;uint64_t start=w3_ns();if(w3_identity(c)||env_inspect(h->log,1)||w3_hw_driver_clients(h->log))return -1;
 char p[PATH_MAX];if(path_join(p,sizeof p,b->opt.root,".v2-hardware.lock"))return -1;int lock=open(p,O_RDWR|O_CREAT|O_CLOEXEC,0600),fd=-1,rc=-1;if(lock<0)return -1;if(flock(lock,LOCK_EX|LOCK_NB)){close(lock);return errorf("hardware lock held");}fd=open("/dev/mem",O_RDONLY|O_SYNC|O_CLOEXEC);if(fd<0)goto done;
 for(unsigned k=0;k<2;k++){b->gp[k]=mmap(NULL,0x100000,PROT_READ,MAP_SHARED,fd,k?B1_GP1:B1_GP0);if(b->gp[k]==MAP_FAILED){b->gp[k]=NULL;goto done;}}
 for(unsigned i=0;i<c->samples;i++){uint32_t a=gp(c,1,0x80);if(!(a&1))goto done;uint32_t v=gp(c,1,0x41080);fprintf(h->log,"{\"event\":\"W3_MIG_PAIR\",\"sample\":%u,\"raw_A\":%u,\"raw_B\":%u}\n",i,a,v);if(manual_mig_pair(a,v))goto done;if(i+1<c->samples)pause_us(100000);if(interrupted)goto done;}
 if(gp(c,1,0xfc)!=0x211013a1||gp(c,0,0x1c)!=0x24090904||gp(c,0,0xd8)&1||gp(c,0,0x34)&1||!w3_status_ok(gp(c,1,0x84)))goto done;
 const uint32_t bases[]={DMA_BASE,GPIO_BASE,GUARD_BASE};for(unsigned k=0;k<3;k++){void *m=mmap(NULL,4096,PROT_READ,MAP_SHARED,fd,bases[k]);if(m==MAP_FAILED)goto done;unsigned offsets[]={k?0:4,0x34};for(unsigned i=0;i<(k?1u:2u);i++){barrier();uint32_t v=*(volatile uint32_t *)((char *)m+offsets[i]);barrier();fprintf(h->log,"{\"event\":\"W3_DMA_GPIO_INITIAL\",\"address\":%u,\"raw\":%u}\n",bases[k]+offsets[i],v);if(!k&&v&(DMA_ERR|8)){munmap(m,4096);goto done;}}munmap(m,4096);}rc=0;
 done:for(unsigned k=0;k<2;k++)if(b->gp[k]){munmap(b->gp[k],0x100000);b->gp[k]=NULL;}if(fd>=0)close(fd);close(lock);c->stage_ns[0]=w3_ns()-start;return rc?errorf("W3 L0 initial identity/calibration/status failed"):0;
}
static int w3_lease_store(W3Context *c,const char *state){char tmp[PATH_MAX];if(snprintf(tmp,sizeof tmp,"%s.tmp",c->lease)>=(int)sizeof tmp)return -1;FILE *f=fopen(tmp,"w");if(!f)return -1;
 fprintf(f,"{\"contract\":\"%s\",\"boot_id\":\"%s\",\"boot_sha256\":\"%s\",\"pid\":%ld,\"ownership_checkpoint_mode\":%s,\"progress_authoritative\":%s,\"state\":",contract,c->b.hw.bootid,c->b.platform.boot_sha,(long)getpid(),c->lease_ownership_mode?"true":"false",c->lease_ownership_mode?"false":"true");json_quote(f,state);fprintf(f,",\"frame\":%u,\"NPU_submissions\":%" PRIu64 ",\"all_buffers_retained\":true,\"safe_physical_release\":false,\"W1\":\"UNPROVEN\",\"PL_maintenance\":[16777216,17825792],\"PS_source\":%u,\"PS_destination\":%u,\"PS_highwater\":%zu,\"PL_extents\":[",c->frame,submissions,c->b.stage_src.phys,c->b.stage_dst.phys,c->b.hw.arena.used);
 for(unsigned i=0;i<c->b.pl_allocation_count;i++)fprintf(f,"%s{\"base\":%" PRIu64 ",\"capacity\":%" PRIu64 "}",i?",":"",c->b.pl_allocations[i].begin,c->b.pl_allocations[i].capacity);fputs("]}\n",f);int rc=fflush(f);
 if(!rc){uint64_t begin=w3_ns();rc=fsync(fileno(f));if(dag_shared_operation)dag_shared_operation("W3_LEASE_FSYNC",state,begin,w3_ns(),rc);}
 if(fclose(f))rc=-1;if(!rc)rc=rename(tmp,c->lease);return rc?-1:0;}
static int lease_receipt_unchanged(W3Context *c){
 struct stat actual;
 if(lstat(c->lease,&actual)||!S_ISREG(actual.st_mode))return -1;
 const struct stat *saved=&c->lease_receipt;
 return actual.st_dev==saved->st_dev&&actual.st_ino==saved->st_ino&&actual.st_size==saved->st_size&&
  actual.st_mtim.tv_sec==saved->st_mtim.tv_sec&&actual.st_mtim.tv_nsec==saved->st_mtim.tv_nsec&&
  actual.st_ctim.tv_sec==saved->st_ctim.tv_sec&&actual.st_ctim.tv_nsec==saved->st_ctim.tv_nsec?0:-1;
}
int w3_lease(W3Context *c,const char *state){
 const uint64_t begin=w3_ns();uint64_t footprint[198]={0};
 if(!c||!state||c->b.pl_allocation_count>64)return -1;
 if(c->lease_ownership_mode){
  if(c->failed||(c->lease_receipt_valid&&lease_receipt_unchanged(c))){c->failed=1;return -1;}
  footprint[0]=c->b.stage_src.phys;footprint[1]=c->b.stage_dst.phys;
  footprint[2]=c->b.hw.arena.used;footprint[3]=c->b.pl_allocation_count;
  footprint[4]=c->b.hw.arena.phys;footprint[5]=c->b.hw.arena.size;
  for(unsigned index=0;index<c->b.pl_allocation_count;++index){
   footprint[6+3*index]=c->b.pl_allocations[index].begin;
   footprint[7+3*index]=c->b.pl_allocations[index].valid;
   footprint[8+3*index]=c->b.pl_allocations[index].capacity;
  }
  if(c->lease_receipt_valid&&!memcmp(footprint,c->lease_footprint,sizeof footprint)){
   if(dag_shared_operation)dag_shared_operation("W3_LEASE_CONFIRMED_UNCHANGED",state,begin,w3_ns(),0);
   return 0;
  }
 }
 int rc=w3_lease_store(c,state);
 if(!rc&&c->lease_ownership_mode){
  rc=lstat(c->lease,&c->lease_receipt);
  if(!rc){memcpy(c->lease_footprint,footprint,sizeof footprint);c->lease_receipt_valid=1;}
 }
 if(rc&&c->lease_ownership_mode)c->failed=1;
 if(dag_shared_operation)dag_shared_operation("W3_LEASE_STORE",state,begin,w3_ns(),rc);
 return rc;
}
int w3_lease_checkpoint_enable(W3Context *c){
 if(!c||c->lease_ownership_mode||w3_valid_lease(c)||c->failed||c->b.npu_pending||c->command.active)return -1;
 c->lease_ownership_mode=1;
 return w3_lease(c,"DURABLE_PHYSICAL_OWNERSHIP_HELD_UNTIL_COLD_REBOOT_PROGRESS_IN_OPERATION_TRACE");
}
int w3_valid_lease(void *p){W3Context *c=p;char id[128];if(!c||!c->admitted||!c->opened||c->b.hw.lockfd<0||interrupted||read_text("/proc/sys/kernel/random/boot_id",id,sizeof id)||strcmp(id,c->b.hw.bootid))return -1;return 0;}
static int authority(void *p,int in_flight){(void)in_flight;W3Context *c=p;return w3_valid_lease(c)||c->b.npu_pending;}
int w3_open(W3Context *c){B1 *b=&c->b;Hardware *h=&b->hw;if(!c->cold||!c->experiment||!access(c->lease,F_OK))return errorf("W3 requires fresh cold exclusive experiment; existing lease retained");
 if(w3_hw_driver_clients(h->log))return -1;fclose(h->log);h->log=NULL;error_sink(NULL);char hw[PATH_MAX];if(path_join(hw,sizeof hw,c->output,"hardware"))return -1;Options o={.execute=1,.fresh=1,.timeout=c->timeout};snprintf(o.root,sizeof o.root,"%s",b->opt.root);snprintf(o.output,sizeof o.output,"%s",hw);
 if(hardware_open(h,&o))return -1;c->opened=1;snprintf(b->opt.output,sizeof b->opt.output,"%s",hw);
 for(unsigned i=0;i<2;i++){b->gp[i]=mmap(NULL,0x100000,PROT_READ|PROT_WRITE,MAP_SHARED,h->memfd,i?B1_GP1:B1_GP0);if(b->gp[i]==MAP_FAILED){b->gp[i]=NULL;return -1;}}
 c->admitted=1;b->cdma_authority=authority;b->cdma_authority_ctx=c;b->platform.base=b->platform.next=4096;b->platform.size=B1_PL_LIMIT-4096;b->platform.exclusive=1;
 if(w3_lease(c,"ACQUIRED_BEFORE_ANY_DMA_OR_NPU"))return -1;
 const unsigned cold[]={4,8,12,16,20,24,28,32,36};for(unsigned i=0;i<9;i++)if(gp(c,1,cold[i]))return errorf("CDMA history contradicts cold-first profile");
 if(gp(c,0,4)||gp(c,0,0x20)||gp(c,0,0x50)||gp(c,0,0x3c)||gp(c,1,0x808)||gp(c,1,0x41084)||gp(c,1,0x41004)||gp(c,1,0x80c)||gp(c,1,0x1018))return errorf("another engine/history contradicts cold-first profile");
 const unsigned stats[]={0xc,0x10,0x14,0xcc,0xd0,0xd4};for(unsigned i=0;i<6;i++)if(gp(c,0,stats[i]))return errorf("NPU has prior task/configuration history");
 if(gp(c,1,0x2004)!=1||gp(c,1,0x201c))return errorf("MMU not cold");for(unsigned i=0;i<128;i++)if(gp(c,1,0x2020+4*i))return errorf("MMU already configured");
 if(alloc_buffer(&h->arena,&b->stage_src,"W3-HP1-upload",EO_STAGE_BYTES)||alloc_buffer(&h->arena,&b->stage_dst,"W3-HP1-readback",EO_STAGE_BYTES))return -1;
 /* Reserve maintenance independently. Runtime allocator skips 16--17MiB. */
 b->pl_allocations[0].begin=0x01000000;b->pl_allocations[0].valid=b->pl_allocations[0].capacity=0x100000;b->pl_allocation_count=1;
 extern void w3_transport_bind(W3Context *);w3_transport_bind(c);return w3_lease(c,"COLD_EXCLUSIVE_BUFFERS_HELD");}
int manual_mig_pair(uint32_t a,uint32_t b){return a==b&&(a&7)==1?0:-1;}

void eo_submitted(void){submissions++;}
