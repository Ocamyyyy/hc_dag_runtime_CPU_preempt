# r11：独立FFT/NPU RUN前准备与当前推理证据

基线`ae4634af020a4fd7f8033bfa23cdccf5a874ae85`。本轮只优化独立探针，不运行51节点，
不重新标定79组合，不改变映射、RTA、Hard-Safe或原始标定预算。
包名`fft_npu_overlap_try9-prepared-r11.tar.gz`，附同名`.sha256`，直接位于共享目录根下。
增量只替换`bin/fft_npu_overlap_board_test`及文档/元数据，不覆盖r10联合入口、模型、数据、
固件、runs或lease。所有源代码与依赖仍在本仓库内。

## r10实际证据与本轮切入点

回传`r10-fft-npu-20230302-125851.results.tar.gz` SHA256：
`42f213f7aaebdd1a4990166065b00d97926245a9ecf0fc25d474a62963328da1`。
真实FFT DMA成功，NPU三头串行/重叠尝试原始输出全部bit-exact。
NPU首次观测72层完成后3.20us才提交FFT MM2S，DMA窗口149.84us；整体返回2/INCONCLUSIVE。
不能据此判断硬件不支持并行，也不能把两个完整API的窗口称为计算重叠。
路由已前移，但fill、整池cache_sync、dma_prepare仍在RUN后；r10不能精确拆分这几段耗时，
不能将RUN到MM2S的约6.016ms全部归为某一个缓存操作。

## 真实调用链与保护边界

```text
EoSession::fft_npu_probe
  dag_job_begin -> actual input upload/readback -> current NPU epoch
  probe_arm: existing FFT route/mode, reserve host request identity
  dag_run_npu -> native Model.run -> statistics clear/ack -> SDK forward
    ManualNpuPolicy.manual_npu_confirm: public configuration and zero count
    provider_write(BASE): probe_before_descriptor
      same input/Job/clear epoch + physical counter zero witness
      full existing ready/drain check
      fill FFT PS buffers -> whole-arena device cache sync -> DMA prepare
      retain exclusive device arena ownership
      original BASE store
    original SIZE store
    provider_write(RUN): software-only prepared identity check
      actual original RUN store + barriers
      probe_after_run (still inside write32, before SDK completion polling)
        first current-run counter poll -> bounded nonzero layer window
        existing S2MM submit -> MM2S submit
        bounded S2MM-busy/NPU-counter observation
        original MM2S wait -> S2MM wait, both length/error checks
        CPU cache sync -> canaries -> actual FFT output download
      return to SDK -> real NPU readiness -> actual output readback
  native NPU validation and three-head serial/overlap byte comparison
```

FFT buffers are allocated once by existing shared initialization. No allocation,
fill, route setup, device cache sync or dma_prepare is performed after NPU RUN.
The AXI DMA path is the existing Simple DMA primitive, not a newly invented SG
descriptor path. Preparation happens before BASE, not between BASE/SIZE/RUN.
SDK clear, MMU, model/session and actual register submission sequence remain intact.

The whole arena is not declared CPU-owned while DMA is live. `prepared_probe` is
a reservation, not a false DMA-completed flag; no LENGTH is submitted during prepare.
SDK PL read/write and allocation callbacks reject interleaving while reserved.
Job epoch, input verification, last acknowledged clear, clear generation, arena
extent, transport generation and RP configuration generation must still match at RUN.
This reservation is local to the explicitly armed probe, not a general W3 concurrency bypass.

On timeout/error/cancel or abandoned prepared state, retain device ownership,
quarantine and leases; disarm only retires the host pointer. No reset, forced drain,
lease deletion, automatic retry or false completion. If the NPU is already complete
before FFT triggering, no DMA is submitted; the still-idle prepared arena is returned
through actual CPU cache sync and the result remains INCONCLUSIVE.

## Timeline and actual progress criterion

`result.json` retains old fields and adds `timeline`, `failure_stage`,
`current_inference_instance_verified`, `dma_busy_samples` and `dma_busy_progress_verified`.
All nanosecond times use CLOCK_MONOTONIC. Zero means not reached/unavailable, not zero cost.

| Fields | Boundary |
|---|---|
| arm/route begin/end | Request reserve and existing FFT route/mode |
| descriptor_prepare begin/end | Full preparation before original BASE |
| zero_read begin/end, zero_layers | Actual current-clear counter read, must be zero |
| fill begin/end | Existing source/destination buffer filling |
| cache_device begin/end | Existing whole-arena ownership transfer |
| dma_prepare begin/end | Original S2MM and MM2S prepare calls |
| run_store begin/end | CPU actual RUN volatile store/barrier bounds, not internal RUN_ACCEPTED |
| callback enter/acquired/exit | Actual post-store hook and mutex waiting |
| first_layer_read begin/end, first_layers | First post-store counter read for this inference |
| s2mm begin/end, MM2S begin/end | Real submit function bounds around address/LENGTH writes |
| dma completion, layer_after | Both waits/length validation finished, then real layer counter |
| cache_cpu begin/end | Actual return to CPU after DMA, before output read |
| job/clear/configuration/transport generation, arena_bytes | Ownership and current-instance witness |

Serial baseline records its FFT preparation/transaction and its subsequent actual
NPU RUN/first read. `current_inference_instance_verified` is the armed overlap proof;
the serial baseline uses the unchanged native clear policy, not a fabricated overlap witness.

The success gate additionally requires at least two increasing current-NPU layer
samples bracketed by **hardware S2MM busy status before and after each sample**,
inside the real post-MM2S/pre-completion interval. Halted/idle/IOC/error/SG status
cannot witness progress. At most128 samples, no logging/extra device writes or
simulated sleeps inside that observation loop; original DMA waits still validate
both actual lengths and errors. Partial or missing evidence is INCONCLUSIVE even
when both computations complete. The C++ report independently rechecks raw samples
and timeline rather than trusting a native success flag alone.

This proves, if observed, current NPU layer progress while a real FFT DMA transaction
is busy. It **does not measure pure FFT-IP busy**; no verified independent FFT busy
signal exists in this interface. No API window is substituted for hardware evidence.
FFT raw output is saved/SHA-recorded but not numerically accepted, as requested.
NPU native validation and all three raw head comparisons remain mandatory.

## Reverse triggering assessment

Starting a complete SDK forward after FFT DMA is already live is not currently
safe: its preparation can use the shared PS staging arena/CDMA/cache domain.
A future reverse probe would have to finish the same input, MMU/clear and descriptor
preparation first, then use the original authorized RUN store (not duplicate or
replay guessed registers), and retain DMA ownership through recovery.
The single2048-frame DMA window is only about150us; reversing order does not ensure
an observable NPU layer transition within it. Therefore r11 first tests the prepared
NPU-first path, and does not expose an unqualified reverse/bypass switch. If that
still misses the window, use these measurements to decide the next legal trigger point.

## r10 memory/first-release work remains independent

No changes to r10 read-only SAR storage, independent diagnostics, first-release
markers or resource cleanup. Actual r10 initialize passed (HWM118.46MiB); first-submit
passed (HWM120.88MiB), completing Hard EO Prepare and SAR S2_0, with zero outstanding
requests/predictions and no lost Trace or OOM record. SAR S2_0 input6144000 bytes is
one quarter of the complete input. These are not 51-node completion or a diagnosis
of the historical r9 hang. The installed r10 formal_joint executable is not replaced
by this incremental probe package. Do not advance to full or periodic experiments.

## Build and software regression

```bash
cd /home/fmsh/hc_dag_runtime_CPU_preempt
cmake --build build/host/soft_overrun_gcc10 -j1
ctest --test-dir build/host/soft_overrun_gcc10 --output-on-failure
cmake --build build/aarch64/soft_overrun_m1 -j1
```

Host tests include real provider BASE/SIZE/RUN hook order with hardware substitutes,
stale counter/epoch rejection, prepared ownership, CDMA/allocation conflicts, partial
failure/cancel quarantine, no-progress INCONCLUSIVE and raw hardware-evidence predicates.
These tests do not qualify hardware parallelism. All existing tests remain enabled.
No79-case calibration or physical board experiment is run by this software delivery.

Final local validation: all36 CTest cases passed (8.07s); the three probe protocol,
evidence and CLI cases each passed10 consecutive runs. The complete AArch64 GNU9
build passed; the probe ELF is AArch64 with `$ORIGIN/../lib` RPATH. These are software
results only, not board acceptance.

## Manual board commands

**Every hardware --run requires a fresh full cold start.** Do not merely assume
Linux reboot clears PL/NPU. Do not run another hardware test first, delete leases
or retry in the same boot. The operator prepares matching TRY9 firmware and flags=1
after cold start. No SD mounts, file copying or flags writes are added to runtime.

Install after copying this archive and SHA to the fixed board root; old process must be exited:

```bash
cd /home/fmsh/experiment
mkdir -p runs
PKG=fft_npu_overlap_try9-prepared-r11.tar.gz
sha256sum -c "$PKG.sha256" &&
tar -xzf "$PKG" --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r11-install-check.log 2>&1
echo "INSTALL_RC=$?"
```

If0, shut down, then manually power off/on and restore firmware/flags by the existing procedure:

```bash
sync
poweroff
```

After logging in, do only this probe, with the serial baseline and one overlap attempt in the same Session:

```bash
cd /home/fmsh/experiment
RUN=runs/r11-fft-npu-$(date +%Y%m%d-%H%M%S)
if ./bin/fft_npu_overlap_board_test \
  --root "$PWD" --inspect-only --mode overlap \
  --firmware-root /lib/firmware \
  > "$RUN.preflight.json" 2> "$RUN.preflight.err"; then
  ./bin/fft_npu_overlap_board_test \
    --root "$PWD" --run --mode overlap \
    --acknowledge-device-ready --acknowledge-unverified-npu-fpga \
    --firmware-root /lib/firmware --output "$RUN" \
    2>&1 | tee -i "$RUN.console.log"
  RC=${PIPESTATUS[0]}
  echo "$RC" > "$RUN.exit-code"
  echo "RUN_RC=$RC OUTPUT=$RUN"
else
  echo "PREFLIGHT_FAILED"
  cat "$RUN.preflight.json"
  cat "$RUN.preflight.err"
fi
```

Stop after one attempt. Return0 only accepts this probe's device-completion/NPU-numeric/
busy-counter evidence, never pure FFT numerical/IP or general Runtime parallelism.
Return2/INCONCLUSIVE must not be relabeled PASS. Save failed results without retry:

```bash
OUT="${RUN}.results.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" \
  ! -name '*.tar.gz' ! -name '*.sha256' -print0 |
tar --null -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

Return archive/SHA through the existing shared board/ folder. Preserve leases and
historical outputs. Nothing in this delivery authorizes51-node or periodic board runs.
