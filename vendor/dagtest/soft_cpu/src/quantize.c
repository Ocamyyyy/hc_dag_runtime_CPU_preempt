#include "b1.h"
int imagemake_quantize(int input, unsigned mean, unsigned scale){
    unsigned raw=(unsigned)(input-(int)mean)&0xffffu;
    int diff=raw>=32768?(int)raw-65536:(int)raw;
    int sc=scale>=32768?(int)scale-65536:(int)scale;
    int64_t v=(int64_t)diff*sc+512;
    int64_t q=v/1024;
    if(v%1024<0)q--;
    if(q>127)q=127;
    if(q<-128)q=-128;
    return (int)q;
}
