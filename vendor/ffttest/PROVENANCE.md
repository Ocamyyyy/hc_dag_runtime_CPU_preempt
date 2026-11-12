# FFTTest Userspace Core Provenance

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
