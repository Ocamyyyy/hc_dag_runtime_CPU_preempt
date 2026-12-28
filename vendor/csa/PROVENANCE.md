# CSA execution subset provenance

Stage-8 local instrumentation: `src/csa_layout_core.c` calls an optional weak
`hc_cpu_checkpoint` at the existing outer tile boundary. No indexing, arithmetic,
padding, file operation order or DMA sequence changes. Without CpuWorker linkage
the hook is absent. `src/applications/csa.cpp` checkpoints between complete frames.
Only the local copy is instrumented; SOURCE_SHA256SUMS still records the original.

The stage-5 FPGA extension adds byte-identical `csa_fpga_backend.c`,
`csa_fpga_formal_bridge.c` and their headers from the same frozen interface
project. They are compiled into a private adapter library behind the existing
C++ FpgaBackend and IFpgaDeviceDriver; they do not replace those interfaces.
The original synchronous C submit/wait contract is preserved inside one Driver
Worker. No mixed-executor or DAG scheduling loop is imported. Current local
checksums are in `SHA256SUMS`; original source hashes are in `SOURCE_SHA256SUMS`.
Upstream repository HEAD is `c25bebcd7be7444a2d3a17d371043201036a8d01`, but
`experimental/csa_typed_dag/` is untracked there. The recorded source hashes,
not HEAD alone, identify the frozen files actually imported.

## CPU subset provenance

Imported on 2026-12-08 from the local mainline-3 project `FFTTest_UserSpace`.
No upstream project files were modified.

- `include/csa_typed_dag.h`, `csa_cpu_fft.h`, `csa_cpu_m2.h`, `csa_cpu_gain.h`
  and corresponding C sources come from `experimental/csa_typed_dag`.
- `src/csa_kiss_fft.c` and `vendor/kissfft/` are the frozen double-precision
  KISS FFT implementation. The upstream BSD-3-Clause license and COPYING are included.
- `include/csa_layout.h`, `include/csa_gain16.h` and `src/csa_gain16.c` come
  from the root hardware/application project.
- `src/csa_layout_core.c` is exactly lines 1–101 of root `src/csa_layout.c`:
  the existing file-descriptor transform and its helpers. The unrelated CLI,
  manifest validation and output-commit wrapper are not imported. The transform
  algorithm is unchanged. It uses no DMA operations.

All imported files except the documented layout excerpt retain their original
bytes. Checksums are recorded in `SHA256SUMS`. No original mixed-executor loop,
priority policy or FPGA hardware implementation is included in this CPU subset.

No blanket license was found for the project-specific CSA source or datasets;
external redistribution requires the project owner's permission. KISS FFT has
its own included license. Frozen interfaces and mapping examples live under
`config/applications/csa/` without alteration.
