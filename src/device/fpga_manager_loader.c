#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

int main(int argc,char **argv){
    if(argc!=3||!argv[2][0]||!strcmp(argv[2],".")||!strcmp(argv[2],"..")||
       strspn(argv[2],"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")!=strlen(argv[2]))return 2;
    int descriptor=open(argv[1],O_WRONLY|O_CLOEXEC|O_NOFOLLOW);
    if(descriptor<0)return 3;
    size_t length=strlen(argv[2]),written=0;
    while(written<length){
        ssize_t amount=write(descriptor,argv[2]+written,length-written);
        if(amount<0&&errno==EINTR)continue;
        if(amount<=0){close(descriptor);return 4;}
        written+=(size_t)amount;
    }
    return close(descriptor)?5:0;
}
