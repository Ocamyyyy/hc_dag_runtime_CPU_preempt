#include "csa_typed_dag.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

enum {
 IDX_S2 = 0,
 IDX_S3 = 4,
 IDX_S4 = 8,
 IDX_S5 = 9,
 IDX_S6 = 13,
 IDX_S7 = 17,
 IDX_S8 = 21,
 IDX_S9 = 22,
 IDX_S10 = 26
};

static int err(char *out,size_t cap,const char *fmt,...){
 va_list ap;
 if(out&&cap){va_start(ap,fmt);vsnprintf(out,cap,fmt,ap);va_end(ap);}
 return -1;
}

const char *csa_stage_name(enum csa_stage stage){
 switch(stage){
  case CSA_STAGE_S2:return "S2"; case CSA_STAGE_S3:return "S3";
  case CSA_STAGE_S4:return "S4"; case CSA_STAGE_S5:return "S5";
  case CSA_STAGE_S6:return "S6"; case CSA_STAGE_S7:return "S7";
  case CSA_STAGE_S8:return "S8"; case CSA_STAGE_S9:return "S9";
  case CSA_STAGE_S10:return "S10";
 }
 return "INVALID";
}

static uint64_t frame_bytes(enum csa_data_format format){
 switch(format){
  case CSA_FMT_COLUMN_2048_IQ16:
  case CSA_FMT_PHASE_Q15_COLUMN_2048:return 8192;
  case CSA_FMT_ROW_4096_IQ16:
  case CSA_FMT_PHASE_Q15_ROW_4096:return 16384;
  case CSA_FMT_GAIN_U32_COLUMN:return 4;
  case CSA_FMT_NONE:return 0;
 }
 return 0;
}

static void slice(struct csa_buffer_slice *s,const char *id,enum csa_data_format format,
                  enum csa_buffer_access access,enum csa_axis axis,uint32_t begin,uint32_t end){
 memset(s,0,sizeof *s);snprintf(s->buffer_id,sizeof s->buffer_id,"%s",id);
 s->format=format;s->access=access;s->axis=axis;s->begin=begin;s->end=end;
 s->byte_offset=(uint64_t)begin*frame_bytes(format);
 s->byte_length=(uint64_t)(end-begin)*frame_bytes(format);
}

static void base_node(struct csa_dag_node *n,const char *id,enum csa_node_type type,
                      enum csa_stage stage,int batch,enum csa_axis axis,uint32_t begin,uint32_t end,
                      uint32_t samples,uint32_t bytes,uint32_t fn,const char *function_id,
                      const char *physical,enum csa_capability_state cpu,
                      enum csa_capability_state fpga,enum csa_fused_prepare prep){
 memset(n,0,sizeof *n);snprintf(n->id,sizeof n->id,"%s",id);n->type=type;n->stage=stage;
 n->batch_index=batch;n->axis=axis;n->begin=begin;n->end=end;n->frames=end-begin;
 n->samples_per_frame=samples;n->bytes_per_frame=bytes;n->hardware_function_number=fn;
 snprintf(n->hardware_function_id,sizeof n->hardware_function_id,"%s",function_id);
 snprintf(n->physical_compatibility,sizeof n->physical_compatibility,"%s",physical);
 n->cpu_capability=cpu;n->fpga_capability=fpga;n->fused_prepare=prep;
}

static int edge(struct csa_typed_dag *d,unsigned from,unsigned to){
 struct csa_dag_node *a=&d->nodes[from],*b=&d->nodes[to];
 if(a->successor_count>=CSA_DAG_MAX_LINKS||b->predecessor_count>=CSA_DAG_MAX_LINKS)return -1;
 a->successors[a->successor_count++]=(uint8_t)to;
 b->predecessors[b->predecessor_count++]=(uint8_t)from;d->edge_count++;return 0;
}

int csa_typed_dag_build_4batch(struct csa_typed_dag *d){
 if(!d)return -1;
 memset(d,0,sizeof *d);snprintf(d->schema,sizeof d->schema,"csa-typed-dag-v1");
 snprintf(d->graph_id,sizeof d->graph_id,"radarsat1-csa-s2-s10-4batch-v1");
 d->azimuth=2048;d->range=3000;d->padded_range=4096;d->left_pad=548;d->right_pad=548;
 d->node_count=CSA_DAG_NODE_COUNT;
 for(unsigned i=0;i<CSA_DAG_BATCHES;i++){
  uint32_t cb=i*750,ce=cb+750,rb=i*512,re=rb+512;char id[24];struct csa_dag_node *n;
  snprintf(id,sizeof id,"S2_%u",i);n=&d->nodes[IDX_S2+i];
  base_node(n,id,CSA_NODE_FFT_BATCH,CSA_STAGE_S2,(int)i,CSA_AXIS_COLUMN,cb,ce,2048,8192,100,"fft.s2.2048.forward.6aa","static-pl:fft0",CSA_CAP_AVAILABLE,CSA_CAP_AVAILABLE,CSA_PREP_NONE);
  slice(&n->inputs[n->input_count++],"s2_input",CSA_FMT_COLUMN_2048_IQ16,CSA_BUFFER_READ,CSA_AXIS_COLUMN,cb,ce);
  slice(&n->outputs[n->output_count++],"s2_output",CSA_FMT_COLUMN_2048_IQ16,CSA_BUFFER_WRITE,CSA_AXIS_COLUMN,cb,ce);

  snprintf(id,sizeof id,"S3_%u",i);n=&d->nodes[IDX_S3+i];
  base_node(n,id,CSA_NODE_M2_BATCH,CSA_STAGE_S3,(int)i,CSA_AXIS_COLUMN,cb,ce,2048,8192,110,"m2.s3.q15.2048","static-pl:m2_0",CSA_CAP_AVAILABLE,CSA_CAP_AVAILABLE,CSA_PREP_GAIN24_SAT16);
  slice(&n->inputs[n->input_count++],"s2_output",CSA_FMT_COLUMN_2048_IQ16,CSA_BUFFER_READ,CSA_AXIS_COLUMN,cb,ce);
  slice(&n->inputs[n->input_count++],"phase1_q15",CSA_FMT_PHASE_Q15_COLUMN_2048,CSA_BUFFER_READ,CSA_AXIS_COLUMN,cb,ce);
  slice(&n->outputs[n->output_count++],"s3_output",CSA_FMT_COLUMN_2048_IQ16,CSA_BUFFER_WRITE,CSA_AXIS_COLUMN,cb,ce);

  snprintf(id,sizeof id,"S5_%u",i);n=&d->nodes[IDX_S5+i];
  base_node(n,id,CSA_NODE_FFT_BATCH,CSA_STAGE_S5,(int)i,CSA_AXIS_ROW,rb,re,4096,16384,120,"fft.s5.4096.forward.aaa","static-pl:fft0",CSA_CAP_AVAILABLE,CSA_CAP_AVAILABLE,CSA_PREP_NONE);
  slice(&n->inputs[n->input_count++],"s4_output",CSA_FMT_ROW_4096_IQ16,CSA_BUFFER_READ,CSA_AXIS_ROW,rb,re);
  slice(&n->outputs[n->output_count++],"s5_output",CSA_FMT_ROW_4096_IQ16,CSA_BUFFER_WRITE,CSA_AXIS_ROW,rb,re);

  snprintf(id,sizeof id,"S6_%u",i);n=&d->nodes[IDX_S6+i];
  base_node(n,id,CSA_NODE_M2_BATCH,CSA_STAGE_S6,(int)i,CSA_AXIS_ROW,rb,re,4096,16384,130,"m2.s6.q15.4096","static-pl:m2_0",CSA_CAP_AVAILABLE,CSA_CAP_AVAILABLE,CSA_PREP_NONE);
  slice(&n->inputs[n->input_count++],"s5_output",CSA_FMT_ROW_4096_IQ16,CSA_BUFFER_READ,CSA_AXIS_ROW,rb,re);
  slice(&n->inputs[n->input_count++],"phase2_q15",CSA_FMT_PHASE_Q15_ROW_4096,CSA_BUFFER_READ,CSA_AXIS_ROW,rb,re);
  slice(&n->outputs[n->output_count++],"s6_output",CSA_FMT_ROW_4096_IQ16,CSA_BUFFER_WRITE,CSA_AXIS_ROW,rb,re);

  snprintf(id,sizeof id,"S7_%u",i);n=&d->nodes[IDX_S7+i];
  base_node(n,id,CSA_NODE_FFT_BATCH,CSA_STAGE_S7,(int)i,CSA_AXIS_ROW,rb,re,4096,16384,140,"fft.s7.4096.inverse.aa9","static-pl:fft0",CSA_CAP_AVAILABLE,CSA_CAP_AVAILABLE,CSA_PREP_GAIN32_SAT16);
  slice(&n->inputs[n->input_count++],"s6_output",CSA_FMT_ROW_4096_IQ16,CSA_BUFFER_READ,CSA_AXIS_ROW,rb,re);
  slice(&n->outputs[n->output_count++],"s7_output",CSA_FMT_ROW_4096_IQ16,CSA_BUFFER_WRITE,CSA_AXIS_ROW,rb,re);

  snprintf(id,sizeof id,"S9_%u",i);n=&d->nodes[IDX_S9+i];
  base_node(n,id,CSA_NODE_M2_BATCH,CSA_STAGE_S9,(int)i,CSA_AXIS_COLUMN,cb,ce,2048,8192,150,"m2.s9.q15.2048","static-pl:m2_0",CSA_CAP_AVAILABLE,CSA_CAP_AVAILABLE,CSA_PREP_NONE);
  slice(&n->inputs[n->input_count++],"s8_output",CSA_FMT_COLUMN_2048_IQ16,CSA_BUFFER_READ,CSA_AXIS_COLUMN,cb,ce);
  slice(&n->inputs[n->input_count++],"phase3_q15",CSA_FMT_PHASE_Q15_COLUMN_2048,CSA_BUFFER_READ,CSA_AXIS_COLUMN,cb,ce);
  slice(&n->outputs[n->output_count++],"s9_output",CSA_FMT_COLUMN_2048_IQ16,CSA_BUFFER_WRITE,CSA_AXIS_COLUMN,cb,ce);

  snprintf(id,sizeof id,"S10_%u",i);n=&d->nodes[IDX_S10+i];
  base_node(n,id,CSA_NODE_FFT_BATCH,CSA_STAGE_S10,(int)i,CSA_AXIS_COLUMN,cb,ce,2048,8192,160,"fft.s10.2048.inverse.6aa","static-pl:fft0",CSA_CAP_AVAILABLE,CSA_CAP_AVAILABLE,CSA_PREP_GAIN_PER_COLUMN_SAT16);
  slice(&n->inputs[n->input_count++],"s9_output",CSA_FMT_COLUMN_2048_IQ16,CSA_BUFFER_READ,CSA_AXIS_COLUMN,cb,ce);
  slice(&n->inputs[n->input_count++],"s10_gain_u32",CSA_FMT_GAIN_U32_COLUMN,CSA_BUFFER_READ,CSA_AXIS_COLUMN,cb,ce);
  slice(&n->outputs[n->output_count++],"s10_output",CSA_FMT_COLUMN_2048_IQ16,CSA_BUFFER_WRITE,CSA_AXIS_COLUMN,cb,ce);
 }
 struct csa_dag_node *n=&d->nodes[IDX_S4];
 base_node(n,"S4_global",CSA_NODE_LAYOUT_GLOBAL,CSA_STAGE_S4,-1,CSA_AXIS_GLOBAL,0,1,0,0,200,"cpu.layout.s4.transpose.pad548","cpu",CSA_CAP_AVAILABLE,CSA_CAP_UNSUPPORTED,CSA_PREP_NONE);
 slice(&n->inputs[n->input_count++],"s3_output",CSA_FMT_COLUMN_2048_IQ16,CSA_BUFFER_READ,CSA_AXIS_COLUMN,0,3000);
 slice(&n->outputs[n->output_count++],"s4_output",CSA_FMT_ROW_4096_IQ16,CSA_BUFFER_WRITE,CSA_AXIS_ROW,0,2048);
 n=&d->nodes[IDX_S8];
 base_node(n,"S8_global",CSA_NODE_LAYOUT_GLOBAL,CSA_STAGE_S8,-1,CSA_AXIS_GLOBAL,0,1,0,0,210,"cpu.layout.s8.crop548.transpose","cpu",CSA_CAP_AVAILABLE,CSA_CAP_UNSUPPORTED,CSA_PREP_NONE);
 slice(&n->inputs[n->input_count++],"s7_output",CSA_FMT_ROW_4096_IQ16,CSA_BUFFER_READ,CSA_AXIS_ROW,0,2048);
 slice(&n->outputs[n->output_count++],"s8_output",CSA_FMT_COLUMN_2048_IQ16,CSA_BUFFER_WRITE,CSA_AXIS_COLUMN,0,3000);

 for(unsigned i=0;i<CSA_DAG_BATCHES;i++){
  if(edge(d,IDX_S2+i,IDX_S3+i)||edge(d,IDX_S3+i,IDX_S4)||edge(d,IDX_S4,IDX_S5+i)||
     edge(d,IDX_S5+i,IDX_S6+i)||edge(d,IDX_S6+i,IDX_S7+i)||edge(d,IDX_S7+i,IDX_S8)||
     edge(d,IDX_S8,IDX_S9+i)||edge(d,IDX_S9+i,IDX_S10+i))return -1;
 }
 return 0;
}

int csa_typed_dag_toposort(const struct csa_typed_dag *d,uint8_t *order,size_t cap){
 if(!d||!order||cap<d->node_count||d->node_count>CSA_DAG_NODE_COUNT)return -1;
 uint8_t indegree[CSA_DAG_NODE_COUNT],used[CSA_DAG_NODE_COUNT]={0};
 for(unsigned i=0;i<d->node_count;i++)indegree[i]=d->nodes[i].predecessor_count;
 for(unsigned out=0;out<d->node_count;out++){
  unsigned pick=d->node_count;
  for(unsigned i=0;i<d->node_count;i++)if(!used[i]&&!indegree[i]){pick=i;break;}
  if(pick==d->node_count)return -1;
  used[pick]=1;order[out]=(uint8_t)pick;
  const struct csa_dag_node *n=&d->nodes[pick];
  for(unsigned k=0;k<n->successor_count;k++){
   unsigned s=n->successors[k];if(s>=d->node_count||!indegree[s])return -1;indegree[s]--;
  }
 }
 return 0;
}

static int has_link(const uint8_t *a,unsigned n,unsigned v){for(unsigned i=0;i<n;i++)if(a[i]==v)return 1;return 0;}
static int one_link(const uint8_t *a,unsigned n,unsigned v){return n==1&&a[0]==v;}

static int validate_cover(const struct csa_typed_dag *d,enum csa_stage stage,uint32_t total,uint32_t width,
                          char *error,size_t error_size){
 uint8_t covered[4096]={0};unsigned count=0;
 if(total>sizeof covered)return err(error,error_size,"coverage bound too large");
 for(unsigned i=0;i<d->node_count;i++)if(d->nodes[i].stage==stage){
  const struct csa_dag_node *n=&d->nodes[i];count++;
  if(n->batch_index<0||n->end<=n->begin||n->end-n->begin!=width||n->end>total)
   return err(error,error_size,"%s invalid batch interval",n->id);
  for(uint32_t x=n->begin;x<n->end;x++)if(covered[x]++)return err(error,error_size,"%s overlap at %u",csa_stage_name(stage),x);
 }
 if(count!=4)return err(error,error_size,"%s requires four batches",csa_stage_name(stage));
 for(uint32_t x=0;x<total;x++)if(!covered[x])return err(error,error_size,"%s gap at %u",csa_stage_name(stage),x);
 return 0;
}

int csa_typed_dag_validate(const struct csa_typed_dag *d,char *error,size_t error_size){
 if(!d||strcmp(d->schema,"csa-typed-dag-v1")||d->node_count!=CSA_DAG_NODE_COUNT||
    d->edge_count!=CSA_DAG_EDGE_COUNT||d->azimuth!=2048||d->range!=3000||d->padded_range!=4096||
    d->left_pad!=548||d->right_pad!=548)return err(error,error_size,"graph identity/dimensions mismatch");
 for(unsigned i=0;i<d->node_count;i++){
  const struct csa_dag_node *n=&d->nodes[i];
  if(!n->id[0]||!n->hardware_function_id[0]||!n->physical_compatibility[0]||
     n->input_count>CSA_DAG_MAX_BUFFERS||n->output_count>CSA_DAG_MAX_BUFFERS||
     n->predecessor_count>CSA_DAG_MAX_LINKS||n->successor_count>CSA_DAG_MAX_LINKS)
   return err(error,error_size,"node %u metadata invalid",i);
  for(unsigned j=i+1;j<d->node_count;j++)if(!strcmp(n->id,d->nodes[j].id))return err(error,error_size,"duplicate node id %s",n->id);
  for(unsigned k=0;k<n->input_count;k++){
   const struct csa_buffer_slice *s=&n->inputs[k];uint64_t fb=frame_bytes(s->format);
   if(!s->buffer_id[0]||s->access!=CSA_BUFFER_READ||s->end<s->begin||s->byte_offset!=(uint64_t)s->begin*fb||s->byte_length!=(uint64_t)(s->end-s->begin)*fb)
    return err(error,error_size,"%s input slice invalid",n->id);
  }
  for(unsigned k=0;k<n->output_count;k++){
   const struct csa_buffer_slice *s=&n->outputs[k];uint64_t fb=frame_bytes(s->format);
   if(!s->buffer_id[0]||s->access!=CSA_BUFFER_WRITE||s->end<s->begin||s->byte_offset!=(uint64_t)s->begin*fb||s->byte_length!=(uint64_t)(s->end-s->begin)*fb)
    return err(error,error_size,"%s output slice invalid",n->id);
  }
  if(n->batch_index>=0){
   for(unsigned k=0;k<n->input_count;k++)if(n->inputs[k].begin!=n->begin||n->inputs[k].end!=n->end)
    return err(error,error_size,"%s input range differs from node range",n->id);
   for(unsigned k=0;k<n->output_count;k++)if(n->outputs[k].begin!=n->begin||n->outputs[k].end!=n->end)
    return err(error,error_size,"%s output range differs from node range",n->id);
  }
  for(unsigned k=0;k<n->successor_count;k++){
   unsigned s=n->successors[k];if(s>=d->node_count||!has_link(d->nodes[s].predecessors,d->nodes[s].predecessor_count,i))
    return err(error,error_size,"edge symmetry invalid at %s",n->id);
  }
 }
 enum csa_stage column_stages[]={CSA_STAGE_S2,CSA_STAGE_S3,CSA_STAGE_S9,CSA_STAGE_S10};
 for(unsigned i=0;i<sizeof column_stages/sizeof column_stages[0];i++)if(validate_cover(d,column_stages[i],3000,750,error,error_size))return -1;
 enum csa_stage row_stages[]={CSA_STAGE_S5,CSA_STAGE_S6,CSA_STAGE_S7};
 for(unsigned i=0;i<sizeof row_stages/sizeof row_stages[0];i++)if(validate_cover(d,row_stages[i],2048,512,error,error_size))return -1;
 if(d->nodes[IDX_S4].stage!=CSA_STAGE_S4||d->nodes[IDX_S4].predecessor_count!=4||d->nodes[IDX_S4].successor_count!=4||
    d->nodes[IDX_S8].stage!=CSA_STAGE_S8||d->nodes[IDX_S8].predecessor_count!=4||d->nodes[IDX_S8].successor_count!=4)
  return err(error,error_size,"global layout fan-in/fan-out mismatch");
 for(unsigned i=0;i<4;i++){
  const struct csa_dag_node *s2=&d->nodes[IDX_S2+i],*s3=&d->nodes[IDX_S3+i],*s5=&d->nodes[IDX_S5+i];
  const struct csa_dag_node *s6=&d->nodes[IDX_S6+i],*s7=&d->nodes[IDX_S7+i],*s9=&d->nodes[IDX_S9+i],*s10=&d->nodes[IDX_S10+i];
  if(s2->predecessor_count||!one_link(s2->successors,s2->successor_count,IDX_S3+i)||
     !one_link(s3->predecessors,s3->predecessor_count,IDX_S2+i)||!one_link(s3->successors,s3->successor_count,IDX_S4)||
     !one_link(s5->predecessors,s5->predecessor_count,IDX_S4)||!one_link(s5->successors,s5->successor_count,IDX_S6+i)||
     !one_link(s6->predecessors,s6->predecessor_count,IDX_S5+i)||!one_link(s6->successors,s6->successor_count,IDX_S7+i)||
     !one_link(s7->predecessors,s7->predecessor_count,IDX_S6+i)||!one_link(s7->successors,s7->successor_count,IDX_S8)||
     !one_link(s9->predecessors,s9->predecessor_count,IDX_S8)||!one_link(s9->successors,s9->successor_count,IDX_S10+i)||
     !one_link(s10->predecessors,s10->predecessor_count,IDX_S9+i)||s10->successor_count)
   return err(error,error_size,"batch-local dependency mismatch at %u",i);
  if(!has_link(d->nodes[IDX_S4].predecessors,4,IDX_S3+i)||!has_link(d->nodes[IDX_S4].successors,4,IDX_S5+i)||
     !has_link(d->nodes[IDX_S8].predecessors,4,IDX_S7+i)||!has_link(d->nodes[IDX_S8].successors,4,IDX_S9+i))
   return err(error,error_size,"global dependency mismatch at %u",i);
  if(d->nodes[IDX_S3+i].fused_prepare!=CSA_PREP_GAIN24_SAT16||
     d->nodes[IDX_S7+i].fused_prepare!=CSA_PREP_GAIN32_SAT16||
     d->nodes[IDX_S10+i].fused_prepare!=CSA_PREP_GAIN_PER_COLUMN_SAT16)
   return err(error,error_size,"fused gain contract mismatch at %u",i);
  if(d->nodes[IDX_S10+i].inputs[1].begin!=i*750||d->nodes[IDX_S10+i].inputs[1].end!=(i+1)*750)
   return err(error,error_size,"S10 gain index mismatch at %u",i);
 }
 uint8_t order[CSA_DAG_NODE_COUNT];if(csa_typed_dag_toposort(d,order,sizeof order))return err(error,error_size,"graph contains a cycle");
 if(error&&error_size)error[0]=0;
 return 0;
}
