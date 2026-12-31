# r20：独立有限多Job及通用RP阶段交接

## 实验身份与边界

沿用四RM冻结合同 `2a7ede9ec8ea6e45`、manifest
`bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480`。
原合同和原单Job限制没有修改。`config/experiments/four_rm_two_jobs.json`
是主线②独立的有限功能验证计划，不是主线①签发的新周期RTA证明。
只改变实际释放次数；DAG、映射、预算、任务优先级及原有路径初始值不变。

| 任务 | 节点/Job | 两次释放/ms | 两次绝对截止时刻/ms |
|---|---:|---|---|
| Hard EO | 8 | 0, 60001 | 60000, 120001 |
| Hard SAR | 31 | 0, 180001 | 180000, 360001 |
| Soft EO 1 | 6 | 7300, 67300 | Best effort |
| Soft EO 2 | 6 | 14800, 74800 | Best effort |

总计8个Job、102节点。调度器的有限未来释放范围为每任务两次，不为不存在的第三个Job无限预留。
预留/继承/扣减算法不变，不重复增加经验裕量。最短超时420001ms，默认600000ms；
实际全部完成并结算后即结束，不需要等待超时。Hard违例仍导致非零退出，但另外记录
`functional_execution_completed`，区分完整执行与截止期满足，不能掩盖违例。

## 资源级接入

`ExecutionRegistry`实现元数据新增RP交接角色，`FpgaBackend`经Dispatcher暴露角色。
RuntimeManager只在角色兼容、不同RP、目标驻留身份可信、已通过原有调度/Soft准入，且
候选优先级不低于当前搬运源时允许第二个请求在途。实际RP状态、Buffer区间租约和输出有效性
仍由原Backend维护；进度事件不完成节点、不释放RP，也不提前激活后继。

- **NMS + Hard ImageMake**：复用r19原Guard2/3及保留S2MM的五Buffer事务。原生NMS编码/
  排序/掩码解包不变；通过线程局部执行钩子将已接纳的RP1请求绑定到本代NMS事务。
  两侧输入先准备、分区间同步，然后NMS输入、Guard2、RP1输入、接收端交付确认、Guard3、
  原NMS接收及Writer真实完成。两个独立请求各自最终回调一次。公共阶段协调在RP0 Worker
  执行，RP1 Worker负责其请求的结果交付；不增加Session、不创建新设备线程。
  只有所有物理操作及缓存同步完成才写入两侧输出。本轮仍保守保留成对事务至双方完成，
  不宣称Writer尾段可以脱离该事务任意执行。
- **FFT/IFFT + Hard ImageMake**：完整FFT帧完成且通路排空后交接；RP0节点/模式及输出租约
  不释放。RP1合法请求在原Worker执行完成后，RP0只恢复路由及Guard，不重新初始化FFT模式、
  不DPR、不重新执行已完成帧。没有合法对端时继续下一帧，不插入延时。
- **M2、NPU、CONFIG、Soft352阶段交接**：没有注册未经验证的交接角色，继续保留必要互斥。
  两个RP目标配置不匹配时，等待安全排空后真实DPR；不允许并发CONFIG，不占用未授权的Rec。
- 复用确认采用上次成功真实CONFIG的身份、白名单及READY状态；已存在合法对端事务时不提交
  会破坏其接收上下文的全局排空健康检查。底层阶段入口仍核查实际驻留、空闲NPU、DMA及Writer。

真实双Session可以驻留但推理必须空闲。新增运行时入口只放宽r19独立探针的“Session未初始化”
条件；不放宽NPU pending、共享命令、缓存/Buffer及本地排空保护。此项与通用Backend接入均须
本轮冷启动板测验证，不能把r19固定RP、无NPU测试外推成新通用路径的硬件安全认证。

W3控制状态仍在Session短时串行化的阶段协调下访问，不直接删除mutex。FFT在完整帧边界让出
该锁；NMS/Writer共用一个协调事务。当前不声称NPU与FPGA并行，也不声称两个API重叠就是
算核重叠。原`serial`入口及r18行为保留；本计划必须显式使用`rp-phased`。

## 计时、Trace及风险

- `release_plan.json`保存8次计划释放、原周期/Offset/Deadline/优先级及计划SHA。
- `events.jsonl`保留初始/提交预测、实际完成、抢占、信用回收、超预算扣减及Soft准入。
- 新增`DMA_FRAME_BOUNDARY`、`TRANSFER_ACQUIRED/RELEASED`、`NMS_PARKED/RESUMED`、
  `WRITER_COMPLETE`；`phase_scope`明确区分MM2S交接和仍被原节点持有的S2MM/Writer。
- 原生硬件日志保留本代RX状态、地址、长度、Writer计数及真实DMA事务；
  `RP_PHASE_PAIR_BOUND/COMPLETE`关联两个请求与硬件代号。
- 完整API仍记录墙钟占用；FFT内部让出时间另记`frame_handoff_wait`，它嵌套于API，不能相加。
  目前采用完整RP/API占用反馈，成对协调可能增加保守占用和超预算扣减，不擅自降低冻结预算。
  若需把新增等待从需求中剥离或用于正式周期保证，须定向测量并复核计量/阻塞模型。
- `device_workers.json`保存Worker accepted/completed及最终RP状态。
  `summary.json`保存8Job结果、截止期、Soft统计、活跃Job峰值及最终在线状态数量。
- 原有独立内存诊断、异步有界Trace、Job完成回收不变。ReferenceReplay不是端到端数值验收。

如实际调度没有遇到兼容、已驻留且同时就绪的对端，则交接次数可以为零；必须如实报告。
硬件活动/结果保持/请求同时在途分别解释，不以102节点完成替代物理计算并行证明。

## Ubuntu构建与增量包

```bash
cd /home/fmsh/hc_dag_runtime_CPU_preempt
cmake --build build/host/soft_overrun_gcc10 -j1
ctest --test-dir build/host/soft_overrun_gcc10 --output-on-failure
cmake --build build/aarch64/soft_overrun_m1 --target formal_joint_board_test dual_rp_handoff_board_test -j1
python3 tools/prepare_formal_joint_package.py --build build/aarch64/soft_overrun_m1 \
  --output build/r20_overlay/formal_joint_update \
  --hardware-manifest config/hardware/formal_joint_try9.json --firmware-mode external \
  --finite-overlay --validation-log build/r20_ctest_final.log
tar -czf build/formal_joint_try9-two-jobs-r20.tar.gz -C build/r20_overlay formal_joint_update
cd build
sha256sum formal_joint_try9-two-jobs-r20.tar.gz > formal_joint_try9-two-jobs-r20.tar.gz.sha256
```

增量包依赖已安装r18/r19的SDK、模型、参考数据及既有资产；只更新联合入口和轻量配置/工具。
内部SHA仅校验本次覆盖文件，完整数据/位流仍由板端`--verify-assets`核对。包内不包含BIN/模型，
不覆盖runs、lease或历史输出。未进行本轮板测，不能声称新集成路径已经实测通过。

## 板端：必须先完整断电再上电

不是仅重启进程。确认旧进程退出后覆盖安装；不删除lease，不在失败现场盲目重试。
用户按既有方式提前准备`/lib/firmware`六份TRY9位流及flags=1；本节不挂载、不复制固件、不写flags。

```bash
cd /home/fmsh/experiment
mkdir -p runs
sha256sum -c formal_joint_try9-two-jobs-r20.tar.gz.sha256 &&
tar -xzf formal_joint_try9-two-jobs-r20.tar.gz --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r20-install-check.log 2>&1
```

冷启动并准备好固件后，只读预检查：

```bash
cd /home/fmsh/experiment
RUN=runs/r20-two-jobs-$(date +%Y%m%d-%H%M%S)
ARGS=(--root "$PWD" --release-plan config/experiments/four_rm_two_jobs.json
  --sar-mode ReferenceReplay --eo-mode ReferenceReplay --npu-mode real
  --timing-mode ACTUAL_FEEDBACK --rm-reuse --device-mode rp-phased
  --hardware-manifest config/hardware/formal_joint_try9.json
  --firmware-mode external --firmware-root /lib/firmware
  --experimental-npu-dpr --acknowledge-unverified-dpr
  --timeout-ms 600000 --output "$RUN")
./bin/formal_joint_board_test "${ARGS[@]}" --inspect-only --verify-assets > "$RUN.preflight.json" 2> "$RUN.preflight.err"
RC=$?; echo "PREFLIGHT_RC=$RC"
cat "$RUN.preflight.err"
python3 -c 'import json,sys; p=json.load(open(sys.argv[1])); assert p["ready_for_run"] and p["real_function_bindings_complete"] and p["calibration_budget_match"]; assert p["finite_functional_validation"] and p["rp_phase_handoff_integrated"] and p["scheduled_computation_nodes"]==102; assert p["npu_mode"]=="real" and all(t["release_count"]==2 for t in p["tasks"]); print("PREFLIGHT_OK")' "$RUN.preflight.json"
```

只有RC=0且PREFLIGHT_OK后，手动启动一次：

```bash
./bin/formal_joint_board_test "${ARGS[@]}" --run > "$RUN.console.log" 2>&1
RC=$?; echo "RUN_RC=$RC OUTPUT=$RUN"
cat "$RUN/summary.json"
python3 tools/check_formal_joint_results.py "$RUN" > "$RUN.check.json"
echo "CHECK_RC=$?"
cat "$RUN.check.json"
python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/export" \
  --device-log "$RUN/device/formal_device.jsonl"
OUT="${RUN}.logs.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" ! -name '*.tar.gz' ! -name '*.sha256' -print0 | \
  tar --null --exclude='*.bin' -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

把OUT与.sha256回传共享根目录。失败也完整回传，不更换映射/预算，不自动重试。
不启动无限周期或900秒实验。历史r18/r19结果保持原样。
