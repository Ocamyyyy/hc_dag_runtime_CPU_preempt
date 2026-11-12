# RADARSAT-1 FFT Assets

These board-validation assets were copied byte-for-byte from `/home/fmsh/FFTTest_UserSpace/references/vectors/radarsat1` on 2026-11-11:

```text
f5b9a0d8d987ce6eec8deb29560061dc8a4a7b747c1739893850c78b2ec595b4  fft_input.bin
6f09c4f86211996c13b28614b859f15fab7b559b341fe4cd86dcaf50e4e18f64  fft_actual.bin
3c4ff34b8975fdecb90098247d69b4b545673d78ddb0912f1b360ae6e486ea73  extraction_report.txt
```

`fft_actual.bin` is used only as the post-execution numerical reference. It is never used as FPGA output or as a substitute for DMA/XFFT execution.
