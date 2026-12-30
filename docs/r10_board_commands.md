# r10手动部署及分阶段板测

包名：`formal_joint_try9-memory-diag-r10.tar.gz`，共享目录根下提供同名`.sha256`。
这是r7完整资产包+r8+r9安装的增量更新，不包含或覆盖模型、数据、BIN、runs、lease。
**所有真实硬件`--run`之前都需要用户完成完整冷启动及静态设计恢复。**
不要仅假定Linux软重启清空了PL/NPU。一次initialize、first-submit、probe或full运行后，
不能在同一启动周期接着启动下一个硬件程序。保留现场，不自动重试，不删除lease。
只读内存采集和inspect不消耗硬件lease。

## 覆盖安装

确认旧进程已退出，用户将压缩包/SHA复制到`/home/fmsh/experiment`，执行：

```bash
cd /home/fmsh/experiment
mkdir -p runs
PKG=formal_joint_try9-memory-diag-r10.tar.gz
sha256sum -c "$PKG.sha256" &&
tar -xzf "$PKG" --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r10-install-check.log 2>&1
echo "INSTALL_RC=$?"
```

必须返回0。无需重新挂载SD卡或覆盖资产；位流及flags由用户按既有流程在冷启动后提前准备。

## 阶段1a：系统只读内存基线（无需冷启动）

```bash
cd /home/fmsh/experiment
BASE=runs/r10-memory-$(date +%Y%m%d-%H%M%S)
python3 tools/memory_diagnostics.py --output "$BASE.jsonl" --duration 10 --interval 2
python3 tools/memory_diagnostics.py --summarize "$BASE.jsonl"
```

默认pid是诊断脚本自身，这里仅测系统基线；要外部观察仍在运行的实验进程需显式`--pid PID`。
真实实验自身的RSS/PSS由其`RUN.diagnostics.jsonl`记录，不用诊断脚本的RSS冒充它。
当前boot的dmesg不代表前一次死机时的内核记录。

## 阶段1b：真实初始化及Payload峰值

**先完整冷启动，准备六份匹配TRY9 BIN到/lib/firmware并确认flags=1。**
不要先运行其他硬件程序。下面使用默认file参考模式，确认真实数据与模型资产不被修改。

```bash
cd /home/fmsh/experiment
STAGE=initialize
RUN=runs/r10-$STAGE-$(date +%Y%m%d-%H%M%S)
BIN="$PWD/bin/formal_joint_board_test"
set -- --root "$PWD" --single-job \
  --sar-mode ReferenceReplay --sar-reference-storage file \
  --timing-mode ACTUAL_FEEDBACK --rm-reuse \
  --hardware-manifest config/hardware/formal_joint_try9.json \
  --firmware-mode external --firmware-root /lib/firmware \
  --experimental-npu-dpr --acknowledge-unverified-dpr \
  --diagnostic-stage "$STAGE" --timeout-ms 300000 --output "$RUN"

if "$BIN" "$@" --inspect-only --verify-assets \
  > "$RUN.preflight.json" 2> "$RUN.preflight.err"; then
  "$BIN" "$@" --run > "$RUN.console.log" 2>&1
  RC=$?
  echo "$RC" > "$RUN.exit-code"
  echo "RUN_RC=$RC OUTPUT=$RUN"
else
  echo "PREFLIGHT_FAILED"
  cat "$RUN.preflight.err"
fi
```

程序应返回0，summary中`stage_passed=true`、`passed=false`、released_jobs=0，
后者明确不是51节点完成。不要因为诊断阶段`passed=false`擅自重试。

```bash
cat "$RUN/summary.json"
python3 tools/memory_diagnostics.py --summarize "$RUN.diagnostics.jsonl"
tail -n 60 "$RUN.console.log"
```

请先回传阶段1结果；没有确认前不进入下一阶段。

## 阶段2：首次释放与首个真实提交

**需要再次完整冷启动并恢复固件/flags准备。** 阶段1通过审核后，重新执行上面完整块，
只将`STAGE=initialize`改为`STAGE=first-submit`，不要复用旧RUN。
本阶段保留四Task首次释放时刻、周期和未来预算，首个ACCEPTED提交被观测后停止新释放并排空。
不是精确只运行一个计算节点，可能有已接受的并行在途操作。
成功判据是`stage_passed=true`和`first_submission_seen=true`，不是四Job全部完成。
若再停滞，保留诊断文件和console，不能删除lease/自动重试。

## 阶段3：独立FFT+NPU探针

**阶段2通过后，再次完整冷启动；不要先运行联合程序。**
实际FFT输出保存但不做数值验收；NPU三头对照、真实层进展、DMA完成及错误检查均保留。

```bash
cd /home/fmsh/experiment
RUN=runs/r10-fft-npu-$(date +%Y%m%d-%H%M%S)
./bin/fft_npu_overlap_board_test --root "$PWD" \
  --inspect-only --mode overlap --firmware-root /lib/firmware \
  > "$RUN.preflight.json" 2> "$RUN.preflight.err"
echo "PREFLIGHT_RC=$?"
cat "$RUN.preflight.json"
```

仅在预检查返回0且ready_for_run=true时执行：

```bash
./bin/fft_npu_overlap_board_test --root "$PWD" --run --mode overlap \
  --acknowledge-device-ready --acknowledge-unverified-npu-fpga \
  --firmware-root /lib/firmware --output "$RUN" > "$RUN.console.log" 2>&1
RC=$?
echo "$RC" > "$RUN.exit-code"
cat "$RUN/result.json"
```

窗口不足的INCONCLUSIVE不是并行PASS；不放宽证据检查，不自动重试。
这是受控独立探针，不是通用Runtime的资源级并行已通过。

## 阶段4：四任务51节点

**以上阶段通过后，重新完整冷启动。** 重新执行阶段1b命令块，仅改`STAGE=full`，
仍使用同一冻结合同、ReferenceReplay和ACTUAL_FEEDBACK，不启用周期实验。
验收需4Job/51节点完成、Hard无miss、四RM真实执行、Trace无丢失、请求和资源正常结算。
本轮没有证据支持直接跳到资源级并行联合运行；阶段5尚未开放为已验证能力。

## 每阶段结束后的现场回传（成功失败均保留）

```bash
cd /home/fmsh/experiment
python3 tools/memory_diagnostics.py --output "$RUN.after-memory.jsonl"
OUT="${RUN}.results.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" \
  ! -name '*.tar.gz' ! -name '*.sha256' -print0 |
tar --null -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

将包和SHA回传共享目录的board/。这会包含独立diagnostics、preflight、console及异步Trace sidecar。
不更改历史输出或lease。若死机后必须人工恢复，保留RUN身份，恢复后只导出现场，不先启动设备程序。
最后一次内存记录/心跳可能因断电丢失；缺失不能解释为阶段成功。
