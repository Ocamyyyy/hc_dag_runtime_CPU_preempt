# r23：周期释放、窗口关闭与安全排空

本轮仅软件开发、Mock协议回归和AArch64构建，不启动板测，不修改冻结映射、RTA、预算、硬件协议或标定数据。

## 入口与合同边界

`formal_joint_board_test --duration-ms L`选择周期窗口模式；与`--single-job`、`--release-plan`及定向相位场景互斥。
原固定单Job、有限双Job模式和RuntimeManager的`submit_soft_job`保留。
`--timeout-ms`是包含排空的总超时，不是释放窗口。至少覆盖最后一个Hard Job的绝对截止期及60秒关闭余地。
采用统一steady-clock epoch；ReleaseTimer按epoch+offset+k*period绝对等待，不以此前Job完成为下一次释放条件。
计划释放时间严格属于[0,L)，L处不释放。计划与实际入队、迟到量分别归档；延迟到窗口外未能入队的请求显式记录RELEASE_WINDOW_MISSED，不能伪称完成所有计划释放。

现有四RM/三RM功能合同在300001ms内是17个Job（Hard EO5、SAR2、Soft各5），不是34。
`validation/host/fixtures/window_34_plan.json`明确声明软件开发专用周期30001/90001/30000/30000及原Soft offset，精确计划10/4/10/10个身份。
该fixture不能部署为正式合同，也没有修改冻结文件。完整34Job/324节点Mock回归另使用缩放时钟，不能作为板端时长或RTA证明。

旧合同的single_job_only限制默认保留；只有显式`--functional-window`才允许独立软件/功能窗口，不继承周期安全认证。
最终合同应通过`--configuration`读取部署目录、manifest SHA、周期、deadline、offset、预算、初始路径余量及映射；不传临时`--functional-profile`。
最终实验配置可以显式设置`rp_image_phases: true`继续使用已验收的ImageMake阶段接口，不依赖临时三RMprofile开关。
当前三RMprofile不是正式默认映射，新合同到达仍须通过现有格式、参数及资源白名单校验，不能把未知格式假定兼容。

## 窗口结束与排空

窗口关闭后停止周期释放；Runtime事件线程写WINDOW_END及每个在途Job的节点排队/执行状态。
快照记录实际观察时间与边界延迟，不把控制线程稍晚处理的状态称为恰好L时刻状态。
window_summary.json在排空期间先写DRAINING快照；排空后根据持久化事件时间重算窗口请求/完成/失败/拒绝及在途数量。
窗口末未完成Hard Job不直接判miss。既有实际完成、路径扣减、超预算保护、未来承诺及非抢占执行规则不变。
drain_summary.json独立记录关闭状态、排空结束、窗口后完成、未释放计划及最终资源结算。
停止新释放不等于强制终止在途硬件；SDK/驱动仍遵守原超时、隔离与lease协议，不删除lease，不盲目复位设备。

## SAR内存与资源上限

只读S6参考32MiB由Job共享，其余参考保持已核验文件支持；不按累计Job数复制参考矩阵。
`--sar-output-slots`默认4、显式范围3..16。每个活跃S7真实输出独立32MiB，容量token绑定实际BufferStorage生命周期，包含归档及其他仍持有该输出的引用。
释放后的槽位供后续Job复用；不等于数据数值复用。归档队列含在写项最多slots*32MiB，不因累计Job数无限增长。
预检查要求槽位覆盖ceil(Hard SAR deadline/period)加两个归档余地；这是按截止期完成条件的容量审计，不是新的可调度性证明或文件系统时延上界。
epoch前检查可用内存：共享参考32MiB+slots*32MiB+1MiB归档scratch+128MiB余地。默认约289MiB，需在Session初始化后再次满足。
若实际长期超限导致容量耗尽，明确失败并安全收敛，不静默丢Hard任务、不扩大Swap、不解除Buffer保护。
归档在最终报告前排空。所有实际输出仍由真实Backend产生；ReferenceReplay不等同端到端数值验收。

## 长期状态审计

初始/提交预测、节点与Payload、路径信用及请求继续随Job结算退休；有效Soft扣减和未来预留不随普通重规划清除。
周期身份和外部接口生成身份改为按任务流单调水位去重，避免保留所有历史ID；不允许旧周期身份再次入队。
非结构化手工post_event身份采用8192项fail-closed上限；正式入口不依赖此路径。外部任务模板标识须属于固定任务集。
近期Job结果默认256项、Runtime Trace近期8192项，完整记录写有界异步档；窗口快照只保存边界时在途状态。
原调度器已提交动作去重上限65536保留，不通过删除有效承诺规避；极大窗口应分开审查该上限，不能声称无限运行永不受限。
本轮不改变独立维护的Hard-Safe/RTA算法或W3共享资源安全保护。

## 文件与统计

- release_plan.jsonl：流式计划身份、计划释放及绝对deadline，不在控制内存累计完整计划。
- window_summary.json、drain_summary.json：窗口和排空分开，窗口结果不是周期安全证明。
- `tools/export_runtime_trace.py RUN/events.jsonl RUN/export --device-log RUN/device/formal_device.jsonl`：输出jobs/nodes/resources/ledger等CSV。
- jobs.csv新增planned_release_us、actual_release_us、release_lateness_us及actual_release_response_us；原response_us保留计划释放基准。
- soft_admission_statistics.csv保存状态变化驱动的等待原因；nodes.csv保留NPU就绪至提交等待，soft_queues.csv保留容量与队列变化。
- memory_statistics.csv解析独立诊断的RSS、HWM、Swap、线程数和MemAvailable；无独立诊断时保留空表，不伪造样本。
- 原有各流响应、吞吐量和AoI统计继续输出；window_summary的吞吐分母为L，完整运行export summary还包括排空，比较时不得混用。

## 手动入口（本轮只准备，不启动板测）

Ubuntu构建：

```bash
cmake --build build/host/soft_overrun_gcc10 -j1
ctest --test-dir build/host/soft_overrun_gcc10 --output-on-failure -j1
cmake --build build/aarch64/soft_overrun_m1 --target formal_joint_board_test -j1
```

当前合同只读功能窗口检查示例，仍为17Job，不冒充最终方案：

```bash
cd /home/fmsh/experiment
./bin/formal_joint_board_test --root "$PWD" --inspect-only \
  --duration-ms 300001 --timeout-ms 600000 --functional-window \
  --functional-profile config/experiments/three_rm_profile.json \
  --device-mode rp-phased --npu-mode real \
  --sar-mode ReferenceReplay --eo-mode ReferenceReplay \
  --sar-reference-storage hybrid-bounded --sar-output-slots 4 \
  --lease-mode ownership-checkpoint --timing-mode ACTUAL_FEEDBACK --rm-reuse \
  --hardware-manifest config/hardware/formal_joint_try9.json \
  --firmware-mode external --firmware-root /lib/firmware \
  --experimental-npu-dpr --acknowledge-unverified-dpr
```

待最终合同恢复至仓库/部署包内并配置其manifest及参数路径后，正式形式为：

```bash
RUN=runs/final-periodic-$(date +%Y%m%d-%H%M%S)
ARGS=(--root "$PWD" --configuration config/runtime/final_periodic.json
  --duration-ms 300001 --timeout-ms 600000 --device-mode rp-phased --npu-mode real
  --sar-mode ReferenceReplay --eo-mode ReferenceReplay
  --sar-reference-storage hybrid-bounded --sar-output-slots 4 --lease-mode ownership-checkpoint
  --timing-mode ACTUAL_FEEDBACK --rm-reuse
  --hardware-manifest config/hardware/formal_joint_try9.json
  --firmware-mode external --firmware-root /lib/firmware
  --experimental-npu-dpr --acknowledge-unverified-dpr --output "$RUN")
./bin/formal_joint_board_test "${ARGS[@]}" --inspect-only --verify-assets
```

`final_periodic.json`为待主线①交付后准备的配置路径，目前不存在，不可直接启动正式实验。
示例600000ms总超时仍须满足新合同返回的minimum_window_timeout_ms；若不足，应按正式排空需求增加总超时，而非修改任务deadline。
合同及预检查通过、用户授权后才将inspect参数替换为`--run`，保持真实设备运行前完整断电上电与用户预备固件/flags要求。
本轮不生成或宣称已经具有最终合同的正式部署包，不自动运行设备或周期实验。
