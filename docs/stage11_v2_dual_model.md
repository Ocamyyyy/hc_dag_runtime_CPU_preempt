# v2 正式映射与双驻留 NPU 适配增量

## 当前状态与验收边界

这是四任务真实联合执行的阶段性增量，**不是已完成的51节点板端闭环**。
`formal_joint_board_test --run --single-job` 当前仍返回2且不启动设备。
尚未把实际双RP/NPU共享物理会话、正式CPU数据绑定接入 `run_formal_experiment`。
不能用本页的软件测试或 SDK 链接成功代替真实联合执行验收。
阻塞原因是适配代码尚未接完，不是要求用户再次证明 NPU/DPR 安全性；默认关闭、
显式双参数授权的现有实验通路保持不变。

## 1. 最新映射来源

本次实际核对远程：

- 主线② `origin/main`：`c166919f088753ef8691d203e3fb1c1c170e163e`，与修改前工作树 HEAD 一致。
- 主线① v2 标签：`chapter4-formal-dual-soft-20261229-v2`。
- 标签对象：`6ab4e33334fe7b92e43b1d8e544ea4c750e11eca`。
- 解引用提交：`167a0c14f8695eb932bd55deae16de5c800c07e7`。
- QHA/91834，mapping_id：`72ee495fa78ee209`。

独立只读参考副本在忽略的 `build/research2-v2-frozen-v2/`；运行依赖已完整本地化为
`references/chapter4/formal_dual_soft_20261229_v2/`，92个manifest载荷逐个校验。
详情见 `references/chapter4/PROVENANCE_V2.md`。冻结包中的 source_commit 是历史来源，
不是本次 v2 标签提交；检查输出分别记录标签提交、manifest SHA、接口 SHA及 mapping_id。
默认两个正式配置均选择整个 v2 包，没有混用旧 RTA 或旧路径余量。

| SAR节点索引 | 外部节点 | v2资源 |
|---|---|---|
| 8 | S5_0 | CPU1 / 1 |
| 10 | S5_2 | RP0 / 10 |
| 11 | S5_3 | CPU1 / 1 |
| 16 | S7_0 | RP0 / 10 |
| 20 | S9_0 | CPU1 / 1 |
| 22 | S9_2 | CPU1 / 1 |
| 23 | S9_3 | CPU1 / 1 |

以上是相对 v1 的7处资源变化。Hard EO RTA=11949ms，Hard SAR RTA=88384ms，
SAR最小路径余量1616ms。四任务51节点、周期15001/90001/15000/15000ms、
Offset 0/0/7300/14800ms及未来预留语义不变。单Job只是每个任务释放一次。
v1包及其既有差分仍保留；loader分别验证固定SHA，禁止profile标签/提交与包混配。
本轮没有运行映射搜索、长窗口仿真或修改调度策略/RTA。

## 2. 双模型 SDK 迁移

沿用现有调用链，没有增加另一套 NPU 执行框架：

```text
NpuBackend → EoDeviceDriver 原Worker → EoSession::execute
  322: dag_upload_input → Hard SDK INPUT 租约
  330: dag_run_npu → Hard 640 Session → 三头真实CDMA输出
  420: dag_soft_npu → Soft 352 Session → 三头真实CDMA输出
```

`EoSession::configure_soft_model(json,raw)` 必须在 initialize 前调用；旧单模型调用保持兼容。
`dag_create_dual` 采用同一个 Device、原来的单调 PL allocator 和两个独立策略/Session。
352先 apply、640再 apply；Device只初始化一次，每Session只apply一次。
注意本运行时为了在计时前准备两模型，两个 apply 都发生在第一次节点计算之前；
RPTest ABA 原实验在第一次A执行后才apply B，**新增启动顺序仍须板端验证**。

- 352：view[2,3)，op526，INPUT 901120B，三头1351680/337920/84480B。
- 640：view[3,4)，op527，INPUT 1638400B，三头204800/51200/12800B。
- 所有跨模型 PL segment 检查不重叠，INPUT与输出保留实际SDK地址/extent检查。
- 首次选择和恢复均先读当前MMU快照，再由原SDK进行模型相关恢复；不是重新初始化Device。
- 真实INPUT上传并回读，原clear确认，SDK forward、waitForReady、72层完成检查，
  实际输出CDMA与输出租约完成后才可报告成功。没有预存推理输出、外部CLI或模拟耗时。
- Hard InputUpload与Inference之间的 INPUT 仍是独占租约；Soft不能覆盖未消费的Hard输入。
- Session只在同一个设备Worker上串行选择；两个Soft任务的PS输出由各自Invocation Buffer持有。
- 失败隔离、NPU/DPR API窗口及输出屏障沿用现有实现；双模型上下文/设备分配保留到进程退出，
  不把局部完成当全局排空，不做物理free/reset或自动重试。

源码来源及本地 SHA 见 `vendor/dagtest/PROVENANCE.md`、`vendor/dagtest/SHA256SUMS`。
RPTest原始代码未改动。这里未迁移数值golden比较、终端解析或原应用调度循环。
尚未迁移原ABA实验的完整权重/指令不可变性验收；不能据此声称本适配器已再次通过ABA数值验收。

## 3. 构建及本机检查

所有产物留在 build 下；SDK资产须先按 `docs/repository_assets.md` 恢复到本仓库内部。

```sh
cmake -S . -B build/host/stage8-recovered \
  -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host/stage8-recovered -j1
ctest --test-dir build/host/stage8-recovered --output-on-failure
cmake -S . -B build/stage8-board-recovered \
  -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
  -DHC_BUILD_EO_DEVICE=ON -DHC_BUILD_HOST_TESTS=OFF
cmake --build build/stage8-board-recovered -j1
```

主机新增 `dual_session_policy` 使用实际导入的C策略函数及软件只读寄存器，覆盖首次切换快照、
恢复、不完整输出拒绝、快照失败隔离及内存不重叠；不是NPU计算验收。
`frozen_deployment` 检查v2完整包、7处映射、新RTA/路径预算及v1/v2篡改拒绝。
`pilot_cli` 检查默认v2、四Job/51节点原型、两Soft流的周期/Offset、profile错配拒绝及默认只读。
`formal_pilot` 仍是明确标记的主机协议回归，不是51节点真实执行日志。

构建过程中 GCC9 曾在STL/系统头报随机 internal compiler error；保留首次失败和重试日志，
没有通过改算法或硬件时序绕过。最终命令结果以随本次交付的实际构建/CTest日志为准。

本次实际结果（未访问开发板）：

- 主机完整构建成功；CTest **20/20，6.27s**，日志 `build/v2-ctest-final.log`。
- 新增策略测试连续20次通过，`build/v2-dual-policy-repeat20.log`，只验证软件状态/快照。
- AArch64全目标构建/链接成功，`build/v2-cross-release-build.log`。
  `nm`确认 `dag_create_dual`、`dag_soft_npu`、`dual_policy_begin` 已链接进联合检查二进制，
  不只是编译了一个未使用的静态库。
- vendor本地完整SHA清单通过，`build/v2-vendor-integrity.log`。
- 本地eo-soft与eo-sdk资产29文件/65181062B的大小和SHA验证通过，`build/v2-device-assets.log`。
- 安装包54MiB，`build/stage11-board-package/`，包内SHA清单逐项通过；包内配置经主机只读
  loader确认选中v2及四个单Job原型，`build/v2-installed-inspection.json`。
- 只读检查仍明确输出 ready_for_run=false、hardware_executed=false；没有执行DMA、DPR、SDK推理。

## 4. 手动部署与当前可执行检查

```sh
cmake --install build/stage8-board-recovered \
  --prefix "$PWD/build/stage11-board-package"
cd build/stage11-board-package
find . -type f ! -path ./SHA256SUMS -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS
sha256sum -c SHA256SUMS
```

程序、SDK库、配置、冻结包和证据是软件检查包，**不是可立即执行51节点的完整实验包**。
完整SAR数据/参考数据、EO输入/模型仍为独立资产包，不能提交Git。
需要 `sar`、`sar-reference`、`eo`、`eo-soft`，SDK库已由install复制；恢复工具见
`tools/local_assets.py`。固件来源/大小/SHA见 `config/hardware/formal_pilot_inventory.json`，
该文件仍是未选择的参考清单，不能自动宣称匹配当前BOOT或自动加载。

SSH可用时复制软件检查包；也可如既有流程复制到已挂载SD卡后sync并安全弹出，不以软链接引用虚拟机路径：

```sh
scp -r build/stage11-board-package user@board:/home/fmsh/hc_stage11
# 板端，默认不写FPGA Manager、不初始化SDK、不启动DMA：
cd /home/fmsh/hc_stage11
sha256sum -c SHA256SUMS
./bin/chapter4_runtime_inspect \
  --scenario config/scheduling/formal_dual_soft.json --inspect-only --predict
./bin/formal_joint_board_test --root . --inspect-only --single-job \
  --sar-mode ReferenceReplay --verify-assets
```

当前不要把 `--run` 作为可完成联合实验的命令。不能提供看似可运行、实际上仍BLOCKED的验收指令。

## 5. 尚未完成的51节点接线

| 项目 | 状态/必须完成的工作 |
|---|---|
| 最新冻结映射/RTA/路径余量 | 已整体导入；v1兼容保留 |
| 352/640共Device、双Session实际SDK调用 | 代码已移植；待当前适配器实机验收 |
| Soft真实CPU Prepare/Decode/NMS/Result | 已有实现；全部安全点/最长不可抢占段仍需完善 |
| Hard CPU私有Job上下文 | 当前共享EO Session，不能谎报private cooperative；需增量拆出CPU数据上下文 |
| 双RP物理硬件会话 | 旧静态CSA会话与EO会话独立，不能简单去锁或并排initialize；需单一DMA/CDMA/allocator所有者 |
| Soft RP1 ImageMake | 352帧真实驱动绑定未完成；不能用640半帧替代 |
| RP0 FFT/IFFT↔NMS | 需接入已验证目标排空/隔离/恢复与重载后ARM/模式初始化，不能仅写firmware成功就READY |
| 实验前实际Bypass确认 | 未接入；冻结合同initial_rm只是模型状态，不是硬件证据 |
| 四任务真实payload_factory/Backend provider | 需连接以上设备/CPU上下文后注入现有run_formal_experiment |
| 4 Job/51真实节点、DPR与双模型轨迹 | 未上板，未完成，不得以主机协议回归替代 |

后续不应继续增加调度算法；优先完成以上真实provider与数据绑定。保守兼容模式、现有FormalScheduler、
独立CONFIG/COMPLETE、共享Rec互斥和已授权实验门禁保持原样。认证余量回收/Hard驻留跳DPR
仍默认关闭，不是阻止当前代码接线的理由。
