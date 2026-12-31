# r22：冻结前定向交接与三RM有限联合验证

包：`formal_joint_try9-three-rm-r22.tar.gz`及同名`.sha256`，直接放共享根目录。
依赖已安装r21的SDK/模型/参考资产，固定覆盖`/home/fmsh/experiment`；不含位流，不覆盖runs或lease。
实现/限制见`r22_runtime_implementation.md`。本包是待板测候选，不是最终参数冻结或并行安全认证。

## 安装

旧实验进程已退出后，把两份文件放到固定根目录再执行：

```bash
cd /home/fmsh/experiment
mkdir -p runs
sha256sum -c formal_joint_try9-three-rm-r22.tar.gz.sha256 &&
tar -xzf formal_joint_try9-three-rm-r22.tar.gz --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r22-install-check.log 2>&1
echo "INSTALL_RC=$?"
```

## A：定向通用Runtime交接（先完整断电再上电）

不是重启进程；由用户按既有方式准备固件和flags=1，不在运行中重复挂载/复制/写flags。
本场景实际初始化Bypass后，再于epoch前真实加载FFT/ImageMake；真实NPU双Session初始化。
SAR0、HardEO20s、Soft80/85s，各1 Job/共51节点。只修改独立测试相位，不改变原8Job计划或预算。

```bash
cd /home/fmsh/experiment
RUN=runs/r22-directed-$(date +%Y%m%d-%H%M%S)
ARGS=(--root "$PWD" --single-job
  --functional-profile config/experiments/three_rm_profile.json
  --phase-scenario config/experiments/three_rm_fft_image_handoff.json
  --require-rp-handoff --device-mode rp-phased --npu-mode real
  --sar-mode ReferenceReplay --eo-mode ReferenceReplay
  --sar-reference-storage hybrid-bounded --lease-mode ownership-checkpoint
  --timing-mode ACTUAL_FEEDBACK --rm-reuse
  --hardware-manifest config/hardware/formal_joint_try9.json
  --firmware-mode external --firmware-root /lib/firmware
  --experimental-npu-dpr --acknowledge-unverified-dpr
  --timeout-ms 300000 --output "$RUN")
./bin/formal_joint_board_test "${ARGS[@]}" --inspect-only --verify-assets \
  > "$RUN.preflight.json" 2> "$RUN.preflight.err"
RC=$?; echo "PREFLIGHT_RC=$RC"; cat "$RUN.preflight.err"
if test "$RC" -eq 0; then
  python3 -c 'import json,sys; p=json.load(open(sys.argv[1])); assert p["ready_for_run"] and p["calibration_budget_match"] and p["real_function_bindings_complete"]; assert p["scheduled_computation_nodes"]==51 and p["require_rp_handoff"] and p["lease_mode"]=="ownership-checkpoint"; assert p["sar_reference_storage"]=="hybrid-bounded" and p["npu_mode"]=="real"; print("PREFLIGHT_OK")' "$RUN.preflight.json" && touch "$RUN.preflight.ok"
fi
```

仅预检查通过后手动启动一次，不自动重试：

```bash
if test -f "$RUN.preflight.ok"; then
  ./bin/formal_joint_board_test "${ARGS[@]}" --run > "$RUN.console.log" 2>&1
  RC=$?; echo "RUN_RC=$RC OUTPUT=$RUN"
  cat "$RUN/summary.json"
  cat "$RUN/phase_acceptance.json"
  cat "$RUN/sar_io_status.json"
fi
```

除4Job/51节点完成、Hard截止期及无Trace丢失外，要求`phase_handoff_covered=true`且transfer/Writer事件非零。
没有触发也返回非零，不能仅看全部节点完成。保存原生`RP_PHASE_HARDWARE`和资源占用，再区分交接、保持和计算重叠。
本次FFT仍按已确认策略不做数值验收；不能把ReferenceReplay或交接事件当作算核并行认证。
运行后执行下方通用回传命令，先复核A再进入B。

## B：原相位三RM 8Job/102节点（再次完整断电再上电）

重新准备固件/flags，不能在A的同次开机直接换进程运行。不删除lease。

```bash
cd /home/fmsh/experiment
RUN=runs/r22-three-rm-$(date +%Y%m%d-%H%M%S)
ARGS=(--root "$PWD"
  --release-plan config/experiments/three_rm_two_jobs.json
  --functional-profile config/experiments/three_rm_profile.json
  --device-mode rp-phased --npu-mode real
  --sar-mode ReferenceReplay --eo-mode ReferenceReplay
  --sar-reference-storage hybrid-bounded --lease-mode ownership-checkpoint
  --timing-mode ACTUAL_FEEDBACK --rm-reuse
  --hardware-manifest config/hardware/formal_joint_try9.json
  --firmware-mode external --firmware-root /lib/firmware
  --experimental-npu-dpr --acknowledge-unverified-dpr
  --timeout-ms 600000 --output "$RUN")
./bin/formal_joint_board_test "${ARGS[@]}" --inspect-only --verify-assets \
  > "$RUN.preflight.json" 2> "$RUN.preflight.err"
RC=$?; echo "PREFLIGHT_RC=$RC"; cat "$RUN.preflight.err"
if test "$RC" -eq 0; then
  python3 -c 'import json,sys; p=json.load(open(sys.argv[1])); assert p["ready_for_run"] and p["calibration_budget_match"] and p["real_function_bindings_complete"]; assert p["scheduled_computation_nodes"]==102 and all(t["release_count"]==2 for t in p["tasks"]); assert p["deployment"]["mapping_id"]=="r21-three-rm-cpu-m2-soft-rp1-v1" and not p["old_rta_and_initial_slack_inherited"]; print("PREFLIGHT_OK")' "$RUN.preflight.json" && touch "$RUN.preflight.ok"
fi
```

```bash
if test -f "$RUN.preflight.ok"; then
  ./bin/formal_joint_board_test "${ARGS[@]}" --run > "$RUN.console.log" 2>&1
  RC=$?; echo "RUN_RC=$RC OUTPUT=$RUN"
  cat "$RUN/summary.json"
  cat "$RUN/sar_io_status.json"
fi
```

不改变原60.001/180.001/60/60秒周期、Hard60/180秒截止期、Soft7.3/14.8秒首次释放，仍仅每流两次。
无失败/遗漏、四Hard截止期、真实6次NPU推理、24个CPU M2、18次FPGA节点及最终状态收敛分别核查。
配置/节点超预算、Soft等待及未触发分支保留，不以预算篡改换取成功。
物理局部DPR并发未获认证，默认门禁仍在；本轮不要重复旧局部DPR短测冒充通用能力。

## 两组通用检查与回传

程序退出后，在保留本次RUN变量的终端执行。失败也回传；不自动再次启动硬件：

```bash
python3 tools/check_formal_joint_results.py "$RUN" > "$RUN.check.json" 2> "$RUN.check.err"
echo "CHECK_RC=$?"; cat "$RUN.check.err"; cat "$RUN.check.json"
python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/export" \
  --device-log "$RUN/device/formal_device.jsonl" > "$RUN.export.log" 2>&1
echo "EXPORT_RC=$?"; cat "$RUN.export.log"
OUT="${RUN}.logs.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" ! -name '*.tar.gz' ! -name '*.sha256' -print0 | \
  tar --null --exclude='*.bin' -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
sync
echo "RESULT=$OUT"
echo "SHA=$OUT.sha256"
```

将OUT与.sha256回传共享根目录。原始bin保留在板端，需要数值排查时单独取，避免常规日志包过大。
所有数据仍区分实际API、CPU服务、等待、计算窗口和参考来源，不写作端到端数值验收。

## Ubuntu构建及预版本参数整理

```bash
cd /home/fmsh/hc_dag_runtime_CPU_preempt
cmake --build build/host/soft_overrun_gcc10 -j1
ctest --test-dir build/host/soft_overrun_gcc10 --output-on-failure -j1
cmake --build build/aarch64/soft_overrun_m1 --target formal_joint_board_test local_dpr_board_test -j1
```

参数工具使用新的、尚不存在的build输出目录；不要覆盖历史参数或直接将预版本当成最终冻结：

```bash
python3 tools/final_calibration_report.py \
  --shared /mnt/hgfs/ubuntu_share/experiment4.5.3 \
  --repository "$PWD" --output build/final_calibration_r22_review
```

待A/B回传复核及用户确认后，再增量更新正式版本、资源合同与SHA交给主线①。本轮不重跑79组、不启动正式周期实验。
