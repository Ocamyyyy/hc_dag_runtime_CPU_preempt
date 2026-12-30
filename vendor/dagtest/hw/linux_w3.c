extern const char *w3_recovery_relative;
#include "v2.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <linux/gpio.h>
#include <ftw.h>
#include <glob.h>
#include <dirent.h>
#include <inttypes.h>
/* Defaults preserve the V2 deployment; B1 has independent boot/session leases. */
#ifndef RPTEST_SESSION
#define RPTEST_SESSION "v2-session.json"
#define RPTEST_SESSION_TMP "v2-session.json.tmp"
#define RPTEST_RECOVERY w3_recovery_relative
#define RPTEST_BOOT_NAME "V2"
#endif
/* All physical addresses below are matched against live DT before mapping. */
typedef struct {
    char dma[PATH_MAX],gpio[PATH_MAX],guard[PATH_MAX],ub[PATH_MAX],pool[PATH_MAX];
    unsigned region;
    int bad,dma_status;
}
Live;
static Live live;
static uint32_t be32(const unsigned char *p){
    return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3];
}
static int property(const char *node,const char *name,unsigned char *b,size_t n){
    char p[PATH_MAX];
    if(path_join(p,sizeof p,node,name))return -1;
    int f=open(p,O_RDONLY|O_CLOEXEC);
    if(f<0)return -1;
    ssize_t r=read(f,b,n);
    close(f);
    return (int)r;
}
static int prop32(const char *node,const char *name,uint32_t *v){
    unsigned char b[8];
    if(property(node,name,b,sizeof b)!=4)return -1;
    *v=be32(b);
    return 0;
}
static int present(const char *node,const char *name){
    char p[PATH_MAX];
    return !path_join(p,sizeof p,node,name)&&!access(p,F_OK);
}
static int compat(const char *node,const char *s){
    unsigned char b[1024];
    int n=property(node,"compatible",b,sizeof b);
    for(int i=0;i<n;){
        size_t z=strnlen((char *)b+i,(size_t)(n-i));
        if(z==(size_t)(n-i))return 0;
        if(!strcmp((char *)b+i,s))return 1;
        i+=(int)z+1;
    }
    return 0;
}
static uint64_t cells64(const unsigned char *p,unsigned cells){
    uint64_t v=0;
    for(unsigned i=0;i<cells;i++)v=(v<<32)|be32(p+4*i);
    return v;
}
static int up(char *path){
    char *s=strrchr(path,'/');
    if(!s||s<path+strlen(DTROOT))return -1;
    *s=0;
    return 0;
}
static int reg64(const char *node,uint64_t *addr,uint64_t *size){
    char parent[PATH_MAX];
    snprintf(parent,sizeof parent,"%s",node);
    if(up(parent))return -1;
    uint32_t ac=2,sc=1;
    prop32(parent,"#address-cells",&ac);
    prop32(parent,"#size-cells",&sc);
    if(ac<1||ac>2||sc<1||sc>2)return -1;
    unsigned char reg[64];
    int n=property(node,"reg",reg,sizeof reg);
    if(n<(int)(4*(ac+sc)))return -1;
    *addr=cells64(reg,ac);
    *size=cells64(reg+4*ac,sc);
    /* Translate each live bus range; map only the verified resulting physical address. */
    while(strcmp(parent,DTROOT)){
        unsigned char ranges[1024];
        int len=property(parent,"ranges",ranges,sizeof ranges);
        char above[PATH_MAX];
        snprintf(above,sizeof above,"%s",parent);
        if(up(above))return -1;
        if(len<0)return -1;
        if(len){
            uint32_t child_ac=2,parent_ac=2,child_sc=1;
            prop32(parent,"#address-cells",&child_ac);
            prop32(above,"#address-cells",&parent_ac);
            prop32(parent,"#size-cells",&child_sc);
            if(child_ac<1||child_ac>2||parent_ac<1||parent_ac>2||child_sc<1||child_sc>2)return -1;
            unsigned stride=4*(child_ac+parent_ac+child_sc);
            if(len==(int)sizeof ranges||len%(int)stride)return -1;
            int found=0;
            for(unsigned off=0;off<(unsigned)len;off+=stride){
                uint64_t child=cells64(ranges+off,child_ac),physical=cells64(ranges+off+4*child_ac,parent_ac),span=cells64(ranges+off+4*(child_ac+parent_ac),child_sc);
                if(*addr>=child&&*addr-child<=span&&*size<=span-(*addr-child)){
                    uint64_t delta=*addr-child;
                    if(physical>UINT64_MAX-delta)return -1;
                    *addr=physical+delta;
                    found=1;
                    break;
                }
            }
            if(!found)return -1;
        }
        snprintf(parent,sizeof parent,"%s",above);
    }
    return 0;
}
static int enabled(const char *node){
    char p[PATH_MAX];
    snprintf(p,sizeof p,"%s",node);
    for(;;){
        unsigned char status[32];
        int n=property(p,"status",status,sizeof status);
        if(n>0&&(status[n-1]!=0||(strcmp((char *)status,"okay")&&strcmp((char *)status,"ok"))))return 0;
        if(!strcmp(p,DTROOT))return 1;
        if(up(p))return 0;
    }
}
/* A disabled DMA node remains the hardware description for userspace MMIO.
 * Other devices and the DMA's parent buses must remain enabled. Driver
 * ownership is checked separately before mapping or writing any hardware. */
int dma_dt_status(const char *status,int parent_enabled){
    if(!parent_enabled)return -1;
    if(!status||!strcmp(status,"okay")||!strcmp(status,"ok"))return 0;
    if(!strcmp(status,"disabled"))return 1;
    return -1;
}
static int dma_node_status(const char *node){
    char parent[PATH_MAX];
    snprintf(parent,sizeof parent,"%s",node);
    if(up(parent))return -1;
    unsigned char status[32];
    int n=property(node,"status",status,sizeof status);
    if(n<0){
        if(errno!=ENOENT)return -1;
        return dma_dt_status(NULL,enabled(parent));
    }
    if(n<1||n==(int)sizeof status||status[n-1]!=0||strnlen((char *)status,(size_t)n)!=(size_t)n-1)return -1;
    return dma_dt_status((char *)status,enabled(parent));
}
static int walk_live(const char *p,const struct stat *s,int flag,struct FTW *w){
    (void)s;
    (void)w;
    if(flag!=FTW_D)return 0;
    uint64_t a,n;
    uint32_t ph;
    if(compat(p,"xlnx,axi-dma-1.00.a")&&!reg64(p,&a,&n)&&a==DMA_BASE&&n>=0x10000){
        if(*live.dma)live.bad=1;
        snprintf(live.dma,sizeof live.dma,"%s",p);
        live.dma_status=dma_node_status(p);
        if(live.dma_status<0)live.bad=1;
    }
    if(!enabled(p))return 0;
    if(compat(p,"xlnx,xps-gpio-1.00.a")&&!reg64(p,&a,&n)&&n>=0x10000){
        if(a==GPIO_BASE){
            if(*live.gpio)live.bad=1;
            snprintf(live.gpio,sizeof live.gpio,"%s",p);
        }
        if(a==GUARD_BASE){
            if(*live.guard)live.bad=1;
            snprintf(live.guard,sizeof live.guard,"%s",p);
        }
    }
    if(compat(p,"ikwzm,u-dma-buf")){
        if(*live.ub)live.bad=1;
        snprintf(live.ub,sizeof live.ub,"%s",p);
        prop32(p,"memory-region",&live.region);
    }
    if(live.region&&!prop32(p,"phandle",&ph)&&ph==live.region)snprintf(live.pool,sizeof live.pool,"%s",p);
    return 0;
}
static int walk_pool(const char *p,const struct stat *s,int f,struct FTW *w){
    (void)s;
    (void)w;
    uint32_t ph;
    if(f==FTW_D&&!prop32(p,"phandle",&ph)&&ph==live.region)snprintf(live.pool,sizeof live.pool,"%s",p);
    return 0;
}
static int attr(const char *name,uint64_t *v){
    char p[PATH_MAX];
    return path_join(p,sizeof p,SYSUB,name)||read_num(p,v);
}
static int platform_driver(uint64_t addr,char *name,size_t cap){
    glob_t g={
        0
    };
    char p[PATH_MAX],r[PATH_MAX];
    int found=0;
    if(!glob("/sys/bus/platform/devices/*/of_node",0,NULL,&g))for(size_t i=0;i<g.gl_pathc;i++){
        uint64_t a,n;
        if(!realpath(g.gl_pathv[i],r)||reg64(r,&a,&n)||a!=addr)continue;
        snprintf(p,sizeof p,"%s",g.gl_pathv[i]);
        char *s=strrchr(p,'/');
        strcpy(s+1,"driver");
        if(realpath(p,r)){
            s=strrchr(r,'/');
            snprintf(name,cap,"%.*s",(int)cap-1,s?s+1:r);
            found++;
        }
    }
    globfree(&g);
    return found;
}
static int live_check(FILE *f){
    memset(&live,0,sizeof live);
    if(nftw(DTROOT,walk_live,32,FTW_PHYS)||!live.region||nftw(DTROOT,walk_pool,32,FTW_PHYS)||live.bad||!*live.dma||!*live.gpio||!*live.guard||!*live.ub||!*live.pool)return errorf("live DT missing/ambiguous V2 devices, invalid DMA status, or disabled parent bus (DMA node itself may be disabled)");
    uint64_t a,n;
    uint32_t v,w1,w2,dual;
    if(reg64(live.pool,&a,&n)||!compat(live.pool,"shared-dma-pool")||!present(live.pool,"reusable")||present(live.pool,"no-map"))return errorf("DT must contain a reusable shared DMA pool referenced by u-dma-buf");
#ifndef RPTEST_FLEX_DMA_POOL
    if(a!=0x30000000||n!=0xc000000)return errorf("DT must contain the requested reusable 192MiB pool at 0x30000000");
#else
    if(a%64||n<ARENA||a>=HP_LIMIT||n>HP_LIMIT-a)return errorf("B1 reserved DMA pool must be aligned, large enough and HP reachable");
#endif
    if(prop32(live.dma,"xlnx,addrwidth",&v)||v!=32)return errorf("DT DMA addrwidth must be 32 for this V2 register map");
    if(prop32(live.dma,"xlnx,sg-length-width",&v)||v!=21||(present(live.dma,"xlnx,include-sg")&&(prop32(live.dma,"xlnx,include-sg",&v)||v)))return errorf("DT DMA must declare 21-bit BTT and Simple mode (no include-sg boolean)");
    if(prop32(live.gpio,"xlnx,gpio-width",&w1)||w1!=32||prop32(live.gpio,"xlnx,gpio2-width",&w2)||w2!=32||prop32(live.gpio,"xlnx,is-dual",&dual)||dual!=1||prop32(live.guard,"xlnx,gpio-width",&w1)||w1!=2)return errorf("live GPIO widths must be 32+32 and Guard=2");
    uint64_t phys,size,mode,coherent,owner;
    if(attr("phys_addr",&phys)||attr("size",&size)||attr("sync_mode",&mode)||attr("dma_coherent",&coherent)||attr("sync_owner",&owner))return errorf("u-dma-buf required sysfs attributes unavailable");
    #ifndef RPTEST_FLEX_DMA_POOL
    if(size!=0x8000000)return errorf("V2 u-dma-buf capacity must be 128MiB");
#endif
    if(phys%64||size<ARENA||size%64||phys<a||phys>HP_LIMIT||size>HP_LIMIT-phys||phys+size>a+n||mode>7||!(mode&3)||coherent>1||owner!=0)return errorf("u-dma-buf allocation/sync/owner invalid: phys=%llx size=%llu owner=%llu",(unsigned long long)phys,(unsigned long long)size,(unsigned long long)owner);
    const char *attrs[]={
        "sync_offset","sync_size","sync_direction","sync_for_device","sync_for_cpu"
    };
    for(unsigned i=0;i<5;i++){
        char p[PATH_MAX];
        if(path_join(p,sizeof p,SYSUB,attrs[i])||access(p,W_OK))return errorf("missing writable cache sync API: %s",attrs[i]);
    }
    char driver[128]="unbound";
    if(platform_driver(DMA_BASE,driver,sizeof driver))return errorf("DMA bound to kernel driver %s; exclusive userspace ownership not established (no automatic unbind)",driver);
    if(f){
        char version[128]="unavailable",p[PATH_MAX];
        path_join(p,sizeof p,SYSUB,"driver_version");
        read_text(p,version,sizeof version);
        fprintf(f,"{\"event\":\"ENVIRONMENT_DT_SYSFS_PASS\",\"phys\":%" PRIu64 ",\"size\":%" PRIu64 ",\"pool_bytes\":%" PRIu64 ",\"dma_coherent\":%" PRIu64 ",\"sync_mode\":%" PRIu64 ",\"sync_owner\":%" PRIu64 ",\"driver_version\":",phys,size,n,coherent,mode,owner);
        json_quote(f,version);
        fprintf(f,",\"dma_dt_status\":\"%s\",\"dma_driver\":\"UNBOUND\",\"cache_sync\":\"u-dma-buf sysfs BIDIRECTIONAL range ownership\"}\n",live.dma_status==1?"disabled":"okay_or_absent");
    }
    return 0;
}
static int other_users(void){
    glob_t g={
        0
    };
    int bad=0;
    if(!glob("/proc/[0-9]*/fd/*",0,NULL,&g))for(size_t i=0;i<g.gl_pathc;i++){
        char *e;
        long pid=strtol(g.gl_pathv[i]+6,&e,10);
        if(pid==(long)getpid())continue;
        char p[PATH_MAX];
        ssize_t n=readlink(g.gl_pathv[i],p,sizeof p-1);
        if(n<0)continue;
        p[n]=0;
        if(!strcmp(p,"/dev/udmabuf0")||!strcmp(p,"/dev/mem")){
            errorf("device also open by pid %ld: %s",pid,p);
            bad=1;
            break;
        }
    }
    globfree(&g);
    return bad?-1:0;
}
static int chip_for(uint32_t address,unsigned lines,char *dev,size_t cap){
    glob_t g={
        0
    };
    char key[16];
    snprintf(key,sizeof key,"%08x",address);
    int found=0;
    if(!glob("/dev/gpiochip*",0,NULL,&g))for(size_t i=0;i<g.gl_pathc;i++){
        int fd=open(g.gl_pathv[i],O_RDONLY|O_CLOEXEC);
        if(fd<0)continue;
        struct gpiochip_info ci={
            0
        };
        if(!ioctl(fd,GPIO_GET_CHIPINFO_IOCTL,&ci)){
            const char *base=strrchr(g.gl_pathv[i],'/')+1;
            char p[PATH_MAX],r[PATH_MAX];
            snprintf(p,sizeof p,"/sys/bus/gpio/devices/%s",base);
            int match=realpath(p,r)&&strstr(r,key);
            if(!match){
                snprintf(p,sizeof p,"/sys/class/gpio/%s",base);
                match=realpath(p,r)&&strstr(r,key);
            }
            if(match||strstr(ci.label,key)){
                if(ci.lines!=lines){
                    close(fd);
                    globfree(&g);
                    return errorf("GPIO chip wrong line count");
                }
                for(unsigned k=0;k<lines;k++){
                    struct gpioline_info li={
                        .line_offset=k
                    };
                    if(ioctl(fd,GPIO_GET_LINEINFO_IOCTL,&li)||li.flags&GPIOLINE_FLAG_KERNEL){
                        close(fd);
                        globfree(&g);
                        return errorf("GPIO %s line %u already used",g.gl_pathv[i],k);
                    }
                }
                snprintf(dev,cap,"%s",g.gl_pathv[i]);
                found++;
            }
        }
        close(fd);
    }
    globfree(&g);
    return found==1?0:errorf("no unique GPIO chardev for %08x",address);
}
static int request_lines(int chip,unsigned start,unsigned count,int output,uint32_t initial){
    struct gpiohandle_request r={
        .flags=output?GPIOHANDLE_REQUEST_OUTPUT:GPIOHANDLE_REQUEST_INPUT,.lines=count
    };
    snprintf(r.consumer_label,sizeof r.consumer_label,"rptest-v2-%s",output?"command":"status");
    for(unsigned i=0;i<count;i++){
        r.lineoffsets[i]=start+i;
        r.default_values[i]=(unsigned char)((initial>>i)&1u);
    }
    if(ioctl(chip,GPIO_GET_LINEHANDLE_IOCTL,&r))return errorf("exclusive GPIO request: %s",strerror(errno));
    return r.fd;
}
static inline void barrier(void){
#if defined(__aarch64__)
    __asm__ volatile("dsb sy":::"memory");
#else
    __sync_synchronize();
#endif
}
static uint32_t mmread(Hardware *h,unsigned space,unsigned off){
    barrier();
    uint32_t v=((volatile uint32_t *)h->maps[space])[off/4];
    barrier();
    return v;
}
static uint32_t busread(void *ctx,unsigned space,unsigned off){
    Hardware *h=ctx;
    uint32_t v=0;
    int fd=(space==1&&off==8)?h->gpio_in:(space==1&&off==0)?h->gpio_out:(space==2&&off==0)?h->guard_out:-1;
    if(fd>=0){
        struct gpiohandle_data d={
            0
        };
        if(ioctl(fd,GPIOHANDLE_GET_LINE_VALUES_IOCTL,&d)){
            h->tainted=1;
            h->p.fault=1;
            errorf("GPIO read: %s",strerror(errno));
            return 0xffffffff;
        }
        unsigned n=space==2?2:32;
        for(unsigned i=0;i<n;i++)v|=(uint32_t)(!!d.values[i])<<i;
    }
    else v=mmread(h,space,off);
    if(h->log)fprintf(h->log,"{\"event\":\"mmio_read\",\"space\":%u,\"offset\":%u,\"value\":%u}\n",space,off,v);
    return v;
}
static int buswrite(void *ctx,unsigned space,unsigned off,uint32_t v){
    Hardware *h=ctx;
    if(h->tainted||space>2||off%4||off>=0x10000)return errorf("refusing invalid/quarantined MMIO");
    int fd=(space==1&&off==0)?h->gpio_out:(space==2&&off==0)?h->guard_out:-1;
    if(fd>=0){
        struct gpiohandle_data d={
            0
        };
        unsigned n=space==2?2:32;
        for(unsigned i=0;i<n;i++)d.values[i]=(unsigned char)((v>>i)&1u);
        if(ioctl(fd,GPIOHANDLE_SET_LINE_VALUES_IOCTL,&d))return errorf("GPIO atomic set: %s",strerror(errno));
        barrier();
    }
    else{
        barrier();
        ((volatile uint32_t *)h->maps[space])[off/4]=v;
        barrier();
    }
    if(h->log)fprintf(h->log,"{\"event\":\"mmio_write\",\"space\":%u,\"offset\":%u,\"value\":%u}\n",space,off,v);
    return 0;
}
static uint64_t busclock(void *unused){
    (void)unused;
    return now_ms();
}
static void busdelay(void *unused,unsigned us){
    (void)unused;
    pause_us(us);
}
int env_inspect(FILE *f,int strict){
    (void)strict;
    if(live_check(f)||other_users())return -1;
    char chip[PATH_MAX],driver[128];
    uint32_t addr[]={
        GPIO_BASE,GUARD_BASE
    };
    unsigned lines[]={
        64,2
    };
    for(int i=0;i<2;i++){
        int bound=platform_driver(addr[i],driver,sizeof driver);
        if(bound&&(strcmp(driver,"gpio-xilinx")||chip_for(addr[i],lines[i],chip,sizeof chip)))return errorf("unsupported/occupied GPIO binding at %08x",addr[i]);
        if(f)fprintf(f,"{\"event\":\"GPIO_OWNERSHIP_AVAILABLE\",\"address\":%u,\"access\":\"%s\"}\n",addr[i],bound?"gpio-xilinx character API":"unbound MMIO");
    }
    return 0;
}
static int checkpoint(Hardware *h,int fresh){
    char p[PATH_MAX];
    Json j;
    int clean=0;
    if(!path_join(p,sizeof p,h->root,RPTEST_SESSION)&&!access(p,F_OK)){
        if(json_load(&j,p))return -1;
        char boot[128];
        int64_t shadow,guard,ctrl;
        int same=!jstr(&j,jget(&j,0,"boot_id"),boot,sizeof boot)&&!strcmp(boot,h->bootid);
        if(same){
            clean=jbool(&j,jget(&j,0,"clean"));
            if(!clean||jnum(&j,0,"shadow",&shadow)||jnum(&j,0,"guard",&guard)||jnum(&j,0,"control",&ctrl)||shadow!=h->p.shadow||guard!=busread(h,2,0)){
                json_free(&j);
                return errorf("same-boot checkpoint mismatch/unclean; full system recovery required");
            }
            h->p.control=(uint32_t)ctrl;
            for(int rp=0;rp<2;rp++){
                int64_t kind;
                char key[32];
                snprintf(key,sizeof key,"rp%d_kind",rp);
                if(jnum(&j,0,key,&kind)||kind<0||kind>2){
                    json_free(&j);
                    return errorf("invalid session kind");
                }
                if(rp)h->rp1_kind=(int)kind;
                else h->rp0_kind=(int)kind;
                snprintf(key,sizeof key,"rp%d_sha",rp);
                if(jstr(&j,jget(&j,0,key),h->loaded_sha[rp],65)){
                    json_free(&j);
                    return errorf("session identity missing");
                }
                h->loaded[rp]=strlen(h->loaded_sha[rp])==64;
            }
        }
        json_free(&j);
    }
    if(!clean&&!fresh)return errorf("first ownership of this boot requires --fresh-boot (assert full " RPTEST_BOOT_NAME " BOOT and no earlier traffic)");
    if(!access(h->quarantine,F_OK)){
        if(json_load(&j,h->quarantine))return -1;
        char boot[128];
        int same=!jstr(&j,jget(&j,0,"boot_id"),boot,sizeof boot)&&!strcmp(boot,h->bootid);
        json_free(&j);
        if(same)return errorf("quarantine from same boot: full system recovery required, do not remove marker to retry");
    }
    if(!clean){
        h->p.control=0x40;
        h->rp0_kind=1;
        h->rp1_kind=0;
    }
    h->input_drained=1;
    h->resumed=clean;
    return 0;
}
int hardware_open(Hardware *h,const Options *o){
    memset(h,0,sizeof *h);
    h->memfd=h->ubfd=h->lockfd=h->gpio_out=h->gpio_in=h->guard_out=-1;
    h->clean=0;
    snprintf(h->root,sizeof h->root,"%s",o->root);
    snprintf(h->outdir,sizeof h->outdir,"%s",o->output);
    snprintf(h->firmware,sizeof h->firmware,"%s",o->firmware);
    h->p.timeout=o->timeout;
    if(!o->execute)return errorf("hardware operation requires --execute");
#if !defined(__aarch64__)
    return errorf("hardware operations only permitted in the AArch64 board build");
#endif
    if(geteuid())return errorf("hardware commands require root");
    if(mkdir(o->output,0755))return errorf("output must be a new directory: %s",o->output);
    char p[PATH_MAX];
    if(path_join(p,sizeof p,o->output,"run.jsonl"))return -1;
    h->log=fopen(p,"wx");
    if(!h->log)return errorf("create run log");
    setvbuf(h->log,NULL,_IOLBF,0);
    h->p.log=h->log;
    error_sink(h->log);
    if(path_join(p,sizeof p,o->root,".v2-hardware.lock"))return -1;
    h->lockfd=open(p,O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW,0600);
    if(h->lockfd<0||flock(h->lockfd,LOCK_EX|LOCK_NB))return errorf("exclusive hardware lock unavailable");
    if(env_inspect(h->log,1))return -1;
    if(attr("phys_addr",&h->ubphys)||attr("size",&h->ubsize)||attr("sync_mode",&h->syncmode)||attr("dma_coherent",&h->coherent))return errorf("read DMA allocation");
    h->ubfd=open("/dev/udmabuf0",O_RDWR|O_SYNC|O_CLOEXEC);
    if(h->ubfd<0||flock(h->ubfd,LOCK_EX|LOCK_NB))return errorf("exclusive u-dma-buf unavailable");
    h->dma_mem=mmap(NULL,ARENA,PROT_READ|PROT_WRITE,MAP_SHARED,h->ubfd,0);
    if(h->dma_mem==MAP_FAILED){
        h->dma_mem=NULL;
        return errorf("u-dma-buf mmap: %s",strerror(errno));
    }
    h->arena=(Allocator){
        h->ubphys,ARENA,0
    };
    h->memfd=open("/dev/mem",O_RDWR|O_SYNC|O_CLOEXEC);
    if(h->memfd<0)return errorf("/dev/mem unavailable: %s",strerror(errno));
    uint32_t addr[]={
        DMA_BASE,GPIO_BASE,GUARD_BASE
    };
    for(unsigned i=0;i<3;i++){
        h->maps[i]=mmap(NULL,0x10000,PROT_READ|PROT_WRITE,MAP_SHARED,h->memfd,addr[i]);
        if(h->maps[i]==MAP_FAILED){
            h->maps[i]=NULL;
            return errorf("MMIO map %08x: %s",addr[i],strerror(errno));
        }
    }
    h->p.bus=(Bus){
        h,busread,NULL,busdelay,busclock
    };
    h->p.shadow=mmread(h,1,0);
    if(read_text("/proc/sys/kernel/random/boot_id",h->bootid,sizeof h->bootid)||path_join(h->quarantine,sizeof h->quarantine,h->root,RPTEST_RECOVERY)||checkpoint(h,o->fresh))return -1;
    /* A running lease survives process crashes; never reclaim it in this boot. */
    char lease[512];
    int n=snprintf(lease,sizeof lease,"{\"boot_id\":\"%s\",\"reason\":\"running hardware lease: interrupted or failed operation requires full system recovery\"}\n",h->bootid);
    if(!access(h->quarantine,F_OK))return errorf("existing W3 boot lease retained; no retry/adoption");
    if(file_save(h->quarantine,lease,(size_t)n))return -1;
    h->hardware=1;
    if(dma_quiet(&h->p))return -1;
    h->clean=1;
    event(&h->p,"BOOT_OWNERSHIP","known-empty software ledger",1);
    return 0;
}
int cache_sync(Hardware *h,int cpu){
    char p[PATH_MAX],b[64];
    const char *keys[]={
        "sync_offset","sync_size","sync_direction",cpu?"sync_for_cpu":"sync_for_device"
    };
    const uint64_t vals[]={
        0,h->arena.used,0,1
    };
    if(!h->arena.used)return errorf("cache sync empty arena");
    for(unsigned i=0;i<4;i++){
        if(path_join(p,sizeof p,SYSUB,keys[i]))return -1;
        snprintf(b,sizeof b,"%llu",(unsigned long long)vals[i]);
        if(write_text(p,b))return -1;
    }
    barrier();
    h->cache_device=!cpu;
    event(&h->p,"cache_sync",cpu?"for_cpu_BIDIRECTIONAL":"for_device_BIDIRECTIONAL",h->arena.used);
    return 0;
}
static void write_words(Hardware *h,size_t off,const unsigned char *data,size_t n,uint32_t fill){
    volatile uint32_t *d=(volatile uint32_t *)((unsigned char *)h->dma_mem+off);
    for(size_t i=0;i<n/4;i++){
        uint32_t v=fill;
        if(data)memcpy(&v,data+4*i,4);
        d[i]=v;
    }
    barrier();
}
static void read_words(Hardware *h,size_t off,unsigned char *data,size_t n){
    const volatile uint32_t *s=(volatile uint32_t *)((const unsigned char *)h->dma_mem+off);
    barrier();
    for(size_t i=0;i<n/4;i++){
        uint32_t v=s[i];
        memcpy(data+4*i,&v,4);
    }
    barrier();
}
static int buffer_range(Hardware *h,const Buffer *b){
    if(b->off<64||b->off%64||b->off>h->arena.used||h->arena.used-b->off<64||b->rounded>h->arena.used-b->off-64||b->rounded%64||!b->bytes||b->bytes>b->rounded||b->bytes%4||b->phys!=h->arena.phys+b->off)return errorf("invalid buffer range %s",b->name);
    return 0;
}
int cache_sync_buffer(Hardware *hardware,const Buffer *buffer,int cpu){
    if(!hardware||!buffer||(cpu!=0&&cpu!=1)||buffer_range(hardware,buffer))return -1;
    const char *keys[]={"sync_offset","sync_size","sync_direction",cpu?"sync_for_cpu":"sync_for_device"};
    const uint64_t values[]={buffer->off-64,buffer->rounded+128,0,1};
    char path[PATH_MAX],value[64];
    for(unsigned index=0;index<4;index++){
        if(path_join(path,sizeof path,SYSUB,keys[index]))return -1;
        snprintf(value,sizeof value,"%llu",(unsigned long long)values[index]);
        if(write_text(path,value))return -1;
    }
    barrier();
    if(hardware->log){fprintf(hardware->log,"{\"event\":\"CACHE_RANGE_SYNC\",\"offset\":%zu,\"bytes\":%zu,\"for_cpu\":%s}\n",buffer->off-64,buffer->rounded+128,cpu?"true":"false");fflush(hardware->log);}
    return 0;
}
int buffer_upload(Hardware *h,const Buffer *b,const unsigned char *data,int fill){
    if(h->cache_device)return errorf("CPU upload while device owns DMA arena");
    if(buffer_range(h,b))return -1;
    write_words(h,b->off-64,NULL,64,0xa55ac33c);
    write_words(h,b->off,NULL,b->rounded,(uint32_t)fill*0x01010101u);
    if(data){
        write_words(h,b->off,data,b->bytes,0);
        const volatile uint32_t *verify=(const volatile uint32_t *)((const unsigned char *)h->dma_mem+b->off);
        for(size_t i=0;i<b->bytes/4;i++){
            uint32_t expected;
            memcpy(&expected,data+4*i,4);
            if(verify[i]!=expected)return errorf("DMA source CPU readback differs at %zu",4*i);
        }
    }
    if(data)event(&h->p,"SOURCE_CPU_READBACK_VERIFIED",b->name,b->bytes);
    write_words(h,b->off+b->rounded,NULL,64,0xa55ac33c);
    if(h->log)fprintf(h->log,"{\"event\":\"allocation\",\"name\":\"%s\",\"physical_address\":%u,\"offset\":%zu,\"valid_bytes\":%zu,\"capacity\":%zu,\"guard_bytes_each_side\":64}\n",b->name,b->phys,b->off,b->bytes,b->rounded);
    return 0;
}
int buffer_canaries(Hardware *h,const Buffer *b,int entire){
    if(h->cache_device)return errorf("CPU read while device owns DMA arena");
    if(buffer_range(h,b))return -1;
    unsigned char guard[64];
    for(int side=0;side<2;side++){
        read_words(h,side?b->off+b->rounded:b->off-64,guard,64);
        for(size_t i=0;i<64;i+=4){
            uint32_t v;
            memcpy(&v,guard+i,4);
            if(v!=0xa55ac33c){
                h->tainted=1;
                return errorf("canary modified %s %s +%zu",b->name,side?"suffix":"prefix",i);
            }
        }
    }
    if(entire){
        const volatile uint32_t *s=(volatile uint32_t *)((const unsigned char *)h->dma_mem+b->off);
        for(size_t i=0;i<b->rounded/4;i++)if(s[i]!=0x6d6d6d6d){
            h->tainted=1;
            return errorf("inactive B bank modified at byte %zu",4*i);
        }
    }
    return 0;
}
int buffer_download(Hardware *h,const Buffer *b,unsigned char *data,int entire){
    if(buffer_canaries(h,b,entire))return -1;
    read_words(h,b->off,data,b->bytes);
    return 0;
}
