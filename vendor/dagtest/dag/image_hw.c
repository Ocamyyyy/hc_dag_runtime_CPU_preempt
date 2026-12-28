/* Separate translation unit: accepted baseline ImageMake source stays intact. */
#include "../imagemake/image_hw.c"
int dag_im_readmit(void){
 W3Context *c=w3_current;
 if(!c||!enabled||w3_valid_lease(c)||c->b.npu_pending||c->b.npu_core_initialized
    ||c->command.active||c->command.error)return -1;
 Hardware *h=&c->b.hw;
 /* RPTest fc_rp1_init(kind=ImageMake), no new reset or allocation. */
 if(dma_quiet(&h->p)||gate(h,1,0,0,0)||wait_gpio(&h->p,0x380,0x280)
    ||cfg_expect(&h->p,0x8c,IM_ID)||cfg_expect(&h->p,0xec,WR_ID)
    ||cfg_expect(&h->p,0xc8,0))return -1;
 fprintf(h->log,"{\"event\":\"DAG_RP1_READMIT_BUFFERS_RETAINED\",\"source\":%u,\"A\":%u,\"B\":%u,\"no_allocation\":true}\n",source.phys,dest.phys,unused_b.phys);
 return 0;
}
