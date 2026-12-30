#pragma once

#ifdef __cplusplus
extern "C" {
#endif
int hc_diagnostics_open(const char* path, int monitor_core);
void hc_runtime_diagnostic(const char* stage, const char* detail);
void hc_diagnostics_close(void);
#ifdef __cplusplus
}
#endif
