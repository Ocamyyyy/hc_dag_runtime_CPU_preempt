#include "w3.h"
#include "dpr.h"
#include <inttypes.h>

int dag_dpr_load(unsigned rp, const char *firmware, DagDprTiming *timing) {
    (void)rp; (void)firmware; (void)timing;
    return errorf("runtime EO adapter forbids DPR; NPU coexistence is not admitted");
}

int dag_live_identity(char *output,size_t capacity){
 W3Context *context=w3_current;
 if(!context||!output||!capacity)return -1;
 int written=snprintf(output,capacity,"{\"boot_id\":\"%s\",\"running_fdt_sha256\":\"%s\",\"boot_file_checked\":false,\"active_rm_binding\":\"OPERATOR_DECLARED\",\"rp0_generation\":0,\"rp1_generation\":0,\"image_PS_arena_base\":%" PRIu64 ",\"PS_highwater\":%zu}",context->b.hw.bootid,context->b.platform.dtb_sha,context->b.hw.arena.phys,context->b.hw.arena.used);
 return written<0||(size_t)written>=capacity?-1:0;
}
