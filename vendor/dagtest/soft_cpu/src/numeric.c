#include "b1.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
extern void hc_cpu_checkpoint(void) __attribute__((weak));
uint32_t b1_le32(const unsigned char *p){
    return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}
void b1_put32(unsigned char *p,uint32_t v){
    for(unsigned i=0;i<4;i++)p[i]=(unsigned char)(v>>(8*i));
}
static uint64_t area(const B1Box *b){
    return (uint64_t)(b->x1-b->x0)*(b->y1-b->y0);
}
static int boxes_ok(const B1Box *b,size_t n,unsigned t,int all){
    if(!b||!n||n>B1_NMS_MAX||t>32768||(all!=0&&all!=1))return errorf("NMS count/threshold/class mode invalid");
    for(size_t i=0;i<n;i++)if(b[i].x1<b[i].x0||b[i].y1<b[i].y0||area(b+i)>0x7fffff)return errorf("NMS geometry invalid at %zu",i);
    return 0;
}
int b1_nms_oracle(const B1Box *b,size_t n,unsigned t,int all,uint32_t *m){
    if(!m||boxes_ok(b,n,t,all))return -1;
    memset(m,0,4*((n+31)/32));
    for(size_t i=0;i<n;i++){
        if(hc_cpu_checkpoint)hc_cpu_checkpoint();
        int keep=1;
        for(size_t j=0;j<i;j++){
        if(j%256==0&&hc_cpu_checkpoint)hc_cpu_checkpoint();
        if((m[j/32]&(1u<<(j%32)))&&(all||b[j].cls==b[i].cls)){
            unsigned x0=b[j].x0>b[i].x0?b[j].x0:b[i].x0,y0=b[j].y0>b[i].y0?b[j].y0:b[i].y0;
            unsigned x1=b[j].x1<b[i].x1?b[j].x1:b[i].x1,y1=b[j].y1<b[i].y1?b[j].y1:b[i].y1;
            uint64_t inter=(x1>x0&&y1>y0)?(uint64_t)(x1-x0)*(y1-y0):0;
            uint64_t uni=area(b+i)+area(b+j)-inter;
            if(inter>((uni*t)>>15)){
                keep=0;
                break;
            }
        }
        }
        if(keep)m[i/32]|=1u<<(i%32);
    }
    return 0;
}
int b1_nms_encode(const B1Box *b,size_t n,unsigned t,int all,uint32_t seq,unsigned char *p,size_t cap){
    if(boxes_ok(b,n,t,all)||!p||cap!=24+12*n)return errorf("NMS input capacity mismatch");
    uint32_t h[]={
        0x4e4d5331,seq,(uint32_t)n,t,(uint32_t)all,0
    };
    for(unsigned i=0;i<6;i++)b1_put32(p+4*i,h[i]);
    for(size_t i=0;i<n;i++){
        b1_put32(p+24+12*i,(uint32_t)b[i].y0<<16|b[i].x0);
        b1_put32(p+28+12*i,(uint32_t)b[i].y1<<16|b[i].x1);
        b1_put32(p+32+12*i,b[i].cls);
    }
    return 0;
}
int b1_nms_validate(const unsigned char *p,size_t bytes,const B1Box *b,size_t n,unsigned t,int all,uint32_t seq,FILE *log){
    uint32_t mask[256];
    if(!p||b1_nms_oracle(b,n,t,all,mask))return -1;
    size_t words=(n+31)/32;
    if(bytes!=32+4*words)return errorf("NMS actual output length %zu expected %zu",bytes,32+4*words);
    uint32_t expect[]={
        0x4e4d5231,seq,0,(uint32_t)n,(uint32_t)words,(uint32_t)(6+3*n),0x4e4d1001,0
    };
    for(unsigned i=0;i<8;i++)if(b1_le32(p+4*i)!=expect[i])return errorf("NMS result header[%u]=%08x expected %08x",i,b1_le32(p+4*i),expect[i]);
    for(size_t i=0;i<words;i++)if(b1_le32(p+32+4*i)!=mask[i])return errorf("NMS first mask mismatch word=%zu got=%08x expected=%08x",i,b1_le32(p+32+4*i),mask[i]);
    if(log)fprintf(log,"{\"event\":\"NMS_CPU_MASK_BIT_EXACT\",\"n\":%zu,\"mask_words\":%zu,\"threshold_q15\":%u,\"all_classes\":%d}\n",n,words,t,all);
    return 0;
}
int b1_cdma_range(uint64_t ps,uint64_t pl,size_t n,uint64_t base,uint64_t size,uint32_t *pslast,uint32_t *pllast){
    if(!n||n%64||ps%64||pl%64||base%64||!size||base>=B1_PL_LIMIT||size>B1_PL_LIMIT-base||ps>=HP_LIMIT||n>HP_LIMIT-ps||pl<base||pl-base>size||n>size-(pl-base))return errorf("CDMA invalid PS/PL owned range or 64-byte alignment");
    *pslast=(uint32_t)(ps+n-64);
    *pllast=(uint32_t)(pl+n-64);
    return 0;
}
int b1_cdma_status(uint32_t v){
    if(v&B1_CDMA_ERROR)return -1;
    return !(v&B1_CDMA_RUNNING)&&(v&B1_CDMA_EMPTY)==B1_CDMA_EMPTY?1:0;
}
static float sigmoid(float x){
    return 1.f/(1.f+expf(-x));
}
static float headval(const int8_t *p,unsigned h,unsigned w,unsigned y,unsigned x,unsigned c){
    size_t index=(((size_t)(c/32)*h+y)*w+x)*32+c%32;
    return (float)p[index];
}
static int order(const void *a,const void *b){
    const B1Detection *x=a,*y=b;
    if(x->score>y->score)return -1;
    if(x->score<y->score)return 1;
    return x->index<y->index?-1:x->index>y->index;
}
/* Original EO profile: 3 anchors, 80 classes, each anchor padded to 128 channels.
 * Pixel-space half-open boxes, clipped then floor(min)/ceil(max), stable score order.
 */
int b1_decode(const int8_t *const p[3],B1Detection *d,size_t capacity,size_t *count,float threshold){
    const unsigned h[]={
        44,22,11
    },w[]={
        80,40,20
    },stride[]={
        8,16,32
    };
    const float norm[]={
        0.14565407760499968f,0.12057171468659648f,0.11211870598980761f
    };
    const float anchor[3][3][2]={
        {
            {
                10,13
            },{
                16,30
            },{
                33,23
            }
        },{
            {
                30,61
            },{
                62,45
            },{
                59,119
            }
        },{
            {
                116,90
            },{
                156,198
            },{
                373,326
            }
        }
    };
    if(!d||!count||!isfinite(threshold)||threshold<=0||threshold>=1)return errorf("decode invalid capacity/threshold");
    *count=0;
    unsigned index=0;
    for(unsigned l=0;l<3;l++){
        if(!p[l])return errorf("decode missing raw head");
        for(unsigned y=0;y<h[l];y++)for(unsigned x=0;x<w[l];x++)for(unsigned a=0;a<3;a++,index++){
            if(x==0&&a==0&&hc_cpu_checkpoint)hc_cpu_checkpoint();
            unsigned c=a*128;
            float v[5];
            for(unsigned k=0;k<5;k++)v[k]=sigmoid(headval(p[l],h[l],w[l],y,x,c+k)*norm[l]);
            if(v[4]<threshold)continue;
            unsigned cls=0;
            float best=-1;
            for(unsigned k=0;k<80;k++){
                float score=v[4]*sigmoid(headval(p[l],h[l],w[l],y,x,c+5+k)*norm[l]);
                if(score>best){
                    best=score;
                    cls=k;
                }
            }
            if(best<threshold)continue;
            if(*count>=capacity)return errorf("candidate capacity exceeded; refusing silent top-k truncation");
            float cx=(v[0]*2.f-.5f+(float)x)*(float)stride[l],cy=(v[1]*2.f-.5f+(float)y)*(float)stride[l];
            float bw=v[2]*v[2]*4.f*anchor[l][a][0],bh=v[3]*v[3]*4.f*anchor[l][a][1];
            B1Detection *q=d+(*count)++;
            q->score=best;
            q->index=index;
            q->box=(B1Box){
                (uint16_t)floorf(fmaxf(0,fminf(640,cx-bw*.5f))),(uint16_t)floorf(fmaxf(0,fminf(352,cy-bh*.5f))), (uint16_t)ceilf(fmaxf(0,fminf(640,cx+bw*.5f))),(uint16_t)ceilf(fmaxf(0,fminf(352,cy+bh*.5f))),(uint16_t)cls
            };
        }
    }
    qsort(d,*count,sizeof *d,order);
    if(hc_cpu_checkpoint)hc_cpu_checkpoint();
    return 0;
}
