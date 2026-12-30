# HC DAG Runtime CPU/FPGA Middleware

当前优先任务为TRY9四RM四任务 **51节点真实单Job功能验证**，以及独立FFT＋NPU
计算窗口的定向板测。已接入标签`chapter4-four-rm-single-job-calibrated-r4-20261230`
（`878969d7`），映射`2a7ede9ec8ea6e45`；它不是正式能耗最优或周期部署合同。
完整命令见[`docs/chapter453_deployment_commands.md`](docs/chapter453_deployment_commands.md)，
原始合同与适用边界见[`docs/four_rm_single_job_r4.md`](docs/four_rm_single_job_r4.md)。
独立程序`fft_npu_overlap_board_test`默认只读，显式授权后先跑真实串行数值对照，
再观察真实NPU RUN/层进度与FFT DMA完成；不将这些观测冒充纯FFT IP busy信号。
该受控探针不等于完整DAG资源级并行已完成，联合入口仍保留W3串行保护。
79组合独立串行标定已回传完成（每组1次预热、3次测量），候选预算快照在
`config/calibration/parameters_for_reanalysis.json`。新实际反馈、驻留确认、
周期独立上下文、共享W3提交约束和运行命令见
[`docs/chapter453_actual_feedback.md`](docs/chapter453_actual_feedback.md)。
已加载与新预算一致的四RM功能合同；旧v2合同不混用新预算。
正式周期板测仍须另行加载批准的周期合同，本次功能合同显式拒绝`--periodic`。
不自动启动单Job或周期板测，不将软件回归写成51节点实机验收。

最新四任务真实单Job入口与完整构建/部署/检查/运行命令见
`docs/formal_joint_single_job.md`。已将真实共享设备provider和payload_factory注入原
`run_formal_experiment`；`--run` 不再无条件拒绝，而按实际部署条件准入。
当前以用户确认的TRY9 FFT+ImageMake为初始状态，不校验或部署BOOT；默认使用板端已准备的
`/lib/firmware/` 六份位流（含独立标定使用的M2），不自动复制BIN、写flags或挂载文件系统；详见操作手册。
尚未执行真实板端联合实验，下面stage11及更早的“入口未接线”描述仅为历史里程碑。

显式授权的 NPU/DPR 实验通路见 `docs/experimental_npu_dpr.md`：默认保守，双重授权后
允许 Session 驻留/forward API 窗口中的合法 CONFIG，保留 Rec、DMA/Buffer 和失败隔离。
这不是重叠/数值安全认证；当前组合provider与联合入口状态见上述单Job文档。

历史映射与双模型移植增量见 `docs/stage11_v2_dual_model.md`：当时默认加载冻结 v2
QHA/91834（`72ee495fa78ee209`），包括新 RTA 和路径预算；已移植共享 Device 的
352/640 双驻留 Session 与真实 Soft NPU 调用，尚待本运行时板测和组合设备接线。

上一增量见`docs/stage10_single_job_runtime.md`：四任务单 Job 控制器、保守逻辑资源预算、
实际结果与逻辑释放分离、CPU预约抢占恢复、51节点主机协议回归及只读联合检查入口已增加。
用户提供的 RPTest 双模型 A→B→A 板测证据已按 SHA 归档：**双驻留串行切换通过，但本运行时
组合驱动接线和51节点真实联合板测仍未完成**。Session/DPR安全性仍由用户验证，显式实验授权
并未被移除。`formal_joint_board_test` 默认只读，
当时 `--run` 明确返回2；当前已改为部署预检查通过后真实启动，仍不能用主机协议测试替代实机验收。

第九阶段见`docs/stage9_frozen_runtime.md`：正式双Soft交接包已本地化并增加四任务加载，
补齐安全点CPU服务反馈、不可变预测/实际时间记录、Job/路径退休及有界异步Trace归档。
`chapter4_runtime_inspect --scenario config/scheduling/formal_dual_soft.json --inspect-only --predict`
可检查冻结场景，不访问硬件。**四任务真实设备接线、352模型FPGA/NPU绑定、运行时双模型迁移、
生产级安全DPR及认证余量回收尚未完成**，不能启动或宣称正式900.001秒实机验收。

```mermaid
flowchart TB
  C["Model: config + FrozenDeployment<br/>四任务 DAG / QHA固定映射 / 预算"] --> R
  E["周期 ReleaseTimer / submit_soft_job<br/>独立Job与Buffer上下文"] --> R
  R["RuntimeManager<br/>身份校验 / 依赖推进 / 失败收敛 / Job退休"] <--> S
  S["FormalScheduler<br/>Hard预测 / Soft效用 / 统一当前与未来路径预算"]
  R --> D["Dispatcher + Registry<br/>逻辑资源 / 功能 / 参数与Buffer资格"]
  D --> CPU["CpuBackend + 原CpuWorker<br/>真实算子 / 安全点 / SERVICE / PREEMPT / RESUME"]
  D --> FPGA["FpgaBackend + RPStateManager<br/>CONFIG独立于SUBMIT"]
  D --> NPU["NpuBackend<br/>不可抢占执行协议"]
  FPGA --> FD["Device/Application<br/>本地CSA会话 / FPGA Manager / DMA / Router"]
  NPU --> ND["本地EO SDK / 352+640共享Device<br/>双驻留串行调用已移植，组合RP接线/板测待完成"]
  CPU --> A["应用适配 csa.cpp / eo.cpp<br/>真实计算与有所有权Buffer"]
  CPU & FPGA & NPU --> V["异步实际完成与进度事件<br/>CONFIG_COMPLETE不能推进DAG"]
  V --> R
  R & S --> T["有界TraceArchive → JSONL / status<br/>离线CSV：预测/实际、资源、Job、路径预算"]
```

第八阶段见`docs/stage8_progress.md`：异常重启后的源码/构建已恢复，主机8/8回归、
正式模式下的真实CPU安全点抢占闭环20次重复及AArch64链接检查通过。
后续增量见`docs/stage8_increment.md`：现为9/9主机回归，动态选核、跨Job FPGA批次、
FPGA/NPU共享未来预算及Soft EO六节点CPU Mask/Result已增加并验证。完整三任务、
352模型真实NPU、RM复用及硬件共存仍未接完，不能宣称完整Hard-Safe或板级通过。

代码与大资产分离：完整SAR数据、EO模型/图片、预编译AArch64 SDK及生成的帧索引不纳入Git，
本地现有文件保留。清单与SHA见`config/assets/local_assets.json`，独立包导出/恢复和构建说明见
`docs/repository_assets.md`。默认源码构建和主机CTest不需要这些包；真实EO构建需先恢复eo-sdk。

本仓库实现异构 DAG 的任务模型、调度与运行时执行、CPU/FPGA/NPU Backend，以及面向具体星载应用的设备适配。保留单帧 FFT和旧30/32 CSA兼容入口；SAR板端入口已扩展31节点/36边，硬实时 EO 640×640仍为7/7，软实时 EO 640×352仍为5/4。硬 EO 已接节点执行适配；软 EO 目前接入真实 CPU ImageMake/Decode/NMS，完整 FPGA/NPU Session 尚未接入，明确拒绝运行而非套用硬 EO。当前二进制均未板端验收。

SAR的Normal/ReferenceReplay输入模式、49,384帧参考索引、真实S11归并、独立输出及手动部署见
`docs/sar_reference_replay.md`。回放只改变输入，不替代真实Backend完成，不能证明端到端成像正确；
两个模式保留相同DAG/映射及实际边Buffer租约。双RP动态驱动和正式在线分派尚未完整接通，回放不绕过硬件门禁。

正式调度移植第一里程碑见 `docs/stage7_progress.md`：已导入新合同 SAR **31/36**、
Hard EO **8/8**、Soft EO **6/5**，新增与固定交接SHA差分的C++预测/统一准入/效用内核，
以及通用释放与JSONL记录。**尚未替换实际BaselineScheduler分派，也未完成新三任务真实
Backend闭环**；不能将上一段历史板端入口视为新合同实现。`chapter4_runtime_inspect`仅
做只读合同/模型检查，拒绝`--run`；SlackReclaim仅影子候选，不提供回收后的硬实时保证。

## 工程分层

- `config/applications/`：静态任务图原型和应用注册表；真实星载应用统一从这里选择配置。
- Model：`include/model/`、`src/model/`，任务模板、实例、映射和数据依赖。
- Scheduling：`include/scheduling/`、`src/scheduling/`，复用原有优先级和就绪队列。
- Runtime：`include/runtime/`、`src/runtime/`，RuntimeManager、Dispatcher、生命周期及 Busy 准入。
- Backend：`include/backend/`、`src/backend/`，统一请求/结果、CpuBackend/FpgaBackend/NpuBackend、Registry 和 Buffer 租约。
- `include/device/`、`src/device/`：设备驱动适配；Linux FPGA Manager 负责动态配置，SAR FFT Driver 负责静态 PL FFT 的真实 SUBMIT。
- `include/applications/`、`src/applications/`：具体星载应用；一个应用尽量集中在一个 `.cpp` 中，负责建立任务图和 CPU 节点数据处理。
- `test/`：仅保留板端硬件验收程序。程序默认只检查环境，必须显式传入 `--run`。

兼容头 `include/linux_fpga_manager_driver.h`、`include/sar_fft_device_driver.h` 和 `include/sar_fft_payload.h` 保留旧 include 路径，新增代码应使用分层后的路径。

Model/Scheduling/Runtime/Backend 的原根目录头文件也保留转发兼容入口。第五阶段实现状态与未完成项见 `docs/stage5_progress.md`；目前不能将 CPU 软件回归解释为 CSA FPGA 或完整 M1/M2/M3 板端验收。

SAR/EO 接口审计、三核分工、SDK 来源、能力限制及手动部署见 `docs/sar_eo_runtime.md`。入口 `sar_eo_runtime_board_test` 默认只读，`--eo-model hard|soft` 选择不同任务模型，不是选择 test1/test2 图片。硬 EO 需 AArch64 的 `HC_BUILD_EO_DEVICE=ON`；组合模式仅允许 SAR M3（CPU）+ 驻留硬 EO。软 EO 完整运行及双模型 NPU 共存均阻塞；NPU 初始化后禁止 DPR，不自动加载位流或删除租约。

## 调度器架构

```mermaid
flowchart TB
    CFG["config/applications + CPU topology<br/>SAR 31/36 · 硬EO 7/7 · 软EO 5/4"] --> APP["Application Adapters<br/>CSA / 两类EO / 单帧FFT<br/>SAR Normal / ReferenceReplay输入绑定"]
    REF["本地冻结参考资产<br/>sealed memfd只读缓存<br/>只作输入，不作完成事件"] --> APP
    APP --> MODEL["Task Model Layer<br/>TaskTemplate / NodeInstance / JobInstance"]

    subgraph SCHEDULING["Scheduling Layer"]
        SCH["BaselineScheduler<br/>现有优先级 / 就绪队列"]
        FORMAL["FormalScheduler C++内核<br/>Hard预测 / 统一路径账本 / Soft效用<br/>尚未连接正式在线分派"]
    end
    NEWCFG["config/scheduling/chapter4<br/>正式31/36 · 8/8 · 6/5<br/>pin SHA / RTA / 固定映射"] --> FORMAL
    FORMAL -. "下一里程碑；非当前实际分派" .-> RM
    subgraph RUNTIME["Runtime Layer"]
        RM["RuntimeManager · 控制核<br/>依赖推进 / 身份校验 / Busy / Job context admission"]
        DISP["Dispatcher · 控制核<br/>固定映射 CPU/FPGA/NPU 路由"]
        RM <--> SCH
        RM --> DISP
    end

    MODEL --> RM

    subgraph BACKEND["Execution Backend Layer"]
        EB["ExecutionBackend"]
        REG["Function / Implementation / Resource Registry"]
        CB["两个 CpuBackend → 原有两个 CpuWorker<br/>核号由 topology 配置 · 目标/实际核校验"]
        NB["NpuBackend<br/>静态 Session · 不可抢占 · 不占 Rec"]
        MOCK["MockBackend"]
        FPGA["FpgaBackend<br/>异步回调 / RP 状态"]
        EB --> MOCK
        EB --> FPGA
        EB --> CB
        EB --> NB
        REG --> CB
        REG --> FPGA
        REG --> NB
    end

    DISP -->|ExecutionRequest| EB
    FPGA -->|ExecutionResult event| RM
    CB -->|ExecutionResult event| RM
    NB -->|ExecutionResult event| RM

    subgraph DEVICE["Device Adaptation Layer"]
        IFACE["IFpgaDeviceDriver"]
        FM["LinuxFpgaManagerDriver<br/>动态 RP CONFIG"]
        FFT["SarFftDeviceDriver<br/>静态 FFT SUBMIT"]
        EO["EoDeviceDriver · 单设备 Worker<br/>持久 EoSession / 原始节点 API"]
        NATIVE["Icraft BUYI + RP1 ImageMake + RP0 NMS<br/>共享 DMA / Router / CDMA / PS arena"]
        CORE["vendor/ffttest core<br/>DMA / GPIO / u-dma-buf"]
        COP["vendor/csa CPU FFT / M2 / Gain / Layout"]
        IFACE --> FM
        IFACE --> FFT
        FFT --> CORE
        IFACE --> EO
        EO --> NATIVE
    end

    FPGA --> IFACE
    NB --> EO
    CB --> COP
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

第五阶段授权的主机回归独立位于 `validation/host/`，默认不构建：

```bash
cmake -S . -B build/host -DCMAKE_C_COMPILER=/usr/bin/gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/g++ -DHC_BUILD_HOST_TESTS=ON
cmake --build build/host -j2
ctest --test-dir build/host --output-on-failure --timeout 20
```

该回归测试 Registry、异步 CPU/Mock 生命周期、Busy 准入、失败和真实 CPU 单帧算子，不打开 FPGA 设备，不运行全尺寸 CSA 实验。

CSA 正式 FPGA Driver 已接入同一 FpgaBackend，支持共享长会话、重复 Batch、FFT/IFFT/M2、取消与故障隔离。新增 `csa_fpga_adapter` 软件回归仅注入硬件 ops，不代表实机通过。源码闭包、两种握手兼容说明和板端单节点命令见 `docs/csa_fpga_backend.md`。板端目标为 `build/csa_fpga_node_board_test`，默认只读，必须显式 `--run --confirm-static-design` 才初始化硬件。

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
