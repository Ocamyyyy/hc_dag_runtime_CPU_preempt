# r24：QHA93608正式候选合同集成与部署边界

## 冻结身份与本地化

主线①标签`chapter4-r22-qha93608-board-candidate-20261231`，commit `ff5ea2f4c74cce041cae3038f0de7e813ecad7aa`。
mapping_id `4c31c2b7d7e6b532`；manifest SHA256 `ef219a2be95a982cfd1f152f90f0925f83f82cc3888b5b26834e920792821b08`。
完整包复制至`references/chapter4/r22_qha93608_board_candidate_20261231`，220条SHA校验通过。
SHA256SUMS为CRLF，Linux使用`sed 's/\r$//' SHA256SUMS | sha256sum -c -`，不修改任何冻结字节。
包内原版verify_contract.py实际通过：Schema、DAG、选中预算、RTA/路径余量及参考Trace身份，保留DEPLOYMENT_APPROVED=false。
校验器声明的能耗重算不是QHA搜索，也不是板端实测功率。独立Python3.11和依赖仅用于本机验证，板端不运行Python调度循环。

## 五层调用链

`FrozenDeployment/Contract → run_formal_experiment → RuntimeManager::formal_dispatch → FormalScheduler → Dispatcher/Registry → CpuBackend/FpgaBackend/NpuBackend → 原真实应用驱动`。
Model校验完整manifest/文件大小/SHA、选中execution_budget和interface一致、RTA路径及周期计划；不再拿旧r4参数验证新映射。
任务配置由`config/runtime/final_periodic.json`绑定。Hard EO ImageMake/NMS使用新合同选中的CPU路径，不沿用旧功能覆盖映射；Soft2 NMS使用RP0，Soft1 NMS在线CPU。
仍为两个CPU计算核、控制CPU2及CPU3归档，单共享设备会话和两类持久真实NPU Session。

## 正式调度与反馈语义

实际入口仅用既有`chapter4::FormalScheduler`，不是BaselineScheduler或影子预测器。
只对本次SHA固定合同选择`frozen_wait_window_feedback`；旧r22/r23反馈模式及全部历史配置默认保持，不能反向改变旧实验结果。

旧ActualFeedback把每个加速动作完整占用扣给所有未完成Hard路径。冻结Python `FeedbackRuntime.guard`之后仍进入原`unified_admission`等待窗口计费。
C++现在保留原窗口并集/同RP/Rec附加阻塞/Future ledger原子commit，再叠加冻结优先级剩余工作guard；FPGA先commit再评估NPU，不能复用两份旧预算。
冻结优先级分支不把低优先级CPU工作当作不可抢占阻塞，也不使用旧`min(全局串行和,优先级界)`替代冻结优先级界。
配置已通过独立完成事件结算后，不在剩余需求中再计同一配置。阶段超预算增量扣减、去重结算、路径信用上限及有效未来承诺保留。

### 差分范围与保守扩展（不可隐去）

- 包内7个FeedbackRuntime/PhaseAccounting原版回归实际通过。
- C++复核同一budget上的观测序列budget-1、budget+1、budget+3、重复budget+3，新增扣减0/1/2/0，重复结算不再次扣减。
- C++冻结分支的NPU等待窗口报价与同状态既有原始窗口公式逐路径一致，不再无条件整段扣所有路径。
- 原3组Hard预测、72次有序FPGA/NPU报价及效用等差分回归继续保留。
- 真实设备没有可靠的“剩余API上界递减”证书，C++仍保守保留在途设备完整剩余需求，而不拿墙钟流逝或未来参考时长冒充有效服务进度。
- 实际共享W3保护域在剩余需求guard中还会增加跨设备阻塞。这与冻结并行模型存在显式差异，不能称全部314节点的选择/时序与Python逐事件等价。
- C++34Job/314节点Mock闭环验证的是合同身份、映射、事件、Buffer、窗口和状态退休，不是实机300秒性能证明。

## 资源冲突及板测放行条件

| 资源/组合 | 当前实现与资格 |
|---|---|
| CPU0/CPU1与设备 | 独立计算Worker，真实安全点抢占保留 |
| RP0/RP1计算权 | 各RP独占；不能跨RP释放计算所有权 |
| DMA/Router | 按已验收完整FFT帧/ImageMake阶段交接，原接收上下文保留 |
| Hard640/Soft352 ImageMake | r22 A/B均进入通用Runtime交接，保留本代计数与Writer真实完成检查 |
| NMS停靠 | 保留r19定向协议；本次负载是否触发按新Trace记录，不能宣称r22通用负载已覆盖 |
| Rec | 单一CONFIG Worker，两个RP配置互斥，同RP计算与配置互斥 |
| 非目标Writer与DPR | 活跃Writer组合未认证，继续保护；完成结果保持试验不能替代它 |
| 静态NPU | 单资源非抢占，Hard640/Soft352复用双驻留Session，Hard Upload至消费租约保留 |
| NPU实际计算与FPGA/DPR | 不因Session已初始化永久拒绝DPR；实际活跃、共享arena与SDK状态仍按原保护，任意重叠未获证明 |

冻结模型RP0/RP1重叠：BUDGET1500ms/6段，参考反馈2316ms/10段；RP0/NPU重叠3882ms/10段、4053ms/14段。
本次Hard NMS为CPU350，实际RP0 NMS来自Soft2的class-aware mask441；不能把350的停靠角色直接赋给441。441继续执行其真实完整受保护API，不能宣称这一变体已获得相同停靠验收。
这些是整窗口成对累计，不能直接相加当作某个SAR Job的额外阻塞，也不能保证由4402ms余量覆盖。
Hard SAR RTA70.598秒、deadline75秒的4402ms余量不能拿来认证当前W3限制。模型与物理差异详见原deployment_evidence及对照脚本输出。
因此软件包始终保留MODEL_EXPERIMENT_READY=true、DEPLOYMENT_APPROVED=false。仅显式`--acknowledge-resource-model-gap`允许用户手动开展有限候选实验，不改认证、不删除W3/Buffer保护、不回放仿真事件冒充设备。

## 释放、缓存、统计

300001ms半开窗口按原周期释放5/4/20/5 Job，共34 Job、314个计划节点；未承诺所有Soft必定接纳或完成。
SAR四次释放共享参考索引，各Job独立输出；沿用r23有界槽位、队列及归档，默认4槽、窗口前再次检查内存，不能将r22历史I/O长尾从参数中删除。
lease-mode ownership-checkpoint只在物理范围未变且回执身份一致时跳过冗余状态写盘；初次/范围变化仍同步持久化。
窗口和排空单独统计；最后SAR绝对deadline300003ms，不能因窗口300001ms结束判其miss或强制取消。
总超时600000ms包含排空余地，不修改deadline。外部请求接口保留，正式候选不混入额外外部请求。

`export_runtime_trace.py`输出jobs/nodes/resources/ledger、等待原因、内存及窗口/排空CSV/JSON。
`compare_frozen_experiment.py`核对相同manifest/时间尺度，再按(task_id,Job序号,node_id)对齐BUDGET与MEASURED_REFERENCE；不同映射或缩放Mock时间拒绝冒充实机对照。
输出node_simulation_comparison.csv、job_response_comparison.csv、resource_gantt_data.csv及model_resource_gaps.csv，可供预测偏差、甘特图、响应分布和资源图绘制。
不从API重叠自动生成纯硬核重叠指标，不将估算能耗写为实测功耗。

## 未进行的事项

本轮不运行设备、正式周期实验或映射搜索，不更改上游冻结快照及Vivado，不新增DMA或强行解除硬件门禁。
部署包完整包含软件/模型/输入/参考资产，但六份BIN继续由用户在启动前准备于/lib/firmware，flags=1只读确认。
实际CPU服务需求、控制开销、共享阻塞、I/O及所有超预算均需正式回传后分析，不能预先要求复现仿真0秒NPU等待或预设Soft响应。
