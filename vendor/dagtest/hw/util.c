#include "v2.h"
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
static char err[1024];
static FILE *errors;
void error_sink(FILE *f){
    errors=f;
}
volatile sig_atomic_t interrupted;
int errorf(const char *fmt,...){
    va_list a;
    va_start(a,fmt);
    vsnprintf(err,sizeof err,fmt,a);
    va_end(a);
    fprintf(stderr,"ERROR: %s\n",err);
    if(errors){
        fputs("{\"event\":\"ERROR\",\"reason\":",errors);
        json_quote(errors,err);
        fputs("}\n",errors);
        fflush(errors);
    }
    return -1;
}
const char *last_error(void){
    return err;
}
uint64_t now_ms(void){
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000+(unsigned long)t.tv_nsec/1000000;
}
void pause_us(unsigned us){
    struct timespec t={
        us/1000000,(long)(us%1000000)*1000
    };
    while(nanosleep(&t,&t)&&errno==EINTR&&!interrupted){
    }
}
int read_text(const char *p,char *b,size_t cap){
    int f=open(p,O_RDONLY|O_CLOEXEC);
    if(f<0)return -1;
    ssize_t n=read(f,b,cap-1);
    int saved=errno;
    close(f);
    errno=saved;
    if(n<0)return -1;
    b[n]=0;
    while(n>0&&(b[n-1]=='\n'||b[n-1]=='\r'))b[--n]=0;
    return 0;
}
int read_num(const char *p,uint64_t *v){
    char s[128],*e;
    if(read_text(p,s,sizeof s))return -1;
    errno=0;
    unsigned long long n=strtoull(s,&e,0);
    if(errno||e==s||*e)return -1;
    *v=n;
    return 0;
}
int write_text(const char *p,const char *v){
    int f=open(p,O_WRONLY|O_CLOEXEC);
    if(f<0)return errorf("open %s: %s",p,strerror(errno));
    size_t n=strlen(v);
    ssize_t r=write(f,v,n);
    int saved=errno;
    int c=close(f);
    errno=saved;
    if(r!=(ssize_t)n||c)return errorf("write %s: %s",p,strerror(errno));
    return 0;
}
int file_read(const char *p,unsigned char **b,size_t *n){
    *b=NULL;
    *n=0;
    struct stat st;
    int f=open(p,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(f<0)return errorf("open %s: %s",p,strerror(errno));
    if(fstat(f,&st)||!S_ISREG(st.st_mode)||st.st_size<0||st.st_size>64*1024*1024){
        close(f);
        return errorf("invalid file size/type: %s",p);
    }
    *n=(size_t)st.st_size;
    *b=malloc(*n+1);
    if(!*b){
        close(f);
        return errorf("allocate file");
    }
    size_t at=0;
    while(at<*n){
        ssize_t k=read(f,*b+at,*n-at);
        if(k<=0){
            free(*b);
            *b=NULL;
            *n=0;
            close(f);
            return errorf("short read %s",p);
        }
        at+=(size_t)k;
    }
    (*b)[*n]=0;
    close(f);
    return 0;
}
int file_save(const char *p,const void *b,size_t n){
    int f=open(p,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0644);
    if(f<0)return errorf("create %s: %s",p,strerror(errno));
    size_t at=0;
    while(at<n){
        ssize_t k=write(f,(const char *)b+at,n-at);
        if(k<=0){
            close(f);
            return errorf("write %s",p);
        }
        at+=(size_t)k;
    }
    int r=fsync(f);
    if(close(f))r=-1;
    return r?errorf("fsync %s",p):0;
}
int path_join(char *b,size_t n,const char *a,const char *s){
    int k=snprintf(b,n,"%s/%s",a,s);
    return k<0||(size_t)k>=n?errorf("path too long"):0;
}
int safe_relative(const char *p){
    if(!*p||*p=='/'||strchr(p,'\\'))return 0;
    for(const char *q=p;*q;){
        const char *e=strchr(q,'/');
        size_t n=e?(size_t)(e-q):strlen(q);
        if(!n||(n==1&&q[0]=='.')||(n==2&&!strncmp(q,"..",2)))return 0;
        if(!e)break;
        q=e+1;
    }
    return 1;
}
int sha256_file(const char *p,char out[65],uint64_t *len){
    struct stat st;
    int f=open(p,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(f<0)return errorf("SHA open %s: %s",p,strerror(errno));
    if(fstat(f,&st)||!S_ISREG(st.st_mode)){
        close(f);
        return errorf("SHA not regular: %s",p);
    }
    if(len)*len=(uint64_t)st.st_size;
    int r=sha256_fd(f,out);
    struct stat after;
    if(!r&&(fstat(f,&after)||after.st_size!=st.st_size||after.st_mtim.tv_sec!=st.st_mtim.tv_sec||after.st_mtim.tv_nsec!=st.st_mtim.tv_nsec))r=-1;
    close(f);
    return r?errorf("SHA read failed or file changed during hashing: %s",p):0;
}
int check_file(const char *p,uint64_t n,const char *sha){
    char actual[65];
    uint64_t size;
    if(strlen(sha)!=64)return errorf("invalid SHA: %s",p);
    if(sha256_file(p,actual,&size))return -1;
    return size!=n||strcasecmp(sha,actual)?errorf("SHA/size mismatch %s: %llu %s",p,(unsigned long long)size,actual):0;
}
void json_quote(FILE *f,const char *s){
    fputc('"',f);
    for(const unsigned char *p=(const unsigned char *)s;*p;p++){
        if(*p=='"'||*p=='\\'){
            fputc('\\',f);
            fputc(*p,f);
        }
        else if(*p<32)fprintf(f,"\\u%04x",*p);
        else fputc(*p,f);
    }
    fputc('"',f);
}
int alloc_buffer(Allocator *a,Buffer *b,const char *name,size_t n){
    if(a->used>a->size||a->used>SIZE_MAX-63||!n||n>DMA_LIMIT||n%4||a->phys%64||a->size>HP_LIMIT||a->phys>=HP_LIMIT||a->size>HP_LIMIT-a->phys)return errorf("invalid DMA arena/length");
    size_t rounded=(n+63)&~(size_t)63;
    size_t start=(a->used+63)&~(size_t)63;
    if(start>a->size||rounded+128>a->size-start)return errorf("DMA allocation exceeds capacity");
    memset(b,0,sizeof *b);
    b->off=start+64;
    b->bytes=n;
    b->rounded=rounded;
    b->phys=(uint32_t)(a->phys+b->off);
    snprintf(b->name,sizeof b->name,"%s",name);
    a->used=start+128+rounded;
    return 0;
}
int check_allocator(const Allocator *a,const Buffer *b,size_t n){
    for(size_t i=0;i<n;i++){
        if(b[i].off<64||b[i].off%64||b[i].off>a->size||a->size-b[i].off<64||b[i].rounded>a->size-b[i].off-64||b[i].rounded%64||!b[i].bytes||b[i].bytes>b[i].rounded||b[i].bytes%4||b[i].phys!=a->phys+b[i].off)return errorf("allocation invalid %s",b[i].name);
        for(size_t j=0;j<i;j++)if(b[i].off-64<b[j].off+b[j].rounded+64&&b[j].off-64<b[i].off+b[i].rounded+64)return errorf("overlapping buffers");
    }
    return 0;
}
