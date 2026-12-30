# AGENTS.md — 主线②软件运行时中间件工程约束

适用范围：`hc_dag_runtime_CPU_preempt` 全仓库。Codex 在编码、重构或清理测试前必须阅读本文件。以下是增量演进的目标约束，不意味着当前代码已经采用相应目录结构。

## 1. 项目定位

本项目负责星载 CPU/FPGA 异构 DAG 的运行时执行中间件：接受静态任务图及固定映射，衔接既有调度器，执行实际 CPU/FPGA 功能，处理异步事件、失败、资源状态及执行轨迹。研究内容一提供节能静态映射；研究内容二提供 RTA/Hard-Safe 算法。**不得重新开发、替换或偷偷修改独立维护的 Hard-Safe/RTA/完整调度算法。**

## 2. 清晰的五层架构（第五阶段起）

- Model：`include/model`、`src/model`；Scheduling：`include/scheduling`、`src/scheduling`。
- Runtime：`include/runtime`、`src/runtime`；Backend：`include/backend`、`src/backend`。
- Device/Application Adapters：保留 `include/device`、`src/device`、`include/applications`、`src/applications`。
- 原根目录公共头保留转发兼容入口；不复制第二套调度器或 Runtime。以下三层职责描述继续适用，Scheduling/Runtime 和 Backend/Adapter 进一步拆分。

1. **任务模型层**：以现有 `task_model.h/.cpp` 和 `config/` 为基础，描述 TaskTemplate、NodeTemplate、JobInstance、节点依赖、静态映射及应用参数。禁止直接操作 FPGA Manager、DMA/GPIO 寄存器。
2. **调度与运行时执行层**：复用 `scheduler.*`、`runtime_manager.*`、`dispatcher.*`，负责调度器对接、就绪/完成事件、请求提交、节点状态、后继推进、失败终止与 Trace。不得耦合特定星载算法的寄存器和数据转换。
3. **设备适配层**：复用 `backend.h`、`fpga_backend.*`、`fpga_device_driver.h`、RP 状态管理和现有真实/模拟 Driver；负责配置、设备调用、硬件完成检测、错误报告。设备层不进行 DAG 推进或任务调度。

推荐依赖：`config + Task Model → Runtime/Dispatcher → ExecutionBackend/IFpgaDeviceDriver → 通用硬件操作与应用适配`；完成/失败沿异步事件反向传递。优先保持现有 include/src 结构，不为实现“分层”而立即迁移大量文件。

## 3. 星载应用统一由 config/ 管理

- **每个真实星载应用**在 `config/` 下有一个可追踪的静态 DAG 原型（优先采用现有项目兼容的 YAML 风格，如 `sar_fft.yaml`），包括应用标识、CPU/FPGA 节点、边、固定资源映射、参数、数据集及参考结果路径。
- `config/` 保存任务图和参数，不能保存代码或直接描述逐条 MMIO 操作；真实 Job 状态由 RuntimeManager 持有。
- 优先复用项目现有解析/实例化途径；没有成熟 YAML loader 时实施最小适配，不为了单个示例创建第二套任务模型或引入过重依赖。
- RP 与镜像兼容关系使用显式 `(resource_id, rp_id, function_id, bitstream_id) → firmware_basename` 映射；**不得默认任何 RP 可加载任何 RM**，也不能直接拼接固件名。
- 静态 PL FPGA 计算资源与需要 CONFIG 的动态 RP 分开建模。

## 4. include/ 与 src/ 坚持增量复用

- 修改前先查看已有类、函数和调用链；**优先扩展现有文件和公共接口**，不得并行新建 `backend_v2`、`runtime_new`、重复的 ExecutionRequest/Result 或另一个调度器。
- 新增源码仅在具有清晰独立职责时进行；在变更报告里解释为何不能复用现有文件。
- 设备适配层区分：①可复用的通用硬件驱动操作（FPGA Manager、AXI DMA/GPIO、u-dma-buf、缓存同步）；②特定星载应用适配。**一个星载应用的专属执行逻辑尽量集中在一个 `.cpp` 文件**（例如 `src/applications/sar_fft.cpp`），必要时才配最小 `.h`；不要把每个应用复制成一套 DMA 驱动。
- `MockBackend`、`FpgaBackend` 共用同一 `ExecutionBackend`，保留按值请求和异步回调契约：接受后恰好回调一次，拒绝不得回调；关闭前排空并保证生命周期安全。
- FPGA `CONFIG` 与计算 `SUBMIT` 分开，配置完成不能推进 DAG；两个 RP 共用一个配置通道，真实配置必须串行，不得把 RP 状态机当成 Hard-Safe 调度器。
- 用户明确授权的 NPU/DPR 并发探索可以通过默认关闭、显式确认风险的实验模式推进，不要求先取得并发数值证明才编写实验入口；不得将实验授权写成硬件安全认证或静默改变保守默认模式。
- 实验模式仍保留 RP/RM 白名单、Rec 互斥、DMA/CDMA/Buffer 所有权及错误隔离；不操作现有受保护现场、不删除 lease、不自动重试或擅自启动板测。NPU API 调用窗口重叠不能冒充实际计算与配置传输重叠。

## 5. 外部仓库代码与依赖必须本地化

- **凡是本仓库需要使用的其他代码仓库（包括主线③）中的源码、头文件、静态库、动态库、构建脚本和必要运行资源，必须将所需版本复制到本仓库内，并由本仓库独立管理和构建。**
- **禁止在 `CMakeLists.txt`、头文件搜索路径、链接参数及构建脚本中直接引用其他仓库的绝对路径或相对路径**，例如 `../FFTTest_UserSpace/...`、`/home/fmsh/FFTTest_UserSpace/...`；不得依赖外部项目的构建目录才能编译。
- 先核实原始代码、依赖关系与许可证，按最小必要范围复制到本仓库合适位置。通用驱动代码尽量归入现有设备适配模块，应用专属代码归入对应应用实现；不得为拷贝而建立重复架构。
- 第三方预编译库如必须使用，应明确目标架构（如 AArch64）、ABI、版本、许可证与运行时依赖，优先从纳入仓库的源码构建；不得将主机 x86_64 二进制误用于开发板。
- 在源码注释或简短清单中记录拷贝来源、版本或提交号、必要的本地修改，便于追溯与更新；不得直接改写原仓库中已验证的代码。
- 本仓库应能够**在不访问其他源码仓库目录的条件下独立配置、编译和链接**。系统提供的标准库、编译器、内核接口及通过明确依赖管理安装的系统依赖不视为“其他代码仓库”，无需复制到本仓库。
- 应用运行时使用的真实输入和参考数据，也应将验收必需的文件纳入本仓库适当的数据/测试资产目录（在许可证、容量允许的前提下），或通过明确的独立数据包部署；不能隐式依赖主线③的 `references/` 路径。
- 大型SAR/EO输入、阶段参考输出、模型、位流、生成的逐帧索引及预编译SDK库使用独立资产包，不提交Git；保留本地文件，版本库只保存清单、SHA256、来源/ABI/许可证说明与恢复工具。少量确定用于接口/算子回归的小测试向量可以保留。
- 独立资产包必须恢复到本仓库内约定路径，CMake仍不得跨仓库引用；默认源码构建和主机CTest不依赖完整数据包。启用真实EO设备构建时明确检查本地SDK是否恢复，缺失须报错，不静默跳过Backend或提供假实现。
- 清理仅移出版本控制，不删除用户本地数据；已发布历史不得擅自重写。大文件必须从所有未发布提交中排除，不能仅追加删除提交；备份包放在忽略的build/下，不推送备份引用。

## 6. 主线③已验证 FFT 程序复用（当前优先任务）

开发环境为 Ubuntu 20.04 虚拟机：

- 主线②：`/home/fmsh/hc_dag_runtime_CPU_preempt`
- 主线③用户态实现：`/home/fmsh/FFTTest_UserSpace`
- 真实 RADARSAT-1 输入数据、FFT 输出及参考结果：`/home/fmsh/FFTTest_UserSpace/references/`

这些路径仅供一次性只读调查与拷贝使用，**不得在可移植程序或 CMake 中硬编码为外部依赖**；拷贝后应使用本仓库内的路径，并由应用配置或命令行覆盖运行数据路径。不要要求 Windows Vivado 工程与 Linux 两仓同目录。

- 先只读检查 `FFTTest_UserSpace` 中已通过实机验证的 `ffttest` 源码、构建方式、`references/` 和数据布局；以实际源码为寄存器时序、缓存同步和完成判据的最终依据。
- 已验证硬件任务：RADARSAT-1 第 2017 列，1536 有效样本补零至 2048；16 位有符号 I/Q 复数；输入、输出各 8192 字节；PS → AXI DMA MM2S → XFFT → AXI DMA S2MM → DDR。已知 DMA 基址 `0x40400000`、GPIO 基址 `0x41200000`、u-dma-buf 物理基址 `0x30000000`、输出 `0x30003000`、FFT 配置字 `0x0D550B`，均需与实际源码核对。
- **从主线③提取并复制已验证的真实 FFT 执行函数及必要依赖到本仓库**，在本仓库内复用这份本地实现；不跨仓库直接链接，也不另写一套寄存器时序，不以启动 `ffttest` 子进程或解析日志作为驱动完成事件。
- 主线②真实 DAG 为 **CPU A（读真实输入/补零/定点准备）→ FPGA B（通过真实 DMA 执行2048点 FFT）→ CPU C（读取本次输出、解析和轻量校验）**。三个节点都必须实际计算/处理数据，由现有 RuntimeManager 推进；禁止 CPU sleep 假执行。
- `references/` 是输入/输出及基准资产；**参考输出不可充当本次 FPGA 运行结果**。主线③已完成数值验证，主线②只做必要的轻量结果确认，不重复 MATLAB 整套验证。
- 静态 FFT 是静态 PL 功能，不要求 FPGA Manager CONFIG；只有真实 DMA/FFT 完成后才允许异步 COMPLETE，失败或超时必须报告失败。
- 显式管理 `ExecutionPayload`、DDR/DMA 缓冲区、CPU/FPGA 任务上下文的所有权和缓存一致性。统一单调时钟，记录 CPU A、DMA/FFT 整体、CPU C 及 DAG 端到端耗时；无法单独测量纯 FFT 时间时不得编造拆分值。

## 7. test/ 仅保留板端验收工程

- `test/` 只保存必须部署到 JFMQL100TAI900 / PCIE715 板端运行的硬件验收程序；不在该目录新增本机 Mock、Fake、纯接口单元测试、历史 day 测试或仅供 CTest 使用的工程。
- `test/` 仅建立板端可执行目标。第五阶段用户已授权必要的主机回归：放在 `validation/host/`，由默认 OFF 的 `HC_BUILD_HOST_TESTS` 独立启用并注册 CTest，不混入板端程序。
- 板端程序必须验证真实 FPGA Manager、DMA/GPIO、u-dma-buf 或实际 CPU→FPGA→CPU 闭环，不能用 sleep、Fake Driver、预存输出或日志解析代替硬件完成。
- 板端程序默认只读检查，必须显式 `--run` 才允许写 FPGA Manager 或启动 DMA；危险操作还应要求必要的二次确认参数。
- 板端程序必须在失败时返回非零退出码，并明确区分环境检查、CONFIG 成功、SUBMIT 成功、数值检查和 DAG 完成；未实际上板时不得宣称硬件通过。
- 主机回归只能验证软件接口、真实 CPU 算子及 Mock 生命周期，不得据此宣称 FPGA 实测通过。构建产物统一放在 `build/` 下，本机配置放 `build/host/`，避免覆盖 AArch64 缓存。

## 8. 修改和验收工作流

1. 先查看 `git status`，不得覆盖已有未提交修改；核查相关源代码、配置和参考项目。
2. 明确本次涉及哪一层、拟复用哪些现有接口、拟修改/新增哪些文件；最小增量实现，不做无关大重构。
3. 变更公共接口时评估兼容性，并同步更新配置、构建与板端验收程序；不得为方便验证重新引入默认本机测试工程。
4. 在 `build/` 中完成交叉编译和静态构建检查；报告真实命令、通过/失败结果及板端实测边界，避免以推测代替验证。
5. 不引入与任务无关的 GPU/OpenCL 功能、完整 DFXCoordinator、算法替代品或大型依赖；不得擅自更改主线③已验证硬件流程和测试资产。
6. 部署压缩包及SHA文件直接放到共享目录 `/mnt/hgfs/ubuntu_share/experiment4.5.3/`，不为每次部署新建共享子目录。板端统一安装根目录为 `/home/fmsh/experiment`，用户将包放在该目录并覆盖解压；若包有单层顶级目录，使用 `--strip-components=1` 解压到该根目录，不再创建版本化板端安装目录。覆盖前确保旧实验进程已退出；不删除或覆盖历史实验输出、lease及其他受保护现场。运行结果允许在固定根目录的 `runs/` 中按实验身份分别归档，不与部署目录重复创建混淆。
7. 全面标定默认每个参数组合1次预热、3次正式执行，包含节点、RM切换及模型切换；预热不进入正式统计。次数由配置统一管理，除用户另行要求外不得擅自增加或改变历史原始数据。最小观测值和经验裕量估计不等于理论下界或WCET。
8. 板端覆盖安装说明使用用户确认的最小模板：`cd /home/fmsh/experiment`、`mkdir -p runs`、准备压缩包/SHA、校验后覆盖解压与内部SHA检查。安装步骤不再创建工程根目录或添加挂载操作；固件复制与flags准备由用户提前完成，与安装分开说明。
