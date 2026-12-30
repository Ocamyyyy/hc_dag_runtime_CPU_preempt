# r12: bounded real FFT train and serial four-RM fallback

## Scope and acceptance boundary

Incremental archive: `formal_joint_try9-multiframe-r12.tar.gz`, installed over r10
or r11 at `/home/fmsh/experiment`. No model, data, firmware, runs or lease changes.
No board execution, 79-case recalibration or periodic experiment is performed here.

The independent probe accepts `--frames 1..32` (default8). One serial FFT train plus
NPU baseline and one admitted FFT train during the second NPU RUN use the same
physical Session. Each frame executes actual RX/TX prepare, RX/TX submit, both DMA
waits and length/error checks, CPU sync, canary/output read and local drain.
The fixed input is reused read-only; each frame has its own8192-byte host output
extent. Every byte of all completed frames is archived in frame order. Frames
after NPU finishes still execute, but cannot witness NPU compute progress.

Every frame records API begin/end, fill/cache boundaries, DMA submission/completion,
layer observations and bounded raw RX-status-bracketed NPU samples. The current
inference clear/epoch/RUN witness is unchanged. Cancellation stops new frames;
partial success is not a completed train. DMA/preparation failures retain quarantine.
Working storage is bounded (maximum32 frames,128 raw samples/frame); no history
accumulates across requests. Native records are heap-owned, not large Worker stacks.

NPU raw heads must match the serial baseline and native numeric checks. FFT output
is saved/SHA-recorded without numeric acceptance, as requested. No sleeps simulate
computation. Whole-arena sync/drain and provider CDMA/allocation exclusion remain.

The evidence predicate accepts increasing current-NPU counters sampled while RX
is busy in different frames; each short frame need not contain a counter increment.
Samples must fall inside their own validated DMA interval, not a preparation gap.
The train span includes sync/drain gaps. Progress across this span is NOT a measured
continuous hardware overlap duration or proof of pure FFT-IP activity. DMA envelope
sum and frame execution-scope sum are reported separately. The overlap frame0
scope begins after the layer trigger and excludes its pre-RUN preparation, which
is recorded separately in descriptor/fill/cache/prepare timestamps. Subsequent
frame scopes include their own preparation and drain. Neither sum is a pure-IP
time or an unchanged single-node calibration API boundary. Missing evidence remains
INCONCLUSIVE, even if both computations succeed. No automatic retry.

`hardware_progress_across_fft_train` is the train acceptance predicate;
`hardware_progress_during_dma_fft_envelope` requires progress within one frame's
busy-bracketed samples. The former may be true while the latter remains false.
Neither supplies a continuous or pure-IP overlap duration.

## Runtime integration audit and remaining blocker

Existing four device lanes are reused: `src/device/eo_device_driver.cpp::Impl::loop`.
No extra Session, Backend or scheduler is introduced. `EoSession::Impl::execute`
still owns the Session mutex across `dag_run_npu`/`dag_soft_npu`, and Registry uses
the W3 shared submission domain. Therefore **general Backend resource-level
parallelism is NOT enabled in r12**. A complete FIFO of accepted FPGA requests
cannot safely be drained inside a RUN callback: those requests may require route
changes, reference I/O, gains, NMS/CDMA or CONFIG, all outside the narrow pre-admitted
FFT arena reservation. Releasing the mutex alone would race command state,
whole-arena ownership, current Job/model and SDK callbacks.

The controlled train remains inside the existing true post-RUN hook. The next
integration step must expose a bounded, resource-qualified prepared-request lease
and exactly-once completion handoff to the existing RP Worker, with scheduler-visible
ownership before submission. This is not supplied as an unsafe parallel switch.

| Operation pair | Current protection | r12 status |
|---|---|---|
| Prepared FFT train + current NPU RUN | One admitted probe; fixed route, owned arena, CDMA excluded | Explicit independent experiment |
| Generic FPGA + NPU full API | Registry W3 domain + Session mutex | Serial fallback only |
| RP0 + RP1 shared DMA/Router | Exclusive transport and whole-arena ownership | Not relaxed |
| CONFIG + target RP | RP ownership, Rec, drain/restore | Not relaxed |
| Hard/Soft NPU | Same persistent Device, model/INPUT lease | Exclusive, unchanged |
| CPU private computation + device | Existing CPU Workers/private Buffers | Unchanged |

Generic logs are extended, not reinterpreted: `NPU_RUN_STORE` records actual PS
store/barrier timestamps; `NPU_LAYER_PROGRESS` includes read boundaries and RUN
identity; `FORMAL_FFT_TRANSACTION` records real MM2S and validated completion
separately from API/drain. These are present in the joint program too. In serial
fallback the logs must not be presented as a parallelism demonstration.

## r9 startup and memory evidence

r10 actual initialization passed with RSS high-water118.46MiB; first-submit passed
with high-water120.88MiB, no recorded OOM, two actual CPU nodes and all outstanding
requests/predictions settled. SAR reference storage remains SHA-verified read-only
files instead of a364392160-byte long-lived memfd copy. File pages are reclaimable;
virtual mappings and shared references are not additional full copies. This does
not prove the original r9 hang was OOM, nor predict the full51-node peak. The joint
entry retains independent memory snapshots/heartbeat, release/plan diagnostics,
timeout, quarantine and failure Trace. The complete stage remains a board test.

The four-RM contract, manifest pin, calibrated reserved budgets, mapping, finite
single releases, deadlines, Soft offsets, feedback and safety gates are unchanged.
Its parallel-model RTA is not a serial-backend deadline certificate. Do not relax
budgets, disable protection or retry to force all51 nodes through.

## Software regression

Full host CTest36/36 passed. Six probe/frozen-contract/initialize/first-submit cases
each passed5 repetitions. All AArch64 targets built successfully. GCC9 initially
ICE'd in standard headers for runtime.cpp and eo_device_driver.cpp; original
failure/verbose retry logs are preserved, no safety checks removed. Final acceptance
used unchanged toolchain, single-threaded rebuild. No physical board validation.

## Install (old experiment process must have exited)

Copy archive and SHA to `/home/fmsh/experiment`, then:

```bash
cd /home/fmsh/experiment
mkdir -p runs
PKG=formal_joint_try9-multiframe-r12.tar.gz
sha256sum -c "$PKG.sha256" &&
tar -xzf "$PKG" --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r12-install-check.log 2>&1
echo "INSTALL_RC=$?"
```

Require0. Before EACH hardware run: full shutdown and physical power cycle, then
operator restores the matching TRY9 firmware in `/lib/firmware` and flags=1. No
mount/copy/flags write is added to runtime; no lease deletion. Inspect is read-only.

```bash
sync
poweroff
```

## A: Independent train probe (one fresh cold start)

```bash
cd /home/fmsh/experiment
RUN=runs/r12-fft-npu-$(date +%Y%m%d-%H%M%S)
if ./bin/fft_npu_overlap_board_test --root "$PWD" --inspect-only \
  --mode overlap --frames 8 --firmware-root /lib/firmware \
  > "$RUN.preflight.json" 2> "$RUN.preflight.err"; then
  ./bin/fft_npu_overlap_board_test --root "$PWD" --run \
    --mode overlap --frames 8 --firmware-root /lib/firmware \
    --acknowledge-device-ready --acknowledge-unverified-npu-fpga \
    --output "$RUN" 2>&1 | tee -i "$RUN.console.log"
  RC=${PIPESTATUS[0]}
  echo "$RC" > "$RUN.exit-code"
  echo "RUN_RC=$RC OUTPUT=$RUN"
else
  echo PREFLIGHT_FAILED
  cat "$RUN.preflight.json" "$RUN.preflight.err"
fi
```

No automatic repeated invocation. Report frame count/completions, NPU comparison,
busy samples and gaps even on exit2. No per-frame increment requirement.

## B: Four-RM51-node functional fallback (a DIFFERENT fresh cold start)

This can be tested independently of probe evidence under existing serial protection.
It is not the resource-parallel joint experiment. No periodic execution is authorized.

```bash
cd /home/fmsh/experiment
RUN=runs/r12-four-rm-serial-$(date +%Y%m%d-%H%M%S)
BIN="$PWD/bin/formal_joint_board_test"
set -- --root "$PWD" --single-job \
  --sar-mode ReferenceReplay --sar-reference-storage file \
  --timing-mode ACTUAL_FEEDBACK --rm-reuse \
  --hardware-manifest config/hardware/formal_joint_try9.json \
  --firmware-mode external --firmware-root /lib/firmware \
  --experimental-npu-dpr --acknowledge-unverified-dpr \
  --diagnostic-stage full --timeout-ms 300000 --output "$RUN"
if "$BIN" "$@" --inspect-only --verify-assets \
  > "$RUN.preflight.json" 2> "$RUN.preflight.err"; then
  "$BIN" "$@" --run 2>&1 | tee -i "$RUN.console.log"
  RC=${PIPESTATUS[0]}
  echo "$RC" > "$RUN.exit-code"
  echo "RUN_RC=$RC OUTPUT=$RUN"
else
  echo PREFLIGHT_FAILED
  cat "$RUN.preflight.json" "$RUN.preflight.err"
fi
```

Required outcomes:4 Jobs/51 nodes completed, no Hard miss, four RM functions truly
executed, Trace complete/lost0, no unsettled requests or quarantined resource.
ReferenceReplay remains scheduling/execution validation, not SAR numerical acceptance.
If deadline or device failure occurs, preserve it; do not change mapping/timeouts
to claim success. Inspect/host regression cannot predict this board outcome.

## Export after either test, success or failure

```bash
cd /home/fmsh/experiment
python3 tools/memory_diagnostics.py --output "$RUN.after-memory.jsonl"
OUT="${RUN}.results.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" \
  ! -name '*.tar.gz' ! -name '*.sha256' -print0 |
tar --null -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

Return archive/SHA through existing shared board folder. Preserve the complete
device/hardware logs, diagnostics and FPGA/runtime sidecars. Do not start periodic
tests until the single-Job result and resource constraints have been reviewed.
