# 第九阶段：正式双Soft冻结交接与执行反馈记录

本阶段是可独立验收的软件增量，**不是四任务真实板端闭环的最终验收**。
未启动板端程序、900.001秒实验、QHA/EXACT、数值成像实验或Vivado构建。
不得用本机通过、可链接SDK或inspect返回0代替真实设备资格。

## 1. 冻结来源与完整性

- 主线②起点：`ebc082fa1a6d7d1b32658401dafc1852b37a2d15`，开始时工作树干净。
- 主线①标签：`chapter4-formal-dual-soft-20261229`。
- 标签对象：`ada43929969211d6f1d5c58f60449032bf8f3977`。
- 标签指向提交：`51323ca00819b0d93b9d08925987faafca226166`。
- 包内算法源码提交：`935d289f65eeee7122b74fe019c458a7202c3321`，两者不是同一个SHA。
- 本地包：`references/chapter4/formal_dual_soft_20261229/`，79个manifest载荷，约3.8MiB。
- `references/chapter4/PROVENANCE.md`记录来源、完整性检查及许可边界。

已阅读README、RUNTIME_ADAPTATION、runtime_adaptation_contract及机器合同。
原包校验器返回VERIFIED；C++ `FrozenDeployment::load`固定manifest SHA，校验每项
字节数/SHA256、SHA256SUMS及本地路径，再由原Contract loader核验图/能力/映射/RTA。
该校验不是完整JSONSchema实现或硬件安全认证。Python副本只作差分审计资料，
CMake不执行仿真器/优化器；不依赖外部仓库源码目录，不提交数据/模型/SDK/位流。

| ID | 实例 | 节点/边 | T/ms | D/ms | Offset/ms |
|---|---|---|---:|---:|---:|
| 0 | hard_eo | 8/8 | 15001 | 15000 | 0 |
| 1 | hard_sar | 31/36 | 90001 | 90000 | 0 |
| 2 | soft_eo_1 | 6/5 | 15000 | best effort | 7300 |
| 3 | soft_eo_2 | 6/5 | 15000 | best effort | 14800 |

两个Soft原型在交接JSON中的priority均为2；不能按priority寻找task_id=3。
本次增加显式id→name查找，并按graph_contract.path复用同一份6/5图，不复制任务模型。
`FrozenDeployment::instantiate`让两个流拥有不同task_id、各自最多3个活跃Job，
超载时丢弃新到Soft Job，记录JOB_DROPPED，不创建伪完成节点；旧应用默认仍用原等待策略。
Hard原型不施加此Soft活跃数门禁，周期释放时间/编号不因上下文等待而重写。

正式窗口及Bypass要求由冻结包读取：`[0,900001)`ms，RP10/11初始均为Bypass。
**加载模型状态不会向板端加载Bypass**。正式运行前的实际身份确认仍未集成。
部署配置为`config/scheduling/formal_dual_soft.json`；资源0/1→CPU0/1，10→RP0，
11→RP1，20→静态NPU，99→Rec。不能将旧40/41/50编号隐式当作正式编号。

## 2. 已实施的执行反馈与生命周期修复

- `ExecutionProgressKind::SERVICE`在原CpuWorker安全点限频反馈真实上下文CPU服务量，
  约每增加1000us报告一次；不是额外线程或sleep。PREEMPT、RESUME、SERVICE和最终
  Result统一减去同一服务起点，排除运行其他fiber期间的服务量。
- Runtime按request/job/node/resource校验反馈；Hard收到的CPU服务量保守向下量化，
  更新剩余执行需求；超预算反馈仍暂停Soft。没有把不可分割SDK调用标为cooperative。
- Formal完成事件等待到`ceil((actual_end-epoch)/tick)`边界后才释放逻辑资源；真实
  start/end原值不改。关闭时排空已接受结果，不再等待时间边界来进行新准入。
- 每轮按实际事件tick排序，同tick先处理已入队的CPU进度/执行完成/配置完成，再处理释放，再调用唯一Formal
  决策入口；RESOURCE_IDLE不再在一组事件处理中途直接触发Soft派发。
- 初次formal_plan保存每个Hard节点的初始预测；ACCEPTED提交保存最近一次预测和
  revision，二者只写一次。CPU暂停/恢复不覆盖这两个预测快照。
- 配置结果独立ID/身份校验，记录完整CONFIG API区间和目标RP/功能/镜像，仍不能推进DAG。
- 已完成/失败Job只有在已接受计算、配置及批次引用都收敛后才退休。退休先记录
  PATH_RETIRED及最终余额，再释放预测/路径表/所有者及Buffer上下文；失败不退款。
- 当前/未来预留不因其他Job退休清空；按任务保存退休释放水位，防止同tick完成的
  周期Job在未来窗口枚举中被当作尚未释放的Job重新预算。
- JOB_FAIL之后所有接受操作收敛时输出JOB_SETTLED，保留最终时间/未收敛数。

安全点的1000us报告间隔不是最长不可抢占区间的证明。只在算子真正调用checkpoint时
才能抢占；400/JPEG、430/Decode、441/NMS及Hard EO共享Session调用等仍须逐函数
审计/拆分及标定。完整Soft CPU按tick动态效用重选也尚未补齐。

## 3. 路径预算和增强模式边界

当前事件顺序（不代表尚未完成的增强模式已认证）：

```mermaid
sequenceDiagram
  participant E as Release/Backend事件
  participant R as RuntimeManager
  participant S as FormalScheduler
  participant D as Dispatcher/设备Worker
  participant T as TraceArchive
  E->>R: CPU进度 / CONFIG结果 / ExecutionResult
  R->>R: ceil完成边界、身份匹配、去重
  R->>T: 保留初始/提交预测、实际区间和状态
  alt CONFIG成功
    R->>R: 更新配置占用；不推进DAG
  else 计算成功且Job有效
    R->>R: 完成节点、advance_dag、保留其他在途操作
  else 失败
    R->>R: 失败收敛、隔离、等待已接受回调
  end
  E->>R: 已到达的Job释放
  R->>S: 保留CPU服务、非抢占占用和历史承诺后重规划
  S-->>R: Hard优先；FPGA报价/commit后NPU新报价
  R->>D: 独立CONFIG或计算SUBMIT
  R->>T: 路径退休余额及Job历史；全部引用收敛才释放状态
```

| RP起始 | 操作/结果 | RP目标 | DAG含义 |
|---|---|---|---|
| UNCONFIGURED/READY | 合法CONFIG接受，独占Rec | RECONFIGURING | 不完成节点 |
| RECONFIGURING | 配置成功 | READY，记录配置身份 | 仅具备后续SUBMIT资格 |
| RECONFIGURING | 配置失败 | ERROR，不能复用 | Job失败收敛 |
| READY | 匹配功能/配置的SUBMIT接受 | EXECUTING | 等待实际API结果 |
| EXECUTING | 计算成功 | READY | 身份核对后才推进后继 |
| EXECUTING | 计算失败 | ERROR/设备隔离 | 不推进后继 |
| RECONFIGURING/EXECUTING | 冲突操作 | 拒绝，状态不变 | 无拒绝完成回调 |
| ERROR | 已验证恢复入口 | 按Driver恢复合同 | 本轮不添加猜测恢复 |

静态PL仍直接SUBMIT，不伪造一次CONFIG；动态READY本身不能证明shell/hash/restartable资格。

没有修改冻结的准入公式、RTA、优化结果或历史实验。FPGA、NPU继续共用同一本账；
FPGA整批commit→重规划→NPU新报价的顺序保留。PATH_MATERIALIZE显式记录未来
预留继承，PATH_RETIRED记录最后余额，不把退休Job的余额转给新Job。

| 机制 | 当前状态 |
|---|---|
| 固定模型预测/统一准入 | 既有C++内核及旧交接差分保留；新包首个Hard EO区间对照增加 |
| 实际完成/CPU服务反馈 | 软件闭环及向上量化已实现，不等于可变时长Hard-Safe证明 |
| 计算/配置候选节省 | 原始计时和候选量可导出，认证量/使用量仍为0 |
| Hard驻留跳DPR | 正式配置关闭；没有未经证明改变every-node语义 |
| Soft驻留复用 | 既有策略内核支持前瞻rec=0；真实Driver驻留/重启资格桥接未完成 |
| SlackReclaim | 影子记录；不能把C−actual无条件加给所有路径或作为正式准入信用 |

冻结包明确`minimum_e=e`属于固定时长仿真，不是实测BCET。实际早完成违反这个下界时，
现运行时暂停Soft，不假装仍具有原窗口证明。尚未实现完整固定预算虚拟占用封装、
可变时长窗口的安全闭合或认证信用事务，因此不能声称正式四任务兼容模式已通过。

## 4. 有界历史与异步归档

`TraceArchive`是独立日志I/O职责，不是第二套Runtime。调用者先创建独占新JSONL文件，
在Runtime启动前set_trace_archive；Runtime和FormalScheduler的记录进入同一档案。

```cpp
auto archive = std::make_shared<TraceArchive>("run/events.jsonl",4096,8*1024*1024,3);
manager.set_history_limits(8192,256);
manager.set_trace_archive(archive);
manager.set_formal_scheduler(formal,weights);
```

- Runtime及Scheduler各保留最近8192条；完整历史交给归档线程，不靠ring存整场实验。
- 已退休outcome默认256个；仍有已接受操作的失败outcome不能为满足历史上限提前销毁。
- 队列同时限制4096条和8MiB；Writer手中的一行另占至多一行大小。控制/设备线程不写盘，
  但JSON构造和短互斥仍有开销，未宣称零开销或已标定WCET。
- Writer可明确绑到housekeeping核3，检查实际核与错误码；默认-1明确表示未指定绑核，
  不能宣称隔离。绑定失败、I/O失败或溢出标记失败/丢失，Runtime暂停Soft准入。
- close排空接受的行、fsync并join；`events.jsonl.status.json`记录accepted/written/lost、
  容量峰值、Writer绑核及complete。容量不足绝不静默宣称完整；不能覆盖旧实验文件。
- `RUNTIME_STATE`记录活跃Job/节点/在途请求/Hard预测的峰值和停止后的存量；
  SCHEDULER_DECISION记录控制线程一次正式决策调用的墙钟开销。
- action_id集合到65536时拒绝新的FPGA/NPU Soft报价，不删除去重证据来继续接纳。

**仍不是整个进程的无限时运行内存有界证明**：任意外部释放的去重ID、事件输入队列、
未收敛异步状态、输入资产总量、进程RSS采样及设备Driver的历史ID还需容量/背压协议。
本轮只证明上述指定历史/队列及正常已完成Job状态可释放；不得用12个小Job单测冒充
900秒峰值内存结果。磁盘故障/进程崩溃的全持久事务也未认证。

## 5. 4.5.3数据格式

原始JSONL混合两类schema：`runtime-event-v2`和`chapter4-scheduling-trace-v1`。
前者的time_us/start_us/end_us为相对EXPERIMENT_BEGIN epoch的整数单调微秒；
兼容保留monotonic_us等绝对单调值。后者为logical_tick，乘tick_ns换算到同一epoch。

| 记录 | 主要字段 |
|---|---|
| INITIAL_PREDICTION | task/job/node、初始planned_start/end、revision |
| SUBMISSION_PREDICTION | 接受提交前最近预测值及revision；不反向覆盖初始预测 |
| NODE_START/CPU_SERVICE/PREEMPT/RESUME | request身份、CPU、服务量、剩余服务需求、时间片边界 |
| NODE_COMPLETE/FAIL | 实际API起止、占用、CPU服务、目标、状态、错误、两份预测和配置耗时 |
| CONFIG_BEGIN/COMPLETE/FAIL | 独立配置ID、RP、功能、镜像、完整配置API区间 |
| JOB_COMPLETE/FAIL/SETTLED/DROPPED | 释放/完成/截止、节点数、未收敛数、Deadline Miss |
| PATH_DEBIT/MATERIALIZE/RETIRED | 路径/释放身份、消耗/继承、初始和最终余额 |
| RUNTIME_STATE/SCHEDULER_DECISION | 状态峰值及最终存量、调度调用开销 |

SAR原payload中的sar_mode、input_source、reference_manifest_sha256、output_source及
job_reference_binding_us保留。绑定耗时是每Job释放前一次，不能按节点重复求和。
ReferenceReplay不替代实际Backend，不是完整SAR数值验收。

```bash
python3 tools/export_runtime_trace.py run/events.jsonl run/csv
```

可保留一次真实主机CPU抢占回归的日志作为采集格式示例（没有FPGA/NPU实测）：

```bash
mkdir -p build/stage9-cpu-example
build/host/stage8-recovered/online_runtime_test --trace-output build/stage9-cpu-example/events.jsonl
python3 tools/export_runtime_trace.py build/stage9-cpu-example/events.jsonl build/stage9-cpu-example/csv
```

输出路径必须是新文件/目录；默认CTest不保留临时文件。不将此格式示例标为正式场景数据。
示例为hard/soft两个单节点合成预算任务上的真实CPU算术，不是正式四任务合同。
示例Writer默认未指定绑核，status明确记录target=-1和实际核；不据此宣称正式三核隔离。

导出nodes.csv、jobs.csv、resources.csv、ledger.csv、control.csv和summary.json。
要求归档complete且行数匹配，否则拒绝；中途错误标记INCOMPLETE，不把部分CSV当完整实验。
CPU资源切片是实际墙钟片段，processor_service_us另列，不能把片段墙钟之和冒充服务时间。
CONFIG同时生成RP和Rec区间；它不是节点计算完成。计算/配置潜在节省与认证信用分列，
当前认证信用0，边界一致性仍需标定。节点API耗时不是FFT IP纯计算时间。
输出占用总量/观测结束时间，不擅自把停止后收敛时间当正式窗口利用率分母。
无完整资源首末边界时，不伪造idle区间或未测得的模型切换时间。

## 6. 功能验收矩阵

| 要求 | 本轮证据 | 尚未完成 |
|---|---|---|
| 正式四任务合同 | frozen_deployment：全包SHA、4模板、31/36、8/8、两个6/5 | 四任务真实发布/部署入口 |
| 两Soft流独立性 | trace_archive：独立释放身份/各流drop-incoming | 两流真实352模型/Buffer板测 |
| CPU抢占/恢复 | online_runtime：真实算术、安全点、服务进度、Buffer冲突 | 全应用函数抢占资格/时间片效用重选 |
| FPGA跨Job批次 | formal_device_runtime：ControlledDriver协议 | 正式双RP Driver批次板测 |
| FPGA/NPU共享预算 | 原内核差分、设备协议、未来预留继承/退休 | 新冻结包完整900001tick差分 |
| 实际完成重规划 | 现Runtime、ceil边界、CPU剩余需求、不可变预测快照 | 有效BCET/可变时长安全证书 |
| 驻留身份/复用 | 原ResidencyLedger身份/失败/失效单测 | 真实shell/hash/restartable接线；Hard默认禁止 |
| 回收去重 | 原record_saving路径局部影子测试，信用始终0 | 认证信用规则及事务 |
| 生命周期/历史 | 接受请求收敛后退休；有界ring、outcome和Writer队列 | 全输入/去重/设备状态背压及长窗RSS |
| Trace完整导出 | trace_archive/trace_export：片段、偏差、配置区间、丢失拒绝 | 板端实际Trace及资源利用率 |
| 应用接口/链接 | 原CPU算子、静态CSA与Hard EO SDK构建回归 | Soft FPGA/NPU、双模型Session与DPR共存 |

新冻结对照仅为首个Hard EO Job的10段CPU/NPU/配置/Rec/执行区间，覆盖全部8节点；
第一次Soft释放前与发布benchmark完全比对。不把这一测试冒充整场双Soft差分。

## 7. 构建、只读部署和真实实验边界

本轮实际结果：

- 完整主机CTest **12/12通过，0.45s**，不是板端结果。
- online_runtime、formal_device_runtime、trace_archive各20次，**60/60通过，4.84s**。
- online_runtime使用本次最新二进制：真实CPU算术、安全点挂起/恢复、进行中服务量、
  ceil完成边界及流式预测记录通过。设备协议用ControlledDriver/Mock，明确不代替实机。
- 五个AArch64目标均已重新编译/链接并逐一核对ELF机器类型：chapter4_runtime_inspect、
  fpga_backend_board_test、sar_fft_runtime_board_test、csa_fpga_node_board_test、sar_eo_runtime_board_test。
- 本机只读profile检查输出0=8/8、1=31/36、2/3=6/5；board_ready=false、hardware_executed=false。
  `--run`实际非零拒绝，未静默进入旧Baseline或模拟执行。
- GCC9曾多次在标准库模板中ICE（系统编译器文件校验及最小STL编译通过），有限串行
  重试最终完整通过。失败/成功日志都保留在build/stage9-*.log，不把中间旧二进制结果
  当作最新源码通过。未对系统工具链、DMA时序或硬件资产作规避性修改。

沿用本机和AArch64独立缓存，所有产物在build内：

```bash
cmake -S . -B build/host/stage8-recovered -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host/stage8-recovered -j1
ctest --test-dir build/host/stage8-recovered --output-on-failure --timeout 15
ctest --test-dir build/host/stage8-recovered -R 'online_runtime|formal_device_runtime|trace_archive' --repeat until-fail:20 --output-on-failure

cmake -S . -B build/stage8-board-recovered \
  -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
  -DHC_BUILD_HOST_TESTS=OFF -DHC_BUILD_EO_DEVICE=ON
cmake --build build/stage8-board-recovered -j1
file build/stage8-board-recovered/{chapter4_runtime_inspect,fpga_backend_board_test,sar_fft_runtime_board_test,csa_fpga_node_board_test,sar_eo_runtime_board_test}
```

HC_BUILD_EO_DEVICE=ON需要先恢复本仓库内eo-sdk资产包；缺失时报错，不套用主机实现。
构建期间若GCC9在标准库模板内ICE，保留失败及重试日志，不将失败编译当通过。

目前可部署的**新正式包入口只做检查**：

```bash
mkdir -p build/stage9-inspection-package/{bin,config,references,docs}
cp build/stage8-board-recovered/chapter4_runtime_inspect build/stage9-inspection-package/bin/
cp -a config/scheduling config/runtime build/stage9-inspection-package/config/
cp -a references/chapter4 build/stage9-inspection-package/references/
cp docs/stage9_frozen_runtime.md build/stage9-inspection-package/docs/
scp -r build/stage9-inspection-package board_user@BOARD_IP:/home/board_user/hc-runtime-inspect
# 或用户手工把上述包提前复制到SD卡，sync后安全卸载；运行不依赖虚拟机挂载路径。
```

板端由用户在复制后的工程根目录运行：

```bash
cd /home/board_user/hc-runtime-inspect
./bin/chapter4_runtime_inspect --scenario config/scheduling/formal_dual_soft.json --inspect-only --predict
```

该命令不打开设备、不加载Bypass、不启动DMA/NPU；board_ready和hardware_executed为false。
`--run`明确非零退出。**尚无可诚实提供的四任务正式900.001秒执行命令**，不能用旧
sar_eo_runtime_board_test的Baseline/旧EO图或Mock入口充当Formal联合实验。

需要继续完成的真实接线：

1. `src/applications/eo.cpp`已有Hard 322/330和8/8 binder；旧板端入口仍未成为四任务入口。
2. 本地SDK已能链接，但Soft 410/RP1、420/NPU尚未绑定真实适配；不得拿640模型替代。
   `/home/fmsh/DAGTest/rtcal/src/soft_main.cpp::Soft::image_fpga/npu`是已定位的实际复用源，
   其中完整标定循环不应被复制为本Runtime的调度循环。
3. 双模型持久Session、INPUT租约/切换费用、D_native安全排空/隔离/恢复和共享设备锁
   仍需工程集成及各模型资格。RPTest的受控352 NMS→Bypass→NMS不代表生产级全局排空；
   原README仍标记W1=UNPROVEN、production_PR_safe=false、Native_global_drain=false。
4. SAR异构DPR后FFT数值问题仍存在；Normal/ReferenceReplay边界保持，不绕过失败。
5. 完整冻结差分、固定预算兼容执行、可变时长安全回收及全进程内存背压不能由上述
   软件小测试推导；未经补齐，Hard跳DPR和信用回收不得默认启用或宣称保证。
