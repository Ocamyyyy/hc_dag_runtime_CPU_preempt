# Localized DAGTest EO node implementation

## r25 private CPU context adaptation

The local `dag/runtime.cpp` shares a process-pinned, immutable source bundle
(images, quantization lookup and reference bytes) between private Job runtimes.
OpenCV's global thread count is set only during the first source initialization,
before any application invocation; subsequent Jobs do not mutate it or reread
the source files. Mutable images, tensors, tickets, decoded boxes and samples
remain private to each DagRuntime. Changing the asset working directory in the
same process is rejected. The application adapter permits ordered cross-core
handoff using per-Job acquire/release ownership and rejects reentrancy without
blocking or holding a global mutex across CPU safe points. These changes do not
modify hardware or the frozen algorithm snapshot. QEMU CPU-only tests use real
operators and reference inference heads, not real NPU inference or board timing.

## r15 completion observation

The original eo_done safety predicates (real layer completion, input epoch, cache
ownership, completed/error-free CDMA generation and controller health) run before
a thread-local observation hook. The hook only posts an identity-bearing Runtime
progress event. Original trace validation, mandatory lease fsync/rename and final
Backend callback remain in place. A reference-mode successor may use a distinct
read-only Buffer before the final callback; this does not release the physical
resource, count the producer physically completed or settle its path credit. Tail failures
still fail the Job. Normal data flow keeps its original final-callback boundary.

## r14 local runtime integration

The r13 runtime compute hook is extended with a Session-owned real FFT frame
handoff, not a second DMA implementation. The local adapter checks RP generation,
FFT size and protocol control before retaining an unchanged route across an NPU
turn. Per-frame cache ownership, original transfer order and completion checks
remain. Native RUN/layer observations now also use the persistent operation log
when SDK light logging is enabled. Shared diagnostic JSON writes are FILE-locked.
Lease flush/fsync/rename and their error handling remain unchanged; timing wraps
them. Only diagnostic CONFIG-log per-line fsync is removed (fflush and final error
checks remain). The FPGA Manager loader reports monotonic sysfs-open/write/close
times through a short pipe without changing firmware content or register timing.
These are local synchronization/instrumentation changes; upstream frozen sources
and SOURCE_SHA256SUMS are not modified. See docs/r14_bidirectional_runtime.md.

## Isolated FFT/NPU compute-window probe

Local additions to `dag/shared_device.c` and `hw/provider.c` are opt-in and used
by `test/fft_npu_overlap_board_test.cpp`, not the DAG dispatcher. The existing
2048 forward route, DMA preparation/submission/wait and output synchronization
are reused without a second DMA implementation. A held immutable input and a
separate writable output are armed before forward. Immediately after the real
RUN store, the provider observes nonzero, incomplete hardware layer progress
before executing one FFT transaction. No upload, output CDMA, DPR, model switch
or second SDK invocation is allowed inside this window. Provider callbacks are
serialized; the hook never reenters the SDK, Session mutex or scheduler.

The pending-NPU/local-clean exception is thread-local and restricted to that
single armed transaction. Command, lease, MIG, GPIO, Writer, DMA, canary and
failure quarantine checks remain; ordinary FFT/M2/DPR paths are not unguarded.
The existing whole PS staging-arena cache ownership is retained: during this
controlled window NPU operates on held PLDDR allocations and all host CDMA
callbacks are excluded. This does NOT implement arbitrary concurrent CDMA,
per-Buffer arena ownership or general full-DAG resource parallel dispatch.

Timing samples bracket MM2S submission/S2MM observed completion and real NPU
layer reads. They are not FPGA-IP busy signals or cycle-accurate overlap proof.
Manual board numerical and overlap validation is pending. Only this affected
FFT/NPU combination needs directed timing checks; prior 79 samples are unchanged.

## Configuration continuation fix (2026-12-29)

Local change: `dag/shared_dfx_transport.c` launches the repository-owned sibling
`bin/fpga_manager_loader` using `posix_spawn`, not `fork` from the multithreaded
NPU SDK process. This avoids invoking SDK/pthread atfork handlers. The helper
only opens, writes the validated firmware basename, and closes the manager node.
Register, isolation, restore, DMA and cache ordering are unchanged. Configuration
stage records are flushed and fsynced independently of light MMIO logging.
The observed board hang is localized to CONFIG; an SDK atfork deadlock is a
plausible cause, not a board-confirmed diagnosis. Existing r3 completed node
measurements may be inherited with an explicit audited flag; CONFIG/MODEL groups
are not inherited across this change. No original reference repository modified.

## Serial full-capability calibration adaptation (2026-12-29)

The external DAGTest snapshot has no Git metadata. The additional shared M2
route/coefficient/packet sequence is extracted from its localized RPTest
`sar/vendor/rp/b1/manual/fullrm_w3/fourcase/hardware.c`, SHA256
`cb7dcb834774b5e84f3190eea7c821b7bc8a49f84b7ea250dc0663393d98bae2`.
`fc_sar_m2_route`, `fc_sar_m2`, `fc_packet`, `fc_m2_idle` are adapted in
`dag/shared_device.c` to borrow the existing W3 Hardware and retained 16KiB
source/destination allocations. Register order, per-frame coefficient load,
DMA start/wait, stream gates, cache transitions, canaries and status checks
are preserved. Golden comparison, independent session admission, internal
DFX probe scheduling and the original application loop are not imported.
This is not the older GPIO-chardev static M2 driver and does not initialize it.

Hard half ImageMake calls the existing native ticket/execute/output path;
private CPU Join accepts actual completed half Buffers using the same three
copies as dag_join, removing any assumption that CPU and FPGA share tickets.
CPU NMS calls existing dag_nms_submit(DAG_CPU)/execute/output, not a new NMS.
Soft mask packets use the existing namespaced b1_nms_encode with Q15=16384,
all_classes=0 (class-aware); Hard EO retains Q15=14746. The common RP0 transport accepts
these two explicit profiles, with one monotonic sequence across both callers.
The soft numeric source SHA256 is
`a92abdb326cc828b36af735c4f8c0513981fd7e24b6b86bbe60ffba9e78d84f8`.
No new golden comparison is inside a timed execution API.

Native model timing measures activate/prepare_invocation around the already
validated calls without moving them. A read-only Worker residency probe checks
the last successful hashed load plus local drain; it neither loads a BIN nor
claims an independently readable live cryptographic RM identity. One W3 lock
and all protected leases remain. These adaptations require manual board
verification and do not certify new hardware coexistence or numerical results.

## Shared formal device integration

The current single-Job adapter is described in docs/formal_joint_single_job.md.
It uses the existing W3Context, PS allocator, DMA/CDMA and Device, never a second
static CSA hardware session. The synchronous CSA frame adapter/gain preparation
is reused through callbacks; no FFT algorithm or alternate DMA implementation
is added. Source snapshots were read only:

| RPTest source | SHA256 |
|---|---|
| b1/manual/fullrm_w3/fourcase/dfx_transport.c | 12c18f7f9f744770c4b897a1864a21b15ef8f113bd3eb11f17cdc7dcba363bed |
| b1/manual/fullrm_w3/fourcase/hardware.c | cb7dcb834774b5e84f3190eea7c821b7bc8a49f84b7ea250dc0663393d98bae2 |
| v2/src/protocol.c | d9e951ee2579439aed8b7a3643ea8722cc847903b903b57651f22066054f9679 |
| v2/src/linux.c | 63c2c86832795858294704480a71a4b316b609efb9fcede850054586131dcc09 |
| b1/src/runner.c | fc00ef48f43f4669897078bd507ac0d558d136f29754b137f284d5e5e148c47a |

dag/shared_dfx_transport.c localizes the loader and hardware_snapshot (busread
redirected to the same Hardware Bus). Loader name is prefixed; flags are prepared
once and checked per load; the fork child uses only open/write/close/_exit, no
stdio or SDK teardown after multithreaded fork. Joint initialization now only
reads flags=1 prepared by the operator, with no flags store at initialization or
per configuration. Original isolation, firmware SHA,
timeout/state and non-target checks remain. shared_rp_protocol.c extracts the
original fft_init and 352 Writer predicate; only private rd/wr wrappers are
expanded to their identical Bus callbacks. shared_device.c borrows W3Context
instead of copying FCContext, adapts its local-ready/route/frame and RP restore
operations, and never calls fc_select's independent hardware/session owner.

ImageMake's existing path uses maximum-352-row retained allocations and local
320/352 views. The 352 parameters/completion predicate come from b1_imagemake;
no golden-output compare or original fourcase scheduling loop is copied.
Weak CPU checkpoints are added at row/candidate boundaries in original numeric
loops without changing arithmetic/order, and private CPU contexts consume actual
PS heads. Codec/resize/qsort opaque spans are not claimed WCET-certified.

The original light-log switch suppresses register-level disk traffic in the
joint mode. A separate buffered operation log preserves MODEL_SELECTED,
configuration restoration, FFT DMA frames and NPU output completion, checked
before completion publication. Initialization/cold-reset logs remain intact.
The authorized experiment remains serialized by one device Worker; no claim of
physical overlap, global drain, safe physical free or new numerical acceptance.
All borrowed source/licensing boundaries remain owner-managed; SHA is provenance,
not a redistribution license or a hardware safety certificate.

Imported from the user's local `/home/fmsh/DAGTest` snapshot on 2026-12-27.
That directory is not a Git repository. `SOURCE_SHA256SUMS` identifies source
bytes; `SHA256SUMS` identifies this local snapshot, including SDK dependencies.
No upstream files were modified. The external project's README and
`docs/EO_DAG_V2_BOARD_REVIEW.md` describe its own acceptance evidence, not
acceptance of the new mainline-2 executable.

## Second inference task: soft EO 640x352

This is not another input image for the 640x640 model. Its graph and capabilities
are copied separately under config/applications/soft_eo. Its full device adapter
is not imported: soft_eo/main.c requires its original four-PR preamble before
the NPU Session. That procedure cannot be silently skipped or folded into SUBMIT.

For the real CPU operators only, soft_cpu/src/numeric.c and three headers were
copied from the RPTest dependencies named in DAGTest soft_eo/SOURCE_ORIGIN.json.
The actual numeric.c and v2/src/data.c hashes match that frozen origin list.
soft_cpu/src/quantize.c is exactly data.c lines 11-21 plus the existing header
include. CMake namespaces its exported numeric/quantization symbols; algorithms
are unchanged. A local error logger is the only support implementation added.
soft_cpu/SOURCE_SHA256SUMS records the original complete files. No CMake path
references RPTest, DAGTest or their build trees. No soft-EO hardware/calibration
loop, four-PR loader or unused second-model dataset is copied into the runtime.

## Required closure

- `dag/runtime.cpp` exposes synchronous individual-node APIs, ticket ownership,
  persistent model/buffers, Prepare, CPU/FPGA ImageMake, Join/Transfer, static
  YOLOv5, CPU Decode and CPU/FPGA NMS. It contains no DAG scheduling loop.
- `src/main.cpp`, `src/device.hpp`, `src/post.hpp`, `imagemake/main.cpp` supply
  its original Model/Frame/SDK helpers. A local `HC_EO_NODE_LIBRARY` guard omits
  the old baseline executable entry. No upstream CLI is called or parsed.
- `hw/`, `imagemake/{linux,protocol,image_hw}.c` and `dag/{linux,image_hw,nms,
  nms_hw,io,trace}.c` retain the original MMIO, guarded buffers, cache, mailbox,
  NPU policy, transport and completion sequence. The root Linux/protocol/trace
  objects are included through the original specialized translation units.
- `generated/model.hpp` is the unchanged upstream `build/model.hpp`, not a
  dependency on its build directory. It fixes YOLO model IDs, scales and anchors.
- The original DPR loader and main/dpr_main application loops are NOT imported.
  `dag/resident_only.c` is a local fail-closed DPR stub plus the existing live
  identity formatting with constant resident generations. No config writes.
- Link-time wrapping of cache/DMA calls is unchanged. To coexist with the older
  CSA C modules, local compile definitions namespace only duplicate utility
  symbols: now_ms, read_num/read_text/write_text, jget/jnum and sha256_fd.
  No hardware sequence or numerical algorithm is replaced.

## SDK / ABI / distribution

Prebuilt `deps/a` and `lib` files are now supplied through the separate `eo-sdk`
asset package, not committed Git objects. Restore them into these same local
paths before enabling HC_BUILD_EO_DEVICE. Headers and source remain in Git.
The original SHA manifests still identify the complete localized snapshot;
verification of SDK binaries requires restoring that package first.

`deps/include`, `deps/a` and `lib` are necessary local copies from the accepted
EO build, not downloaded or rebuilt versions. They are AArch64 binaries and
must never be linked into x86_64 host regression.

- Icraft XRT: `3.6.2.0-06264b2(2409111903)`.
- Icraft XIR: `3.6.2.0-ac71183(2409111903)`.
- OpenCV headers/static libraries and their codec dependencies come from the
  same DAGTest `deps` snapshot. Runtime uses the copied Icraft shared libraries
  and standard AArch64 Linux glibc/libstdc++/pthread/dl dependencies.
- Deployed `DagDetection` is 40 bytes (u32 row, f32 score, four f64 coordinates).
  The public task Buffer wraps it in a u64 count plus capacity 25200.

No blanket project/SDK redistribution license was found in the provided
snapshot. Preserve notices in the included headers; this localization is for
the owner's thesis environment. Confirm SDK, OpenCV/codec and dataset rights
before any external redistribution. SHA lists do not grant a license.

## Explicit experimental NPU/DPR admission

The local dag/runtime.cpp now has two narrowly scoped mainline-2 guard hooks:
immediately before SDK forward, and after actual ready/layer checks but before
output CDMA. The former opens an explicitly opted-in NPU API window; the latter
waits at most ten monotonic seconds for an accepted CONFIG before reserving the
output-transfer phase. Default resident-only ownership makes both hooks no-ops.
The extra barrier timing is non-additive; it remains part of the full NPU API
occupancy. MMIO, reset/clear, forward, completion checks, cache synchronization,
data layouts and numerical algorithms retain their original order.

SOURCE_SHA256SUMS remains the original imported source identity; SHA256SUMS
records the modified local runtime.cpp. The original DAGTest and RPTest sources
were not changed. This is not the RPTest dual-model port or its Native DPR loader:
CONFIG still uses the existing mainline-2 FpgaBackend/LinuxFpgaManagerDriver.
The resident_only.c internal loader remains closed, rather than inventing its
missing isolation/rebind implementation. Experimental authorization is not a
hardware safety certificate or evidence of actual PCAP/NPU compute overlap.

## Dual-resident model port

`hw/dual_session.c` is RPTest b1/manual/dual_model_try9/ownership.c, original
SHA256 6454bffffe39b535c78ec33b8774f27785ecfd26835034d0e49f2d519bbd9310;
its include is redirected to the local minimal header. The source version
is 0.1.1, as pinned in references/hardware/dual_model_aba/PROVENANCE.md. No
external repository is used at build/runtime and no upstream file was changed.

The corresponding read-only reference main.cpp SHA256 is
88c945b6ad15fbeb9a268a9a1e4fc92800218fd38341d82c4c872be80ab01e31;
device.hpp SHA256 is 3c9876cccdecbab9b811fc0a60af7583d3b2c7ac38281b1d105a8023a70d0ea6.
The existing localized SDK device adapter is reused, not a second Device/plugin.

Model::init/apply_view/attach now share the existing Device adapter and apply
logic. The new dag_create_dual path preserves the verified model apply order:
352 model first, cold Device initialization once, then 640 model on that same
Device with a derived per-Session policy. Unlike the original ABA experiment,
both applies now precede the first task execution, so this startup sequence
still requires board validation. Both SDK Sessions and all allocations
remain resident, with all cross-model physical extents checked disjoint.
dag_create and its old single-model call sites remain source compatible.

dag_soft_npu consumes actual invocation INPUT bytes, uploads/readbacks the owned
SDK INPUT, performs the original clear/SDK forward/ready/72-layer checks and
actual output CDMA before success. It does not load a saved output, call an
external CLI, run numerical golden comparison, or recreate Sessions per node.
Hard and Soft activation select their own policies; resume refreshes the shared
MMU snapshot before SDK-driven table restoration. Per-model Session identities
and MODEL_SELECTED events are recorded. The local dual_policy_begin wrapper
selects the original first-run raw MMU snapshot or consumed-policy resume,
matching the two paths in dual_model_try9/main.cpp Model::run; it introduces no
register writes or reset. Failed snapshot poisons the policy. Shutdown/failure retain the dual native
context rather than freeing uncertain device allocations.

This is a code port plus build/interface validation, not a fresh board-level
ABA acceptance or the completed dual-RP four-task integration. The old
resident-only FPGA adapter and independent static CSA driver still cannot be
composed by merely enabling the DPR flag; a single physical resource owner and
real RM restart/rebind path must connect their execution operations first.

## r10 mainline-2 diagnostic/probe delta (base b08ae696)

Only the localized copy is changed. `dag/runtime.cpp` records independent memory
checkpoints before/after the Hard640/Soft352 Network and Session construction;
no SDK allocation, MMU restore, model identity or algorithm is substituted.
`dag/shared_device.c::dag_shared_probe_arm` prepares the existing FFT route/mode
before the real NPU RUN; `dag_shared_probe_after_run` then performs the unchanged
DMA frame transaction. The layer-register/MM2S/S2MM evidence checks and all
ordinary W3/NPU guards remain. This is the explicitly authorized isolated probe,
not a general Runtime parallelism or DPR safety qualification. Original snapshot
SHA manifests remain provenance of the upstream bytes, not hashes of these
intentional local edits. See `docs/r10_memory_and_startup_review.md` for boundaries.

## r11 isolated FFT/NPU preparation and observation delta (base ae4634a)

Only this localized snapshot is changed. `dag/shared_device.c` factors the same
fill/cache/prepare/S2MM/MM2S/wait/sync sequence into prepared and execution phases.
`hw/provider.c` invokes preparation before the original SDK RUN BASE write, after
ManualNpuPolicy configuration/clear confirmation. BASE/SIZE/RUN order is unchanged;
the pre-RUN software check adds no MMIO between descriptor words. The entire PS
arena remains device-owned until both DMA channels settle and CPU sync succeeds;
interleaved SDK CDMA/allocations are rejected while reserved. Failures quarantine
instead of resetting or reclaiming uncertain resources.
`hw/platform_w3.c` records actual RUN store barrier bounds and the first current-RUN
layer read. The probe retains bounded S2MM busy-bracketed NPU counter samples;
it does not infer pure FFT-IP activity. No algorithm, SDK reset/model sequence,
ordinary cache ownership rule, bitstream or accepted time parameter is replaced.
The isolated probe is opt-in, unqualified until manual board verification. Source
SHA manifests still describe original upstream bytes; local deltas are Git-versioned.
# r12 local incremental changes

The same r11 provider hook now admits a bounded train of 1..32 real FFT frames.
Every frame retains original RX/TX preparation, RX then TX submission, both DMA
wait/length checks, whole-arena CPU sync, canaries, download and local drain.
Outputs are separate host extents, hardware buffers reused only after completion.
RUN and layer progress logs include monotonic boundaries and RUN identity; FFT
transaction logs distinguish actual DMA from full API/drain. No general SDK
concurrency, static-shell change, register sequence change or numerical acceptance
is claimed. The original source manifests remain the upstream version reference.
# r13 local Runtime compute-phase integration

Native provider hooks release the existing Session only after the original RUN
store, retain layer polling, and reacquire before shared SDK/CDMA/output operations.
Current clear/input epoch and callback-thread identity are checked. A native
thread-local FFT lease reuses the original route/cache/DMA/wait/drain implementation;
no alternative DMA engine or external application scheduler is introduced. Raw
NPU/RX-status observations do not mutate SDK poll state. Short FILE record locks
protect JSON lines, not complete device operations. Soft inference stage timings
and per-inference sample reset are instrumentation/lifetime changes, not algorithms.
Source baseline and original register sequencing remain as in the upstream manifests.
This is explicitly authorized experimental software, not a hardware/RTA certificate.

## r18 local comparison instrumentation

`dag/runtime.cpp` retains the original SDK, DMA, clear, RUN, completion, output
and lease sequence. Additional samples expose Hard input model preparation and
Soft FRAME_ACTIVE/OUTPUTS_CAPTURED lease envelopes plus the existing observed
RUN-to-layer-ready duration. Lease/fsync native timings remain nested, not additive
to full API time. No register operation, numerical algorithm or safety gate changes.
Upstream source checksums remain the baseline; local modifications are tracked by Git.

## Fixed-TRY9 dual-RP phased candidate (2026-12-30)

The matching Windows review and draft are localized under
`references/hardware/try9_resources/`; exact SHA pins are in
`config/hardware/dual_rp_handoff.json`. New phase entry points in `dag/image_hw.c`
and the NMS preparation accessor in `dag/nms_hw.c` reuse the existing mailbox,
per-channel DMA prepare/submit/wait, allocator, integer NMS oracle and ImageMake
completion predicate. Legacy full-node entry points and their transfer sequence
remain unchanged. `hw/linux_w3.c` adds explicit cache-line/guard-range sync for
this exclusive FPGA-only pilot, not a global replacement for arena ownership.
No NPU Session, DPR, new register, whole-DMA reset or output FIFO is introduced.
Candidate input delivery and Guard/route ACK observations are not arithmetic-busy
signals; actual board and numerical acceptance remain pending.
# r22 runtime/IO candidates

Local changes retain the original durable lease mode. Explicit ownership-checkpoint
mode in hw/core.c/w3.h first persists a fail-closed receipt, checks inode/metadata
and every physical allocation extent, and only elides duplicate progress writes
when ownership is unchanged. Allocation changes still use fflush/fsync/rename;
receipt loss or persistence failure isolates the context. Progress is recorded in
the operation trace, never used as physical-release authorization. This is not a
new hardware/power-loss safety certificate. Generic local DPR gates remain.
dag/image_hw.c reserves fixed handoff buffers before epoch and retains critical
phase snapshots through dag_shared_record even in light MMIO mode. Upstream
DAGTest/RPTest, frozen hardware and imported SOURCE_SHA256SUMS remain untouched.

# r21 three-RM functional integration

Repository-local incremental changes only; no upstream source or hardware changes.
`dag/image_hw.c` reuses the original Soft352 parameters/Writer completion contract,
extends private-range handoff to function410, and serves ImageMake before the next
complete FFT frame without reinitializing its mode. No incomplete FFT frame park.
`dag/shared_device.c` adds a thread-local raw FFT frame hook and a controlled
RP0-only local-DPR prepare/load/restore probe while RP1 input is delivered and its
Writer buffers remain owned. `dag/shared_dfx_transport.c` reuses the existing
FPGA Manager loader without global reset/gate operations during transfer.
These extensions are host protocol tested candidates, not board safety evidence;
generic Runtime local-DPR concurrency and NPU-active DPR are not enabled by them.
The untouched imported hashes remain in SOURCE_SHA256SUMS; current local hashes
are retained in SHA256SUMS and each deployment source manifest.
Seven stale current-manifest entries from pre-existing r20 local adaptations were
also refreshed after checking their working bytes exactly match HEAD; their code
was not modified during r21. Imported SOURCE_SHA256SUMS remains unchanged.

# r20 finite Runtime integration

Local incremental adaptation only; upstream DAGTest/RPTest is unchanged. The r19
five-buffer NMS/ImageMake protocol is reused through a thread-local NMS execution
hook and an idle-session Runtime entry. Cache range synchronization, original RX
identity, Guard2/3 and Writer last-B checks are retained. FFT yields only after a
completed frame, then restores the route without FFT reinitialization. NPU/M2/DPR
remain exclusive. These new Runtime combinations are not board-qualified by the
earlier fixed-RP probe; no new RTL, DMA engine or FIFO is introduced.
