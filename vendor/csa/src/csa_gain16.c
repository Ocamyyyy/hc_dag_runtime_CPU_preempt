#include "csa_gain16.h"

#include <limits.h>
#include <string.h>

static uint32_t magnitude_i16(int16_t value){
 int32_t wide=value;return (uint32_t)(wide<0?-wide:wide);
}
static int16_t decode_i16(uint32_t bits){
 int32_t value=(int32_t)(bits&UINT32_C(0xffff));
 if(value>=32768)value-=65536;
 return (int16_t)value;
}
int16_t csa_gain_component(int16_t input,unsigned gain,uint64_t *saturation_count){
 /* Do not replace this multiply with a left shift: shifting a negative
  * signed value is undefined behavior. */
 int32_t scaled=(int32_t)input*(int32_t)gain;
 if(scaled>INT16_MAX){if(saturation_count)++*saturation_count;return INT16_MAX;}
 if(scaled<INT16_MIN){if(saturation_count)++*saturation_count;return INT16_MIN;}
 return (int16_t)scaled;
}
int16_t csa_gain16_component(int16_t input,uint64_t *saturation_count){return csa_gain_component(input,16,saturation_count);}
void csa_gain16_iq(const int16_t *input_i,const int16_t *input_q,
                   int16_t *output_i,int16_t *output_q,size_t count,
                   struct csa_gain16_stats *stats){
 struct csa_gain16_stats local;memset(&local,0,sizeof local);local.sample_count=count;
 for(size_t k=0;k<count;k++){
  uint32_t peak=magnitude_i16(input_i[k]);
  output_i[k]=csa_gain16_component(input_i[k],&local.saturation_i_count);
  output_q[k]=csa_gain16_component(input_q[k],&local.saturation_q_count);
  if(peak>local.input_peak_component)local.input_peak_component=peak;
  peak=magnitude_i16(input_q[k]);if(peak>local.input_peak_component)local.input_peak_component=peak;
  peak=magnitude_i16(output_i[k]);if(peak>local.output_peak_component)local.output_peak_component=peak;
  peak=magnitude_i16(output_q[k]);if(peak>local.output_peak_component)local.output_peak_component=peak;
 }
 if(stats)*stats=local;
}
void csa_gain16_packed_iq32(const uint32_t *input,uint32_t *output,size_t count,
                            struct csa_gain16_stats *stats){
 csa_gain_packed_iq32(input,output,count,16,stats);
}
void csa_gain_packed_iq32(const uint32_t *input,uint32_t *output,size_t count,unsigned gain,
                          struct csa_gain16_stats *stats){
 struct csa_gain16_stats local;memset(&local,0,sizeof local);local.sample_count=count;
 for(size_t k=0;k<count;k++){
  int16_t in_i=decode_i16(input[k]),in_q=decode_i16(input[k]>>16);
  int16_t out_i=csa_gain_component(in_i,gain,&local.saturation_i_count);
  int16_t out_q=csa_gain_component(in_q,gain,&local.saturation_q_count);
  uint32_t peak=magnitude_i16(in_i);if(peak>local.input_peak_component)local.input_peak_component=peak;
  peak=magnitude_i16(in_q);if(peak>local.input_peak_component)local.input_peak_component=peak;
  peak=magnitude_i16(out_i);if(peak>local.output_peak_component)local.output_peak_component=peak;
  peak=magnitude_i16(out_q);if(peak>local.output_peak_component)local.output_peak_component=peak;
  output[k]=(uint32_t)(uint16_t)out_i|((uint32_t)(uint16_t)out_q<<16);
 }
 if(stats)*stats=local;
}
