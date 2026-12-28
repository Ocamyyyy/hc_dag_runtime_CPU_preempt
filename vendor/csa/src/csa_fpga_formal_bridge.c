#include "csa_fpga_formal_bridge.h"

static int bridge_open(void *v){
 struct csa_fpga_formal_bridge *b=v;if(!b||b->session||b->closed)return -1;
 int rc=csa_b1_hw_open(&b->session,b->fft_contract,b->m2_contract,b->timeout_ms);
 if(rc&&b->session){(void)csa_b1_hw_close(b->session,0);b->session=NULL;b->closed=1;}
 return rc;
}
static int bridge_route_fft(void *v,unsigned mode,unsigned samples){struct csa_fpga_formal_bridge *b=v;return !b||!b->session?-1:csa_b1_hw_route_fft(b->session,mode,samples);}
static int bridge_fft(void *v,const uint8_t *in,uint8_t *out,unsigned bytes){struct csa_fpga_formal_bridge *b=v;return !b||!b->session?-1:csa_b1_hw_fft_frame(b->session,in,out,bytes);}
static int bridge_route_m2(void *v){struct csa_fpga_formal_bridge *b=v;return !b||!b->session?-1:csa_b1_hw_route_m2(b->session);}
static int bridge_m2(void *v,const uint8_t *in,const uint8_t *co,uint8_t *out,unsigned samples,uint32_t *status){
 struct csa_fpga_formal_bridge *b=v;return !b||!b->session?-1:csa_b1_hw_m2_frame_n(b->session,in,co,out,samples,status);
}
static int bridge_abort(void *v){
 struct csa_fpga_formal_bridge *b=v;if(!b||!b->session)return -1;int rc=csa_b1_hw_close(b->session,0);b->session=NULL;b->closed=1;return rc;
}
static int bridge_close(void *v,int success){
 struct csa_fpga_formal_bridge *b=v;if(!b)return -1;if(!b->session)return b->closed&&!success?0:-1;
 int rc=csa_b1_hw_close(b->session,success);b->session=NULL;b->closed=1;return rc;
}
const struct csa_fpga_hw_ops *csa_fpga_formal_ops(void){
 static const struct csa_fpga_hw_ops ops={bridge_open,bridge_route_fft,bridge_fft,bridge_route_m2,bridge_m2,bridge_abort,bridge_close};return &ops;
}
