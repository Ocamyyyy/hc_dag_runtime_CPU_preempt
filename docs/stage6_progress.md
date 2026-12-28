# SAR / two EO tasks / three-core milestone

Date: 2026-12-27. Existing uncommitted stage-5 work is preserved. No commit or
board experiment was created. Full audit, source symbols, build/deploy commands
and limitations: sar_eo_runtime.md.

## Implemented

- SAR retains 30 nodes / 32 edges, the existing CPU/FPGA implementations and
  static CSA session. Full owned file/slice payload binding and actual S10 gain
  metadata are now connected to the common Runtime board entry.
- Hard-real-time EO is 640x640, one class, seven nodes / seven edges. Its actual
  node APIs and persistent Icraft Session are localized and wrapped by the
  existing CpuBackend/FpgaBackend and the new NpuBackend. One device Worker and
  a common domain serialize the original DMA/Router/CDMA/NPU session.
- Soft-real-time EO is a DIFFERENT model: 640x352, 80 classes, five nodes / four
  edges, separate function IDs and Buffer signatures. Its real original CPU
  ImageMake/Decode/class-aware NMS are registered and tested. No 640-model alias.
- Three-core topology is configured and checked: two existing CpuWorkers plus
  a separate Runtime/control core. Device/config threads have explicit affinity
  options. Kernel affinity failures are errors, not successful degraded startup.
- Runtime routes NPU through the same request/result/event identity path.
  Generic max_active_jobs admission protects a persistent image context without
  putting its next Prepare in front of the active Job's CPU successors. Busy
  retries, failed-job settlement and stop-time failure outcomes are retained.
- EO resident RP admission is separate from CONFIG. NPU model residency blocks
  generic FPGA Manager writes via the process hardware interlock. No automatic
  DPR, recovery, new CPU thread pool or scheduling algorithm is introduced.
- The board entry exports node/job summaries and current valid EO outputs;
  config/model/data/SDK dependencies are internal to this repository.

## Explicitly incomplete / blocked

- Soft EO native Prepare/FPGA/NPU adapters are NOT bound. The reference SDK and
  source exist; its original initialization requires four actual PR operations
  BEFORE Session creation. A callable resident/pre-NPU admission contract must
  be reviewed separately; do not skip the preamble or hide it inside SUBMIT.
- Simultaneous hard/soft model residency/switching and SAR FPGA + EO/NPU shell
  coexistence are NOT established. Both are rejected rather than emulated.
- The DAGTest SAR D_native terminal M2 profile is not substituted for the
  existing static CSA Driver. Full DFX coordination and resource scheduling,
  formal Hard-Safe/RTA and the mapping optimizer remain external work.
- No new executable has passed actual board acceptance. Software checks do not
  prove DMA/Writer/NPU liveness, numerical image quality or detection accuracy.

## Actual validation

- Native CTest: execution_foundation, csa_cpu_adapter, csa_fpga_adapter and
  sar_eo_runtime, 4/4 passed (0.08 s recorded run).
- sar_eo_runtime repeated 10/10; csa_fpga_adapter repeated 20/20, passed.
- ASan + UBSan: 4/4 passed (0.28 s recorded run), with detect_leaks=0.
  No leak-detection claim; ambiguous native failure intentionally retains its
  opaque SDK context and physical leases until process exit.
- QEMU/AArch64 CPU-only native-node check: real Prepare, reverse-order CPU
  ImageMake siblings, Stitch and NMS passed; Decode rejected absent NPU heads.
  NPU and MMIO were not executed. This is not inference/hardware acceptance.
- All four board programs built/linked as AArch64, including the new
  sar_eo_runtime_board_test. Its ELF contains the real native SDK/frame and
  soft CPU symbols; deployment RPATH is $ORIGIN/../lib.
- Active compile_commands.json contains no source dependency on DAGTest,
  FFTTest_UserSpace or RPTest. Frozen CSA interface SHA checks passed; copied
  source, SDK, assets and the soft CPU origin hashes are recorded and checked.
- GCC 9 intermittently ICE'd in standard headers. Logs are retained in build/;
  pinned serial compiler subprocesses succeeded without changing algorithms.
