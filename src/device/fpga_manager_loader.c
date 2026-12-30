#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

static uint64_t monotonic_ns(void){
    struct timespec value;
    if(clock_gettime(CLOCK_MONOTONIC,&value))return 0;
    return (uint64_t)value.tv_sec*1000000000ull+(uint64_t)value.tv_nsec;
}

int main(int argc,char **argv){
    if((argc!=3&&(argc!=4||strcmp(argv[3],"--timing-stdout")))||!argv[2][0]||!strcmp(argv[2],".")||!strcmp(argv[2],"..")||
       strspn(argv[2],"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")!=strlen(argv[2]))return 2;
    uint64_t opened=monotonic_ns();
    int descriptor=open(argv[1],O_WRONLY|O_CLOEXEC|O_NOFOLLOW);
    if(descriptor<0)return 3;
    uint64_t beginning=monotonic_ns();
    size_t length=strlen(argv[2]),written=0;
    while(written<length){
        ssize_t amount=write(descriptor,argv[2]+written,length-written);
        if(amount<0&&errno==EINTR)continue;
        if(amount<=0){close(descriptor);return 4;}
        written+=(size_t)amount;
    }
    uint64_t ending=monotonic_ns();
    int result=close(descriptor)?5:0;
    uint64_t closed=monotonic_ns();
    if(argc==4&&printf("FMW1 %llu %llu %llu %llu %d\n",(unsigned long long)opened,
       (unsigned long long)beginning,(unsigned long long)ending,(unsigned long long)closed,result)<0)return 6;
    return result;
}
