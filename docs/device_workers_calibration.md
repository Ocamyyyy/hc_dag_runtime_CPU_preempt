# 设备Worker与全面标定：当前实现和待完成项

本阶段为增量软件里程碑，不是全面标定完成或真实硬件并行验收。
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
下一步必须把native全局对象拆为有明确所有权的DMA/Router、CDMA/NPU、目标RP/Rec域，
明确所有锁顺序与跨域排空、SDK可重入性后，再缩短保护范围。
本版本不能作为已经解除全局串行化的最终参数标定架构，不能冻结新正式参数。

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
模型选择/上传/三头回传的独立子区间仍需继续补齐native测量钩子，未知值不能填0或由总时间相减伪造。

## 全能力清单与明确缺口

`config/calibration/try9_runtime.json`覆盖79个计划参数组合：
SAR10类代表节点的全部CPU0/1及合法RP，Hard EO8节点，Soft EO6节点，
两个RP各三种RM的不同源目标切换与同RM复用，以及Hard640/Soft352四种模型连续/切换条件。
按用户最新要求，每组合1次预热、3次正式测量；预热不计入统计，不修改已有历史样本。
节点执行、RM切换和模型切换均使用这一采样次数；若后续调整必须显式更新计划，不隐式改变覆盖门槛。
任务输入、Batch范围、增益、布局由现有Payload合同决定，不重新实现算子。

尚未完成共享会话适配的组合：

- SAR M2 RP1（function_id 110/130/150）：shared_csa_ops没有系数/计算回调，不能并排初始化另一个静态Driver绕过共享所有权。
- Hard EO CPU NMS：formal shared registry尚未注册私有CPU NMS函数。
- Hard EO RP1 ImageMake：私有CPU Job的ticket/Join与共享Session的ticket尚未贯通；仅有Registry声明不等于该组合可正式测量。
- Soft EO RP0 NMS mask：441的class-aware mask合同不同于Hard EO350的kept-detections合同，不可替代。
- 全面的独立节点/全应用/并发标定板端runner尚未完成，不能把四任务固定映射运行当作全能力标定。

已允许配置适配将M2 RM名称交给已有native m2恢复分支；这不意味着M2计算回调已经完成。
未注册、输入不合法或未知设备恢复状态的请求仍拒绝，不引入Mock或伪计算。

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
下一步先完成native共享域拆分及上述适配器，再提供真正全面runner和手动--run命令，随后由用户上板回传。
