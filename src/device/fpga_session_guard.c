#define _POSIX_C_SOURCE 200809L
#include "device/fpga_session_guard.h"
#include <pthread.h>
#include <time.h>

enum SessionOwner { OWNER_NONE, OWNER_EXCLUSIVE, OWNER_EXPERIMENTAL_EO };
enum SessionActivity { ACTIVITY_IDLE, ACTIVITY_EXCLUSIVE, ACTIVITY_NPU_CALL, ACTIVITY_CPU };
static pthread_mutex_t guard_mutex = PTHREAD_MUTEX_INITIALIZER;
static enum SessionOwner owner = OWNER_NONE;
static enum SessionActivity activity = ACTIVITY_IDLE;
static int quarantined;
static int configuration_active;
static unsigned long long configuration_generation;
static int npu_operation;
static int real_npu_context;
static int fft_window_owned;
static pthread_t fft_window_thread;
static pthread_cond_t configuration_done;
static pthread_once_t condition_once = PTHREAD_ONCE_INIT;
static int condition_error;

static void initialize_condition(void) {
    pthread_condattr_t attributes;
    condition_error = pthread_condattr_init(&attributes);
    if (condition_error) return;
    condition_error = pthread_condattr_setclock(&attributes,CLOCK_MONOTONIC);
    if (!condition_error) condition_error = pthread_cond_init(&configuration_done,&attributes);
    pthread_condattr_destroy(&attributes);
}

int ffttest_session_claim(void) {
    pthread_mutex_lock(&guard_mutex);
    int result = -1;
    if (!quarantined && owner == OWNER_NONE && !configuration_active) {
        owner = OWNER_EXCLUSIVE;
        result = 0;
    }
    pthread_mutex_unlock(&guard_mutex);
    return result;
}

void ffttest_session_release(void) {
    pthread_mutex_lock(&guard_mutex);
    owner = OWNER_NONE;
    activity = ACTIVITY_IDLE;
    pthread_mutex_unlock(&guard_mutex);
}

void ffttest_session_quarantine(void) {
    pthread_once(&condition_once,initialize_condition);
    pthread_mutex_lock(&guard_mutex);
    quarantined = 1;
    if (!condition_error) pthread_cond_broadcast(&configuration_done);
    pthread_mutex_unlock(&guard_mutex);
}

int ffttest_session_is_quarantined(void) {
    pthread_mutex_lock(&guard_mutex);
    const int result = quarantined;
    pthread_mutex_unlock(&guard_mutex);
    return result;
}

int hc_experimental_eo_session_claim(void) {
    pthread_mutex_lock(&guard_mutex);
    int result = -1;
    if (!quarantined && owner == OWNER_NONE && !configuration_active) {
        owner = OWNER_EXPERIMENTAL_EO;
        real_npu_context = 1;
        activity = ACTIVITY_EXCLUSIVE;
        result = 0;
    }
    pthread_mutex_unlock(&guard_mutex);
    return result;
}

int hc_fpga_only_session_claim(void) {
    pthread_mutex_lock(&guard_mutex);
    int result=-1;
    if(!quarantined&&owner==OWNER_NONE&&!configuration_active){
        owner=OWNER_EXPERIMENTAL_EO;activity=ACTIVITY_EXCLUSIVE;real_npu_context=0;result=0;
    }
    pthread_mutex_unlock(&guard_mutex);return result;
}

int hc_experimental_eo_session_ready(void) {
    pthread_mutex_lock(&guard_mutex);
    const int result = quarantined || owner != OWNER_EXPERIMENTAL_EO || configuration_active ? -1 : 0;
    if (!result) activity = ACTIVITY_IDLE;
    pthread_mutex_unlock(&guard_mutex);
    return result;
}

int hc_experimental_eo_operation_begin(int operation_kind) {
    if (operation_kind < HC_EO_DEVICE_PREPARATION || operation_kind > HC_EO_CPU_COMPUTATION) return -1;
    pthread_mutex_lock(&guard_mutex);
    int result = -1;
    if (!quarantined && owner == OWNER_EXPERIMENTAL_EO && activity == ACTIVITY_IDLE &&
        (!configuration_active || operation_kind == HC_EO_CPU_COMPUTATION)) {
        activity = operation_kind == HC_EO_CPU_COMPUTATION ? ACTIVITY_CPU : ACTIVITY_EXCLUSIVE;
        npu_operation = operation_kind == HC_EO_NPU_INVOCATION;
        result = 0;
    }
    pthread_mutex_unlock(&guard_mutex);
    return result;
}

void hc_experimental_eo_operation_end(void) {
    pthread_mutex_lock(&guard_mutex);
    if (owner == OWNER_EXPERIMENTAL_EO) activity = ACTIVITY_IDLE;
    npu_operation = 0;
    pthread_mutex_unlock(&guard_mutex);
}

int hc_experimental_eo_npu_window_begin(void) {
    pthread_mutex_lock(&guard_mutex);
    int result = 0;
    if (owner == OWNER_EXPERIMENTAL_EO) {
        if (quarantined || !npu_operation || activity != ACTIVITY_EXCLUSIVE || configuration_active) result = -1;
        else activity = ACTIVITY_NPU_CALL;
    }
    pthread_mutex_unlock(&guard_mutex);
    return result;
}
int hc_experimental_eo_fft_begin(void) {
    pthread_mutex_lock(&guard_mutex);
    const int result=quarantined||configuration_active||fft_window_owned||
        owner!=OWNER_EXPERIMENTAL_EO||activity!=ACTIVITY_NPU_CALL||!npu_operation?-1:0;
    if(!result){fft_window_owned=1;fft_window_thread=pthread_self();}
    pthread_mutex_unlock(&guard_mutex);return result;
}
void hc_experimental_eo_fft_end(void) {
    pthread_once(&condition_once,initialize_condition);
    pthread_mutex_lock(&guard_mutex);
    if(fft_window_owned&&!pthread_equal(fft_window_thread,pthread_self()))quarantined=1;
    else fft_window_owned=0;
    if(!condition_error)pthread_cond_broadcast(&configuration_done);
    pthread_mutex_unlock(&guard_mutex);
}

int hc_experimental_eo_output_begin(long long timeout_us) {
    if (timeout_us <= 0 || timeout_us > 60000000) return -1;
    pthread_mutex_lock(&guard_mutex);
    const int experimental_owner = owner == OWNER_EXPERIMENTAL_EO;
    pthread_mutex_unlock(&guard_mutex);
    if (!experimental_owner) return 0;
    pthread_once(&condition_once,initialize_condition);
    if (condition_error) return -1;
    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC,&deadline)) return -1;
    deadline.tv_sec += timeout_us / 1000000;
    deadline.tv_nsec += (timeout_us % 1000000) * 1000;
    if (deadline.tv_nsec >= 1000000000) { ++deadline.tv_sec; deadline.tv_nsec -= 1000000000; }
    pthread_mutex_lock(&guard_mutex);
    int result = 0;
    if (owner == OWNER_EXPERIMENTAL_EO) {
        if (!npu_operation || activity != ACTIVITY_NPU_CALL) result = -1;
        while (!result && !quarantined && (configuration_active||fft_window_owned))
            result = pthread_cond_timedwait(&configuration_done,&guard_mutex,&deadline);
        if (result || quarantined) { quarantined = 1; result = -1; }
        activity = ACTIVITY_EXCLUSIVE;
    }
    pthread_mutex_unlock(&guard_mutex);
    return result;
}

int hc_fpga_configuration_claim(int allow_unverified_npu_dpr, int *npu_context) {
    pthread_mutex_lock(&guard_mutex);
    int result = -1;
    if (npu_context) *npu_context = 0;
    if (!quarantined && !configuration_active && !fft_window_owned && (owner == OWNER_NONE ||
        ((allow_unverified_npu_dpr||!real_npu_context) && owner == OWNER_EXPERIMENTAL_EO && activity != ACTIVITY_EXCLUSIVE))) {
        configuration_active = 1;
        if (npu_context && owner == OWNER_EXPERIMENTAL_EO && real_npu_context)
            *npu_context = activity == ACTIVITY_NPU_CALL ? 3 : 1;
        result = 0;
    }
    pthread_mutex_unlock(&guard_mutex);
    return result;
}

void hc_fpga_configuration_release(void) {
    pthread_once(&condition_once,initialize_condition);
    pthread_mutex_lock(&guard_mutex);
    configuration_active = 0;
    if (!condition_error) pthread_cond_broadcast(&configuration_done);
    pthread_mutex_unlock(&guard_mutex);
}

int hc_fpga_configuration_completed(void) {
    pthread_mutex_lock(&guard_mutex);
    const int result = configuration_active && !quarantined ? 0 : -1;
    if (!result) ++configuration_generation;
    pthread_mutex_unlock(&guard_mutex);
    return result;
}

unsigned long long hc_fpga_configuration_generation(void) {
    pthread_mutex_lock(&guard_mutex);
    const unsigned long long result = configuration_generation;
    pthread_mutex_unlock(&guard_mutex);
    return result;
}
