# 第十阶段：四任务单 Job 软件闭环与保守逻辑预算

## 验收边界

本阶段新增可独立验证的软件增量，保留 FormalScheduler、RuntimeManager、Dispatcher、
CpuWorker、FpgaBackend、NpuBackend。没有另写调度循环或修改冻结 Hard-Safe/RTA。
**尚未达到 51 个真实计算节点联合板端完成的里程碑。**

用户提供 RPTest 双驻留 A→B→A 验收：两个 Session 各 apply 一次，三头分别 bit-exact，
A2 复用原 A Session，Device 只初始化一次。本仓库保留其 SHA 固定的元数据快照，见
`references/hardware/dual_model_aba/PROVENANCE.md`。该成果是静态 NPU 串行切换验收，
不是本仓库运行时的驱动接线验收，也不是 Session 后 DPR / 全局排空 / 物理释放验收。
未运行任何真实硬件程序或 900.001 秒实验。
用户正在验证 Session 中及 Session 后 DPR：当前状态是验证中，不是“不支持”或永久禁止。
本仓库只在证据尚未交接时保留既有保护，不提前判定验证结论。

## 分层与复用

| 层 | 本次文件与职责 |
|---|---|
| Model | scheduling_contract 的 release_count；保留四任务周期、Offset、固定映射与未来预留 |
| Scheduling | 继续唯一 FormalScheduler；冻结算法源码未修改 |
| Runtime | experiment.cpp 接现有释放/事件核心；logical_budget.cpp 隔离实际结果与逻辑释放 |
| Backend | CpuBackend/CpuWorker 可抢占预算保留；FPGA/NPU 延迟释放输出所有权 |
| Adapter/Application | formal_pilot.cpp 将真实应用原型绑定冻结图/映射；FPGA Manager 可选一次 flags 准备 |

新增文件仅用于独立职责：通用实验生命周期、逻辑预算事件处理、正式应用原型对照，
不是第二套 Runtime、Backend、DAG 算法或 DMA 驱动。

```mermaid
flowchart TB
  F["FrozenDeployment 四任务 8+31+6+6<br/>固定映射 / T,D,Offset / 未来预留"] --> P
  P["formal_pilot 应用原型绑定<br/>独立 Job / Buffer / 输入模式"] --> E
  E["experiment 单次初始化 → 计时 epoch<br/>ReleaseTimer count=1 或原周期"] --> R
  R["原 RuntimeManager<br/>真实结果校验 / 逻辑释放 / 依赖推进 / 失败收敛"] <--> S["原 FormalScheduler<br/>统一路径账本 / 当前与未来承诺"]
  R --> D["原 Dispatcher / Registry"]
  D --> C["CpuBackend + 原 CpuWorker<br/>真实计算 → 可抢占虚拟预算保留"]
  D --> H["FpgaBackend / NpuBackend<br/>真实 CONFIG 或 SUBMIT / 独立输出所有权"]
  C & H --> B["BACKEND_COMPLETE<br/>保留实际时间与状态"]
  B --> L["逻辑服务/资源预算结束<br/>不伪造 Backend 回调，不提前释放后继"]
  L --> R
  R & B & L --> T["有界 TraceArchive<br/>真实占用与逻辑预约分开导出"]
```

## 时间模型与 Buffer

- `ACTUAL_FEEDBACK` 保持既有默认语义；正式单 Job 控制器显式使用
  `CONSERVATIVE_COMPATIBLE`。保守 C/R 是逻辑预算，不是实际执行下界。
- CPU 用 CLOCK_THREAD_CPUTIME_ID 计真实服务；实际函数返回即一次真实回调。
  同一个 CpuWorker 保留 C−C_act 的逻辑预约，由原优先级队列抢占/恢复，
  仅在该预约被选中期间消耗余额，不计运行其他节点或被抢占等待。
  这是条件变量定时保留，不是 sleep 假计算，实际服务和逻辑服务字段完全分开。
- FPGA/NPU 实际 API 成功后，保留节点资源到不早于 submit/actual_start+C 的量化边界；
  CONFIG 同理保留 Rec/RP 的 R。CONFIG 完成不推进 DAG，预算释放后才可 SUBMIT。
- 物理失败立即走正式失败/隔离机制；超预算仍关闭 Soft 准入。
  物理已经完成、仅控制线程晚处理的逻辑预约，不再误记为硬件执行超限。
- CPU 逻辑服务满额进度不先于最终完成边界减少到零；每次正式派发先处理到期预算，
  不在预测表内部重入修改就绪集合。控制开销仍需板端审计，不宣称额外安全证书。
- ExecutionResult 时间不被预算扩写；`output_ownership` 保留 FPGA/NPU BufferLease，
  CPU 同样持有 lease 至逻辑结束。Job 未通过正常完成事件不能消费输出；shutdown
  取消逻辑预约、排空所有已接受物理工作及回调，不将取消伪装成物理执行失败。
- 该模式不自动退还路径预算；候选节省与认证余量分离，认证新增值仍为0。
  Hard RM 复用与可变时长安全回收尚未完整接入真实联合 Driver，默认不能启用。

## 单 Job 与初始化

`run_formal_experiment` 是可注入真实资源的通用控制器，运行原 FormalScheduler。
调用者提供现有 Backend、准备函数和 payload 工厂，不执行应用专用硬件寄存器操作。
单 Job count=1、两条 Soft 流身份独立；T=15001/90001/15000/15000ms 和
Offset=0/0/7300/14800ms 不变，不能通过 count=1 删除未来 Hard 预留。

Backend 初始化、平台准备/初始 Bypass 确认、首次四个 Job 的数据准备、Trace 写线程准备
均在 epoch 前。正式阶段才释放 Job，初始化分项写 initialization.json。
退出先停止释放，再 Runtime/设备排空、Trace 归档；恢复调用方原 affinity。
Job/节点计数实时累计，周期模式不长期累计所有已完成 Job 的内存副本。

`LinuxFpgaManagerPaths.prepare_flags_once=true` 是可选初始化方式：设备 Worker
初始化时写1并读回，后续 CONFIG 只验证 flags 仍为1；变更返回 FLAGS_STATE_CHANGED。
默认 false 保持原 flags→firmware 逐次顺序，不改变已验证路径。未自动套用至其他 Native 加载器。
`tools/prepare_runtime_firmware.py` 默认 dry-run，只准备明确登记、校验过的 basename；
--apply 需清单 selection_confirmed=true、目录事先存在，不覆盖不同文件，不改权限/设备树/sysfs。
TRY9 清单仅参考，不能自动覆盖用户当前 TRY13 BOOT 或选择旧位流。

## 功能验收矩阵

| 功能 | 本阶段状态 |
|---|---|
| 冻结四任务51节点原型/映射/单次释放 | 已接入；保留原周期和未来预留 |
| 实际完成与逻辑预算分离、CPU预约抢占恢复 | 主机回归；不是全部真实算子抢占资格证明 |
| CONFIG/计算完成事件独立、关闭/Buffer所有权 | 主机接口回归；未证明真实全局排空 |
| 四任务51节点事件/依赖/预算闭环 | 主机协议替身，1/10时钟；不是真实 SAR/EO 计算验收 |
| RPTest 双驻留352/640串行 A→B→A | 用户提供的独立板测通过；本运行时适配未完成 |
| Soft ImageMake RP1、两模型持久 Session 统一接线 | 待复用 RPTest 源码闭包接入，不冒充已实现 |
| Session后DPR、安全隔离、初始Bypass真实确认 | 阻塞；保留原门禁，不借ABA结果解除 |
| 全部正式 CPU 算子安全点/最长非抢占段 | 待审计标定；不把共享Session调用直接标cooperative |
| Hard/Soft真实RM驻留复用、认证路径余量回收 | 未形成完整设备闭环；只保留预算与候选记录 |
| 4 Job /51真实计算节点联合板测 | 尚未执行，不能宣称通过 |

## 构建、只读部署检查

```sh
cmake -S . -B build/host/stage8-recovered -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host/stage8-recovered -j1
ctest --test-dir build/host/stage8-recovered --output-on-failure
cmake -S . -B build/stage8-board-recovered -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ -DHC_BUILD_EO_DEVICE=ON -DHC_BUILD_HOST_TESTS=OFF
cmake --build build/stage8-board-recovered -j1
```

真实 EO 构建需先恢复 `eo-sdk` 独立包。`eo-soft` 包登记真实352模型/插件/输入，
不提交Git；本地验证和导出：

```sh
python3 tools/local_assets.py verify --group eo-soft
python3 tools/local_assets.py export --group eo-soft --output build/eo-soft-assets.tar.gz
cmake --install build/stage8-board-recovered --prefix "$PWD/build/stage10-board-package"
scp -r build/stage10-board-package user@board:/home/fmsh/hc_stage10
```

部署程序/库/config/references 与恢复的 data 均需保持仓库约定相对布局。
`references/chapter4` 和 `references/hardware/dual_model_aba` 需一并部署；不需要 Python 算法环境。
硬件/数据大包必须另行恢复，不能因 inspect 返回0 就判断所有资产与运行资格均就绪。

```sh
cd /home/fmsh/hc_stage10
./bin/formal_joint_board_test --root . --inspect-only --single-job --sar-mode ReferenceReplay
./bin/formal_joint_board_test --root . --inspect-only --single-job --verify-assets
```

`--run` 目前**明确拒绝并返回2**，没有 FPGA 写入、DMA、NPU初始化或自动加载Bypass。
不能提供伪成功的实机运行命令；真实组合 provider、CPU资格和Session后DPR闭合后才开放。
`--periodic` 仅完成合同计数/通用控制器支持，本轮不启动周期板测。

## Trace 与论文数据

```sh
python3 tools/export_runtime_trace.py runs/某次运行/events.jsonl runs/某次运行/csv
```

- nodes.csv：初始/提交预测、真实 API/CPU服务、逻辑预算/释放、状态及SAR来源。
- backends.csv：真实结果原始起止/CPU服务；不因逻辑延迟改成硬件执行时间。
- resources.csv：真实 API / CPU实际切片 / 实际 CONFIG与Rec区间。
- logical_resources.csv：CPU虚拟预算、设备逻辑占用、逻辑Rec预约；不与实际利用率混加。
- jobs.csv：逻辑响应时间与 actual_last_backend_end_us 分列，截止期判定采用逻辑完成口径。
- ledger.csv、control.csv：统一路径承诺、调度开销；认证回收列仍为0。
- 归档缺行、丢失或未结束切片使导出拒绝，不能静默生成完整实验结果。

本软件记录可用于4.4.3/4.4.4实现机制说明；4.5.3真实资源利用率、模型切换与DPR收益
仍须人工板测获得，主机协议日志不是正式实验数据。

## 本轮实际软件验证

- 主机全量 CTest：17/17 通过，约6.1秒；日志 `build/stage10-ctest-final.log`。
- logical_budget 连续20次通过；原队列 CPU 预约抢占、Buffer排他、关闭取消及设备逻辑预算覆盖。
- formal_pilot 连续3次通过，每次4个Job/51节点，HOST_PROTOCOL_VALIDATION、1/10时钟；
  是协议替身和CPU小计算，不是真实应用/模型执行。
- AArch64 全目标编译链接通过，含真实EO SDK构建；6个入口经 file 确认为 AArch64。
  `formal_joint_board_test` 的 RPATH 为 `$ORIGIN/../lib`，部署依赖由本地SDK包安装。
- 编译过程多次遇到 GCC9 在标准库头文件中的随机 internal compiler error / Segmentation fault；
  保存失败日志后串行增量重试，最终主机与交叉构建都返回0；未以旧二进制冒充本轮构建。
- 双模型证据副本 SHA256SUMS 校验2/2通过；eo-soft 本地资产5文件/9,941,138B校验通过。
- 未运行板端程序，未写真实 flags/firmware，未启动DMA/NPU/长时间实验。

后续还需关注长期实验时 Backend 历史请求ID集合的增长、粗粒度 BufferLease 对并行的限制、
控制线程实际开销和真实算子安全点；当前单 Job 软件验证不等于完整长时有界性或硬实时证明。
