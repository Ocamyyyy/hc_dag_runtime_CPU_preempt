# v2 主线②运行时适配与迁移说明

本版只替换部署映射及其完整分析合同，正式在线源码与v1逐字节相同。准确函数及行号见`implementation_map.json`。`runtime_entry.py`仅执行模型集成检查。

## 必须一起更新

- `runtime_interface.json`的39个Hard节点固定映射、执行/重构需求、RTA和逐路径余量。
- `parameters/hard_rta_full.json`、`parameters/path_slack.csv`及相应来源版本。SAR响应界88384ms、最低余量1616ms，不能保留旧88380/1620。
- 两个Soft流的已选实现及独立Buffer命名空间。ImageMake固定RP1，NPU固定20，CPU节点实例在线分配；沿用效用策略、过载和统一准入规则。
- 阶段一读`single_job_release_plan.json`，在释放源限制每任务一次；阶段二读`periodic_release_plan.json`。不能通过改T/D或删除未来预算规则实现单Job模式。

## 在线模块及状态更新

`runtime_code/src/runtime_state.py`维护Job、节点、队列、CPU/RP/Rec状态；`unified_runtime.py`、`runtime.py`推进完成/释放/提交并调用预测调度；`hard_schedule.py`提供规范Hard未来表；`unified_admission.py`的waiting_windows/charges/deduct/replan/select_and_commit提供FPGA与NPU共享余量事务；`soft_schedule.py`管理FPGA批次，`policy.py`比较效用。数据结构、资源占用、单位与原v1一致。

Backend完成事件必须具备唯一event_id、task/job/node/resource、单调时间、完整API与搬运完成、Buffer所有权释放、成功状态和state_version。先按规范同刻顺序归并事件，再释放资源、更新依赖/剩余工作、重规划预测表、检查Soft候选。FPGA和NPU动作必须顺序使用更新后的同一份路径预算，不能各自用提交前的余量。

接口中的minimum_e/minimum_r仅属于冻结固定确定时长模型，**不是实际执行时长下界**。真实提前完成的时序窗口、路径信用与未来预留需主线②在有效下界和已验证的可变时长条件下实现；不能简单将预算减去实耗后向所有路径退款。首轮可按保守预算保留逻辑占用，但仍须验证实际完整API不超预算及共享干扰条件。

## DPR复用与信用

Soft resident复用在模型中已实现：resident身份、物理兼容、RP可用都成立时，动作rec=0；按较短动作重新做waiting-window、当前/未来路径预算检查，扣减并重规划。它已经避免了该次DPR，不得再次把省下的时间重复返还。

Hard在本冻结模型中仍为every-job FPGA重构；Hard驻留跳DPR与真实提前完成自动回收没有在模型中启用。主线②可自主实现其实际执行适配，但必须记录其与固定模型的语义差别并完成必要安全复核；不能只置布尔开关便宣称既有EST/LST、carry-in、驻留证书、1/T重构频率LP仍严格适用。DPR结束必须指完整API准备/加载/恢复全部结束，不能在仅传输bitstream结束时释放资源。

NPU非抢占、单占用、零DPR、不请求Rec；Session不禁止DPR。NPU模型切换、设备锁、DDR/CDMA和Buffer等待由Backend建立实际占用/隔离条件。仿真中的资源并行不自动证明实际设备可并行。

## 不需要移植的离线模块

主线②消费已冻结映射和RTA，毋须在板端运行QHA、LLH、配置转移LP、驻留证书、EXACT周期检测或论文统计。新候选3RM仿真基准已随包提供；板端Trace应另存并与其比较，不能覆盖仿真证据。
