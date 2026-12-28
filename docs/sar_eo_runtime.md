# SAR / EO backend integration and three-core runtime

Full SAR/EO data, models and prebuilt AArch64 SDK libraries are independent local
packages, not Git payloads. Restore them using `tools/local_assets.py` and the
pinned catalog in `config/assets/local_assets.json`; see `docs/repository_assets.md`.
The ordinary host regression uses its own sparse Buffer-shape fixtures, never
the full SAR dataset. Missing EO SDK assets make EO_DEVICE=ON fail explicitly.

## Audit findings and boundaries

Three different application templates are retained: SAR has the frozen 30 nodes,
32 edges; hard-real-time EO has seven nodes, seven edges (640x640, one ship
class); soft-real-time EO has five nodes, four edges (640x352, 80 classes).
The two inference tasks have different models, data layouts and node semantics.
Hard EO test1/test2 are images for its model, not the two inference tasks.

Actual references inspected:

- DAGTest `dag/graph.json`, `dag/api.h`, `dag/runtime.cpp`: seven-node layout,
  buffer sizes, synchronous node API and per-session ownership.
- `src/main.cpp` Model::init, `src/device.hpp`, `hw/npu_policy.c`: real Icraft
  3.6.2 SDK, persistent BUYI Session/INPUT/heads, MMU checks, bounded forward.
- `dag/runtime.cpp` execute_image, run_npu, dag_decode, execute_nms;
  `dag/nms_hw.c` dag_nms_run and `imagemake/image_hw.c` im_half: actual CPU,
  ImageMake RP1, static NPU, CPU Decode and real NMS RP0 implementations.
- `docs/EO_DAG_V2_BOARD_REVIEW.md`, `docs/EO_DAG_FREEZE_V2.md`: upstream EO
  evidence and explicit prohibition of DPR after NPU initialization.
- `soft_eo/README.md`, graph.json, main.c, SOURCE_ORIGIN.json and
  `docs/soft_eo/SOFT_EO_BOARD_ACCEPTANCE.md`: a second, actually verified EO
  model with its own B/G/R/0 signed16 input, 80-class heads, integer NMS and
  mandatory four-PR initialization preamble before its persistent Session.
  `wf_prepare/cpu/image/npu/nms` and generated `bp_session_*` are its actual
  node/device interfaces. Its calibration resident/dpr loops are NOT imported.
- `sar/hardware.c` sar_hw_configure/frame/one_way_m2: a different D_native
  hardware profile with terminal M2 transition, not automatically interchangeable
  with the existing mainline-2 CSA static session.

The new adapter therefore retains the existing CSA Driver for its known static
profile. It does not silently switch it to DAGTest's SAR DFX transport. Combined
SAR FPGA + EO/NPU execution is rejected before hardware access. The combined
entry currently admits SAR M3 (CPU only) + resident EO, and only one EO image
owns the persistent session per release. Periods are modeled, but this manual
entry performs one Job per selected application, not a periodic campaign.

## Five-layer call chain

```text
config + frozen graph -> Model TaskTemplate + per-Job Buffer views
 -> BaselineScheduler / RuntimeManager (control CPU)
 -> Dispatcher -> Function/Resource validation
 -> CpuBackend (two existing CpuWorkers)
 -> FpgaBackend (existing static CSA or admitted resident EO RPs)
 -> NpuBackend (same ExecutionRequest/Result, nonpreemptable)
 -> shared EoDeviceDriver Worker -> EoSession -> original individual-node API
 -> current owned outputs -> asynchronous event -> Runtime identity checks/DAG
```

No second scheduler, RuntimeManager or DAG loop is imported. The private upstream
type named DagRuntime is only a persistent node/device context behind EoSession.
Calls to dag_create initialize the device/model once, outside the Runtime event
loop. Native blocking execute/forward/transfer calls occur on a CpuWorker or
device Worker, never on the Runtime control event thread.

## Function and resource registration

| Logical function | CPU | FPGA | NPU |
|---|---|---|---|
| 100/2048 S2,120 S5,140 S7,160 S10 FFT/IFFT | frozen real CPU | existing CSA static Driver | no |
| 110 S3,130 S6,150 S9 M2 | frozen real CPU | existing CSA static Driver | no |
| 200 S4,210 S8 layout | frozen real CPU | no | no |
| 300 hard EO Prepare | OpenCV letterbox/RGB | no | no |
| 310 hard EO ImageMake (half parameter 0/1) | frozen Host Cast lookup | resident RP1 LUT ImageMake | no |
| 320 hard EO JoinTransfer | actual stitch + CDMA, composite CPU node | no standalone compute implementation | no |
| 330 hard EO YOLOv5s | no registered inference fallback | no | real static Icraft BUYI |
| 340 hard EO Decode | actual C32 dequantization / decode / filtering | no | no |
| 350 hard EO NMS | actual stable float NMS | real resident RP0 NMS | no |
| 400 soft EO Prepare | native JPEG/crop interface NOT YET adapted | no | no |
| 410 soft EO ImageMake | real original mean128/Q10=1016 quantizer | verified upstream, NOT bound here | no |
| 420 soft EO YOLOv5s 352 | no inference fallback | no | verified upstream, NOT bound here |
| 430 soft EO Decode | real frozen 80-class b1_decode | no | no |
| 440 soft EO NMS | real class-aware integer Q15 oracle | verified upstream, NOT bound here | no |

EO functions are local IDs, not edits to frozen CSA IDs. Resource 0/1 are the two
CPU Workers; CSA static resource 30; EO RP1=40 (rp=1, config=1), RP0=41 (rp=0,
config=1), NPU=50. The config IDs identify the pinned catalog entries recorded
in config/hardware/eo; they are not FFT mode words or synthesized filenames.
The resident catalog is metadata only: generic FPGA Manager flags/firmware
writes do not implement D_native Guard/Writer isolation and restoration and
must not be used as a substitute for that pre-NPU protocol.
Rec=60 is a reserved single configuration resource in the prototype, not an
implemented configuration scheduler or an occupied NPU resource.

Soft CPU code comes from the exact RPTest dependencies listed in DAGTest's
SOURCE_ORIGIN.json: b1/src/numeric.c SHA 13571582743700b1bc8d677adb6138ac1b9de62563ba31124734a85d0e045753
and the unchanged imagemake_quantize excerpt of v2/src/data.c. CPU functions
410/430/440 work through the same CpuBackend even without the AArch64 SDK.
They never alias hard EO's LUT, three 18-channel heads, floating coordinates
or single-class NMS. Source graph/capability JSONs are copied unchanged;
historical PENDING fields in that source snapshot are not silently upgraded.

Without HC_BUILD_EO_DEVICE, hard EO definitions can be inspected but no unavailable
hard CPU/FPGA/NPU implementations/capabilities are registered. Soft CPU operators
remain available. Registration does not
equate a compiled SDK to mainline-2 hardware acceptance.

## Affinity and thread ownership

config/runtime/three_core.conf specifies control_core, compute_core_0,
compute_core_1 and device_core. The first three must be distinct and available
in the caller's allowed CPU mask. device_core may share control, but not compute.
The default board example is control=0, Workers=1/2, device=0. Invalid masks or
failed pthread_setaffinity_np are errors; no two-core fallback.

- Runtime/Scheduling/Dispatcher run on the checked control thread; main/control
  is also pinned after initialization. CpuBackend reuses exactly two CpuWorkers.
- CPU operators record sched_getcpu before/after execution; target mismatch fails.
- EO FPGA/NPU share one checked device Worker/session. CSA has its existing
  Worker with an optional checked device_cpu_core. FPGA Manager has a separate
  asynchronous configuration Worker with the same optional affinity field.
- The SDK/OpenCV code is not a second application CPU scheduling pool. OpenCV
  retains its existing single-thread configuration.

The upstream EO node API is not thread-safe. Registry admission serializes its
session across CPU, ImageMake, NMS, NPU and CDMA calls; actual CPU calls still
run on their designated CpuWorkers. This does NOT claim parallel EO sibling
computation; SAR CPU work can use the other Worker concurrently.
EO also sets generic TaskTemplate.max_active_jobs=1: new image Jobs wait before
entering CPU queues, so a waiting Prepare cannot block an active image's later
CPU nodes. Original release/deadline timestamps are retained during this wait.

## Resources, data, failures and CONFIG

EO's physical exclusion domain is eo.shared-session-dma-cdma-npu, not separate
fictitious independent DMA/Router/CDMA engines. Busy domain or Buffer leases
return RESOURCE_BUSY for the existing Runtime retry path. Separate owning
Buffers are used for both RGB halves, C4 halves, resident input token, three
heads, candidates and kept detections. Native ticket bytes/job identity and
resident token epoch are checked; Decode compares its owned input to the actual
completed heads before using the frozen decoder.

NpuBackend uses the existing IFpgaDeviceDriver asynchronous value/callback
contract for the shared device Worker; FpgaDriverResult is the legacy type name
for its hardware completion envelope. It does not implement CNN arithmetic,
own a second Session or occupy Rec. Accepted requests are retained and drained;
rejections do not callback. Shutdown must be on an owner/control thread.

RESIDENT_RP is explicit pinned admission after the native session's initialization
and operator-confirmed profile; it is not fake CONFIG completion. Native checks
and actual per-execution Writer/NMS headers still apply. The original snapshot
does not prove an independent live RM identity; preserve the operator declaration
boundary. Dynamic RP CONFIG remains separate and required for nonresident RMs.
The EO Driver refuses CONFIG/reset entirely; its public entry never calls DPR.

The process hardware guard now also protects Linux FPGA Manager requests.
It rejects CONFIG while a native session is held; this is a coexistence safety
interlock, not a Rec lease charged to NPU inference. Configuration writes are
serialized across Driver instances. Write/state failure quarantines the process
except a missing firmware file before any write. EO teardown conservatively
prohibits hardware reuse in-process even after success: the upstream Native
global-drain/physical-free proof is absent. Existing same-boot native leases are
retained; no reset, automatic recovery or lease deletion is added.

Driver failures/ambiguous completion quarantine associated buffers/session;
on an ambiguous native EO failure the opaque SDK context is intentionally
retained until process exit instead of destroying potentially live handles.
unaccepted work cannot publish output. Native bounded waits and SDK deadlines
are preserved. Request deadlines are checked before and after device work;
there is no forced interruption of an active NPU forward. Failed Jobs retain
accepted operations until settlement. Request/job/node/resource/function/RP/
config identity is checked before Runtime updates state. CONFIG has its own
event domain and never advances the DAG. Stopping the Runtime drains accepted
work then marks unadmitted nodes failed instead of reporting a successful Job.

## Configuration, timing and Trace

config/applications/eo/application.yaml and its unchanged graph.json document
the hard EO prototype; config/applications/soft_eo preserves the separate 5/4
prototype and unbound native capabilities. Existing frozen CSA files remain unchanged. The small
config/applications/sar_eo.conf is actually read by the manual entry for all three tasks'
task's period/deadline/offset; --timing and --topology override paths. Mapping
presets are explicit CLI selections, not a new arbitrary YAML/JSON parser or
static-mapping optimizer. SAR CPU batch suffixes 0/2 map to Worker 0, 1/3 to
Worker 1, and global layouts to Worker 0. EO mapping cc/cf/fc/ff chooses the two
ImageMake implementations; --eo-nms selects CPU/RP0 independently.

NODE SUMMARY records job/node/request, device/resource/function/RP/config,
target CPU, actual compute CPU, actual device Worker CPU, ready/dispatch/start/finish,
inclusive execution_us, completed frames, quarantine/state/error.
JOB SUMMARY records completed/total/unsettled nodes, monotonic release/finish/
deadline and end-to-end time. EO_RESULT and output files come from current valid
Buffers only. No golden comparison, accuracy or image-quality experiment runs.
Control-loop polling and Offset waits are not simulated node computation.

The common clock is std::chrono::steady_clock (Linux monotonic); native nested
samples retain CLOCK_MONOTONIC ns. Inclusive node envelopes must not be added
again to native DMA/forward/cache subintervals, nor to wall time. No pure IP
latency or WCET claim is made.

## Build and software-only verification

```bash
cmake -S . -B build/host -DCMAKE_C_COMPILER=/usr/bin/gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/g++ -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host -j1
ctest --test-dir build/host --output-on-failure --timeout 30

cmake -S . -B build -DCMAKE_C_COMPILER=/usr/bin/aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/aarch64-linux-gnu-g++ \
  -DHC_BUILD_HOST_TESTS=OFF -DHC_BUILD_EO_DEVICE=ON
cmake --build build -j1
cmake --build build --target eo_cpu_adapter_check -j1
qemu-aarch64-static -L /usr/aarch64-linux-gnu \
  -E LD_LIBRARY_PATH="$PWD/vendor/dagtest/lib" \
  build/eo_cpu_adapter_check "$PWD/data/eo"
```

The optional last target is under validation/host, not test/, and runs only real
CPU Prepare/ImageMake/Stitch/NMS. hardware=0/npu=0, no MMIO/NPU replay; Decode
must reject absent hardware heads. Native sar_eo_runtime regression uses an
explicitly software-only controlled Driver for the NPU interface, not YOLO
inference or performance evidence. It checks two real CPU Workers, control
affinity, Busy, dependencies, failure, Buffer ownership and CONFIG separation.
It also checks the distinct hard 7/7 and soft 5/4 model identities, executes the
real soft CPU ImageMake/80-class Decode/class-aware NMS on small unit inputs,
and rejects binding soft FPGA/NPU functions to the hard model's Session.

GCC 9 in this VM intermittently crashed inside standard-library headers during
native and cross compilation. No numerical source was changed to work around
it. A successful validation build used a compiler subprocess pinned to one
available VM CPU and a larger shell stack, for example
`taskset -c 0 bash -c 'ulimit -s unlimited; cmake --build build -j1'`.
This is a build-only workaround, NOT a single-core mode for the board program.

## Deployment and manual board entry

```bash
cmake --install build --prefix "$PWD/build/sar_eo_package"
cd build/sar_eo_package
find bin lib config data -type f -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS
sha256sum -c SHA256SUMS
```

Copy the CONTENTS to the SD card's /home/fmsh/hc_dag_runtime_board while it is
attached to the VM (or scp to that directory if SSH is available). No mounting
of a VM filesystem on the running board is required. Keep bin/, lib/, config/,
data/, README.md and SHA256SUMS together; SDK RPATH is $ORIGIN/../lib. On board:

```bash
cd /home/fmsh/hc_dag_runtime_board
sha256sum -c SHA256SUMS
./bin/sar_eo_runtime_board_test --inspect-only --application both
```

Inspect-only does not initialize devices, create output/state directories or
claim the running hardware identity. Verify the actual try9_B D_native full
boot and exclusive ownership externally; do not run the legacy sticky FFT
program in the same session. Only then, manually, once per fresh admitted boot:

```bash
mkdir -p logs
set -o pipefail
sudo ./bin/sar_eo_runtime_board_test --run --application both \
  --confirm-profile try9b-d-native --sar-mapping M3 --eo-images ff --eo-nms fpga \
  --eo-image 0 --output logs/sar-eo-run-001 2>&1 | tee logs/sar-eo-run-001.log
```

This releases SAR and hard EO Jobs through the common Runtime. It does NOT run
both YOLO models. --eo-model soft --inspect-only shows the five-node prototype;
--run with that selection fails before touching hardware because its native
Session adapter is unbound. Use --eo-image 1 only for another hard-EO image in a subsequent manually authorized session;
no batch campaign is started. Source images/model/coefficients are local.
For EO alone use --application eo with the same profile. For standalone SAR
FPGA use a separate known CSA static boot, --application sar --sar-mapping M1
(or M2), --confirm-profile csa-static and a new output directory. No bitstream
switch or automatic DPR is performed. Failure returns nonzero: preserve all
native logs/leases and current outputs, do not delete leases or auto-retry.

## Not implemented / not verified

- New executable has NOT run on a board. Upstream acceptance is not transferred
  to this binary, three-core arrangement or combined SAR CPU + EO execution.
- SAR FPGA + EO/NPU mixed physical-shell coexistence is blocked; adapting the
  D_native SAR terminal M2 path would require its own reviewed session policy.
- Automatic DFX CONFIG/SUBMIT coordination and safe recovery are not implemented.
- Soft EO native Prepare/FPGA/NPU adapters are NOT integrated. Its SDK and
  upstream evidence exist; the blocker is the distinct 352 model/session/buffer
  contract and mandatory four-PR initialization, not a missing SDK. That preamble
  must not be hidden inside initialize or SUBMIT or skipped to force reuse of
  the 640 session. A separate reviewed admission/node adapter is needed.
- No simultaneous hard/soft NPU model residency, CPU YOLO fallback or FPGA
  Decode/layout implementation is registered. Native global allocator/MMU
  ownership and model switching are not proven by single-model acceptance.
- NMS float CPU (>=0.45) and RP0 integer Q15 (strict >, 8192 max) differ in
  general; the original checked implementation is retained, never truncated.
- One EO image owns its node session. Generic max_active_jobs=1 admission defers
  additional Jobs before they enter CPU queues, preserving their release/deadline
  and avoiding head-of-line blocking of active-job successors. The board entry
  still releases only one Job per application; periodic campaigns are not tested.
- Arbitrary mapping file loading, formal Hard-Safe/RTA and energy-optimal fixed
  mapping remain external; BaselineScheduler's ordering is not changed.
- Process guards do not prove cross-process Native recovery or system-wide
  quarantine. Respect existing physical locks and operator recovery boundaries.
