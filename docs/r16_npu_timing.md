# r16：独立 NPU 定时器模式

## 实验范围与参数

默认 `--npu-mode real` 保持 r15 真实双模型路径。显式 `--npu-mode timer` 使用同一
ExecutionBackend / Dispatcher / RuntimeManager / FormalScheduler，不创建第二套调度器。
CPU、四种 FPGA RM、DMA、CONFIG、驻留确认与配置复用仍是真实操作。
NPU 是单一资源20、异步且不可抢占，**不是硬件推理**，不申请 Rec、DMA、CDMA。
不使用真实 NPU SDK、Device/Session、模型 apply、输入上传或逐次推理 lease 持久化。
真实 FPGA 共享硬件上下文仍执行原有冷启动、W3 lease、缓存、Rec、RP/DMA及错误隔离保护。
硬件库仍链接以支持 FPGA；“链接SDK”不等于“创建真实推理 Session”。

定时长度由 Dispatcher 已有的 expected_exec_us 输入，来自当前冻结合同的对应节点执行预留，
不是平均时间、最小值或代码中的统一延时，不再叠加25%裕量。

| 当前四RM合同任务/节点 | 当前预留/us | 模拟资源 |
|---|---:|---|
| Hard EO InputUpload | 308000 | NPU20；独立逻辑上传，不操作真实CDMA |
| Hard EO NPU | 92000 | NPU20；消费本Job上传token |
| Soft EO1 E2_NPU | 480000 | NPU20；含合同规定的上传/推理边界 |
| Soft EO2 E2_NPU | 480000 | 同一NPU20，独立Job上下文 |

来源：references/chapter4/calibrated_r4_four_rm_single_job_20261230，
manifest SHA256 bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480。
数值只是当前合同说明；更换合法部署合同后按新节点预算读取，不硬编码这些数值。
Hard上传预算与推理预算分别执行，不在推理节点再次加入上传预算。
真实FPGA仍保留共享物理提交域；模拟NPU独立于此物理域，但仍参加原正式安全准入及统一余量扣减。
原 serial_device_domain 预测包络保守保留，不借模拟模式删掉安全检查或自行改RTA。

## 生命周期与数据

NpuTimingBackend 使用一个绑定CPU2的 Worker，通过 steady_clock + condition_variable::wait_until
等待到期，无忙轮询、不阻塞调度线程。运行时仍优先派发Hard；Backend不作优先级选择。
并发submit返回RESOURCE_BUSY，Runtime保持就绪等待；接受恰好一次最终回调，拒绝不回调。
shutdown仅由控制/所有者线程调用，排空已经接受的完整定时及参考输出交付，返回后无回调。
回调可以submit，不能关闭/销毁自身；回调内initialize返回false，shutdown明确拒绝，避免join重入死锁。
Backend及输出提供者的所有者必须覆盖关闭和回调生命周期。每实例最多65536个已接受唯一ID，
达到容量时明确拒绝，不无限保存历史，也不自动重用ID。

复用 EoReferenceData 的模型/固定图片/节点/Batch/格式/SHA合同；六份原始三头输出
在epoch前复制并封存为共享只读memfd，约1.95MiB，不在到期路径读取SD卡。
到期后复制到本Job独立可写输出，BufferLease完成可见性后才发最终回调。
Hard上传产生16字节本Job token；推理校验Job和上传身份且只消费一次。
Soft两个流共用只读参考，但具有不同上下文、可写输出和请求身份。
错误、超时、参考输出交付失败均为FAILED，不伪造硬件推理成功。

可配合EO Normal或ReferenceReplay；两种模式的NPU边界均为参考输出，
所以均不证明完整EO端到端数值正确性。SAR ReferenceReplay语义不变。
timer与真实 fft-npu-window 探索模式不能组合，模拟资源重叠不是硬件并行证据。

## 计量与 r15 等待诊断

请求时间、定时到期观测、参考输出复制、最终回调分别记录。
实际占用从接受至参考交付完成，包含真实唤醒抖动与复制，不伪造准确到期或纯NPU硬件活动。
Trace标记 NPU_TIMING_SIMULATION、timing_simulated=true、hardware_inference=false；
export_runtime_trace.py 输出资源类型 NPU_TIMING_SIMULATION，不能统计为真实NPU计算。
summary 的混合scope与4个模拟节点单列；4Job/51节点中47个CPU/FPGA计算节点真实，
另4个为逻辑上传/推理定时节点。配置事件仍为真实且与计算完成分离。
正负反馈、Soft超预算保护、未来预留、CPU服务计量及Soft有界队列保持原机制。

r15原始回传中，Soft EO2 E2_NPU在15.135537s就绪、48.527893s提交，
等待33.392356s；不是NPU本次推理或其Worker排队时间，本次真实API仅680.305ms。
等待区间包含SAR S6_0 M2的16.010638—39.592741s，以及S7_0 FFT的
40.496063—48.511794s；M2不符合既有FFT/NPU窗口，必须继续物理互斥。
S7_0也未观察到窗口内NPU提交；原Trace缺少逐候选拒绝原因，不能把整段等待武断地
全部归因于同一个锁或准入公式。r16新增状态变化驱动的DEVICE_ADMISSION_WAIT，
区别物理共享域、NPU占用、Soft安全暂停、准入拒绝及效用等待，不按每tick刷屏。
等待原因状态在提交、完成和Job退役时清理。替换NPU并不取消安全准入，
故不承诺Soft2等待必然清零。

## 手动板测

本包覆盖已安装r15及全部资产的固定目录，不包含模型、SAR或位流重复副本。
**写设备前必须完全断电再上电冷启动**，不是仅重启进程；不得删除lease或自动重试。
用户按既有方式准备/lib/firmware及flags=1。只读inspect无需启动设备。

```bash
cd /home/fmsh/experiment
mkdir -p runs
sha256sum -c formal_joint_try9-npu-timer-r16.tar.gz.sha256 &&
tar -xzf formal_joint_try9-npu-timer-r16.tar.gz --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r16-install-check.log 2>&1

RUN=runs/r16-timer-$(date +%Y%m%d-%H%M%S)
ARGS=(--root "$PWD" --single-job --sar-mode ReferenceReplay --eo-mode ReferenceReplay
      --npu-mode timer --timing-mode ACTUAL_FEEDBACK --rm-reuse --device-mode serial
      --hardware-manifest config/hardware/formal_joint_try9.json
      --firmware-mode external --firmware-root /lib/firmware --timeout-ms 300000 --output "$RUN")
./bin/formal_joint_board_test "${ARGS[@]}" --inspect-only --verify-assets > "$RUN.preflight.json" 2> "$RUN.preflight.err"
RC=$?; echo "PREFLIGHT_RC=$RC"
```

仅在预检查退出0、ready_for_run=true、npu_mode=timer且errors为空，并已冷启动时运行：

```bash
./bin/formal_joint_board_test "${ARGS[@]}" --run > "$RUN.console.log" 2>&1
RC=$?; echo "RUN_RC=$RC OUTPUT=$RUN"
cat "$RUN/summary.json"
python3 tools/check_formal_joint_results.py "$RUN" > "$RUN.check.json"
python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/export"
OUT="${RUN}.results.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" ! -name '*.tar.gz' ! -name '*.sha256' -print0 | tar --null -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

运行后回传归档及SHA；失败保留现场，不在同一次冷启动盲目重跑。
真实NPU对照保留 --npu-mode real 及既有显式NPU/DPR授权参数，另行冷启动，不能混称本次timer验收。
当前冻结包限定single-job；等待主线①新周期合同后再手动进行周期实验，不放宽现合同门禁。

## Ubuntu 独立构建

```bash
cmake -S . -B build/host/release-gcc10 -DCMAKE_C_COMPILER=gcc-10 -DCMAKE_CXX_COMPILER=g++-10 -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=gold -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host/release-gcc10 -j1
ctest --test-dir build/host/release-gcc10 --output-on-failure
cmake -S . -B build/aarch64/release -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ -DHC_BUILD_EO_DEVICE=ON -DHC_BUILD_HOST_TESTS=OFF
cmake --build build/aarch64/release -j1
```

主机需已有GCC10；本轮实测复用本仓库build/toolchain_host_gcc10中的隔离编译器，
构建目录分别为build/host/soft_overrun_gcc10和build/aarch64/soft_overrun_m1。
本机软件回归不等于真实板卡通过。本轮未启动任何设备实验，也不重新执行79组标定。

本轮实际结果：完整CTest 41/41通过；定时器、四RM 51节点定时协议、反馈、设备运行时、
配置保护、Trace导出、结果检查7项各连续20次，共140/140通过。
三份现有板端目标formal_joint_board_test、fft_npu_overlap_board_test、
runtime_calibration_board_test均完成AArch64编译链接，真实NPU与定时器符号同时保留。
完整日志随增量包validation_reports归档。四RM主机测试使用缩放时钟和FPGA协议替身，
不冒充真实SAR/EO执行或板级验收；定时器本身是真实异步等待。
