# r18：真实NPU四任务单Job对照

## 不变项与检查结果

基于r17 `e2f95197d9666db4caa787ba3dd40352a09448a6`，保留区间租约、事件/时间边界调度、
分阶段超预算、驻留复用、路径反馈、CPU安全点及动态状态释放。不改映射、RTA或预算。
沿用四RM合同映射`2a7ede9ec8ea6e45`，manifest SHA256为
`bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480`。
本轮与r17的主要实验变量仅为`--npu-mode real`；仍使用serial和SAR/EO ReferenceReplay。
Hard640/Soft352两个Session在epoch前初始化，同一物理Device，Soft两流私有Job/Buffer。
InputUpload为真实SDK上传及live token，不是一次forward；期望3次真实推理、0次timed完成。
新增项仅为观测计时/来源、回归及交付，不调整SDK时序、W3保护或设备互斥粒度。

链路：run_formal_experiment → RuntimeManager/Dispatcher → NpuBackend → EoDeviceDriver
NPU Worker(CPU2) → EoSession → dag_upload_input/dag_run_npu/dag_soft_npu → 原SDK。
原双Session驻留机制不变。CPU0/1计算，控制CPU2，归档CPU3；不要求物理FPGA/NPU重叠。

## 观测与来源

- `export/nodes.csv`保留ready_to_submit_us、worker_queue_wait_us、shared_resource_wait_us、
  device_api_us、回调至handler延迟、预测/实际时间、输入输出Buffer及来源。
- `export/components.csv`中的stage_model_select_prepare、stage_cdma_upload_verified(Hard独立Upload)、
  stage_input_upload_verified(Soft)、stage_forward_ready、stage_output_return、output_buffer_write、
  dag_shared_flush保留原范围。Hard与Soft新增/补齐nested_lease_begin、nested_lease_trace_end、
  nested_run_to_layer_ready。分项可嵌套，不能相加推导未测量的硬核时间。
- 原生device JSONL的NPU_MMIO_TIMING提供实际RUN提交至观测到层完成的时间戳；
  DEVICE_OPERATION_TIMING记录W3_LEASE_STORE、W3_LEASE_FSYNC及trace持久化等真实分项。
  这些是软件观测包络，不是纯NPU硬核忙碌周期。缺失分项必须标不可用，不以0代替。
- real节点标记ACTUAL_SDK_FORWARD_PRIVATE_JOB_HEAD_BUFFERS；InputUpload为
  ACTUAL_SDK_INPUT_UPLOAD_LIVE_LEASE_TOKEN。ReferenceReplay下后继读取独立、只读的
  eo_reference_inputs(资产/SHA/模型/输入身份)，不是把参考结果充作本次推理输出。
  私有实际头Buffer仍先完成真实SDK回传；本轮来源记录及执行通过不等于端到端数值验收。
- COMPUTE_COMPLETE最多提前释放允许的参考CPU依赖，不释放物理NPU/W3，不完成Job或认证余量；
  必要lease/fsync和完整API结束后才最终回调。真实尾部失败仍失败，保留隔离现场。
- r17的M2 API超预算及CPU文件I/O长尾继续保留。不得为使r18通过而修改预算或截断时长。

## Ubuntu构建

```bash
cd /home/fmsh/hc_dag_runtime_CPU_preempt
cmake --build build/host/soft_overrun_gcc10 -j1
ctest --test-dir build/host/soft_overrun_gcc10 --output-on-failure
cmake --build build/aarch64/soft_overrun_m1 --target formal_joint_board_test fft_npu_overlap_board_test runtime_calibration_board_test -j1
```

增量包`formal_joint_try9-real-npu-r18.tar.gz`覆盖已安装r17，继续使用已有模型、数据和用户准备的
六份TRY9固件；不含这些大型资产，不覆盖runs或lease。SDK与双模型真实构建保留，缺失不降级Mock。

## 覆盖安装

确认旧实验进程已退出。用户把包及.sha256复制到固定目录后：

```bash
cd /home/fmsh/experiment
mkdir -p runs
sha256sum -c formal_joint_try9-real-npu-r18.tar.gz.sha256 &&
tar -xzf formal_joint_try9-real-npu-r18.tar.gz --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r18-install-check.log 2>&1
```

**本轮真实设备运行必须先完全断电再上电冷启动，不是只重启进程。不删除lease，不自动重试。**
冷启动后用户按既有方式准备`/lib/firmware`及`flags=1`；以下命令不复制固件、不写flags、不挂载。
inspect-only不创建推理Session；如执行失败或卡住，保留所有现场并回传，不在同一启动中重跑。

## 板端只读预检查

```bash
cd /home/fmsh/experiment
RUN=runs/r18-real-$(date +%Y%m%d-%H%M%S)
ARGS=(--root "$PWD" --single-job --sar-mode ReferenceReplay --eo-mode ReferenceReplay
      --npu-mode real --timing-mode ACTUAL_FEEDBACK --rm-reuse --device-mode serial
      --hardware-manifest config/hardware/formal_joint_try9.json
      --firmware-mode external --firmware-root /lib/firmware
      --experimental-npu-dpr --acknowledge-unverified-dpr
      --timeout-ms 300000 --output "$RUN")
./bin/formal_joint_board_test "${ARGS[@]}" --inspect-only --verify-assets > "$RUN.preflight.json" 2> "$RUN.preflight.err"
RC=$?; echo "PREFLIGHT_RC=$RC"
cat "$RUN.preflight.err"
python3 -c 'import json,sys; p=json.load(open(sys.argv[1])); assert p["ready_for_run"] and p["calibration_budget_match"] and p["real_function_bindings_complete"]; assert p["npu_mode"]=="real" and p["deployment"]["mapping_id"]=="2a7ede9ec8ea6e45" and p["scheduled_computation_nodes"]==51; assert len(p["tasks"])==4 and all(t["release_count"]==1 for t in p["tasks"]); print("PREFLIGHT_OK")' "$RUN.preflight.json"
```

两个实验确认参数沿用原显式授权，不构成NPU/DPR硬件安全认证。仅在退出0且PREFLIGHT_OK后运行下一段。

## 真实单Job及结果回传

```bash
./bin/formal_joint_board_test "${ARGS[@]}" --run > "$RUN.console.log" 2>&1
RC=$?; echo "RUN_RC=$RC OUTPUT=$RUN"
cat "$RUN/summary.json"
python3 tools/check_formal_joint_results.py "$RUN" > "$RUN.check.json"
echo "CHECK_RC=$?"
python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/export"
OUT="${RUN}.logs.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" ! -name '*.tar.gz' ! -name '*.sha256' -print0 | tar --null --exclude='*.bin' -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

回传OUT和.sha256至共享根目录。轻量回传不包含大型矩阵bin，板端真实输出不删除；
必要时另取实际头Buffer进行独立数值验证，不能把ReferenceReplay输入当作真实输出。
检查器校验4Job/51节点、Hard截止期、两真实模型与3次forward身份、四RM计算、Trace完整、资源结算。
检查失败照样回传，不修改映射/预算自动重试。不启动周期或900秒实验。

## 参数交接

`tools/final_calibration_report.py`纳入r4及可用r12～r18原始包，逐来源SHA，保留长尾。
当前r18未板测，因此`final_calibration/`为含r17的预汇总，不是最终冻结。
真实NPU与TIMER独立；CPU服务/墙钟、API/活动/队列、DPR/初始化/复用分开。
中文参数报告、CSV、JSON、来源和SHA齐备；真实活动未独立测量则不可用。
不新增25%或2/3倍裕量；有限最大观测不是理论WCET，最终预算与主线①共同确认。

```bash
python3 tools/final_calibration_report.py --shared /mnt/hgfs/ubuntu_share/experiment4.5.3 --output build/final_calibration_r18_after_board --repository "$PWD"
```

输出目录必须不存在。收到r18原始包后再执行上式并核验，不能提前声称真实NPU兼容性或周期可调度性已板测通过。
