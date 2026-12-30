# TRY9 全面独立标定统计报告

## 覆盖结论

79/79 组合完整：SAR 27、Hard EO 17、Soft EO 13、配置/驻留 18、模型 4。
每组合 1 次预热 + 3 次正式测量；共 316 条成功记录，正式统计仅使用 237 条测量。
43 组（172 条）继承自先前已完成结果，36 组（144 条）来自本次续测。继承记录逐字段与原回传核对通过。
全部测量的目标核/实际核一致。CONFIG/RP0/RP1/NPU Worker 位于 CPU2；CPU 算子在 CPU0/CPU1。

## 统计口径

CPU 主参数采用 processor_service_us；FPGA/NPU 采用取得 W3 锁后的完整 device_api_us。
节点测量前准备输入并确认 RM；节点 API 参数不重复包含 DPR。队列、W3 锁等待和完成反馈单列。
统计均值、观测最小值、观测最大值；经验预算为 ceil(观测最大值 × 1.25)，不是理论 WCET；观测最小值不是 BCET 下界。
所有单位见字段后缀：统计 CSV 为 us，parameters.json 为 ns。预热不进入统计。
timing_components.csv 中 -1/缺失值按 UNAVAILABLE 处理，绝不当作 0。只有 3 次正式样本，不提供误导性的高分位尾部保证。

## SAR 数据规模

S2/S3/S9/S10 代表节点为 Batch 0：750 帧 × 2048 点；S5/S6/S7 为 512 帧 × 4096 点。
它们是四个并行 Batch 中一个 Batch 的工作量，不是单帧，也不是完整四 Batch 总量。S4/S8/S11 为全局布局/归并。
representative_workloads.csv 保存实际帧范围、输入 Buffer 和别名。参数共享只适用于同阶段、帧数、布局、系数及增益等价的 Batch。
SAR 采用 ReferenceReplay，仍执行真实 Backend；本次不构成正常全链路成像数值验收。

## DPR 与模型切换

DPR 12 个源/目标不同组合、同 RM 驻留检查 6 个组合；后者不算实际 DPR。
configuration_load_call_us 是完整加载调用范围，不是可独立证明的纯配置传输时间；准备、恢复及完整 API 分开保留，不能相加重复计费。
dpr_target_envelopes.csv 提供各目标在已测不同源 RM 下的经验包络；不能外推到未测条件。
4 个模型组合包括同模型复用及 hard640/soft352 双向切换。主值是目标完整上传/推理/回传 API，不是纯切换额外开销。
model_select_us 是身份选择的已测软件范围，model_initialization_us=0 表示复用已初始化 Session，不代表推理或模型切换免费。

## 新旧参数与安全边界

old_new_node_parameters.csv 对照当前冻结 v2 合同，按应用、代表节点与资源连接；不修改冻结配置、映射或历史 RTA。
数值差异可能来自 Worker、调用边界、真实硬件搬运、状态检查和日志；当前数据不能单独证明每个差异的因果。
W3 全局保护保留，全部组合串行；未执行共享资源并发标定，不能据此解除互斥或证明硬件任意并行。
完整79组执行/接口覆盖已通过；数值、硬实时安全性、理论 WCET、板级能耗和四任务联合实验仍未由此获证。
跨启动周期绝对单调时间不可相减；使用 origin_boot_id 与 origin_binary_sha256 区分记录，继承样本不得伪装成本次重新测量。

## 关键配置统计（ms，仅3次正式样本）

| 组合 | 最小 | 平均 | 最大 | 最大×1.25 |
|---|---:|---:|---:|---:|
| CONFIG:r10:Bypass->Bypass | 4.413 | 4.439 | 4.458 | 5.573 |
| CONFIG:r10:Bypass->FFT | 590.972 | 591.237 | 591.462 | 739.328 |
| CONFIG:r10:Bypass->NMS | 589.998 | 592.385 | 596.087 | 745.109 |
| CONFIG:r10:FFT->Bypass | 591.135 | 591.344 | 591.620 | 739.525 |
| CONFIG:r10:FFT->FFT | 4.422 | 4.447 | 4.461 | 5.577 |
| CONFIG:r10:FFT->NMS | 595.010 | 606.194 | 627.843 | 784.804 |
| CONFIG:r10:NMS->Bypass | 591.175 | 626.417 | 696.871 | 871.089 |
| CONFIG:r10:NMS->FFT | 587.164 | 591.192 | 595.114 | 743.893 |
| CONFIG:r10:NMS->NMS | 4.414 | 4.451 | 4.483 | 5.604 |
| CONFIG:r11:Bypass->Bypass | 4.435 | 4.464 | 4.485 | 5.607 |
| CONFIG:r11:Bypass->M2 | 519.819 | 525.347 | 535.557 | 669.447 |
| CONFIG:r11:Bypass->ImageMake | 524.165 | 524.173 | 524.178 | 655.223 |
| CONFIG:r11:M2->Bypass | 522.436 | 522.824 | 523.393 | 654.242 |
| CONFIG:r11:M2->M2 | 4.459 | 4.465 | 4.470 | 5.588 |
| CONFIG:r11:M2->ImageMake | 519.109 | 522.130 | 527.386 | 659.233 |
| CONFIG:r11:ImageMake->Bypass | 522.178 | 535.381 | 561.758 | 702.198 |
| CONFIG:r11:ImageMake->M2 | 523.205 | 524.824 | 527.438 | 659.298 |
| CONFIG:r11:ImageMake->ImageMake | 4.453 | 4.459 | 4.465 | 5.582 |
| MODEL:hard640->hard640 | 232.018 | 234.393 | 235.617 | 294.522 |
| MODEL:hard640->soft352 | 382.763 | 383.165 | 383.713 | 479.642 |
| MODEL:soft352->soft352 | 382.802 | 382.995 | 383.354 | 479.193 |
| MODEL:soft352->hard640 | 235.221 | 235.680 | 236.173 | 295.217 |

## 文件说明

- samples.jsonl / raw_samples.csv：全部原始样本及来源；CSV额外提供反馈与提交到回调时间。
- execution_statistics.csv / node_execution_statistics.csv：79组总表及57组节点主参数。
- timing_components.csv：服务、API、队列、锁等待、配置及模型分项；不可测量分项明确标记。
- dpr_transition_statistics.csv / residency_reuse_statistics.csv / npu_model_statistics.csv：专门分表。
- parameters.json：复用现有主线②报告schema的参数候选，保留安全资格标志为false。
- parameters_for_reanalysis.json：57个节点沿用冻结optimizer的parameter_key（通过已有node_aliases对应），附6个目标RM候选预算；需先审查计时边界与适配器。
- old_new_node_parameters.csv：相对于主线①冻结v2合同的新旧对照，保留双方代表节点身份；需主线①按合同映射接入再执行RTA。
- evidence_audit.json / provenance.json / execution_report.json：来源、覆盖、Worker及继承证据。
- calibration_plan.json / hardware_inventory.json：统计计划和六份RM身份快照。
- SHA256SUMS：本目录全部交付文件完整性。
