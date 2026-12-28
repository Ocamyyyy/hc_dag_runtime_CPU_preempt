#include "b1.h"
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
static int relevant(const char *s){
    return strstr(s,"/dev/mem")||strstr(s,"udmabuf")||strstr(s,"/dev/uio")||strstr(s,"libaxiql")||strstr(s,"libicraft")||strstr(s,"libcustomop");
}
int b1_maintenance_clients(FILE *log){
    DIR *d=opendir("/proc");if(!d)return errorf("MAINTENANCE_PROC_INVENTORY_UNAVAILABLE");
    struct dirent *e;unsigned count=0;int rc=0;
    while((e=readdir(d))){
        char *end;long pid=strtol(e->d_name,&end,10);
        if(!*e->d_name||*end||pid<=0||pid==(long)getpid())continue;
        if(++count>4096){rc=errorf("MAINTENANCE_PROCESS_LIMIT");break;}
        char path[PATH_MAX],buf[8192];
        if(snprintf(path,sizeof path,"/proc/%ld/maps",pid)>=(int)sizeof path){rc=-1;break;}
        /* The pinned executable forks a watchdog before opening hardware.
         * Its parent maps the same Icraft libraries but submits no work.
         * Exempt only that identical-executable parent from the library test;
         * still inspect all of its device descriptors below. */
        int watchdog=0;
        if(pid==(long)getppid()){
            struct stat own,parent;char exe[128];
            snprintf(exe,sizeof exe,"/proc/%ld/exe",pid);
            watchdog=!stat("/proc/self/exe",&own)&&!stat(exe,&parent)&&own.st_dev==parent.st_dev&&own.st_ino==parent.st_ino;
        }
        FILE *maps=fopen(path,"r");
        if(maps){
            while(fgets(buf,sizeof buf,maps))if(!watchdog&&relevant(buf)){if(log)fprintf(log,"{\"event\":\"MAINTENANCE_CLIENT_BLOCKER\",\"pid\":%ld,\"kind\":\"mapped runtime or hardware\"}\n",pid);rc=-1;break;}
            fclose(maps);
        }else if(errno!=ENOENT&&errno!=ESRCH){rc=errorf("cannot inspect process maps pid=%ld",pid);break;}
        snprintf(path,sizeof path,"/proc/%ld/fd",pid);DIR *fds=opendir(path);
        if(!fds){if(errno!=ENOENT&&errno!=ESRCH)rc=errorf("cannot inspect process descriptors pid=%ld",pid);if(rc)break;continue;}
        struct dirent *fd;
        while((fd=readdir(fds))){
            if(fd->d_name[0]=='.')continue;
            char link[PATH_MAX];int n=snprintf(link,sizeof link,"%s/%s",path,fd->d_name);
            if(n<0||(size_t)n>=sizeof link){rc=-1;break;}
            ssize_t len=readlink(link,buf,sizeof buf-1);if(len<0)continue;buf[len]=0;
            if(relevant(buf)){if(log)fprintf(log,"{\"event\":\"MAINTENANCE_CLIENT_BLOCKER\",\"pid\":%ld,\"kind\":\"hardware descriptor\"}\n",pid);rc=-1;break;}
        }
        closedir(fds);if(rc)break;
    }
    closedir(d);
    return rc?errorf("MAINTENANCE_OTHER_CLIENT: stop its new submissions and wait its real completion; no automatic kill/unbind"):0;
}
