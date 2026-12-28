#include "control.h"
static int until(const W3IO *io,unsigned off,uint32_t mask,uint32_t want,unsigned ms){uint64_t begin=io->clock_ms(io->ctx);for(unsigned i=0;i<1000000;i++){uint32_t v;if(io->read(io->ctx,off,&v))return -1;if((v&mask)==want)return 0;if(io->clock_ms(io->ctx)-begin>=ms||io->pause(io->ctx,20))return -1;}return -1;}
int w3_status_ok(uint32_t s){return s==W3_EMPTY;}
int w3_target_commit(const W3IO *io,unsigned ms){uint32_t old;if(!io||!io->read||!io->write||!io->clock_ms||!io->pause||!ms||io->read(io->ctx,0x2c,&old))return -1;uint32_t token=old^0x80000001u;if(io->write(io->ctx,0x2c,token))return -1;return until(io,0x2c,UINT32_MAX,token,ms);}
int w3_command_start(W3Command *m,const W3IO *io,unsigned d,unsigned ms){uint32_t s;if(!m||d<1||d>2||m->active||m->error||m->generation==UINT64_MAX||io->read(io->ctx,0x84,&s)||!w3_status_ok(s))return -1;
 if(io->write(io->ctx,4,0)||w3_target_commit(io,ms)||until(io,4,UINT32_MAX,0,ms))return -1;
 m->generation++;m->direction=d;m->completed=0;m->active=1;
 if(io->write(io->ctx,4,d)||w3_target_commit(io,ms)||until(io,4,UINT32_MAX,d,ms)){m->error=1;return -1;}m->start_writes++;return 0;
}
int w3_command_wait(W3Command *m,const W3IO *io,unsigned ms){if(!m||!m->active)return -1;uint64_t begin=io->clock_ms(io->ctx);for(unsigned n=0;n<1000000;n++){
 uint32_t s;if(io->read(io->ctx,0x84,&s)){m->error=1;return -1;}m->last_status=s;if(s&(W3_ERRORS|0xffff8800u))m->error=1;
 /* With W3, bit2 stays asserted through the actual last B. An error never
  * authorizes clearing/cancelling early. Wait only, never retry or reset. */
 if(!(s&W3_RUNNING)&&(s&W3_EMPTY)==W3_EMPTY){if(s&0x1100)m->error=1;m->active=0;m->completed=!m->error;return m->error?-1:0;}
 if(io->clock_ms(io->ctx)-begin>=ms||io->pause(io->ctx,50)){m->error=1;return -1;}
 }m->error=1;return -1;}
int w3_command_clear(W3Command *m,const W3IO *io,unsigned ms){if(!m||!m->error||m->active)return -1;uint32_t s;if(io->read(io->ctx,0x84,&s)||s&W3_RUNNING||(s&(W3_ERRORS&~W3_HP_WRITE_ERROR))||(s&W3_EMPTY)!=W3_EMPTY)return -1;
 if(io->write(io->ctx,4,0)||w3_target_commit(io,ms)||until(io,4,UINT32_MAX,0,ms)||io->write(io->ctx,4,0x100)||w3_target_commit(io,ms)||until(io,4,UINT32_MAX,0x100,ms)||until(io,0x84,W3_HP_WRITE_ERROR,0,ms))return -1;
 m->clear_pulses++;
 if(io->write(io->ctx,4,0)||w3_target_commit(io,ms)||until(io,4,UINT32_MAX,0,ms)||io->read(io->ctx,0x84,&s)||!w3_status_ok(s))return -1;
 m->last_status=s;m->error=0;m->completed=0;return 0;
}
