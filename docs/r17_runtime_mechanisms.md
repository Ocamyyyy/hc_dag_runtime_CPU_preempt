# r17：区间租约、分阶段反馈与事件驱动

## 保留的实验基线

沿用r16 fb7a783、四RM功能合同、mapping 2a7ede9ec8ea6e45、4Job/51节点、原周期/Offset/Deadline。
NPU使用显式timer模式；CPU/FPGA/DPR真实。Normal/ReferenceReplay与真实NPU模式均保留。
没有修改主线①冻结映射、RTA、算法搜索、历史数据、硬件协议或79组标定。
本轮板测待用户执行，不宣称新的硬实时证明或真实设备并行通过。

本轮软件验收：主机完整CTest 43/43；区间权限、四RM 51节点定时协议、设备协议、
反馈门禁、NPU定时器、历史汇总6项各连续20次，共120/120。
三份既有板端目标完成AArch64编译链接。期间一次GCC9内部错误按原单线程Release命令
重试后通过，保留诊断日志，没有降低优化级别、跳过测试或删除安全检查。
软件测试不证明r17硬件响应时间改善；更新后的执行参数仍待用户板测与主线①复核。

## 1. Buffer权限

复用BufferStorage/View/Lease，不建第二套数据模型。
租约按[offset,offset+length)登记READ/WRITE：读读共享，不相交读写/写写共享，重叠写冲突。
一个请求先校验全部视图、输入有效性与冲突，再原子登记全部权限；失败不留下部分锁。
全局短元数据事务使用try_lock，控制线程不等待计算线程；不在计算期间持有该锁。
应用不得在持有BufferStorage元数据mutex时等待Runtime或安全点。

文件Storage按实际fstat设备号+inode识别同一底层文件，fd仍由各Storage持有。
别名共用权限和已发布/失败/隔离区间；已核验只读/密封引用不能通过可写别名覆写。
状态以弱索引追踪并清理；输出所有权保留期间权限不释放，最终释放同步兼容leased标志。
成功输出合并有效区间，失败只使实际输出区间无效，隔离保护实际参与区间；设备隔离仍按原Driver执行。
同一Backing上的lifetime_dependencies仍作为真实READ权限保留，不因ReferenceReplay省略。

SAR已有Batch视图的offset/length保持不变，因此S5/S6/S7/S9/S10不同Batch不再仅因共用阶段文件被阻塞。
真实前驱完成条件、W3、同RP、DMA/Router、Rec及Buffer寿命仍独立约束，不由字节不相交推导硬件无冲突。

## 2. 反馈与合法派发

超预算未结算身份改为(节点实例,配置/计算阶段)。CONFIG成功可独立结算其已知需求，
不必等待同一节点计算结束；先前累计路径扣减和未来预留保留，重复阶段事件不重复结算。
计算阶段仍有自己的预算监视和结算，失败不被成功CONFIG掩盖。

原Soft加速器准入、统一路径账本、未来预留和效用公式保持；默认纯调度器接口仍采用原全局门禁。
真实Runtime显式请求区分可抢占CPU：只有已注册的private CPU安全点实现，且无致命/Trace/预测故障、
无未结算Hard CPU超限并通过剩余工作包络时，才可在纯加速器超限期间派发。
不允许以此开启新的非抢占FPGA/NPU动作，不强停在途操作，不移除失败门禁。
固定CPU资格在效用候选构建前筛选，不再先选CPU0再因节点固定CPU1而丢弃。

所有候选可记录状态变化的DEVICE_ADMISSION_WAIT：区间冲突、后端Busy、物理域/Rec/RP占用、
CPU优先级/固定映射/安全点资格、安全门禁、路径包络或效用选择。重复原因不逐tick刷屏，Job退役清理。
r16 Soft2的32.994秒发生在E0_PREPARE提交之前，不是NPU定时器等待；r17不预设改善值，
由新Trace区分资格选择和门禁，保持相同输入、释放相位和合同对比。

真实EoSession取得原共享保护后发DEVICE_API_START，仅报告完整API边界，不改MMIO时序。
Runtime从该边界监视设备执行预算，排队/锁等待另记并反映在后续预测及安全包络，
不把提交至获得锁的时间重复计作API执行超限。等待API开始超过预算仍暂停新的加速器准入，
收到可信开始事件后仅清除这一特定原因，不能清除其他故障。

CPU记录cpu_max_checkpoint_service_gap及cpu_max_checkpoint_wall_gap。
后者排除协作式暂停区间，但包含I/O和OS停顿；OpenCV/文件调用内部仍不可切分。
这些是本次最长观测安全点间隔，不是最大非抢占区间的理论保证，需交给主线①复核。

## 3. 事件与时间边界

逻辑tick仍1ms，但完整调度不按每毫秒轮询。
Job释放、完成、配置完成、抢占/恢复、资源释放和首次预算跨越驱动调度。
CPU服务事件持续更新服务量和增量扣减，但同一服务更新不强制完整重规划。
无事件时条件变量等待最近的预测起止、准入窗口端点、候选动作时长交点、未来释放及预算到期。
同一批到达事件仍按既有完成→释放→Hard→Soft顺序处理；量化完成仍向上对齐tick。
已经超限且上界未知的在途设备保留10ms监视边界，不是将全局1ms循环改成10ms轮询。
新动作前仍执行最新安全检查；不假设设备会在下一监视点完成。

SCHEDULER_METRICS记录唤醒、决策、实际预测重建、准入和效用调用次数，
控制线程CPU服务量与墙钟累计/均值/最大值分开。
P95使用固定1024桶、每桶25us的上界估计；溢出桶采用实际最大值，不冒充精确百分位。
CPU2上的调度与设备线程仍共享核心；回调至handler延迟保留在节点Trace。
export/control.csv与export/summary.json保留新统计；无无限历史数组。

## 4. 历史参数预汇总

工具：tools/final_calibration_report.py；结果共享目录calibration_final/。
读取r4 canonical原始样本、r12/r13/r14/r15/r16原始归档，逐个SHA核验；r17标PENDING_BOARD_RUN。
预热、失败、不可用分项不进入有效统计；保留原行。r14已完成操作可纳入观测，但不证明完整实验。
r12旧CONFIG_REUSE重试记录保留并排除重复统计，不冒充真实DPR。
NPU timer使用TIMER独立类别，不更新真实NPU参数；两个Soft流保留独立Job和原始值。
原始native持久化分项按实际API时间包络关联，嵌套分项不能相加；未知活动时间为不可用，不用API冒充纯IP能耗。

proposed_scheduling_demand_ns仅作为预版本观测覆盖下限：max(原预留,合并最大观测向上取整到1ms)。
没有重新套25%或2/3倍；最终建议预留为null，等待r17和双方确认。
这些值不是新的安全上界/WCET，不替换当前冻结部署预算；未授权周期实验或正式重新搜索。
工具可在r17回传后重跑，在保留来源与样本身份的前提下增量冻结。

## 5. 编译与部署

继续复用build/host/soft_overrun_gcc10与build/aarch64/soft_overrun_m1；源码不跨仓库依赖。

```bash
cmake --build build/host/soft_overrun_gcc10 -j1
ctest --test-dir build/host/soft_overrun_gcc10 --output-on-failure
cmake --build build/aarch64/soft_overrun_m1 --target formal_joint_board_test fft_npu_overlap_board_test runtime_calibration_board_test -j1
```

增量包：formal_joint_try9-runtime-r17.tar.gz，覆盖已安装r16。所有原资产与历史runs保留。
**实际设备运行前完全断电再上电冷启动；不删除lease，不自动重试。** 用户先准备固件和flags=1。

```bash
cd /home/fmsh/experiment
mkdir -p runs
sha256sum -c formal_joint_try9-runtime-r17.tar.gz.sha256 &&
tar -xzf formal_joint_try9-runtime-r17.tar.gz --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r17-install-check.log 2>&1
RUN=runs/r17-timer-$(date +%Y%m%d-%H%M%S)
ARGS=(--root "$PWD" --single-job --sar-mode ReferenceReplay --eo-mode ReferenceReplay
      --npu-mode timer --timing-mode ACTUAL_FEEDBACK --rm-reuse --device-mode serial
      --hardware-manifest config/hardware/formal_joint_try9.json
      --firmware-mode external --firmware-root /lib/firmware --timeout-ms 300000 --output "$RUN")
./bin/formal_joint_board_test "${ARGS[@]}" --inspect-only --verify-assets > "$RUN.preflight.json" 2> "$RUN.preflight.err"
echo "PREFLIGHT_RC=$?"
cat "$RUN.preflight.err"
```

仅当退出0、ready_for_run=true且无errors，再执行：

```bash
./bin/formal_joint_board_test "${ARGS[@]}" --run > "$RUN.console.log" 2>&1
echo "RUN_RC=$? OUTPUT=$RUN"
cat "$RUN/summary.json"
python3 tools/check_formal_joint_results.py "$RUN" > "$RUN.check.json"
python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/export"
OUT="${RUN}.logs.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" ! -name '*.tar.gz' ! -name '*.sha256' -print0 | tar --null --exclude='*.bin' -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

验收4Job/51节点、2Hard无违例、四RM实际完成、区间权限正确、Trace无丢失、请求状态清零。
47个CPU/FPGA节点是真实计算，4个NPU节点为定时器；不宣称完整SAR/EO数值通过。
轻量回传仅不打包大型.bin，板端原始矩阵输出不删除；Trace、设备日志、统计和诊断保留。
先单Job，不运行周期实验，不重做79组标定。r17结果通过后才讨论最终参数与新映射。
