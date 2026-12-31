# r22：正式参数冻结前的运行时集中完善

## 基线、边界与未完成项

基于r21提交`50a47ef`，保留三RM派生配置、8 Job/102节点、实际反馈、路径扣减/信用、有限未来预留、CPU安全点和四条CPU2设备Worker。
不修改原冻结映射、RTA、预算文件或历史板测；不运行QHA、不改硬件、不自动板测。
本轮软件回归/交叉编译不等于新板测通过。参数整理是**等待r22回传的预版本**，不提前冻结或供主线①当成已证明上界。

局部DPR的通用运行时接入仍有明确阻塞：r21短测Writer在加载前已完成，且没有真实NPU Session。
它不能认证“活跃Writer＋真实双Session驻留＋局部DPR”。因此本轮不删除`dag_shared_ready`、NPU、Rec或目标RP保护，
也不把该组合加入正式分析默认。短测入口保留，关键阶段日志完善；需要匹配该组合的证据后才能扩大默认通路。
当前完成的是有界I/O、可信驻留准入、预测/实际记录以及可验证的定向FFT交接候选。
NMS的固定RP阶段成果继续保留；其通用Runtime自然/定向触发仍需回传验证，不宣称已完成。

## 五层内的增量变更

| 层 | 文件/符号 | 职责 |
|---|---|---|
| Model | `NodeTrace`、`JobInstance::initial_prediction_archived` | 现有初始/提交预测字段及每Job一次归档标志 |
| Scheduling | 原`FormalScheduler`、反馈包络 | 原安全算法不重写；累计扣减、未来承诺不清除 |
| Runtime | `formal_plan/formal_submitted/refresh_residency/formal_wait` | 两级预测、可信驻留缓存、阶段机会与拒绝原因 |
| Backend | 原CPU/FPGA/NPU及BufferLease | 请求身份、异步回调及区间生命周期不替换 |
| Application/Device | `SarReferenceData`、`SarOutputArchive`、`EoSession`、W3 | 有界参考/输出缓存、lease所有权检查点、真实阶段协调 |

## 两级预测及时间语义

- 每Hard Job所有初始节点预测齐备后发出一次`INITIAL_JOB_PREDICTION`，包含释放/预计结束/节点数/版本。
  `INITIAL_PREDICTION`的初始记录仍只写一次，不被完成后重规划反向覆盖；它不是RTA响应上界。
- 初始设备预测仍保留声明的保守重构预算；`planned_configuration_*`仅在存在配置区间时有效，NPU为不可用。
- 节点接受提交时记录`SUBMISSION_PREDICTION`：CPU服务与墙钟预测分开；FPGA配置已完成或可靠复用后，
  提交预测仅计当前完整计算API预算，不再次叠加DPR。未独立标定的传输子区间显式不可用，不虚构纯IP时间。
- `submit_begin_us`、`accepted_return_us`不混用；异步实际开始可以早于接受返回。
- `physical_resource_release_us`改用Backend提供的真实释放标记，控制线程处理时刻另记；缺少标记时留空，
  不再用事件处理时刻伪装硬件释放。CPU服务时间片和节点实际起止仍保留。
- Job结束继续退休预测/路径/请求状态；物理SDK lease保留到进程退出，不冒充物理释放认证。

## 驻留身份与准入

原`verify_reuse_`会无条件清空准入驻留集合，导致已经真实确认的ImageMake仍按DPR需求准入。
新增有界的每RP确认缓存，只由匹配身份的成功CONFIG/异步验证完成更新；保留shell/RP/configuration/SHA身份。
仅在Ledger有效、Backend READY、无介入CONFIG时允许零DPR需求。CONFIG开始、错误/丢失状态会失效缓存。
未确认身份仍按原保守预算并走异步验证；不把预测加载当成真实配置。缓存软件核查不是新的硬件live-ID证明，
要求已有独占设备会话，实验中不得在外部手工重构/复位。
原始三RM初始路径信用仍为零，没有恢复旧映射RTA余量。Soft CPU、FPGA和NPU的安全机制不关闭。

## W3 durable ownership checkpoint（显式选择）

`--lease-mode durable`保留原逐状态写入/fflush/fsync/rename流程，作为对照。
新`--lease-mode ownership-checkpoint`在所有设备/双模型初始化后先完成一次原方式的持久化，
将永久fail-closed物理所有权与逐帧进度分开。回执始终`all_buffers_retained=true`、`safe_physical_release=false`，
并明确进度不再由该JSON给出，进度来源为现有操作Trace。

每次申请仍检查同一回执inode/大小/mtime/ctime，比较PS arena、源/目的地址、highwater及完整PL分配范围。
物理范围变化必须重新执行原持久化；仅不变的所有权跳过重复状态写盘。fsync失败、回执丢失/变化立即隔离，
不静默重建或自动恢复。Frame编号和提交次数不是释放许可，不因进度变化削弱永久保留语义。
没有将必要fsync移到异步线程，也不提供“总是返回成功”的lease实现。
固定的交接FFT缓冲区前移到初始化分配，避免首次阶段事务引入未预备物理范围。
此优化仍待板测检查，不声称文件系统/断电安全获得额外认证；原模式默认保留。

## SAR有界缓存与输出归档（显式选择）

`--sar-reference-storage hybrid-bounded`仅支持单Job或既有有限双Job计划：

- SHA核验后只把S6参考矩阵复制到只读sealed memfd，32MiB，由Job共享只读引用，实验epoch前完成。
- 每个SAR Job的真实S7输出使用独立32MiB memfd，所有Batch仍用实际字节区间租约；数据来自真实Backend，不是参考输出。
- 原DAG完成和Buffer生命周期不变。节点上下文释放后，CPU3有界归档线程才将该矩阵复制到原`s7_output.bin`。
  归档队列连同在写项最多64MiB（两份矩阵）；溢出/写入/绑核失败明确报错，不阻塞控制线程或静默丢数据。
- 矩阵缓存上界96MiB，另外有1MiB归档scratch及小对象开销；检查至少224MiB MemAvailable，包含128MiB额外余地。
  不扩大Swap、不清缓存。其他矩阵/系数仍为可回收文件引用，可能存在I/O，继续纳入实际API/响应观测。
- 每份输出附`.archive.json`，区分实际输出完整性、归档时间、非节点API、无断电持久性承诺。
  部分失败输出也尽量归档并明确不完整。关闭时排空归档，错误不能被最终成功掩盖。
- 不支持将本模式直接扩展至无限周期Hard Job；不能把96MiB说成整个进程总峰值。

## 阶段协调和记录

两RP仍分别持计算权；只在既有允许边界交接DMA。ImageMake输入本代交付后保留Writer与Buffer，
NMS保留原S2MM/Guard2→3，FFT只切完整帧，不重置未完成帧、不重配模式。
成对事务两侧真实完成且CPU可见后，在完整帧边界允许对端Worker交付已完成结果，再恢复原FFT路由/所有权。
交接等待单独计量并嵌套于源完整API，不从账本里擅自退款。

关键`RP_PHASE_HARDWARE`写入独立操作日志，不再随详细MMIO轻量模式流向/dev/null。
`RP_HANDOFF_SOURCE_ACTIVE`和状态变化驱动的`RP_HANDOFF_WAIT`关联就绪对端、驻留及准入拒绝原因。
不会在每个没有变化的循环输出完整预测；原增量超预算监测和账本扣减保留，未通过删记录掩盖超额需求。

定向场景`three_rm_fft_image_handoff.json`只修改独立测试的释放相位：SAR0、HardEO20s、Soft80/85s，
先实际Bypass初始化再真实加载FFT/ImageMake，均排除实验epoch。原三RM8Job计划完全不改。
`--require-rp-handoff`要求真实交接/Writer完成事件，否则退出非零；它不等同纯算核并行或FFT数值验收。

## 本机验证结果（不是板端验收）

完整主机CTest 51/51通过；lease、参考回放、正式设备Runtime、三RM配置、阶段协议及CLI六组回归连续各执行5次，30次通过。
使用本仓库AArch64工具链及已恢复SDK构建`formal_joint_board_test`和`local_dpr_board_test`，编译链接通过。
全部562项本地vendor清单SHA通过。命令和日志随增量包保留于`validation_reports/`。
历史预汇总包含13份来源、773条节点、106条DPR及747条复用记录；预热/失败/模拟与真实样本分开处理。
r22实机样本尚缺，不能据此宣称长尾已消除、阶段交接已通过或参数已经最终冻结。

## 参数交接口径

`tools/final_calibration_report.py`保留r4及r12～r21有效原始样本与所有长尾，并可追加r22正式回传。
定时器样本独立，不进入真实NPU参数。输出包含统计、分项、三RM映射、预测对照及真实资源边界。
`proposed_scheduling_demand_ns`预版本只是覆盖历史观测的floor，不是安全上界；不重复增加裕量，最终margin留给双方确认。
能耗活动时长不可直接用完整设备API替代；缺少纯计算观测时保留不可用，不按API减I/O虚构。
只有用户完成本轮板测并确认稳定性及资源边界后，才形成最终冻结版本并交主线①重算RTA/初始余量/映射。
