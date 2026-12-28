/* Packet layout and integer IoU arithmetic from RPTest/b1/src/numeric.c. */
#include "nms.h"
#include <string.h>
uint32_t dag_le32(const unsigned char *p){return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static void put32(unsigned char *p,uint32_t x){for(unsigned i=0;i<4;i++)p[i]=(unsigned char)(x>>(i*8));}
static uint64_t area(const DagNmsBox *b){return (uint64_t)(b->x1-b->x0)*(b->y1-b->y0);}
static int valid(const DagNmsBox *b,size_t n){
 if(!b||!n||n>DAG_NMS_MAX)return -1;
 for(size_t i=0;i<n;i++)if(b[i].x1<b[i].x0||b[i].y1<b[i].y0||area(b+i)>0x7fffff)return -1;
 return 0;
}
int dag_nms_oracle(const DagNmsBox *b,size_t n,uint32_t *mask){
 if(!mask||valid(b,n))return -1;
 memset(mask,0,4*((n+31)/32));
 for(size_t i=0;i<n;i++){
  int keep=1;
  for(size_t j=0;j<i;j++)if((mask[j/32]&(1u<<(j%32)))&&b[j].cls==b[i].cls){
   unsigned x0=b[j].x0>b[i].x0?b[j].x0:b[i].x0,y0=b[j].y0>b[i].y0?b[j].y0:b[i].y0;
   unsigned x1=b[j].x1<b[i].x1?b[j].x1:b[i].x1,y1=b[j].y1<b[i].y1?b[j].y1:b[i].y1;
   uint64_t inter=x1>x0&&y1>y0?(uint64_t)(x1-x0)*(y1-y0):0;
   uint64_t uni=area(b+i)+area(b+j)-inter;
   if(inter>((uni*DAG_NMS_Q15)>>15)){keep=0;break;}
  }
  if(keep)mask[i/32]|=1u<<(i%32);
 }
 return 0;
}
int dag_nms_encode(const DagNmsBox *b,size_t n,uint32_t seq,unsigned char *p,size_t bytes){
 if(valid(b,n)||!p||bytes!=24+12*n)return -1;
 uint32_t header[]={0x4e4d5331,seq,(uint32_t)n,DAG_NMS_Q15,0,0};
 for(unsigned i=0;i<6;i++)put32(p+4*i,header[i]);
 for(size_t i=0;i<n;i++){
  put32(p+24+12*i,(uint32_t)b[i].y0<<16|b[i].x0);
  put32(p+28+12*i,(uint32_t)b[i].y1<<16|b[i].x1);
  put32(p+32+12*i,b[i].cls);
 }
 return 0;
}
int dag_nms_header(const unsigned char *p,size_t bytes,size_t n,uint32_t seq){
 if(!p||!n||n>DAG_NMS_MAX||bytes!=32+4*((n+31)/32))return -1;
 uint32_t h[]={0x4e4d5231,seq,0,(uint32_t)n,(uint32_t)((n+31)/32),(uint32_t)(6+3*n),0x4e4d1001,0};
 for(unsigned i=0;i<8;i++)if(dag_le32(p+4*i)!=h[i])return -1;
 if(n%32 && (dag_le32(p+bytes-4)>>(n%32)))return -1;
 return 0;
}
