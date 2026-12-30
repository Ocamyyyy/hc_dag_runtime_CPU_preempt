# r13: Runtime FFT/NPU compute-phase lease and r12 budget audit

## Delivered scope

The four-RM single-Job contract remains pinned to mapping `2a7ede9ec8ea6e45`, manifest
`bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480`.
No frozen budgets, task periods, offsets, mapping, RTA or historical measurements
are changed. No board test, periodic experiment or79-case recalibration is run here.

Software validation:37/37 host CTest passed (9.07s). Five protocol/runtime/ownership
cases each passed10 consecutive runs, including generic eligible requests accepted
while NPU is in-flight, identity retirement, actual native hook handoff, output
waiting for a held DMA frame, foreign SDK thread rejection, reuse uniqueness and
existing feedback regressions. All AArch64 targets built successfully. These are
software results, not hardware parallelism or RTA certification.

Two modes use the SAME RuntimeManager, Dispatcher, Backend and persistent Device:

- `--device-mode serial`: default full-API Session/domain fallback.
- `--device-mode fft-npu-window --acknowledge-unverified-compute-window`: experimental
  real Runtime path, not the independent probe and not a claim of certified hardware
  concurrency. The existing experimental NPU/DPR acknowledgement is also required.

The independent probe is retained unchanged as a diagnostic, not the primary test.

## Resource ownership and thread handoff

```mermaid
flowchart TD
  M[Model: frozen DAG / mapping / Buffer contexts] --> S[Existing FormalScheduler]
  S --> R[Runtime: ready / in-flight / path feedback / NPU INPUT lease]
  R --> D[Dispatcher: Registry implementation eligibility]
  D --> B[Existing CPU / FPGA / NPU Backend]
  B --> W[CPU2 CONFIG / RP0 / RP1 / NPU Workers]
  W --> E[EoSession: persistent dual-model Device]
  E --> P[Native provider: original RUN store]
  P --> O[Compute-only window: release Session mutex]
  O --> F[RP Worker: exclusive DMA / Router / PS arena lease]
  O --> N[NPU Worker: SDK layer polling / PL computation]
  F --> C[Frame completion / cache sync / drain]
  N --> Q[SDK shared access or output: request window close]
  Q --> C
  C --> T[NPU regains Session before CDMA / output]
  T --> U[Existing Backend completion callbacks]
  U --> R
```

The Registry implementation trait `independent_npu_compute` is published only by
the real CSA FFT/IFFT adapter (100/120/140/160). CPU and M2/NMS/ImageMake are not
silently qualified. Runtime queries the existing Backend via Dispatcher; it does
not embed CSA function numbers. FPGA resources keep the SAME shared DMA/Router
Registry domain. Only NPU uses a separate context domain in the experimental mode.

The provider opens the window AFTER the actual RUN store, on the same Worker that
installed the hook. Current input/clear epoch is checked. Only layer-count reads
remain concurrent. Before non-layer access, register mutation, allocation, CDMA
read/write or output-ready transition, the provider closes the window and regains
the Session mutex. Foreign-thread mutating SDK callbacks are rejected, not allowed
to unlock another thread's mutex. This SDK-thread condition requires board review.

A selected RP Worker may execute real FFT frames under a native compute lease;
whole-arena synchronization, original DMA order, length/error checks and drain are
retained. The NPU output phase cannot regain the arena until the current frame has
completed and returned ownership. A long FPGA Batch yields this lease at a frame
boundary when close is requested, waits for NPU ownership/output completion, then
resumes normally. This is host/transport arbitration, not hardware node preemption.
Accepted request ownership and callbacks remain on the original RP Worker.

| Pair | Before | r13 window mode |
|---|---|---|
| FFT/IFFT and current NPU compute | Full API serialized | Eligible after RUN; separate Device Workers |
| RP0 and RP1 data path | Shared DMA/Router/arena | Still exclusive |
| NPU upload/output and FFT arena | Shared staging/cache | Still exclusive; frame-boundary handoff |
| Any CONFIG and active device operation | Global drain/Rec/RP guards | Still exclusive in this milestone |
| Hard and Soft NPU | One context/input owner | Still exclusive |
| CPU private work and device | Independent | Unchanged |

NPU INPUT ownership persists across Hard InputUpload and inference, but no longer
excludes unrelated FPGA work for the entire Job. Runtime gates unsupported device
combinations before submission; it does not enqueue multiple Soft device requests
behind a lower-level lock. CONFIG remains separate from node completion.

This first resource-level mode does NOT guarantee a particular51-node workload
will naturally expose overlap: route setup, verification, cache/drain and short
NPU computation can still leave no overlap. No delays or extra computation are
inserted to make evidence appear. Non-target-RP DPR and RP1/NPU concurrency remain
unqualified, not globally enabled.

## Trace, feedback and lifetime

`CONFIG_REUSE` is emitted only AFTER an execution request is accepted, with its
nonzero request ID, Job/node, RP, configuration and bitstream SHA. Busy retries do
not increment reuse counts. Existing path credit/debit, future reservations,
Soft-overrun gating and exactly-once settlement are unchanged and regression-tested.

Repeated no-change dispatch-loop logs are replaced by state-change/periodic
`SCHEDULER_DECISION` aggregate counters. Final `RUNTIME_STATE` persists all calls,
total cost and maximum cost; exporter uses these counters rather than interpreting
sampled log count as scheduler call count. Prediction processing is not repeated
within the same logical tick without a state change. Initial and submission
predictions, CPU slices, ledger changes and safety gates are retained. Genuine
incremental overrun debits are NOT dropped to reduce file size.

Raw evidence includes `NPU_RUN_STORE`, `NPU_LAYER_PROGRESS`,
`NPU_COMPUTE_WINDOW_OPEN/CLOSED`, `BACKEND_FRAME_BEGIN/END`,
`FORMAL_FFT_TRANSACTION` and `NPU_COUNTER_DURING_FFT_DMA`. The latter reads the NPU
counter without modifying SDK counter state and brackets it with real RX status.
Only non-idle/non-error DMA samples before NPU completion can witness progress.
Whole API overlap, whole Batch span or a single constant layer count is not proof
of simultaneous hardware computation. No pure FFT-IP busy signal exists here.

Session data are still owned by existing Jobs/Buffer leases; no second pool/Device
or writable cross-Job Buffer is created. Soft native samples are cleared per
inference rather than growing over periodic calls. Native multi-call JSON records
have short FILE locks to prevent concurrent line corruption, not execution locks.
The r10 read-only SAR reference storage and independent memory checkpoints remain.

## r12 evidence and budget boundary audit

Actual r12:4 unique Jobs/51 unique completed requests; Hard EO3.105s, Hard SAR101.679s,
both met this contract's deadlines. Trace lost0; peak VmHWM130.68MiB, minimum
MemAvailable603.91MiB, OOM count0. This does not diagnose the historical r9 hang.

`tools/audit_board_budgets.py` streams returned archives without extracting binaries
or changing parameters. The delivered r12 audit has55 completed operations and13
over-budget records. Queue/lock waits are reported separately, never added again
to CPU service or the full API comparison. Unmeasured internal times remain unknown.

| r12 operation | Reserved ms | Actual API/service ms | Additional recorded evidence |
|---|---:|---:|---|
| Soft1 NPU |480|2339.688|model select0.328ms; queue0.120ms; lock0 |
| Soft2 NPU |480|823.387|model select0.334ms; queue0.118ms; lock0.001ms |
| SAR S7_3 |7687|11166.115|reference read3417.550ms |
| SAR S7_0 |7687|9909.529|reference read1669.940ms |
| DPR ImageMake |660|957.568|load call884.329ms; restore19.759ms |
| DPR NMS |785|1047.050|load call1009.114ms; restore14.459ms |
| DPR M2 |670|992.871|load call947.725ms; restore21.663ms |
| DPR FFT |744|1359.672|load call1088.597ms; restore30.166ms |

The Soft NPU excess is not explained by model selection or Worker queuing. r12
does not contain enough internal transfer/forward/return timings to assign the
remaining time reliably. r13 adds Soft upload/readback/clear/forward/output samples,
Hard native samples, FPGA output-write and window-output-wait components. Components
tagged nested overlap their parent and MUST NOT be summed as extra node demand.
Shared IO totals in a compute window may include concurrent FFT activity; do not
assign these totals exclusively to NPU.

SAR file-backed replay differs from preloaded calibration conditions: S7_3's file
read explains much of its excess, but subtracting it does NOT certify a replacement
budget. Four DPR load calls exceed reserved bounds; unclassified outer API remainder
is not invented as hardware activity. Only affected combinations need targeted
remeasurement (1 warmup/3 samples), then new empirical parameters plus mainline①
RTA/mapping review. No extra25% margin or in-place budget edit is applied here.

## Periodic experiment gate

The current four-RM deployment is explicitly single-Job-only. It cannot authorize
a finite periodic experiment. This delivery does NOT change its periods/deadlines,
delete future reservations or manufacture a periodic certificate. The existing
periodic loader/entry remains available for a NEW reviewed deployment configuration.
Required handoff: matching parameter SHA, reviewed API/IO conditions, resource
model, mapping, RTA/path budgets, finite release window and approval after this
single-Job window test. Until that bundle exists, do NOT run `--periodic`.

## Manual deployment and one single-Job experiment

Archive: `formal_joint_try9-runtime-window-r13.tar.gz` plus SHA, directly under shared
`/mnt/hgfs/ubuntu_share/experiment4.5.3/`. Install over r12; preserve runs/leases.

```bash
cd /home/fmsh/experiment
mkdir -p runs
PKG=formal_joint_try9-runtime-window-r13.tar.gz
sha256sum -c "$PKG.sha256" &&
tar -xzf "$PKG" --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r13-install-check.log 2>&1
echo "INSTALL_RC=$?"
```

Require0. **Before EVERY hardware run: full shutdown, physically power off/on,
then operator restores matching TRY9 firmware and flags=1.** Do not run another
hardware test first, delete leases or retry in the same boot.

```bash
sync
poweroff
```

After power-on and existing firmware preparation, execute in Bash:

```bash
cd /home/fmsh/experiment
RUN=runs/r13-four-rm-window-$(date +%Y%m%d-%H%M%S)
BIN="$PWD/bin/formal_joint_board_test"
set -- --root "$PWD" --single-job \
  --device-mode fft-npu-window --acknowledge-unverified-compute-window \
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

For the serial control, use a DIFFERENT cold start/RUN and replace the device-mode
line with `--device-mode serial`. Do not call the serial result a parallel test.
No numerical SAR acceptance is asserted for ReferenceReplay.

## Lightweight result return

Preserve full .bin outputs on the board; return logs first:

```bash
cd /home/fmsh/experiment
python3 tools/memory_diagnostics.py --output "$RUN.after-memory.jsonl"
OUT="${RUN}.logs.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" \
  ! -name '*.tar.gz' ! -name '*.sha256' -print0 |
tar --null --exclude='*.bin' -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

Return archive/SHA. Acceptance still requires4/51, no Hard miss, lost0, settled
requests, valid Buffer ownership and actual shared-resource Trace. If the workload
does not show hardware progress overlapping FFT, report that honestly; do not infer
parallelism from Worker/API overlap or rerun unchanged code blindly.
