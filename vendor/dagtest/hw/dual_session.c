#include "dual_session.h"
#include <string.h>
int dual_ranges_disjoint(uint64_t a,uint64_t n,uint64_t b,uint64_t m){if(!n||!m||a>UINT64_MAX-n||b>UINT64_MAX-m)return 0;return a+n<=b||b+m<=a;}
static int snapshot(ManualNpuPolicy *p){for(unsigned i=0;i<128;i++)if(p->raw.read32(p->raw.ctx,MANUAL_MMU+0x20+4*i,&p->table[i]))return -1;return p->raw.read32(p->raw.ctx,MANUAL_MMU+4,&p->bank)||p->raw.read32(p->raw.ctx,MANUAL_MMU+0x1c,&p->mode);}
int dual_policy_derive(ManualNpuPolicy *p,const ManualNpuPolicy *base){if(!p||!base||p==base||base->reset_step!=8||base->failed||base->submitted||base->range_count||base->applied)return -1;*p=*base;p->io.ctx=p;return snapshot(p);}
int dual_policy_resume(ManualNpuPolicy *p){if(!p||p->failed||p->reset_step!=8||!p->applied||!p->submitted||!p->count_reached||!p->outputs_read)return -1;p->submitted=p->descriptor_step=p->count_reached=p->outputs_read=0;p->input_verified=p->clear_verified=0;p->run_base=p->run_size=0;return snapshot(p);}
int dual_policy_begin(ManualNpuPolicy *policy){
 if(!policy||policy->failed||policy->reset_step!=8||!policy->applied||!policy->raw.read32)return -1;
 if(policy->submitted&&(!policy->count_reached||!policy->outputs_read))return -1;
 int result=policy->submitted?dual_policy_resume(policy):snapshot(policy);
 if(result)policy->failed=1;
 return result;
}
