#pragma once
#ifdef __cplusplus
extern "C" {
#endif
int ffttest_session_claim(void);
void ffttest_session_release(void);
void ffttest_session_quarantine(void);
int ffttest_session_is_quarantined(void);
int hc_experimental_eo_session_claim(void);
int hc_fpga_only_session_claim(void);
int hc_experimental_eo_session_ready(void);
enum HcEoOperation { HC_EO_DEVICE_PREPARATION, HC_EO_NPU_INVOCATION, HC_EO_CPU_COMPUTATION };
int hc_experimental_eo_operation_begin(int operation_kind);
void hc_experimental_eo_operation_end(void);
int hc_experimental_eo_npu_window_begin(void);
int hc_experimental_eo_fft_begin(void);
void hc_experimental_eo_fft_end(void);
int hc_experimental_eo_output_begin(long long timeout_us);
int hc_fpga_configuration_claim(int allow_unverified_npu_dpr, int *npu_context);
void hc_fpga_configuration_release(void);
int hc_fpga_configuration_completed(void);
unsigned long long hc_fpga_configuration_generation(void);
#ifdef __cplusplus
}
#endif
