# Stage 5 incremental integration

## Verified software milestones

1. Five-layer headers/sources, compatibility forwarding headers, read-only
   Function/Implementation/Resource registries, and the existing CpuBackend
   implemented on the existing CpuWorker. No additional CPU pool is created.
2. Real CPU FFT/IFFT (2048/4096), M2, gain preparation, and the existing layout
   transform localized from the frozen CSA implementation. The CSA application
   builds the original 30 nodes and 32 edges; built-in M1/M2/M3 resolve to
   10/20, 2/28 and 30/0 CPU/FPGA nodes respectively.

3. The formal CSA FPGA C adapter/bridge and shared hardware session are now
   localized behind CsaFpgaDeviceDriver and the existing FpgaBackend. All seven
   hardware stages and the legacy logical function alias support repeated
   asynchronous Batch submissions. Host tests inject hardware ops, not boards.

This is NOT full-CSA board acceptance. The real FPGA code is compiled and
linked but has not been executed on the board in this milestone.

## Contracts

- Register functions/implementations/capabilities, then `freeze()` before use.
  A function ID identifies the same parameter/buffer contract on CPU and FPGA.
  FPGA registry bindings select IFpgaDeviceDriver; they do not synthesize
  hardware results. Shared FPGA domain leases now enforce admission across
  resources using the same Registry instance.
- `CpuBackend::submit` is asynchronous. Requests are values and retain an owned
  Payload. Accepted requests callback exactly once, including errors; rejected
  requests do not callback. Operator-provided result identity is overwritten
  with the original request identity.
- CPU shutdown drains accepted work and callbacks and joins the same CpuWorker;
  use one CPU Backend per Worker/resource. Shutdown/destruction must be invoked
  on the owner/control thread, never inside that Backend's callback.
- Buffer descriptions/parameters are immutable after submission. The caller
  must not resize or mutate borrowed storage while leased. `BufferStorage`
  owns either memory or a duplicated regular-file descriptor. Registry checks
  extents; the executor checks function-specific shapes.
- Leases are deliberately conservative: all views sharing one storage object
  serialize, even when disjoint. Successful slices publish only their ranges;
  failed output is invalid; quarantined storage cannot be admitted again.
  Different storage objects referring to one file must not be used as aliases;
  S4/S8 explicitly reject input/output inode aliasing.
- CPU deadlines are absolute monotonic microseconds, checked before execution,
  between CSA frames and at result collection; there is no forced preemption.
  CPU operator time is an inclusive total, not hardware core latency.
- Runtime keeps failed jobs and template snapshots alive until dispatched
  operations settle, then retires their templates/nodes after removing pending
  queue references. Pending failed-job entries are discarded without changing
  scheduler priority comparisons. CPU and FPGA Backend completions share the
  request/job/node/resource validation path.
- Busy requests remain ready and are retried by the Runtime admission loop.
  This is not a new scheduling algorithm. Expired admission deadlines fail
  without executing the node. The 1 ms retry interval is control-loop polling,
  not simulated node execution time.
- `RuntimeManager::stop()` first closes admission, drains Backends and Workers,
  then stops its event thread. Registered Backend/Worker objects must not be
  destroyed independently while Runtime is active. The legacy NodeExecutor
  path is retained for the existing real SAR FFT board program and has no
  default sleep-based computation.

## FPGA session milestone

- Legacy `fft_configure` and formal `fft_configure_csa` are explicit protocol
  entries sharing the existing GPIO access module. One extended upstream DMA
  module serves both profiles; the original single-frame DMA prefix is unchanged.
- A process-wide hardware lease protects legacy/CSA session ownership. A CSA
  Driver owns one formal long session and one Worker; share that Driver and
  Registry across logical FPGA resources rather than opening per-node sessions.
- One Batch is executed frame by frame using global frame indices. All frames,
  output writes and native cache synchronization must finish before success.
  Partial failure invalidates output; hardware failure conservatively quarantines
  the invocation and session after native bounded cleanup. No automatic restart.
- Cancellation/deadline are checked at frame boundaries and collection. Active
  DMA is not forcibly interrupted by the new code; existing per-phase timeouts
  remain authoritative. The frozen C API reports phase failures as -1, so the
  hardware error code does not invent a specific timeout cause from elapsed time.
- Driver shutdown drains accepted work, callbacks and the Worker, then closes
  the formal session. Backend shutdown waits for outstanding Driver submission
  calls before closing it. Shutdown inside a CSA callback/submission observer is
  rejected with a logic_error; control-thread shutdown is required. Do not
  destroy the Backend or Driver inside their own callback.
- Static SUBMIT never calls FPGA Manager. This is not a DFX coordinator.

See `docs/csa_fpga_backend.md` for source closure, compatibility and manual
single-node board commands.

## Remaining milestones
- Parse custom JSON mappings/configure the application file Buffer table and
  complete board acceptance. The subsequent SAR/EO milestone now binds owned
  files and preserves M3 actual gains in per-column output. The current graph builder
  accepts the three frozen presets, not arbitrary mapping JSON overrides.
- The subsequent SAR/EO milestone binds S4/S8 full file payloads to the common
  Runtime board entry. Full-size board acceptance remains pending; CPU unit
  tests verify the unchanged layout core on a small tile-edge roundtrip.
- Existing CONFIG and RPStateManager interfaces are retained. Automatic
  CONFIG-before-SUBMIT orchestration is not implemented in this milestone.
- Real FPGA single-node and full M1/M2/M3 board tests remain manual and have not
  been run. Historical timing evidence is not WCET or current-ELF acceptance.

## Build

All artifacts stay under `build/`. AArch64: `cmake -S . -B build` then
`cmake --build build -j1` using the existing cross-compiler cache.
Host regression: configure `build/host` with native gcc/g++ and
`-DHC_BUILD_HOST_TESTS=ON`, build, then run CTest there. No FPGA devices are
opened by host regression. `test/` remains board-only.

## Validation recorded for this milestone

- Native Debug C++ build with `-Wall -Wextra -Wpedantic -Werror`: passed.
- CTest `execution_foundation` and `csa_cpu_adapter`: 2/2 passed.
- Foundation test repeated 20 times: 20/20 passed.
- AddressSanitizer + UndefinedBehaviorSanitizer: 2/2 passed, with
  `ASAN_OPTIONS=detect_leaks=0` (leak detection not claimed).
- AArch64 build of both existing board executables: passed after retrying
  GCC 9 internal compiler errors in standard-library headers. No algorithmic
  changes were made to work around these compiler crashes.
- Frozen interface SHA256 checks: all 5 passed. Vendor CPU subset checksums
  and original byte identities are recorded separately.
- No board execution, FPGA numerical acceptance or complete CSA run was performed.

## FPGA extension validation

The latest source adds the `csa_fpga_adapter` host regression to the two existing
tests. It checks repeated FFT/IFFT/M2 batches through the actual frozen C adapter
with injected hardware ops, mode/route selection, fused gains, shared-resource
Busy, partial failure/quarantine, cancellation, deadlines, callback uniqueness,
safe shutdown and both FFT handshake profiles. This is software interface
evidence only, not FPGA numerical acceptance. Results are reported separately
with each implementation handover.

Latest FPGA extension verification (2026-12-08): native CTest 3/3 passed
(0.05 s); `csa_fpga_adapter_test` repeated 20/20 passed; ASan + UBSan CTest
3/3 passed (0.13 s, `ASAN_OPTIONS=detect_leaks=0`). The three board targets,
including `csa_fpga_node_board_test`, compiled and linked as AArch64 ELF.
The new ELF contains the real formal bridge and FFT/M2 hardware session symbols.
Vendor, selected vector and frozen interface SHA256 checks passed, as did
`git diff --check`. No board program or actual FPGA operation was executed.
