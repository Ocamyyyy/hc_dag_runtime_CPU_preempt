#define _GNU_SOURCE
#include "csa_layout.h"
#include "ffttest.h"
#include <sys/stat.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
extern void hc_cpu_checkpoint(void) __attribute__((weak));

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1U << 0)
#endif

static int mul_u64(uint64_t a,uint64_t b,uint64_t *v){
 if(a&&b>UINT64_MAX/a)return -1;
 *v=a*b;return 0;
}
static int add_u64(uint64_t a,uint64_t b,uint64_t *v){
 if(b>UINT64_MAX-a)return -1;
 *v=a+b;return 0;
}
static int geometry(const struct csa_layout_geometry *g,uint64_t *in_bytes,uint64_t *out_bytes){
 uint64_t n,span;
 if(!g||!g->n_az||!g->n_rg||!g->n_rg_hw||
    add_u64(g->left_pad,g->n_rg,&span)||add_u64(span,g->right_pad,&span)||span!=g->n_rg_hw||
    mul_u64(g->n_az,g->n_rg,&n)||mul_u64(n,4,in_bytes)||
    mul_u64(g->n_az,g->n_rg_hw,&n)||mul_u64(n,4,out_bytes)||
    *in_bytes>INT64_MAX||*out_bytes>INT64_MAX)return -1;
 return 0;
}
static int xpread(int fd,void *buf,size_t count,uint64_t offset){
 unsigned char *p=buf;size_t done=0;
 while(done<count){
  ssize_t n=pread(fd,p+done,count-done,(off_t)(offset+done));
  if(n<0&&errno==EINTR)continue;
  if(n<0)return -1;
  if(!n){errno=EIO;return -1;}
  done+=(size_t)n;
 }
 return 0;
}
static int xpwrite(int fd,const void *buf,size_t count,uint64_t offset){
 const unsigned char *p=buf;size_t done=0;
 while(done<count){
  ssize_t n=pwrite(fd,p+done,count-done,(off_t)(offset+done));
  if(n<0&&errno==EINTR)continue;
  if(n<0)return -1;
  if(!n){errno=EIO;return -1;}
  done+=(size_t)n;
 }
 return 0;
}
static int prepare_output(int fd,uint64_t bytes){
 if(ftruncate(fd,0)||ftruncate(fd,(off_t)bytes))return -1;
 int e=posix_fallocate(fd,0,(off_t)bytes);
 if(e&&e!=EOPNOTSUPP&&e!=ENOSYS){errno=e;return -1;}
 return 0;
}
int csa_layout_transform_fds(int input_fd,int output_fd,const struct csa_layout_geometry *g,int inverse){
 uint64_t in_bytes,out_bytes;uint32_t tile[CSA_LAYOUT_TILE][CSA_LAYOUT_TILE];
 if(input_fd<0||output_fd<0||geometry(g,&in_bytes,&out_bytes)){errno=EINVAL;return -1;}
 struct stat st;if(fstat(input_fd,&st)||!S_ISREG(st.st_mode)||st.st_size<0||
    (uint64_t)st.st_size!=(inverse?out_bytes:in_bytes)){errno=EINVAL;return -1;}
 uint64_t target=inverse?in_bytes:out_bytes;
 if(prepare_output(output_fd,target))return -1;
 for(uint32_t az0=0;az0<g->n_az;az0+=CSA_LAYOUT_TILE){
  if(hc_cpu_checkpoint)hc_cpu_checkpoint();
  uint32_t rows=g->n_az-az0;if(rows>CSA_LAYOUT_TILE)rows=CSA_LAYOUT_TILE;
  for(uint32_t rg0=0;rg0<g->n_rg;rg0+=CSA_LAYOUT_TILE){
   uint32_t cols=g->n_rg-rg0;if(cols>CSA_LAYOUT_TILE)cols=CSA_LAYOUT_TILE;
   if(!inverse){
    for(uint32_t c=0;c<cols;c++){
     uint64_t word=(uint64_t)(rg0+c)*g->n_az+az0;
     if(xpread(input_fd,&tile[c][0],(size_t)rows*4,word*4))return -1;
    }
    for(uint32_t r=0;r<rows;r++){
     uint32_t row[CSA_LAYOUT_TILE];
     for(uint32_t c=0;c<cols;c++)row[c]=tile[c][r];
     uint64_t word=(uint64_t)(az0+r)*g->n_rg_hw+g->left_pad+rg0;
     if(xpwrite(output_fd,row,(size_t)cols*4,word*4))return -1;
    }
   }else{
    for(uint32_t r=0;r<rows;r++){
     uint64_t word=(uint64_t)(az0+r)*g->n_rg_hw+g->left_pad+rg0;
     if(xpread(input_fd,&tile[r][0],(size_t)cols*4,word*4))return -1;
    }
    for(uint32_t c=0;c<cols;c++){
     uint32_t column[CSA_LAYOUT_TILE];
     for(uint32_t r=0;r<rows;r++)column[r]=tile[r][c];
     uint64_t word=(uint64_t)(rg0+c)*g->n_az+az0;
     if(xpwrite(output_fd,column,(size_t)rows*4,word*4))return -1;
    }
   }
  }
 }
 return 0;
}
