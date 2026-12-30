# r14：FFT帧边界双向交接与长尾诊断

## 范围

沿用现有FormalScheduler、RuntimeManager、Dispatcher、Registry、双模型Session及四条设备Worker。
不修改冻结合同、映射、预算、RTA或79组原始数据。不启动板测或周期实验。
默认`serial`后备保留；实验性`fft-npu-window`仍需显式授权，不代表硬件安全认证。

原四RM合同、51节点和首次释放时间完全保留。新增独立功能场景
`config/experiments/fft_npu_bidirectional.json`只在内存中改变释放相位：
Hard SAR=0ms、Hard EO=0ms、Soft1=42000ms、Soft2=44000ms。
该相位参考r13约40秒后出现的S7长FFT Batch，不保证每次自然出现重叠。
它继承原节点、映射、数据、预算及优先级，但不继承任何改变相位后的RTA证明。
预检查明确记录父manifest及相位场景内容；不覆盖原合同或历史结果。

## 双向交接及保护

新增`include/device/device_handoff.h`是现有Session锁的线程交接协议，不创建线程池或Backend。
NPU Worker在等待Session前登记准备需求。FFT仅在真实帧完成、输出同步及原事务排空后
让出Session；先预读下一帧输入，避免在短NPU窗口内才做文件读取。
NPU完成输入准备并真实写入RUN后，原SDK hook发布计算窗口；FFT重新取得原DMA/缓存租约。
NPU访问共享寄存器、CDMA或回收输出前关闭窗口，等待当前帧结束，之后FFT继续原请求。
保持已接受请求身份、输出Buffer和RP所有权，整个Batch仍只完成回调一次。

交接后检查RP0配置代数、FFT点数和协议control身份；完全相同才保留已设置的路由阶段。
NPU仅使用其寄存器/CDMA上下文，不修改FFT模式。身份改变时仍走原完整路由准备。
每帧原有数据传输、缓存同步、错误检查及DMA完成判据不变，不提前释放在途DMA。

| 操作对 | r13 | r14实验模式 |
|---|---|---|
| NPU已执行时提交合格FFT | 允许 | 保留 |
| 长FFT已接受时提交NPU | 拒绝 | 在真实帧边界交接准备，RUN后允许FFT恢复 |
| NPU上传/输出与FFT共享arena | 互斥 | 仍互斥 |
| RP0/RP1共享DMA/Router | 互斥 | 仍互斥 |
| CONFIG与设备在途事务 | 排空/Rec保护 | 不解除该保护 |
| Hard/Soft NPU | 单一独占Session执行 | 不改变 |

## 长尾计时

`device/formal_device.jsonl`在light模式下也持久保留：

- `NPU_RUN_STORE`：真实PS RUN写入及barrier前后时间，不冒充设备接受或纯计算busy。
- `NPU_LAYER_PROGRESS`：当前推理实例的实际层计数读取时间及值。
- 原`FORMAL_FFT_DMA_COMPLETE`、`NPU_COUNTER_DURING_FFT_DMA`及帧边界事件。
- `DEVICE_OPERATION_TIMING`：`W3_TRACE_FLUSH`、`W3_LEASE_STORE`、嵌套的`W3_LEASE_FSYNC`。
- CONFIG子进程：`CONFIG_POSIX_SPAWN`、`CONFIG_SYSFS_OPEN/WRITE/CLOSE`及父进程等待包络。

子进程通过短管道回传CLOCK_MONOTONIC时间；原sysfs写入内容、flags策略及隔离顺序不变。
失败或未取得子进程计时时保持失败/不可用，不由父API余量反推真实配置传输时间。
`CONFIG_SYSFS_WRITE`仍是内核firmware store调用，不等于纯配置口传输活动时间。

lease仍执行原`fflush + fsync + fclose + rename`及错误检查，不删除、不复用受保护现场。
只去除诊断CONFIG日志的逐条fsync，保留其fflush、最终flush/ferror检查。
该日志不是设备租约或恢复权威；异常断电可能丢失末尾诊断，不能据缺失日志宣称成功。
日志JSON多字段写入加FILE锁，防止两个Worker把一条记录拼接损坏。

Runtime节点Trace新增`callback_emit_monotonic_us`、`completion_handler_monotonic_us`、
`callback_to_handler_us`；未提供回调时间的旧Backend明确记为不可用。
API分项新增`output_buffer_write`和`dag_shared_flush`。嵌套计时不得重复相加。
这些计时用于定位r13 Soft NPU收尾6479.7ms和M2加载调用3462.961ms，尚无新板测根因证明。

## 调度唤醒

实际完成/释放事件仍立即唤醒控制线程。无READY节点、无活动CPU计算时，依据设备预算、
预测区间边界和量化完成事件确定下一次检查，最多10ms；有就绪节点或CPU活动保持原频率。
设备达到/超过预算后恢复逐tick检查，不省略实时增量超预算扣减。保守兼容模式不改变。
这是一项保守、有限的空闲轮询优化，不是对正式调度算法或准入账本的替换。

## 软件验证与边界

- 主机GCC10完整CTest：38/38通过，9.26秒。
- 六项交接、真实合同协议、反馈及loader回归各连续10次：60/60通过，28.15秒。
- AArch64 GCC9全部目标编译链接通过；首次尝试在标准头`type_traits:655`出现随机ICE，
  保留失败日志，后续相同单线程命令成功，未删除安全检查或降低优化规避。
- 修改的六个本地vendor文件SHA与本地清单一致；原SOURCE_SHA256SUMS不变。
- 主机协议不能证明设备并行或新安全证书。未执行任何真实板测。

帧交接等待另记`nested_frame_handoff_wait`，仍位于原完整API包络内，不能重复相加。
它可能改变观测到的节点阻塞和API时长；本轮不据此私自降低/提高冻结预算。
需向主线①复核交接等待的阻塞归属及资源冲突模型，并仅对受影响FFT/NPU组合定向复测。
NPU层进展落在DMA包络内仍不等于纯FFT IP busy重叠；缺乏进展时结论必须为证据不足。

## r12/r13交接数据

`tools/audit_board_budgets.py`可接受多个原始结果压缩包，流式核验SHA并导出：
`r12_r13_operations.csv`、`comparison.json`及各源的原始操作对照。
本次共110条完成操作（每轮51计算+4任务DPR），通过原参数的节点别名及显式配置映射对照。
未执行的合法组合标为未观测，不以零填充，也不伪称重新完成79组标定。
CPU/FPGA原标定最大值2倍、NPU3倍仅作为主线①提案列，不应用到运行时，不再叠加25%。
初始化Bypass不属于Job操作；模型选择时间保留，未重新测四组独立模型切换。
异常长尾单独标记，内部缺失分项不可由残差猜成硬件计算。

## 覆盖安装

增量包`formal_joint_try9-bidirectional-r14.tar.gz`覆盖已安装r13。
共享根目录只放该压缩包及SHA文件；板端包也放在固定目录后执行：

```bash
cd /home/fmsh/experiment
mkdir -p runs
PKG=formal_joint_try9-bidirectional-r14.tar.gz
sha256sum -c "$PKG.sha256" &&
tar -xzf "$PKG" --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r14-install-check.log 2>&1
echo "INSTALL_RC=$?"
```

要求安装返回0。**每一次真实硬件运行前均须完整断电冷启动**，不能在已有lease的同一启动中重跑。
安全退出旧进程后`sync; poweroff`，由用户断电再上电；不要删除lease。
用户按既有流程提前准备TRY9六份固件及flags=1，本包不挂载、不复制固件、不写flags。

## 只读预检查及一次定向联合运行

以下Bash命令只允许在本次冷启动未执行其他硬件测试时使用：

```bash
cd /home/fmsh/experiment
RUN=runs/r14-directed-$(date +%Y%m%d-%H%M%S)
BIN="$PWD/bin/formal_joint_board_test"
set -- --root "$PWD" --single-job \
  --phase-scenario config/experiments/fft_npu_bidirectional.json \
  --device-mode fft-npu-window --acknowledge-unverified-compute-window \
  --sar-mode ReferenceReplay --sar-reference-storage file \
  --timing-mode ACTUAL_FEEDBACK --rm-reuse \
  --hardware-manifest config/hardware/formal_joint_try9.json \
  --firmware-mode external --firmware-root /lib/firmware \
  --experimental-npu-dpr --acknowledge-unverified-dpr \
  --timeout-ms 300000 --output "$RUN"
if "$BIN" "$@" --inspect-only --verify-assets > "$RUN.preflight.json" 2> "$RUN.preflight.err"; then
  "$BIN" "$@" --run 2>&1 | tee -i "$RUN.console.log"
  RC=${PIPESTATUS[0]}
  echo "$RC" > "$RUN.exit-code"
  echo "RUN_RC=$RC OUTPUT=$RUN"
else
  echo PREFLIGHT_FAILED
  cat "$RUN.preflight.json" "$RUN.preflight.err"
fi
```

标准四RM单Job复测时另一次冷启动，去掉`--phase-scenario`一行，其余保持原冻结相位。
串行对照另一次冷启动，把设备模式替换为`--device-mode serial`并去掉窗口确认参数。
不自动重试，不进入周期模式；该功能场景及当前部署均不提供新周期RTA保证。

## 导出与回传

```bash
python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/csv" \
  --device-log "$RUN/device/formal_device.jsonl"
python3 tools/memory_diagnostics.py --output "$RUN.after-memory.jsonl"
OUT="${RUN}.logs.tar.gz"
find "$RUN" -type f ! -name '*.bin' ! -name '*.jpg' ! -name '*.png' -print0 > "$RUN.return-files"
find runs -maxdepth 1 -type f -name "$(basename "$RUN").*" \
  ! -name '*.tar.gz' ! -name '*.sha256' -print0 >> "$RUN.return-files"
tar --null -czf "$OUT" --files-from="$RUN.return-files"
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

保留板端全部实际输出，先回传日志包及SHA，不需要重复上传完整SAR矩阵。
验收必须检查真实帧DMA完成、当前RUN对应层进展及NPU输出；两个API区间相交不构成硬件并行证据。
FFT继续不做数值验收；ReferenceReplay不证明SAR端到端数值正确。
