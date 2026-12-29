# 设备Worker与全面标定：当前实现和待完成项

本阶段提供79组合串行板端Runner，不是全面实测完成或真实硬件并行验收。
没有运行板端测量，没有生成新的实测时间参数，没有改动冻结RTA、QHA映射、历史结果或Vivado发布物。

## 线程与所有权

```mermaid
flowchart TB
    RT["CPU2: Runtime / FormalScheduler / Dispatcher"] --> CONFIG["CPU2: CONFIG Worker / FIFO / unique Rec"]
    RT --> RP0["CPU2: RP0 Worker"]
    RT --> RP1["CPU2: RP1 Worker"]
    RT --> NPU["CPU2: NPU Worker / exclusive nonpreemptive"]
    RT --> CPU0["CPU0: existing CpuBackend / CpuWorker"]
    RT --> CPU1["CPU1: existing CpuBackend / CpuWorker"]
    CONFIG & RP0 & RP1 & NPU --> GUARD["one EoSession / W3 global-state engineering lock retained"]
    GUARD --> HW["DMA / CDMA / Router / RP / dual resident NPU sessions"]
    RT --> TRACE["CPU3: bounded asynchronous Trace archive"]
```

实现：`src/device/eo_device_driver.cpp`。仅CONFIG Worker调用一次EoSession初始化，其他Worker复用同一物理会话。
每条队列有界；同RP的CONFIG/执行互斥，NPU请求独占，CONFIG FIFO串行。提交不创建Session或重新分配固定硬件地址。
各线程检查绑核返回值及sched_getcpu；请求接受后排空并恰好反馈一次，关闭后不再反馈。
`device_workers.json`记录每条Worker的目标/实际核、接受/完成计数及峰值队列长度。
设备等待队列及共享Session锁使用条件变量/阻塞互斥，不忙轮询。
底层已验证硬件完成轮询顺序暂未改写；SDK内部轮询是否需要可控让出CPU，仍须单独审计/板测。

## 为什么不能据此声称硬件可以并行

`src/applications/eo.cpp`的EoSession::Impl::execute以及configure仍持有同一mutex。
这不是认定硬件天然互斥，而是尚未安全拆分的软件保护域。

源码依据：`vendor/dagtest/dag/shared_device.c`使用静态fft_source/fft_destination、fft_samples、resident[]、operation_log，
并经全局w3_current读写Hardware/Protocol/Writer/Guard/租约。
dag_shared_ready明确要求NPU pending、command、DMA、缓存、Writer均达到局部排空条件。
`src/device/fpga_session_guard.c`同时管理进程级NPU活动、CONFIG generation与隔离状态。
因此仅移除C++ mutex会使这些全局对象及配置恢复检查发生竞争；目前没有做这种修改。

独立Worker的软件派发已具备，但真实API仍可能在Session锁上串行。
本轮明确不拆分W3保护域；独立标定逐组合串行，通过现有Backend/Worker测量，
W3等待与获得锁后的完整API分别记录。并发验证另行安排，不是本次独立标定的前置条件。
新参数适用条件必须注明当前W3串行保护，不能据此宣称任意混合并行执行已通过。

## 计时边界

统一结构：`ExecutionTiming`，经IFpgaDeviceDriver、FpgaBackend/NpuBackend和Runtime完成事件传递。
CPU节点另保留processor_service_us，不能用含抢占/等待的API墙钟代替CPU服务需求。

| 字段 | 含义 |
|---|---|
| worker_queue_wait_us | 入设备队列至Worker取出 |
| shared_resource_wait_us | 等待EoSession/W3工程保护锁 |
| device_api_us | 获得锁后实际API边界，包含该API内部的数据准备/搬运/完成检查 |
| data_transfer_us | 暂无独立可靠边界时为-1，不能推算 |
| hardware_active_us | 暂无硬件活动证据时为-1，不能把API时间当成纯计算 |
| configuration_prepare_us | native DagDprTiming.precheck_ns折算 |
| configuration_load_call_us | request_complete_ns折算；加载调用还含隔离/验证等，并非独立配置传输活动 |
| configuration_restore_us | restore_ready_ns折算 |
| shared_resource_domain | 当前工程保护域身份 |

事件Tags及CSV保留上述字段，不把排队或共享锁等待重复加入RTA的节点计算需求。
预算安全检查仍可用完整占用口径保守检测超限；参数重标定需单独检查新旧API边界，不能直接替换冻结时间。
model_select_us测量原有activate/prepare_invocation调用；初始化一次，节点中的model_initialization_us为0。
Hard模型选择发生在InputUpload；Hard NPU节点只计推理/回传。模型切换组合计目标完整上传+推理API，源模型执行排除。
纯IP、不可独立观测的传输分量仍为-1，不由总时间相减伪造。

## 全能力清单与明确缺口

`config/calibration/try9_runtime.json`覆盖79个计划参数组合：
SAR10类代表节点的全部CPU0/1及合法RP，Hard EO8节点，Soft EO6节点，
两个RP各三种RM的不同源目标切换与同RM复用，以及Hard640/Soft352四种模型连续/切换条件。
按用户最新要求，每组合1次预热、3次正式测量；预热不计入统计，不修改已有历史样本。
节点执行、RM切换和模型切换均使用这一采样次数；若后续调整必须显式更新计划，不隐式改变覆盖门槛。
任务输入、Batch范围、增益、布局由现有Payload合同决定，不重新实现算子。

本次补齐的共享会话适配：

- SAR M2 RP1（110/130/150）：shared_csa_ops复用原fc_sar_m2系数加载和DMA/状态检查序列，借用同一W3会话和16KiB缓冲区。
- Hard EO CPU NMS：私有CPU上下文调用原生dag_nms_submit(DAG_CPU)/execute/output。
- Hard EO RP1 ImageMake：原生FPGA半帧执行输出写入任务Buffer；私有Join消费真实两半帧，不再要求来自同一后端的ticket。
- Soft EO RP0 NMS mask：441使用真实class-aware、Q15=16384包及硬件返回mask；不拿Hard EO350结果代替。
- 独立Runner：test/runtime_calibration_board_test.cpp；不复制Scheduler或原应用调度循环，不启动周期混合调度。

六份TRY9 BIN全部由config/hardware/formal_joint_try9.json显式列出名称、大小和SHA；不按编号拼接文件名。
未注册、输入不合法或未知设备恢复状态的请求仍拒绝，不引入Mock或伪计算。

节点测量之前经真实Backend/Worker准备输入和目标RM，计时排除这些准备。
配置切换先确认源RM，再测目标加载；同RM复用走FpgaBackend::verify_residency_async及CONFIG Worker只读检查，
不写firmware、不占Rec、不发CONFIG/计算完成事件。RP短暂控制占用使用已有状态机互斥，检查失败使RP进入ERROR。
此探针仅检查成功配置SHA身份记录和局部排空，不声称具有独立的在线RM哈希寄存器。
实际DPR仍串行调用原安全加载/恢复流程。同一RM显式强制重载与复用是不同实验操作。

运行、分任务、续测、完整部署命令见[runtime_calibration_board_commands.md](runtime_calibration_board_commands.md)。
每样本fsync追加samples.jsonl、导出samples.csv；初始化/准备及其他操作另存operations.jsonl，失败不自动重试。
独立Runner的持久化发生在测量API结束之后；正式混合运行时的CPU3异步Trace机制保持不变。

## 本机计划与数据审查（不访问硬件）

```bash
python3 tools/calibration_report.py \
  --plan config/calibration/try9_runtime.json \
  --output build/calibration-plan
```

输出目录须不存在；输出execution_statistics.csv列出所有必测身份，未测字段为空，状态明确缺失。
有真实板端原始样本CSV后使用：

```bash
python3 tools/calibration_report.py \
  --plan config/calibration/try9_runtime.json \
  --samples board-samples.csv --output build/calibration-review
```

输入至少包含case_id、sample_id（每个case/phase内唯一）、phase(warmup/measurement)、status(SUCCEEDED/FAILED)、processor_service_us/device_api_us。
输出仅是经验统计：最小观测值不是理论下界，最大观测值加25%不是理论WCET。
当前工具始终eligible_for_formal_parameter_freeze=false；即便样本覆盖完整，仍须核对板端来源、计量边界、
并发约束、未迁移适配器与主线①实际机器接口后，才能交付正式可读参数。
不能把本机合成回归CSV用作实测数据。

## 当前验收边界

主机device_workers测试用受控Session验证独立线程、单次初始化、RP冲突、Rec串行、关闭排空及回调唯一性，
不证明真实SDK跨线程调用、设备物理并行或新时间参数。
runtime_feedback测试验证驻留复用、不同RM切换、跨Job/Hard-Soft共享、单路径信用及承诺保持；
ACTUAL_FEEDBACK采用额外的串行剩余需求充分检查，不能将经验预算提升为已证明的硬件WCET。
CONSERVATIVE_COMPATIBLE保留作原固定预算回归。
板端默认仍为CONSERVATIVE_COMPATIBLE且关闭驻留跳DPR；可用`--timing-mode ACTUAL_FEEDBACK --rm-reuse`
显式选择已提供软件回归的反馈/驻留扩展。禁止在固定时长准入窗口不变的情况下直接跳DPR。
该开关不放宽超限保护，不意味着当前经验预算已成为硬件WCET或适合正式硬实时保证。
现有实际完成反馈、预测表/路径余量、延迟超限Soft保护及去重机制保持不变，不属于独立标定的执行门槛。
下一步由用户在匹配TRY9平台上手动标定回传，再审核计时边界、经验参数及主线①适配；不启动900秒实验。
