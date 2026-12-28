#ifndef W3_CONTROL_H
#define W3_CONTROL_H
#include <stdint.h>
#include <stddef.h>
#ifndef FC_TRY9_IDENTITY_H
#define FC_TRY9_IDENTITY_H
#undef W3_CONTRACT
#undef W3_BOOT_SHA
#undef W3_BOOT_BYTES
#define W3_CONTRACT "TRY9B-FULLRM-20261223-r1"
#define W3_BOOT_SHA "82accf01cb9c1617e6f7e0833c523a2f75bae80d1fc055d069650ec662e5d074"
#define W3_BOOT_BYTES 18403840u
#endif
#define W3_HP_WRITE_BUSY 4u
#define W3_HP_WRITE_ERROR 8u
#define W3_ERRORS 0x44aau
#define W3_RUNNING 0x55u
#define W3_EMPTY 0x2200u
/* Local controller lifecycle; never a Native/global-drain assertion. */
typedef struct {void *ctx;int(*read)(void *,unsigned,uint32_t *);int(*write)(void *,unsigned,uint32_t);uint64_t(*clock_ms)(void *);int(*pause)(void *,unsigned);} W3IO;
typedef struct {uint64_t generation;unsigned direction;int active,error,completed;uint32_t last_status;unsigned start_writes,clear_pulses;} W3Command;
int w3_status_ok(uint32_t);
int w3_target_commit(const W3IO *,unsigned timeout_ms);
int w3_command_start(W3Command *,const W3IO *,unsigned direction,unsigned timeout_ms);
int w3_command_wait(W3Command *,const W3IO *,unsigned timeout_ms);
int w3_command_clear(W3Command *,const W3IO *,unsigned timeout_ms);
#endif
