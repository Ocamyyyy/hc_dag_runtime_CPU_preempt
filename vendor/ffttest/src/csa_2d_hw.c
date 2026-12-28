#include "csa_2d.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct b1_hw {
 struct dma dma;
 struct ubuf ubuf;
 struct gpio fft_gpio;
 struct m2_gpio m2_gpio;
 struct axis_switch sw;
 struct contract fft,m2;
 uint64_t out_off;
 size_t maplen;
 unsigned timeout,owned_bytes;
 int dma_opened,ubuf_opened,fft_opened,m2_opened,sw_opened,touched,tx_owned,rx_owned,safe;
 int quiet_enabled,sync_logging_old;
};
int csa_b1_hw_open(void **opaque,const struct contract *fft,const struct contract *m2,unsigned timeout){
 struct b1_hw *h=calloc(1,sizeof *h);if(!h)return fail("allocate CSA B1 hardware session");
 h->dma.fd=h->ubuf.fd=h->fft_gpio.out=h->fft_gpio.in=h->m2_gpio.output=h->m2_gpio.input=-1;
 h->sw.input.fd=h->sw.output.fd=-1;h->fft=*fft;h->m2=*m2;h->timeout=timeout;h->safe=1;*opaque=h;
 if(dma_unbound()||mmio_no_driver(INPUT_SWITCH_BASE)||mmio_no_driver(OUTPUT_SWITCH_BASE)||ubuf_info(&h->ubuf))return -1;
 long page=sysconf(_SC_PAGESIZE);if(page<=0||dma_buffer_layout(fft,&h->ubuf,(uint64_t)page,16384,&h->out_off,&h->maplen))return -1;
 if(ubuf_open(&h->ubuf,h->maplen))return -1;
 h->ubuf_opened=1;
 if(gpio_discover(&h->fft_gpio)||!h->fft_gpio.mapping_verified||gpio_acquire(&h->fft_gpio,fft))return fail("CSA B1 FFT GPIO acquisition/mapping failed");
 h->fft_opened=1;
 if(m2_gpio_discover(&h->m2_gpio)||m2_gpio_open(&h->m2_gpio,0))return -1;
 h->m2_opened=1;
 uint32_t status;if(m2_gpio_read(&h->m2_gpio,&status)||status&M2_BUSY)return fail("CSA B1 M2 initially busy");
 if(m2_gpio_open(&h->m2_gpio,1))return -1;
 if(dma_open(&h->dma,1))return -1;
 h->dma_opened=1;
 for(unsigned ch=0;ch<=0x30;ch+=0x30){uint32_t sr=dr(&h->dma,ch+4);if((sr&8)||!(sr&3))return fail("CSA B1 DMA active/SG before takeover");}
 h->touched=1;if(dma_reset(&h->dma,timeout))return -1;
 if(axis_switch_open(&h->sw,h->dma.fd,1))return -1;
 h->sw_opened=1;
 h->sync_logging_old=ubuf_set_sync_logging(0);h->m2_gpio.quiet_success=1;h->quiet_enabled=1;
 logmsg("CSA B1 shared hardware session opened once: DMA/udmabuf/FFT GPIO/M2 GPIO/Switch; scratch=%zu bytes\n",h->maplen);return 0;
}
int csa_b1_hw_route_fft(void *opaque,unsigned mode,unsigned samples){
 struct b1_hw *h=opaque;if(!h||!(((mode==0||mode==1)&&samples==2048)||((mode==2||mode==3)&&samples==4096)))return fail("CSA B1 invalid FFT route/mode");
 if(axis_switch_route_fft(&h->sw,h->timeout))return -1;
 h->fft.mode=mode;return fft_configure_csa(&h->fft_gpio,&h->fft,h->timeout);
}
int csa_b1_hw_fft_frame(void *opaque,const unsigned char *input,unsigned char *output,unsigned bytes){
 struct b1_hw *h=opaque;if(!h||(bytes!=8192&&bytes!=16384))return fail("CSA B1 invalid FFT frame");
 ubuf_write_bytes(h->ubuf.map,input,bytes);ubuf_zero_bytes((char*)h->ubuf.map+h->out_off,bytes);h->tx_owned=h->rx_owned=1;h->owned_bytes=bytes;
 if(ubuf_sync(0,bytes,1,0)||ubuf_sync(h->out_off,bytes,0,0)||dma_packet(&h->dma,h->ubuf.phys,h->ubuf.phys+h->out_off,h->fft.addr_bits,bytes,h->timeout,1))return -1;
 if(ubuf_sync(0,bytes,1,1))return -1;
 h->tx_owned=0;
 if(ubuf_sync(h->out_off,bytes,0,1))return -1;
 h->rx_owned=0;
 ubuf_read_bytes(output,(char*)h->ubuf.map+h->out_off,bytes);return 0;
}
int csa_b1_hw_route_m2(void *opaque){
 struct b1_hw *h=opaque;if(!h)return -1;if(axis_switch_route_m2(&h->sw,h->timeout))return -1;
 if(m2_gpio_write(&h->m2_gpio,(2048u<<2)|2u)||m2_clear_error(&h->m2_gpio,h->timeout))return -1;
 return 0;
}
int csa_b1_hw_m2_frame_n(void *opaque,const unsigned char *input,const unsigned char *coeff,unsigned char *output,unsigned samples,uint32_t *final_status){
 struct b1_hw *h=opaque;uint32_t status;unsigned bytes=samples*4;if(!h||!samples||samples>4096)return -1;
 if(dma_halt_s2mm(&h->dma,h->timeout))return -1;
 ubuf_write_bytes(h->ubuf.map,coeff,bytes);h->tx_owned=1;h->owned_bytes=bytes;
 if(ubuf_sync(0,bytes,1,0)||m2_start(&h->m2_gpio,samples,1,h->timeout)||
    dma_packet(&h->dma,h->ubuf.phys,0,h->m2.addr_bits,bytes,h->timeout,0)||m2_wait_done(&h->m2_gpio,1,h->timeout,&status)||ubuf_sync(0,bytes,1,1))return -1;
 h->tx_owned=0;
 ubuf_write_bytes(h->ubuf.map,input,bytes);ubuf_zero_bytes((char*)h->ubuf.map+h->out_off,bytes);h->tx_owned=h->rx_owned=1;h->owned_bytes=bytes;
 if(ubuf_sync(0,bytes,1,0)||ubuf_sync(h->out_off,bytes,0,0)||m2_start(&h->m2_gpio,samples,0,h->timeout)||
    dma_packet(&h->dma,h->ubuf.phys,h->ubuf.phys+h->out_off,h->m2.addr_bits,bytes,h->timeout,1)||m2_wait_done(&h->m2_gpio,0,h->timeout,&status))return -1;
 if(ubuf_sync(0,bytes,1,1))return -1;
 h->tx_owned=0;
 if(ubuf_sync(h->out_off,bytes,0,1))return -1;
 h->rx_owned=0;
 ubuf_read_bytes(output,(char*)h->ubuf.map+h->out_off,bytes);if(final_status)*final_status=status;return 0;
}
int csa_b1_hw_m2_frame(void *opaque,const unsigned char *input,const unsigned char *coeff,unsigned char *output){return csa_b1_hw_m2_frame_n(opaque,input,coeff,output,2048,NULL);}
int csa_b1_hw_close(void *opaque,int success){
 struct b1_hw *h=opaque;if(!h)return 0;int rc=0;uint32_t status=0;
 if(!success&&h->dma_opened&&h->touched){logmsg("CSA B1 failure snapshot before bounded DMA cleanup:\n");dma_dump(&h->dma);h->safe=!dma_abort(&h->dma,h->timeout);if(!h->safe)rc=1;}
 if(h->safe){if(h->tx_owned&&ubuf_sync(0,h->owned_bytes,1,1))rc=1;if(h->rx_owned&&ubuf_sync(h->out_off,h->owned_bytes,0,1))rc=1;}
 else logmsg("QUARANTINE udmabuf0: CSA B1 DMA stop unproven; no CPU reuse or Switch restoration\n");
 int m2_quiet=!h->m2_opened||(!m2_gpio_read(&h->m2_gpio,&status)&&!(status&M2_BUSY));
 if(h->sw_opened&&h->sw.changed){if(h->safe&&m2_quiet){if(axis_switch_restore(&h->sw,h->timeout))rc=1;}else {fail("CSA B1 routes not restored because DMA/M2 quiescence is unproven");rc=1;}}
 if(h->sw_opened)axis_switch_close(&h->sw);
 if(h->dma_opened)dma_close(&h->dma);
 if(h->m2_opened)m2_gpio_close(&h->m2_gpio);
 if(h->fft_opened)gpio_release(&h->fft_gpio);
 if(h->ubuf_opened)ubuf_close(&h->ubuf);
 if(h->quiet_enabled)ubuf_set_sync_logging(h->sync_logging_old);
 free(h);return rc;
}
