#include "v2.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <time.h>
extern char **environ;
void dag_shared_record(const char *,const char *);
void dag_shared_operation(const char *,const char *,uint64_t,uint64_t,int) __attribute__((weak));
static uint64_t manager_ns(void){struct timespec value;if(clock_gettime(CLOCK_MONOTONIC,&value))return 0;return (uint64_t)value.tv_sec*1000000000ull+value.tv_nsec;}
int hardware_snapshot(Hardware *h,const char *name){
    event(&h->p,"snapshot",name,now_ms());
    for(unsigned space=0;space<3;space++){
        const unsigned offsets[]={
            0,4,0x18,0x28,0x30,0x34,0x48,0x58
        };
        unsigned n=space==0?8:space==1?4:2;
        for(unsigned i=0;i<n;i++)h->p.bus.read(h->p.bus.opaque,space,space==0?offsets[i]:i*4);
    }
    if(h->p.fault)return -1;
    for(unsigned off=0xc4;off<=0xec;off+=4){
        uint32_t v;
        if(cfg(&h->p,off,0,0,&v))return -1;
    }
    return 0;
}
/* Resolve the root and file independently: /lib itself may alias /usr/lib.
 * The kernel receives a relative request, never the canonical absolute path. */
int firmware_request_name(const char *root,const char *file,char *request,size_t capacity){
    char resolved_root[PATH_MAX],resolved_file[PATH_MAX];
    struct stat st;
    if(!request||!capacity)return errorf("firmware request buffer is empty");
    request[0]=0;
    if(!realpath(root,resolved_root))return errorf("resolve firmware root %s: %s",root,strerror(errno));
    if(stat(resolved_root,&st)||!S_ISDIR(st.st_mode))return errorf("firmware root is not a directory: %s",root);
    /* Preserve the existing no-final-symlink policy of the SHA reader. */
    if(lstat(file,&st)||!S_ISREG(st.st_mode))return errorf("firmware file is not regular: %s",file);
    if(!realpath(file,resolved_file))return errorf("resolve firmware file %s: %s",file,strerror(errno));
    size_t prefix=strlen(resolved_root);
    if(prefix<2||strncmp(resolved_file,resolved_root,prefix)||resolved_file[prefix]!='/')return errorf("firmware file resolves outside kernel firmware root: file=%s root=%s",resolved_file,resolved_root);
    const char *relative=resolved_file+prefix+1;
    if(!safe_relative(relative))return errorf("invalid kernel firmware relative request: %s",relative);
    if(strlen(relative)>=capacity)return errorf("kernel firmware request is too long");
    memcpy(request,relative,strlen(relative)+1);
    return 0;
}
int firmware_precheck(const Dataset *data,const char *directory,FILE *log){
    for(int i=0;i<5;i++){
        char file[PATH_MAX],request[PATH_MAX],kernel_file[PATH_MAX],canonical[PATH_MAX];
        const Bit *b=&data->bits[i];
        if(path_join(file,sizeof file,directory,b->filename)||check_file(file,b->bytes,b->sha)||firmware_request_name("/lib/firmware",file,request,sizeof request)||path_join(kernel_file,sizeof kernel_file,"/lib/firmware",request)||check_file(kernel_file,b->bytes,b->sha))return -1;
        if(!realpath(file,canonical))return errorf("firmware changed during precheck: %s",file);
        if(log){
            fputs("{\"event\":\"FIRMWARE_RESOLUTION_SHA_PASS\",\"configured_file\":",log);
            json_quote(log,file);
            fputs(",\"canonical_file\":",log);
            json_quote(log,canonical);
            fputs(",\"kernel_request\":",log);
            json_quote(log,request);
            fprintf(log,",\"sha256\":\"%s\",\"hardware_action\":false}\n",b->sha);
        }
    }
    return 0;
}
static uint32_t status(Hardware *h){
    return h->p.bus.read(h->p.bus.opaque,1,8);
}
static int gate(Hardware *h,int run,int stream,int writer,int q){
    return control(&h->p,h->p.control&3,0,run,stream,writer,q,0);
}
static int await_manager(Hardware *h,const char *firmware){
    char executable[PATH_MAX];
    ssize_t length=readlink("/proc/self/exe",executable,sizeof executable-1);
    if(length<=0||length>=(ssize_t)sizeof executable-1)return errorf("resolve FPGA Manager loader directory");
    executable[length]=0;char *basename=strrchr(executable,'/');
    if(!basename||(size_t)(basename-executable)+sizeof "/fpga_manager_loader">sizeof executable)return errorf("FPGA Manager loader path too long");
    strcpy(basename+1,"fpga_manager_loader");
    int telemetry[2];if(pipe2(telemetry,O_CLOEXEC|O_NONBLOCK))return errorf("FPGA Manager telemetry pipe");
    posix_spawn_file_actions_t actions;
    int action_error=posix_spawn_file_actions_init(&actions);
    if(action_error){close(telemetry[0]);close(telemetry[1]);return errorf("FPGA Manager spawn actions");}
    action_error=posix_spawn_file_actions_adddup2(&actions,telemetry[1],STDOUT_FILENO);
    if(!action_error)action_error=posix_spawn_file_actions_addclose(&actions,telemetry[0]);
    if(action_error){posix_spawn_file_actions_destroy(&actions);close(telemetry[0]);close(telemetry[1]);return errorf("FPGA Manager spawn redirection");}
    char *arguments[]={executable,"/sys/class/fpga_manager/fpga0/firmware",(char *)firmware,"--timing-stdout",NULL};
    pid_t pid;
    dag_shared_record("CONFIG_MANAGER_SPAWN_BEGIN",firmware);
    uint64_t spawning=manager_ns();
    int spawned=posix_spawn(&pid,executable,&actions,NULL,arguments,environ);
    posix_spawn_file_actions_destroy(&actions);close(telemetry[1]);
    if(dag_shared_operation)dag_shared_operation("CONFIG_POSIX_SPAWN",firmware,spawning,manager_ns(),spawned);
    if(spawned){close(telemetry[0]);return errorf("spawn FPGA Manager loader: %s",strerror(spawned));}
    dag_shared_record("CONFIG_MANAGER_SPAWN_RETURNED",firmware);
    int ws=0;
    uint64_t end=now_ms()+h->p.timeout;
    for(;;){
        pid_t r=waitpid(pid,&ws,WNOHANG);
        if(r==pid)break;
        if(r<0&&errno==EINTR)continue;
        if(r<0){close(telemetry[0]);return errorf("wait FPGA Manager child");}
        if(interrupted||now_ms()>=end){
            kill(pid,SIGKILL);
            /* Do not block on an uninterruptible kernel write. */
            waitpid(pid,&ws,WNOHANG);
            close(telemetry[0]);
            return errorf("FPGA Manager write timed out; system recovery required");
        }
        pause_us(1000);
    }
    char timing[256];ssize_t amount=read(telemetry[0],timing,sizeof timing-1);close(telemetry[0]);
    if(amount>0){timing[amount]=0;unsigned long long opened,beginning,ending,closed;int code;
        if(sscanf(timing,"FMW1 %llu %llu %llu %llu %d",&opened,&beginning,&ending,&closed,&code)==5&&
           opened&&opened<=beginning&&beginning<=ending&&ending<=closed&&dag_shared_operation){
            dag_shared_operation("CONFIG_SYSFS_OPEN",firmware,opened,beginning,code);
            dag_shared_operation("CONFIG_SYSFS_WRITE",firmware,beginning,ending,code);
            dag_shared_operation("CONFIG_SYSFS_CLOSE",firmware,ending,closed,code);
        }
    }
    if(dag_shared_operation)dag_shared_operation("CONFIG_CHILD_WAIT_ENVELOPE",firmware,spawning,manager_ns(),ws);
    if(!WIFEXITED(ws)||WEXITSTATUS(ws))return errorf("FPGA Manager firmware store failed");
    dag_shared_record("CONFIG_MANAGER_WRITE_COMPLETE",firmware);
    char state[128];
    do{
        if(read_text("/sys/class/fpga_manager/fpga0/state",state,sizeof state))return errorf("read FPGA Manager state");
        if(!strcmp(state,"operating"))return 0;
        if(strstr(state,"error"))return errorf("FPGA Manager state %s",state);
        if(interrupted)break;
        pause_us(1000);
    }
    while(now_ms()<end);
    return errorf("FPGA Manager operating timeout");
}
static int writer_safe(Hardware *h){
    uint32_t st,e,a,b,d;
    if(cfg(&h->p,0xc4,0,0,&st)||cfg(&h->p,0xc8,0,0,&e)||cfg(&h->p,0xcc,0,0,&a)||cfg(&h->p,0xd0,0,0,&b)||cfg(&h->p,0xd4,0,0,&d))return -1;
    return (st&0xbu)==0xbu&&!(st&0x114)&&!e&&!d&&a==b?0:errorf("Writer not PR-safe: C4=%08x C8=%08x CC=%u D0=%u D4=%u",st,e,a,b,d);
}
int dag_shared_transfer_only(Hardware *hardware,const Bit *bit,const char *root){
    char file[PATH_MAX],request[PATH_MAX],kernel[PATH_MAX],flags[32];
    if(!bit||bit->rp!=0||path_join(file,sizeof file,root,bit->filename)||check_file(file,bit->bytes,bit->sha)||
       firmware_request_name("/lib/firmware",file,request,sizeof request)||path_join(kernel,sizeof kernel,"/lib/firmware",request)||
       check_file(kernel,bit->bytes,bit->sha)||read_text("/sys/class/fpga_manager/fpga0/flags",flags,sizeof flags)||
       (strcmp(flags,"1")&&strcmp(flags,"0x1")&&strcmp(flags,"00000001")))return -1;
    return await_manager(hardware,request);
}
int dag_shared_load_partial(Hardware *h,const Bit *b,const Options *o){
    char path[PATH_MAX],firm[PATH_MAX],request[PATH_MAX],kernel_file[PATH_MAX];
    dag_shared_record("CONFIG_LOAD_PRECHECK",b->filename);
    if(!h->clean||!h->input_drained||h->p.fault||h->tainted||dma_quiet(&h->p)||writer_safe(h))return errorf("PR refused: unfinished/unknown DMA, CDC, mailbox or Writer ledger");
    if(wait_gpio(&h->p,0x3c84,0x3c84))return -1;
    if(path_join(path,sizeof path,o->bitstreams,b->filename)||check_file(path,b->bytes,b->sha)||path_join(firm,sizeof firm,o->firmware,b->filename)||check_file(firm,b->bytes,b->sha))return -1;
    if(firmware_request_name("/lib/firmware",firm,request,sizeof request)||path_join(kernel_file,sizeof kernel_file,"/lib/firmware",request)||check_file(kernel_file,b->bytes,b->sha))return -1;
    if(h->log){
        fputs("{\"event\":\"firmware_request\",\"name\":",h->log);
        json_quote(h->log,request);
        fputs("}\n",h->log);
    }
    uint32_t low=h->p.shadow&7u,guard=h->p.bus.read(h->p.bus.opaque,2,0),ctl=h->p.control,kind=(status(h)>>8)&3,cc,d0;
    dag_shared_record("CONFIG_SNAPSHOT_BEGIN",b->filename);
    if(cfg(&h->p,0xcc,0,0,&cc)||cfg(&h->p,0xd0,0,0,&d0)||hardware_snapshot(h,"before_PR"))return -1;
    if(b->rp==0){
        dag_shared_record("CONFIG_RP0_ISOLATE_BEGIN",b->filename);
        if(h->p.bus.write(h->p.bus.opaque,2,0,0))return -1;
        h->p.shadow&=~4u;
        if(h->p.bus.write(h->p.bus.opaque,1,0,h->p.shadow)||wait_gpio(&h->p,1,0))return -1;
    }
    else{
        if(gate(h,!!(ctl&8),!!(ctl&16),!!(ctl&32),1)||wait_gpio(&h->p,(1u<<7)|(1u<<2)|(1u<<10)|(1u<<11)|(1u<<12),(1u<<7)|(1u<<2)|(1u<<10)|(1u<<11)|(1u<<12))||gate(h,0,0,0,1)||wait_gpio(&h->p,2,2))return -1;
    }
    h->clean=0;
    dag_shared_record("CONFIG_ISOLATED",b->filename);
    uint64_t start=now_ms();
    event(&h->p,"LOAD_BEGIN",b->filename,b->bytes);
    char flags[32];
    if(read_text("/sys/class/fpga_manager/fpga0/flags",flags,sizeof flags)||
       (strcmp(flags,"1")&&strcmp(flags,"0x1")&&strcmp(flags,"00000001"))||await_manager(h,request))return -1;
    event(&h->p,"LOAD_PASS",b->filename,now_ms()-start);
    dag_shared_record("CONFIG_MANAGER_OPERATING",b->filename);
    fprintf(h->log,"{\"event\":\"bitstream_identity\",\"rp\":%d,\"kind\":\"%s\",\"sha256\":\"%s\"}\n",b->rp,b->kind,b->sha);
    h->loaded[b->rp]=1;
    strcpy(h->loaded_sha[b->rp],b->sha);
    if(b->rp){
        h->rp1_kind=!strcmp(b->kind,"bypass")?0:!strcmp(b->kind,"m2")?1:2;
        if((h->p.shadow&7u)!=low||(h->p.bus.read(h->p.bus.opaque,1,0)&7u)!=low||h->p.bus.read(h->p.bus.opaque,2,0)!=guard)return errorf("RP1 PR modified non-target RP0 control");
    }
    else{
        h->rp0_kind=!strcmp(b->kind,"fft");
        uint32_t a,d;
        if(h->p.control!=ctl||((status(h)>>8)&3)!=kind||cfg(&h->p,0xcc,0,0,&a)||cfg(&h->p,0xd0,0,0,&d)||a!=cc||d!=d0)return errorf("RP0 PR modified non-target RP1 state");
    }
    h->clean=1;
    return hardware_snapshot(h,"after_LOAD_not_INIT");
}
int recover_writer(Hardware *h){
    if(!h->input_drained||h->p.active||h->p.fault||h->tainted)return errorf("recovery refused: input CDC consumption cannot be proven");
    if(dma_quiet(&h->p)||wait_gpio(&h->p,(1u<<12)|(1u<<13),(1u<<12)|(1u<<13))||gate(h,0,0,0,1)||cfg_write(&h->p,0xc0,2))return -1;
    uint64_t end=now_ms()+h->p.timeout;
    uint32_t st,d;
    do{
        if(cfg(&h->p,0xc4,0,0,&st)||cfg(&h->p,0xd4,0,0,&d))return -1;
        if((st&3)==3&&!(st&0x110)&&!d)break;
        if(interrupted)break;
        pause_us(100);
    }
    while(now_ms()<end);
    if((st&3)!=3||st&0x110||d)return errorf("Writer recovery timed out waiting AXI B responses; full system recovery required");
    if(cfg_write(&h->p,0xc0,1)||cfg_expect(&h->p,0xc8,0)||wait_gpio(&h->p,2,2)||writer_safe(h))return -1;
    h->clean=1;
    event(&h->p,"RECOVERY_CANCELLED_FRAME","not a numeric PASS",st);
    return 0;
}
