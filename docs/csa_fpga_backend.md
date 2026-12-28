# CSA FPGA execution adapter

## Call chain and source closure

```text
ExecutionRequest -> FpgaBackend (Registry/domain/Buffer admission)
 -> CsaFpgaDeviceDriver (one Worker, one long hardware session)
 -> csa_fpga_execute_frame / csa_fpga_backend submit + wait
 -> csa_fpga_formal_ops -> csa_b1_hw_*
 -> Router + FFT/M2 GPIO + DMA + u-dma-buf cache sync
 -> owned output Buffer -> ExecutionResult -> RuntimeManager event
```

The synchronous frozen C interface is private implementation machinery inside
the Driver Worker. The public C++ asynchronous Backend interface is unchanged;
there is no second RuntimeManager or DAG execution loop.

Required source closure, all repository-local:

| Module | Files / symbols |
| --- | --- |
| Frozen frame adapter | `vendor/csa/src/csa_fpga_backend.c`, `csa_fpga_execute_frame` |
| Formal bridge | `vendor/csa/src/csa_fpga_formal_bridge.c`, `csa_fpga_formal_ops` |
| Long session | `vendor/ffttest/src/csa_2d_hw.c`, `csa_b1_hw_open/route_fft/fft_frame/route_m2/m2_frame_n/close` |
| DMA/cache | `dma_mmio.c`, `udmabuf.c`, existing ordered register access, packet polling and sync |
| M2/router | `m2.c`, `m2_gpio.c`, `axis_switch.c` |
| Contract/parser/link helpers | `fft_modes.c`, `fft_m2.c`, `batch_json.c`, `common.c`, `sha256.c` |
| Numerical metadata | Existing typed DAG and gain sources under `vendor/csa` |

The complete C objects are retained so their existing validation dependencies
link normally; no linker garbage-collection tricks or new register algorithms
are used. No `csa_mixed_executor`, root CSA runtime loop, batch CLI or prebuilt
foreign binary is imported. Both native and AArch64 link the real formal bridge.
Snapshot identities and the few local compatibility edits are documented in
`vendor/ffttest/PROVENANCE.md`, `vendor/csa/PROVENANCE.md`, their local
`SHA256SUMS` and original `SOURCE_SHA256SUMS` manifests.

## Session and ownership rules

Register CPU definitions, then `register_csa_fpga_functions`, then freeze the
Registry. Construct one CsaFpgaDeviceDriver for the physical FPGA and share it
with the relevant FpgaBackend resource bindings. Logical FPGA resources sharing
DMA/Router must use the same Registry and serialization-domain string. Registry
domain contention returns RESOURCE_BUSY before calling the Driver; Runtime's
existing admission retry handles it without failing the Job.

The Driver opens the formal session once, retains it across requests, and closes
it at shutdown. The Worker serializes route changes, FFT mode configuration,
M2 coefficient loading, hardware polling, cache synchronization and output copy.
No per-node DMA reset or new configuration-port scheduler is added.

Requests must be submitted through FpgaBackend, which holds Buffer leases until
completion. Driver calls do not independently re-acquire the Backend's lease.
Payload/Buffer descriptors remain immutable while accepted, and file storage
retains its own descriptor. Success is published only after the whole Batch is
complete and CPU-visible output has been written. File visibility is guaranteed
by completed writes; this is not a filesystem durability/fsync contract.

Cancellation is explicit via `FpgaBackend::cancel(request_id)`; Ctrl+C in the
board runner requests it once and waits. Active hardware finishes or fails its
existing bounded phase before cancellation is collected at a frame boundary.
Shutdown drains instead of silently dropping accepted requests. Invoke shutdown
on a control thread, never destroy a Backend/Driver from its own callback.

Hardware failure stops the Batch, performs the existing bounded session cleanup,
marks the invocation buffers QUARANTINED and prohibits session reuse. The
process-wide real-device guard also prevents legacy/CSA takeover after poisoning.
It is not a kernel-level quarantine: other processes must obey the native
cooperative locks and operator recovery policy. No automatic reset/retry or RP
recovery is claimed. The old sticky-done profile retains its own fresh-reset rule.

The native hardware API returns -1 for several phase failures including timeout;
the wrapper reports HARDWARE_FAILED and preserves native diagnostics rather than
inferring a false exact cause from elapsed time. An expired request deadline has
a separate DEADLINE_EXPIRED code. Timing is inclusive Batch I/O/control/adapter
time, not a pure FFT/M2 IP latency or a sum of independent phases.

## Functions and hardware profiles

| function_id | Stage | Samples | Operation / input preparation |
| --- | --- | --- | --- |
| 100 / 2048 | S2 | 2048 | forward FFT; 2048 is the explicit logical legacy alias |
| 110 | S3 | 2048 | M2 with fused Gain24 |
| 120 | S5 | 4096 | forward FFT |
| 130 | S6 | 4096 | M2 |
| 140 | S7 | 4096 | AA9 inverse FFT, fused Gain32 |
| 150 | S9 | 2048 | M2 |
| 160 | S10 | 2048 | inverse FFT, frozen per-column gain |

S4/S8 have no FPGA registration. S10 `peak_safe=1` remains CPU-only. S10 produces
an additional actual-gain metadata output using the same function signature as
the CPU path. FPGA input preparation is performed only by the frozen adapter,
not repeated by the wrapper. Every request is a subset of one frozen Batch,
with global `begin/end` indices preserved.

`rp_id=-1` and `configuration_id=-1` identify static PL. FFT mode words are not
DFX bitstream identifiers. `configure_async` rejects without callback; FPGA
Manager/RPStateManager remain separate. The legacy board program still selects
the sticky-done entry; the CSA Driver explicitly selects the repeated req-high /
done-low / req-low / done-high entry. Function ID 2048 does not implicitly select
the legacy handshake when used with the CSA Driver.

## Build and deploy (manual board operation)

```bash
# AArch64 artifacts remain directly under build/.
cmake -S . -B build -DCMAKE_C_COMPILER=/usr/bin/aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/aarch64-linux-gnu-g++ -DHC_BUILD_HOST_TESTS=OFF
cmake --build build -j1

# Native regression stays beneath build/ and does not open FPGA devices.
cmake -S . -B build/host -DCMAKE_C_COMPILER=/usr/bin/gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/g++ -DHC_BUILD_HOST_TESTS=ON
cmake --build build/host -j2
ctest --test-dir build/host --output-on-failure --timeout 30
```

Copy `build/csa_fpga_node_board_test`, `config/` and `data/csa_node_vectors/`
to a board working directory while its SD card is mounted in the VM. Preserve
relative paths, for example:

```text
/home/fmsh/hc_dag_runtime_board/
  bin/csa_fpga_node_board_test
  config/hardware/csa/...
  data/csa_node_vectors/...
  logs/
```

The deployed contract copies may be selected with `--fft-contract` and
`--m2-contract`; use the existing deployment contracts appropriate to the loaded
CSA AA9 static design. Repository templates are not automatically rewritten.
Do not use the old single-frame BOOT.bin for the CSA profile.

On the board, after confirming the actual static design and exclusive device
ownership (no other FFT/DMA/Router clients):

```bash
cd /home/fmsh/hc_dag_runtime_board
mkdir -p logs
set -o pipefail
./bin/csa_fpga_node_board_test --inspect-only \
  --input data/csa_node_vectors/fft_2048_forward_b6_column0/input.bin
```

The default mode never initializes the hardware or creates output files. The
following commands explicitly run hardware; they have NOT been executed by the
agent. Outputs must not already exist; choose a fresh log prefix for each run.

```bash
RUN=$(date +%Y%m%d-%H%M%S)

# S2 FFT, raw RADARSAT frame. No per-frame numerical reference is supplied.
sudo ./bin/csa_fpga_node_board_test --run --confirm-static-design --function 100 \
  --input data/csa_node_vectors/fft_2048_forward_b6_column0/input.bin \
  --output logs/$RUN-s2.bin --deadline-ms 30000 2>&1 | tee logs/$RUN-s2.log

# S5 FFT, including byte-exact comparison to the copied frozen reference.
sudo ./bin/csa_fpga_node_board_test --run --confirm-static-design --function 120 \
  --input data/csa_node_vectors/fft_4096_forward_b6_row0/input.bin \
  --reference data/csa_node_vectors/fft_4096_forward_b6_row0/expected.bin \
  --output logs/$RUN-s5.bin --deadline-ms 30000 2>&1 | tee logs/$RUN-s5.log

# S6 M2, using actual input/coefficient data and the frozen integer reference.
sudo ./bin/csa_fpga_node_board_test --run --confirm-static-design --function 130 \
  --input data/csa_node_vectors/m2_4096_s6_row0/input.bin \
  --coefficient data/csa_node_vectors/m2_4096_s6_row0/coeff.bin \
  --reference data/csa_node_vectors/m2_4096_s6_row0/expected.bin \
  --output logs/$RUN-s6.bin --deadline-ms 30000 2>&1 | tee logs/$RUN-s6.log

# S7 IFFT: preferably feed the immediately preceding successful S6 output.
# Gain32 is fused by the formal adapter. No matching S7 row-0 reference is bundled.
sudo ./bin/csa_fpga_node_board_test --run --confirm-static-design --function 140 \
  --input logs/$RUN-s6.bin --output logs/$RUN-s7.bin \
  --deadline-ms 30000 2>&1 | tee logs/$RUN-s7.log
```

Run each next command only after the previous command exits 0 and no quarantine
or teardown error is reported. Independent sessions may route repeatedly on the
CSA profile; this is not permission to run the legacy sticky-done profile twice
without its required reset. For a Batch use `--begin N --frames K`; input and
coefficient files must cover global offsets N*frame_bytes (S10 gain uses N*4).
The output is a compact K-frame slice. For S10, `--coefficient` names the frozen
u32 gain table, and an additional `OUTPUT.gain.u32` file records actual gains.
Do not feed already gain-prepared FFT test vectors as raw CSA stage inputs.

Acceptance requires exit 0, all requested frames completed, non-quarantined
output/session, and `REFERENCE byte_exact_match=1` when a matching reference is
supplied. S2/S7 completion without a reference is not a numerical/image PASS.
Preserve the logs and actual output, compare with the existing mainline-3
acceptance process, and only then advance to full M1/M2/M3 manual integration.
