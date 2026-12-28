#pragma once
#ifdef __cplusplus
extern "C" {
#endif
int ffttest_session_claim(void);
void ffttest_session_release(void);
void ffttest_session_quarantine(void);
#ifdef __cplusplus
}
#endif
