#include <stdatomic.h>

static atomic_bool claimed = ATOMIC_VAR_INIT(0);
static atomic_bool quarantined = ATOMIC_VAR_INIT(0);

int ffttest_session_claim(void) {
    if (atomic_load(&quarantined)) return -1;
    _Bool expected = 0;
    if (!atomic_compare_exchange_strong(&claimed, &expected, 1)) return -1;
    if (atomic_load(&quarantined)) { atomic_store(&claimed, 0); return -1; }
    return 0;
}

void ffttest_session_release(void) { atomic_store(&claimed, 0); }
void ffttest_session_quarantine(void) { atomic_store(&quarantined, 1); }
