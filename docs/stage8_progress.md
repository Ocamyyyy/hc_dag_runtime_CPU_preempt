# 第八阶段工作记录：构建已恢复，首个软件闭环通过，整机功能未完成

## 基线和当前阻塞

开始时工作树干净；本地和通过git ls-remote核实的云端main均为
`77fb677f718ebf386d59bc703d76a3234b28a093`。恢复后的首个软件里程碑按用户要求独立提交；
下述历史故障记录不代表最终构建状态，后续增量另行记录。

新增/修改的代码尚不是完整正式Hard-Safe运行时。首个软件闭环的恢复验证见下节。
构建期间观察到：GCC9多次在标准头内部崩溃；部分生成的.o和可执行文件为空，
另有测试文件不具备ELF格式；新建的src/runtime/formal_runtime.cpp包含NUL和
OpenCV符号/二进制片段，不再是有效C++源码。原因尚未确认，不能直接断言是磁盘故障。
独立的极小编译探针确实生成有效ELF且返回42，但不能据此证明工程构建正常。

用户随后说明中途发生过系统异常重启，并授权继续构建。异常现场已保留；已重建新增
源码文本，在全新的构建目录编译并逐个检查ELF，再执行测试。没有执行磁盘修复、
修改系统配置、复用异常二进制或将重启直接当作已经证明的损坏原因。

旧build/host的CTest报告1失败、7通过，但其中有空可执行文件，所谓通过可能只是shell
将空文件作为空脚本执行，**这份结果全部不作为验收证据**。独立build/host/stage8
当时也未完成编译。这些旧结果仍然作废，不能与下列恢复后的实际结果混用。

## 恢复后的实际验证

- 未修改的703份已跟踪文本与HEAD逐字节比对，无额外差异；Git对象连通性检查通过。
  当时文本扫描只发现新增formal_runtime.cpp含NUL，已经重建；该检查不是文件系统健康认证。
- build/host/stage8-recovered从零配置/编译成功，8个测试文件均有有效ELF头。
  最终CTest为8/8、0.25s；包含原7项回归和新增online_runtime。
- online_runtime连续20次通过、0.31s：真实CPU算术、同一Worker安全点上下文切换、
  高优先级Hard在Soft挂起区间执行、恢复后完成、冲突Buffer拒绝且无回调、
  周期Hard与外部Soft请求、FormalScheduler模式Trace及账本导出。
- 测试初次失败的原因是误用PayloadFactory里的Job ID作为预期；ReleaseTimer按原契约
  清除该字段并由Runtime分配hard_job1。已修正测试身份预期，不更改释放/调度规则来迁就测试。
- build/stage8-board-recovered全目标编译链接成功；原四个板端程序及
  chapter4_runtime_inspect逐一通过ELF/AArch64机器类型检查。SDK24项SHA验证通过。
- GCC9在重建中仍偶发标准头内部崩溃，失败日志保留；串行重试后完成。不能据此认定
  原因已经排除。最终产物不再为空文件，也没有通过shell执行空文件获得伪通过。
- 没有执行AArch64程序、板端实验、DMA、DPR或NPU推理；没有完成ucontext的ASan/TSan认证。
- 恢复现场、失败/成功日志和源码备份位于
  build/stage8_diagnostics；本地大资产仍在忽略路径，不纳入Git。

```bash
cmake -S . -B build/host/stage8-recovered -DCMAKE_C_COMPILER=/usr/bin/gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/g++ -DCMAKE_BUILD_TYPE=Release \
  -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host/stage8-recovered -j2
ctest --test-dir build/host/stage8-recovered --output-on-failure --timeout 15
ctest --test-dir build/host/stage8-recovered -R online_runtime --repeat until-fail:20 --output-on-failure

cmake -S . -B build/stage8-board-recovered -DCMAKE_C_COMPILER=/usr/bin/aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/aarch64-linux-gnu-g++ -DCMAKE_BUILD_TYPE=Release \
  -DHC_BUILD_HOST_TESTS=OFF -DHC_BUILD_EO_DEVICE=ON
cmake --build build/stage8-board-recovered -j1
```

## 已写入的工作稿和职责

| 层 | 路径/关键符号 | 当前性质 |
|---|---|---|
| Scheduling | FormalScheduler::suspend_soft/update | 失败关闭门禁及预测更新Trace，不改变原准入公式 |
| Runtime | runtime_manager.h/.cpp、formal_runtime.cpp | 正式模式安装入口、事件分派和CONFIG身份关联；新增cpp已恢复，首个CPU闭环通过 |
| Dispatcher | configure/rp_state/supports_preemption | 将配置结果包装成独立事件；不把CONFIG推进为节点完成 |
| Backend | CpuBackend、FunctionImplementation::cooperative_cpu | 可选协作抢占能力及多在途请求的工作稿；默认旧行为保留 |
| CPU Worker | post_cooperative/checkpoint/processor_service_us | 同一OS线程上的ucontext栈式挂起/恢复，不增加CPU线程池 |
| Application | csa.cpp、eo.cpp | CSA帧间安全点；Hard EO独立Join/InputUpload的真实API绑定工作稿 |
| 本地CPU算子副本 | csa_layout_core.c | 原外层tile边界的可选弱安全点，不改变索引、算术、padding或MMIO |
| 主机回归 | validation/host/online_runtime_test.cpp | 真实CPU算术抢占/恢复、Buffer冲突、周期Hard/外部Soft；通过20次重复 |

安全点不能在持有共享mutex、设备事务、不可重入库状态时触发。暂停节点的Buffer租约
继续保留，高优先级请求若与之冲突应返回RESOURCE_BUSY，让所有者继续完成；不能等待
同一线程上暂停任务所持的mutex。只有明确标记的纯CPU实现和私有CPU域才可启用。
这不是任意指令抢占；安全点最大距离、控制延迟和切换成本尚未测量/计入分析参数，
不能宣称已满足第三章理想抢占模型或Linux实时优先级要求。

## 功能验收矩阵

| 项目 | 本轮状态 | 仍需完成 |
|---|---|---|
| FormalScheduler实际事件接入 | 首个真实CPU闭环通过 | 三任务真实时钟、多设备和单调预留完整差分 |
| Hard预测及FPGA/NPU统一账本 | 已有内核，集成工作稿 | 在途事件、失败/超限与多Job完整差分 |
| FPGA批次 | 未完成 | 多Job批次原子提交/逐项结算；当前工作稿对多成员候选关闭Soft，不能冒称支持 |
| Soft动态CPU选择 | 未完成 | 节点实例执行映射覆盖及完整CPU效用时间片语义 |
| 周期Hard/外部Soft | 同一正式模式CPU闭环通过 | 多周期、多任务及外部请求压力/边界验证 |
| CPU挂起/恢复 | 真实算术顺序及服务量测试通过 | 最大不可抢占段标定、更多算子、取消和故障组合测试 |
| SAR31/36及两种数据模式 | 上轮已有，本轮未重新验收 | Normal数值和双RP动态Driver实际验收 |
| Hard EO8/8 | 新builder/binder形状/依赖测试通过，321/322实际API绑定交叉编译通过 | 真实SDK执行/INPUT租约、测量口径及CPU安全点；旧板端入口仍不是新8节点整机验收 |
| Soft EO6/5完整Backend | 未完成 | 原352模型Session、真实Prepare/FPGA/NPU及独立Mask/Result；不可用硬EO顶替 |
| CONFIG/节点完成分离 | 新增Runtime事件工作稿 | 双RP串口、重复配置反馈、失败Job排空及真实Driver测试 |
| RM复用 | 未接入 | 成功驻留身份、restartable/隔离恢复证据；当前工作稿沿用保守重配置 |
| 余量回收 | 仍仅候选Trace | 认证量不增加、未来预留不退还；须正式安全证书 |
| 双模型切换及DPR共存 | 阻塞 | SDK会话所有权、模型切换开销及模型特定硬件证据 |

上表记录91f8cea第一里程碑边界。后续第二里程碑已补入动态实例选核、跨Job批次事务、
共享FPGA/NPU未来预算实际事件测试及Soft EO六节点CPU接口，见stage8_increment.md。
其中批次和动态资源选择的软件回归已通过；完整CPU按tick策略、352模型真实NPU及RM复用仍未完成。

## 4.4.3分层图（设计/工作稿，不是验收图）

```mermaid
flowchart TB
  CFG["本地合同/固定映射/输入模式"] --> MODEL["Model: TaskTemplate / Job / Buffer"]
  RELEASE["周期释放 / 外部Soft请求"] --> RM["RuntimeManager: 单控制线程"]
  MODEL --> RM
  RM <--> FORMAL["FormalScheduler: 预测/统一扣减/未来预留"]
  RM --> DISP["Dispatcher / Registry"]
  DISP --> CPU["CpuBackend → 原两个CpuWorker<br/>安全点栈式挂起/恢复（未验收）"]
  DISP --> FPGA["FpgaBackend / RPStateManager"]
  DISP --> NPU["NpuBackend / 持久Session"]
  FPGA --> DRIVER["现有真实Driver / 唯一Rec / DMA与Router保护"]
  CPU --> OPS["已验证CPU算子 + 本地安全点仪表"]
  NPU --> SDK["模型专属SDK适配（完整Soft/切换未接完）"]
  CPU --> EVENTS["按值身份化异步事件"]
  FPGA --> EVENTS
  NPU --> EVENTS
  EVENTS --> RM
```

## 4.4.4事件图（目标协议，待测试确认）

```mermaid
sequenceDiagram
  participant R as Release
  participant M as RuntimeManager
  participant S as FormalScheduler
  participant D as Dispatcher
  participant B as Backend/设备Worker
  R->>M: JOB_RELEASE(原计划时间/独立输入所有权)
  M->>S: 当前实际快照 / 保留历史扣减与未来预留
  S-->>M: Hard动作 / Soft候选和统一准入报价
  opt 需要动态配置
    M->>D: CONFIG(独立配置ID)
    D->>B: configure_async
    B-->>M: CONFIG_COMPLETE或CONFIG_FAIL
    Note over M: 校验配置ID/目标；不调用advance_dag
  end
  M->>D: SUBMIT(唯一执行ID)
  D->>B: 异步执行 / CPU安全点切换
  B-->>M: START / PREEMPT / RESUME（仅CPU）
  B-->>M: ExecutionResult(真实完成/失败)
  M->>M: 身份校验 / 去重 / 失败隔离 / 成功才推进依赖
  M->>S: 资源实际释放 / 实际服务量 / 重新预测
```

## RP状态机

| 起始 | 事件 | 成功目标 | 失败 |
|---|---|---|---|
| UNCONFIGURED/READY | 明确CONFIG且RP/Rec可用 | RECONFIGURING | 拒绝时不产生完成回调 |
| RECONFIGURING | 已接受配置真实完成 | READY，更新功能/镜像身份 | ERROR，身份无效 |
| READY | 匹配RM的SUBMIT | EXECUTING | 不匹配/忙则拒绝，不推进DAG |
| EXECUTING | 已接受计算真实完成 | READY | ERROR/隔离，不推进后继 |
| ERROR | 已验证恢复入口 | UNCONFIGURED或确认后的READY | 保持ERROR，禁止盲目复用 |

主线④相关证据：共享目录dpr_capabilities.json及RPTest
session_dpr/README.md只覆盖原640x352模型、RP1驻留、RP0 NMS→Bypass→NMS等
显式受控序列。硬640模型标为PENDING_MODEL_SPECIFIC_INTEGRATION，SAR回到FFT标为
BLOCKED_NUMERIC；W1、Native_global_drain及production_PR_safe未得到全局证明。
本轮没有删除原硬件安全门禁，也不把这些工程保护宣称论文永久硬件限制。
