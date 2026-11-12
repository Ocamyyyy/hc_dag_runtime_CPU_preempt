# HC DAG Runtime CPU/FPGA Middleware

本仓库实现异构 DAG 的任务模型、调度与运行时执行、异步 FPGA Backend，以及面向具体星载应用的设备适配。当前真实应用原型是 RADARSAT-1 第 2017 列的 2048 点正向 FFT。

## 工程分层

- `config/applications/`：静态任务图原型和应用注册表；真实星载应用统一从这里选择配置。
- `include/task_model.h`、`src/task_model.cpp`：任务模板、节点实例和作业状态等任务模型。
- `include/{scheduler,dispatcher,runtime_manager}.h`、对应 `src/`：调度与运行时执行层；负责依赖推进、资源路由和完成事件去重。
- `include/backend.h`、`include/fpga_backend.h`、对应 `src/`：统一异步执行 Backend 与 FPGA 状态适配。
- `include/device/`、`src/device/`：设备驱动适配；Linux FPGA Manager 负责动态配置，SAR FFT Driver 负责静态 PL FFT 的真实 SUBMIT。
- `include/applications/`、`src/applications/`：具体星载应用；一个应用尽量集中在一个 `.cpp` 中，负责建立任务图和 CPU 节点数据处理。
- `test/`：仅保留板端硬件验收程序。程序默认只检查环境，必须显式传入 `--run`。

兼容头 `include/linux_fpga_manager_driver.h`、`include/sar_fft_device_driver.h` 和 `include/sar_fft_payload.h` 保留旧 include 路径，新增代码应使用分层后的路径。

## 调度器架构

```mermaid
flowchart TB
    CFG["config/applications<br/>静态任务图原型"] --> APP["Satellite Application<br/>RADARSAT-1 FFT"]
    APP --> MODEL["Task Model Layer<br/>TaskTemplate / NodeInstance / JobInstance"]

    subgraph RUNTIME["Scheduling & Runtime Execution Layer"]
        RM["RuntimeManager<br/>依赖推进 / 事件去重 / 作业状态"]
        SCH["BaselineScheduler<br/>现有策略"]
        DISP["Dispatcher<br/>CPU/FPGA 路由"]
        CPU["CpuWorker<br/>应用 CPU 节点执行器"]
        RM <--> SCH
        RM --> DISP
        DISP --> CPU
        CPU -->|NODE_FINISH| RM
    end

    MODEL --> RM

    subgraph BACKEND["Execution Backend Layer"]
        EB["ExecutionBackend"]
        MOCK["MockBackend"]
        FPGA["FpgaBackend<br/>异步回调 / RP 状态"]
        EB --> MOCK
        EB --> FPGA
    end

    DISP -->|ExecutionRequest| EB
    FPGA -->|ExecutionResult event| RM

    subgraph DEVICE["Device Adaptation Layer"]
        IFACE["IFpgaDeviceDriver"]
        FM["LinuxFpgaManagerDriver<br/>动态 RP CONFIG"]
        FFT["SarFftDeviceDriver<br/>静态 FFT SUBMIT"]
        CORE["vendor/ffttest core<br/>DMA / GPIO / u-dma-buf"]
        IFACE --> FM
        IFACE --> FFT
        FFT --> CORE
    end

    FPGA --> IFACE
    CORE --> HW["JFMQL100TAI900 / PCIE715<br/>DMA → XFFT → DMA"]
```

动态 RP 配置与静态 FFT 执行是两条不同路径：Linux FPGA Manager 的 CONFIG 完成不会推进 DAG；只有 `ExecutionBackend::submit()` 接受的节点请求返回成功 `ExecutionResult` 后，`RuntimeManager` 才推进后继节点。

## RADARSAT-1 FFT 原型

`config/applications/radarsat1_fft.yaml` 定义应用、任务和节点标识、固定资源映射、数据路径及判定阈值，其静态 DAG 为：

```text
A_PREPARE (CPU) -> B_FFT (static FPGA) -> C_PROCESS (CPU)
```

- A 读取 1536 个复数 `int16 I/Q` 样本，并补零到 2048 点。
- B 编译仓库内 `vendor/ffttest/` 中按原字节本地化的 `common.c`、`dma_mmio.c`、`udmabuf.c` 和 `gpio_ctrl.c`，执行真实 DMA/XFFT 流程。
- C 解析真实输出，计算能量、峰值，并可与 `fft_actual.bin` 比较 SNR 和复数相关系数。
- `ExecutionPayload` 以 `shared_ptr` 保证 CPU/FPGA 异步执行期间缓冲区生命周期。

输入、参考结果和硬件契约分别位于仓库内 `data/radarsat1/` 与 `config/hardware/sar_fft/`，默认配置不依赖外部仓库或环境变量。

板端日志分别报告 CPU A 数据准备、DMA/FFT 整体、FPGA Backend、CPU C 结果处理和 DAG 端到端耗时，并以 `NODE SUMMARY`、`JOB SUMMARY` 输出节点状态、目标/实际 CPU 核和资源编号。`fpga_dma_fft_total_us` 的边界是 DMA 传输启动至完成轮询返回，包含 MM2S、XFFT 流处理和 S2MM，不能解释为 FFT IP 的纯计算时间。

## 构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

`test/` 不包含本机 Mock/Fake 或 CTest 工程。`build/` 使用 AArch64 交叉编译器生成板端验收程序，不能在 x86 主机直接执行。

## AArch64 板端运行

当前 `build/` 使用工程既有的 AArch64 交叉编译配置。首次配置或重新创建该目录时可显式指定编译器：

```bash
CC=aarch64-linux-gnu-gcc CXX=aarch64-linux-gnu-g++ \
cmake -S . -B build
cmake --build build --target sar_fft_runtime_board_test -j
ssh root@BOARD_IP 'mkdir -p /tmp/hc_runtime'
scp build/sar_fft_runtime_board_test root@BOARD_IP:/tmp/hc_runtime/
scp -r config data root@BOARD_IP:/tmp/hc_runtime/
```

板端运行目录必须同时保留 `config/` 和 `data/` 的相对路径。

默认只读检查：

```bash
cd /tmp/hc_runtime
./sar_fft_runtime_board_test \
  --inspect-only --config config/applications/radarsat1_fft.yaml
```

仅在位流、地址、u-dma-buf 和硬件契约已确认匹配，且当前系统是新鲜复位状态时执行：

```bash
./sar_fft_runtime_board_test \
  --run --confirm-fresh-reset \
  --config config/applications/radarsat1_fft.yaml \
  --output /tmp/radarsat1_fft_output.bin
```

程序不会执行外部 `ffttest` 命令，也不会用 sleep 或预存输出伪造 FPGA 完成。真实成功必须来自 DMA/FFT 完成轮询；当前底层硬件契约仍标记为未验证时，`--run` 会拒绝执行。
