# r24 QHA93608：300001ms正式候选窗口操作

完整包`formal_joint_try9-qha93608-r24.tar.gz`及`.sha256`直接放共享根目录。不是硬件认证包：DEPLOYMENT_APPROVED=false。
首次候选运行需用户确认模型资源差异，保留所有设备保护；不再安排单Job测试。

## 1 安装

旧实验进程已退出，包/SHA放在/home/fmsh/experiment后执行，不添加挂载、不覆盖runs或lease：

```bash
cd /home/fmsh/experiment
mkdir -p runs
sha256sum -c formal_joint_try9-qha93608-r24.tar.gz.sha256 &&
tar -xzf formal_joint_try9-qha93608-r24.tar.gz --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r24-install-check.log 2>&1
echo "INSTALL_RC=$?"
```

## 2 完整断电再上电，预检查

用户按原流程准备/lib/firmware六份匹配TRY9 BIN及flags=1；运行时不复制、不挂载、不写flags。
本程序在epoch前初始化双模型、共享设备、两个RP真实Bypass、缓存和Trace。

```bash
cd /home/fmsh/experiment
RUN=runs/r24-qha93608-$(date +%Y%m%d-%H%M%S)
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
assert p["calibration_budget_match"] and p["real_function_bindings_complete"]
assert p["deployment"]["mapping_id"]=="4c31c2b7d7e6b532"
assert p["deployment"]["manifest_sha256"]=="ef219a2be95a982cfd1f152f90f0925f83f82cc3888b5b26834e920792821b08"
assert [t["release_count"] for t in p["tasks"]]==[5,4,20,5]
assert p["scheduled_computation_nodes"]==314
assert p["timing_mode"]=="ACTUAL_FEEDBACK" and p["npu_mode"]=="real"
assert p["resource_model_gap_acknowledged"] and not p["DEPLOYMENT_APPROVED"]
print("PREFLIGHT_OK")
' "$RUN.preflight.json" && touch "$RUN.preflight.ok"
fi
```

## 3 用户确认后，手动启动一次

保留同一终端RUN/ARGS；预检查成功不等于硬实时部署认证。窗口约5分钟，后续允许排空，最多按总超时收敛。

```bash
if test -f "$RUN.preflight.ok"; then
  ./bin/formal_joint_board_test "${ARGS[@]}" --run > "$RUN.console.log" 2>&1
  RC=$?; printf '%s\n' "$RC" > "$RUN.exit_code"
  echo "RUN_RC=$RC OUTPUT=$RUN"
  test ! -f "$RUN/summary.json" || cat "$RUN/summary.json"
  test ! -f "$RUN/window_summary.json" || cat "$RUN/window_summary.json"
  test ! -f "$RUN/drain_summary.json" || cat "$RUN/drain_summary.json"
fi
```

任何失败、miss或超时保留现场，不删除lease、不自动重试、不改预算掩盖结果。

## 4 检查、仿真对齐与回传

程序退出后执行，失败也打包；不将排空完成的Soft计入窗口内吞吐量：

```bash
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
sync
echo "RESULT=$OUT"
echo "SHA=$OUT.sha256"
ls -lh "$OUT" "$OUT.sha256"
```

回传两个文件至共享根目录experiment4.5.3。原始bin留在板端，需要数值分析再单独取。
只有用户确认300001ms候选结果后，才另行准备更长窗口；不自动运行900秒。
