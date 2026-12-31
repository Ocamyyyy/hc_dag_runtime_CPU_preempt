# r25：300001ms四任务周期候选命令

依赖已安装r24完整数据/模型/SDK及冻结合同。本包仅更新程序、工具、说明与日志；不含大型资产或部分位流。
先确保旧实验进程退出，不删除lease或历史输出。软件修复不等于硬实时部署认证，DEPLOYMENT_APPROVED=false保持。

## 安装

将两个文件放入/home/fmsh/experiment后执行：

```bash
cd /home/fmsh/experiment
mkdir -p runs
sha256sum -c formal_joint_try9-qha93608-r25.tar.gz.sha256 &&
tar -xzf formal_joint_try9-qha93608-r25.tar.gz --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r25-install-check.log 2>&1
echo "INSTALL_RC=$?"
```

## 必须完整断电再上电

不要仅退出程序后再次运行。用户按既定方式准备/lib/firmware及flags=1；此处不添加挂载、复制或写flags操作。

## 只读预检查

以下及后续命令在同一Bash终端执行。

```bash
cd /home/fmsh/experiment
RUN=runs/r25-qha93608-$(date +%Y%m%d-%H%M%S)
echo "$RUN" > runs/r25-current-run.txt
ARGS=(--root "$PWD" --configuration config/runtime/final_periodic.json
  --duration-ms 300001 --timeout-ms 600000
  --device-mode rp-phased --npu-mode real
  --sar-mode ReferenceReplay --eo-mode ReferenceReplay
  --sar-reference-storage hybrid-bounded --sar-output-slots 4
  --lease-mode ownership-checkpoint --timing-mode ACTUAL_FEEDBACK --rm-reuse
  --hardware-manifest config/hardware/formal_joint_try9.json
  --firmware-mode external --firmware-root /lib/firmware
  --experimental-npu-dpr --acknowledge-unverified-dpr
  --acknowledge-resource-model-gap --output "$RUN")
./bin/formal_joint_board_test "${ARGS[@]}" --inspect-only --verify-assets \
  > "$RUN.preflight.json" 2> "$RUN.preflight.err"
RC=$?; echo "PREFLIGHT_RC=$RC"; cat "$RUN.preflight.err"
if test "$RC" -eq 0; then
  python3 -c '
import json,sys
p=json.load(open(sys.argv[1]))
assert p["ready_for_run"],p.get("preflight_errors")
assert p["application_mapping_executable"],p["application_mapping_errors"]
assert p["application_mapping_errors"]==[]
assert p["calibration_budget_match"] and p["real_function_bindings_complete"]
assert p["deployment"]["mapping_id"]=="4c31c2b7d7e6b532"
assert p["deployment"]["manifest_sha256"]=="ef219a2be95a982cfd1f152f90f0925f83f82cc3888b5b26834e920792821b08"
assert [t["release_count"] for t in p["tasks"]]==[5,4,20,5]
assert p["scheduled_computation_nodes"]==314
assert p["timing_mode"]=="ACTUAL_FEEDBACK" and p["npu_mode"]=="real"
assert not p["DEPLOYMENT_APPROVED"]
print("PREFLIGHT_OK")
' "$RUN.preflight.json" && touch "$RUN.preflight.ok"
fi
```

## 用户手动启动300001ms窗口及排空

仅PREFLIGHT_OK后执行，不自动重试。窗口约5分钟，600秒为含排空的总超时，不是修改任务截止期。

```bash
if test -f "$RUN.preflight.ok"; then
  ./bin/formal_joint_board_test "${ARGS[@]}" --run > "$RUN.console.log" 2>&1
  RC=$?; printf '%s\n' "$RC" > "$RUN.exit_code"
  echo "RUN_RC=$RC OUTPUT=$RUN"
  for FILE in summary.json window_summary.json drain_summary.json; do
    if test -f "$RUN/$FILE"; then echo "===== $FILE ====="; cat "$RUN/$FILE"; fi
  done
else
  echo "PREFLIGHT_NOT_PASSED"
fi
```

## 检查、对齐和回传

程序退出后执行，失败也保留并打包；不要删除lease重试。

```bash
cd /home/fmsh/experiment
RUN=$(cat runs/r25-current-run.txt)
python3 tools/check_formal_joint_results.py "$RUN" > "$RUN.check.json" 2> "$RUN.check.err"
echo "CHECK_RC=$?"; cat "$RUN.check.err"; cat "$RUN.check.json"
python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/export" \
  --device-log "$RUN/device/formal_device.jsonl" > "$RUN.export.log" 2>&1
echo "EXPORT_RC=$?"; cat "$RUN.export.log"
python3 tools/compare_frozen_experiment.py \
  --contract references/chapter4/r22_qha93608_board_candidate_20261231 \
  --run "$RUN" --output "$RUN/comparison" > "$RUN.compare.log" 2>&1
echo "COMPARE_RC=$?"; cat "$RUN.compare.log"
OUT="${RUN}.logs.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" ! -name '*.tar.gz' ! -name '*.sha256' -print0 |
tar --null --exclude='*.bin' -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
sha256sum -c "$OUT.sha256"
sync
echo "RESULT=$OUT"
echo "SHA=$OUT.sha256"
ls -lh "$OUT" "$OUT.sha256"
```

将两个文件回传experiment4.5.3共享根目录；原始bin保留板端，按需单独取。不自动延长900秒。
