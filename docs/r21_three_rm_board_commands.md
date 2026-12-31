# r21 三RM、8 Job / 102节点：手动板测命令

最新增量包：`formal_joint_try9-three-rm-r21.tar.gz`及同名`.sha256`。
依赖已安装r20及其SDK、模型、真实/ReferenceReplay数据。包不含BIN/模型、不覆盖runs/lease。
新配置、参数来源、未完成项及资源矩阵见`r21_resource_review.md`。
本轮不自动启动任何板测；不要求重新标定79组或启动无限周期实验。

## 安装

先确认旧实验进程已经退出。用户把压缩包/SHA直接放到固定目录后执行：

```bash
cd /home/fmsh/experiment
mkdir -p runs
sha256sum -c formal_joint_try9-three-rm-r21.tar.gz.sha256 &&
tar -xzf formal_joint_try9-three-rm-r21.tar.gz --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r21-install-check.log 2>&1
echo "INSTALL_RC=$?"
```

## 第一阶段：局部DPR短测，必须完整断电再上电

不是只重启进程，不删除lease。每次冷启动后由用户按原方式准备六份TRY9固件及flags=1；
运行中不挂载、不复制、不写flags。先只读检查，再运行一次：

```bash
cd /home/fmsh/experiment
RUN=runs/r21-local-dpr-$(date +%Y%m%d-%H%M%S)
./bin/local_dpr_board_test --root "$PWD" --firmware-root /lib/firmware --inspect-only > "$RUN.preflight.json" 2>&1
RC=$?; echo "PREFLIGHT_RC=$RC"; cat "$RUN.preflight.json"
```

仅RC=0且`ready_for_run=true`时手动执行：

```bash
./bin/local_dpr_board_test --root "$PWD" --firmware-root /lib/firmware \
  --output "$RUN" --run --acknowledge-local-dpr-experiment > "$RUN.console.log" 2>&1
RC=$?; echo "RUN_RC=$RC OUTPUT=$RUN"
cat "$RUN/result.json"
OUT="${RUN}.logs.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" ! -name '*.tar.gz' ! -name '*.sha256' -print0 | \
  tar --null -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

本短测无真实NPU、无DAG释放，真实串行Soft352基准后保留另一代Writer上下文，RP0 FFT→NMS真实加载。
验收需`passed=true`且两份Soft输出bit-exact。结果保持不等于DPR与算核重叠；须回传审核原生记录。
失败不删除lease、不自动重试；保留现场。第一阶段尚未复核通过前，不继续联合测试。

## 第二阶段：三RM联合运行，再次完整断电再上电

即使短测成功，也不能在同次开机继续新进程；重新冷启动并由用户准备固件/flags。
通用Runtime仍保留尚未验证的并发DPR门禁，不能将下列测试称为局部DPR并发验收。
三RM映射不继承旧RTA和旧初始余量；采用初始零信用及原剩余需求认证，可能保守等待Soft。

```bash
cd /home/fmsh/experiment
RUN=runs/r21-three-rm-$(date +%Y%m%d-%H%M%S)
ARGS=(--root "$PWD" --release-plan config/experiments/three_rm_two_jobs.json
  --functional-profile config/experiments/three_rm_profile.json
  --device-mode rp-phased --npu-mode real
  --sar-mode ReferenceReplay --eo-mode ReferenceReplay --timing-mode ACTUAL_FEEDBACK --rm-reuse
  --hardware-manifest config/hardware/formal_joint_try9.json
  --firmware-mode external --firmware-root /lib/firmware
  --experimental-npu-dpr --acknowledge-unverified-dpr
  --timeout-ms 600000 --output "$RUN")
./bin/formal_joint_board_test "${ARGS[@]}" --inspect-only --verify-assets > "$RUN.preflight.json" 2> "$RUN.preflight.err"
RC=$?; echo "PREFLIGHT_RC=$RC"; cat "$RUN.preflight.err"
python3 -c 'import json,sys; p=json.load(open(sys.argv[1])); assert p["ready_for_run"] and p["real_function_bindings_complete"] and p["calibration_budget_match"]; assert p["deployment"]["mapping_id"]=="r21-three-rm-cpu-m2-soft-rp1-v1" and not p["old_rta_and_initial_slack_inherited"]; assert p["scheduled_computation_nodes"]==102 and all(t["release_count"]==2 for t in p["tasks"]); assert p["npu_mode"]=="real" and p["soft352_writer_phases_enabled"]; print("PREFLIGHT_OK")' "$RUN.preflight.json"
```

只有RC=0且PREFLIGHT_OK后运行一次：

```bash
./bin/formal_joint_board_test "${ARGS[@]}" --run > "$RUN.console.log" 2>&1
RC=$?; echo "RUN_RC=$RC OUTPUT=$RUN"
cat "$RUN/summary.json"
python3 tools/check_formal_joint_results.py "$RUN" > "$RUN.check.json"
echo "CHECK_RC=$?"; cat "$RUN.check.json"
python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/export" --device-log "$RUN/device/formal_device.jsonl"
OUT="${RUN}.logs.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" ! -name '*.tar.gz' ! -name '*.sha256' -print0 | \
  tar --null --exclude='*.bin' -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

回传OUT和.sha256，包括失败、超限、等待及未触发分支，不换预算/映射掩盖失败。
预期8次释放/8 Job/102唯一节点完成，M2仅CPU、RP0 FFT/NMS、RP1 Hard/Soft ImageMake，真实NPU Hard2/Soft4。
Hard截止期与超预算分别核查；Soft等待可能存在，记录实际原因。阶段交接/跨Job复用是否出现以实际Trace为准，
不强迫产生指定次数。ReferenceReplay不代表SAR或EO端到端数值验收，有限8Job不证明周期可调度性。

## Ubuntu重建与打包

```bash
cd /home/fmsh/hc_dag_runtime_CPU_preempt
cmake --build build/host/soft_overrun_gcc10 -j1
ctest --test-dir build/host/soft_overrun_gcc10 --output-on-failure -j1
cmake --build build/aarch64/soft_overrun_m1 --target formal_joint_board_test local_dpr_board_test -j1
python3 tools/prepare_formal_joint_package.py --build build/aarch64/soft_overrun_m1 \
  --hardware-manifest config/hardware/formal_joint_try9.json --firmware-mode external \
  --three-rm-overlay --validation-log build/r21_ctest_final.log --output build/r21_overlay
tar -C build -czf build/formal_joint_try9-three-rm-r21.tar.gz r21_overlay
```

输出目录必须是尚不存在的新build目录；共享目录只放压缩包和SHA，不展开新版安装树。
