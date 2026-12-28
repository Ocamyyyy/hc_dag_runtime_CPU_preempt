#include "csa_cpu_gain.h"
#include <string.h>
int csa_cpu_gain_choose(const uint8_t *p,size_t samples,unsigned original,struct csa_cpu_gain_choice *c){
 if(!p||!c||!samples||samples>4096||original<32||original>8192||(original&(original-1)))return -1;
 memset(c,0,sizeof *c);c->original=original;
 for(size_t i=0;i<samples*2;i++){
  unsigned u=(unsigned)p[2*i]|((unsigned)p[2*i+1]<<8);int v=u<32768?(int)u:(int)u-65536;
  if(v>0&&(unsigned)v>c->positive_peak)c->positive_peak=(unsigned)v;
  if(v<0&&(unsigned)-v>c->negative_peak)c->negative_peak=(unsigned)-v;
 }
 unsigned limit=original;
 if(c->positive_peak&&32767/c->positive_peak<limit)limit=32767/c->positive_peak;
 if(c->negative_peak&&32768/c->negative_peak<limit)limit=32768/c->negative_peak;
 if(!limit)return -1;
 c->actual=1;while(c->actual<=limit/2)c->actual*=2;
 return 0;
}
