# 主线②在线模块、状态接口与真实完成适配

## 实现状态与代码证据

|能力|状态|实际代码|
|---|---|---|
|CPU可抢占、RP/NPU非抢占、Rec串行|已实现，固定模型|`runtime_code/src/hard_schedule.py::generate_static_hard_schedule`|
|Hard固定映射与逐Job完整DPR|已实现，冻结语义|`hard_schedule.py::_submit_one_hard_fpga_node`的config_start+r；NPU独立提交|
|预测调度更新、保留在途占用及CPU已处理工作|已实现|`runtime.py::renew_hard_jobs_stage`、`unified_admission.py::replan`及`runtime.py::_extract_existing_*`|
|统一FPGA/NPU直接阻塞、当前/未来路径预算|已实现|`unified_admission.py::waiting_windows/charges/deduct/select_and_commit`|
|Soft FPGA已驻留跳DPR|已实现|`select_and_commit`用resident判断requires；`runtime.py::_commit_soft_fpga_batch_and_replan_hard_schedule`再次核验；`soft_schedule.py::submit_batch_candidate`给出零配置区间|
|真实节点提前完成的Backend回调|未实现|`RuntimeSimulator.step`只按模型时间推进，`_process_hard_schedule_end_boundaries`仅在计划end消费完成|
|提前完成后自动增加路径余量|未实现|没有对应外部通知/credit/refund API；`deduct`只有保守扣减，现有replan不自动赠送余量|
|Hard当前RM驻留时跳DPR|未实现且本次禁用|Hard调度每个节点config_end=config_start+r，不查询resident取消DPR|
|Soft复用后的额外DPR“退款”|不适用|准入时已经rec=0，不能再加回同一份时间|

表中的内部函数是模型级移植参考，不是线程安全、可直接连接设备的Backend服务API。主线②需实现资源提交/确认/失败处理适配层。

## 需要保留的状态和调用关系

`UnifiedRuntimeSimulator.initialize/step` → `runtime`完成/依赖传播、Hard renew与分派、Soft释放 → `unified_admission.select_and_commit`。

状态至少包括：当前时间、Hard/Soft Job与节点依赖、CPU已获服务量、RP/NPU/Rec占用、resident与待配置RM、Soft FIFO/批次、Hard预测表、逐路径当前余量、未来预留和准入日志。资源编号取runtime_interface，不把RP0误作CPU0。

1. 同刻先处理完成，传播依赖并处理Hard释放/分派，再处理Soft动作；具体阶段以`RuntimeSimulator.step`和其调用链为准。
2. Soft FPGA通过当前/未来预算检查后，先提交模型、扣减、重规划；Soft NPU再基于更新后的状态生成候选。两动作不能同时使用旧余量。
3. 当前预算归属 `(task_id,job_id,path_id)`；未来键 `(task_id,release_time,path_id)`。Job实例化时转移预留，不能被Hard renew恢复成全额base slack。
4. NPU动作规模1、非抢占、零Rec、不产生RP释放附加Rec阻塞；Hard NPU就绪优先。
5. config_end才更新RP resident；execute_end只释放占用，不清除resident。错误、Reset、未知加载状态必须让复用失效。
6. `SoftSchedulingPolicy`六权重为1/1/0.5/0.5/0.25/0.25，CPU/FPGA效用和平局规则复用`policy.py`。NPU使用同一AoI/进度/队列/占用原则，由统一模块实现。

## 真实提前完成：建议事件合同，当前未接入

Backend事件必须携带唯一event_id、task/job/node、resource、实际单调时钟时间、API及Buffer/传输所有权是否完全释放、成功/失败、配置身份及状态版本。不能只发“计算核done”就释放完整API占用。将真实时间向上量化到调度tick，避免在实际完成前使资源可用。

安全接入前必须同时完成：

- 在声明的真实可变执行模型下确认有效下界；不可将保守上界继续用作EST下界。必要时取有效零下界并重新分析全部窗口、carry-in、阻塞、路径余量。
- 后端验证完整节点API结束、异步DMA/CDMA完成、输出可见、Buffer租约释放，事件去重并与资源/Job当前版本匹配。
- 在同一状态事务中完成依赖传播、释放真实占用，保留其他在途CPU/RP/NPU/Rec及已提交Soft动作，重建剩余Hard预测。
- 路径余量回收只能使用已经建立安全依据的新增信用；不能将“上界−实际耗时”简单地同时加给所有路径或当成新的base slack。
- 对每条受影响路径和未来预留保留可审计的charge/credit归属，保证不重复回收；更新和重规划完成前不接纳下一Soft动作。
- 重规划失败、时长超界或状态不一致时fail-closed，保留证据；不能继续使用旧的乐观预测表。

现代码提供上述重规划的部分构件，但不具备完整事件桥接、可变时长闭合证明或信用回收实现。本次没有新增该算法。首轮板端可采用保守时间封装：真实早完成仍维持逻辑占用至冻结预算结束；只有在完整API时长确实不超预算等条件成立时，才与固定模型相容。

## 已驻留跳DPR：Soft与Hard必须区分

**Soft已支持**：实际resident=目标RM、物理部署兼容且RP可用时，requires_reconfiguration=false，Rec占用0，duration仅含batch执行；按该实际较短动作重新做waiting-window并集与当前/未来预算检查，扣减后重规划。Backend须同时验证bitstream版本/哈希、有效配置、输入尺寸、Buffer及设备状态；不能依赖过时缓存。提交失败必须采用受验证的事务回滚或作废状态重规划，不能只回加一个猜测时间。

**Hard本次禁用**：改变every-job语义会缩短最早窗口，并改变长期重构频率。即使原执行上界仍较保守，也不能直接沿用原EST/LST、carry-in、驻留证书及配置转移LP的1/T事件频率。只有同步重建相应理论、模型及验证后才可启用，不是一个部署布尔开关。

NPU会话不禁止DPR；但NPU模型切换、共享设备锁、DDR、CDMA和Buffer所有权必须满足合同的条件。模型内资源并行不代表当前Backend已经实现隔离。主线②需要核验这些物理条件及为两Soft流分配独立输入/输出命名空间。

## 离线与在线边界

主线①离线：固定映射搜索、静态适配及正式RTA、能耗安全界/LP/证书、EXACT与论文分析。主线②在线：读取映射/时序/初始余量，维护真实状态与队列、候选效用、准入和事件重规划、失败处理及审计。直接复用本包模型时可加载完整RTA快照，无需在线跑SciPy或QHA。
