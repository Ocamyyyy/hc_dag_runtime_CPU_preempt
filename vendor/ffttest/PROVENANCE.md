# FFTTest Userspace Core Provenance

## Stage-5 CSA hardware extension (2026-12-08)

The original snapshot below remains the provenance of the legacy single-frame
profile. The hardware module now contains one extended DMA implementation,
localized from the current mainline-3 snapshot, shared by legacy and CSA paths.

Imported unchanged: `dma_mmio.c`, `udmabuf.c`, `fft_modes.c`, `fft_m2.c`,
`m2.c`, `m2_gpio.c`, `axis_switch.c`, `batch_json.c`, `sha256.c` and the
corresponding `csa_2d.h`, `fft_modes.h`, `fft_m2.h`, `m2.h` headers.
`csa_2d_hw.c` is unchanged except that its FFT handshake call explicitly selects
`fft_configure_csa` instead of the legacy entry point.

Local compatibility edits:

- `ffttest.h`: current upstream ABI plus declarations of the explicit CSA
  handshake and the process-wide session guard.
- `common.c`: original legacy contract validator retained; the upstream
  monotonic `now_us` helper added. Legacy JSON/handshake requirements are not
  silently replaced with the newer protocol.
- `gpio_ctrl.c`: original module retained; the current upstream `fft_configure`
  body is added as `fft_configure_csa`. Both profiles use the same existing
  GPIO discovery/access helpers. No MMIO or DMA algorithm is duplicated.
- `dma_transfer` and its original helpers are byte-identical to the legacy
  source prefix; upstream additions supply the formal multi-frame packet API.

`SOURCE_SHA256SUMS` records the mainline-3 source bytes and `SHA256SUMS` the local
snapshot. Upstream HEAD is `c25bebcd7be7444a2d3a17d371043201036a8d01`.
The imported working tree has local changes in `include/csa_2d.h`,
`include/fft_modes.h`, `src/csa_2d_hw.c` and `src/fft_modes.c`; therefore HEAD
alone does not identify the imported snapshot. The source hashes are authoritative.
Source location is the mainline-3 project documented in AGENTS.md, not a CMake
dependency. No hardware JSON was re-reviewed or upgraded.

## Original legacy snapshot

The files under `vendor/ffttest/include` and `vendor/ffttest/src` were copied byte-for-byte from the locally validated project at `/home/fmsh/FFTTest_UserSpace` on 2026-11-11.

Only the minimum hardware execution core is included:

- `include/ffttest.h`
- `src/common.c`
- `src/dma_mmio.c`
- `src/udmabuf.c`
- `src/gpio_ctrl.c`

No source modification was made during localization. The source project does not contain a license file or per-file license declaration; redistribution rights must be confirmed before distributing this repository outside the thesis project.

SHA256 values:

```text
6decab851afa1614d1d227a4efd932b442c733dbbd9343d6c12d9f685f3b4dc1  include/ffttest.h
f0df585537649e583d5f2111a9bf1e6a1326e0a1477fdc2d043cc18501179c9b  src/common.c
6b4077b2da540dd6f336d809f201934f402263aded7d037bf00e28c6b93acdd3  src/dma_mmio.c
a76e8e0eece9c9d890272d22dcc095f8eb91b6e191f53637cdeb81a275f4ca15  src/gpio_ctrl.c
cb163656a66a25b1c69aaea2ea170cb57c39ab71cf32e2bd139fca9a35a5f7bb  src/udmabuf.c
```
