# 当前增量：r22冻结前运行时与定向交接

最新包`formal_joint_try9-three-rm-r22.tar.gz`；安装、A定向51节点、B原相位102节点及回传命令
见`r22_final_runtime_board_commands.md`。两组分别完整断电冷启动，先复核A再B，不删除lease。
真实NPU、三RM映射不变；显式选择有界SAR缓存和durable ownership checkpoint。
这是待板测候选，不是参数最终冻结；局部DPR通用并发仍有硬件证据阻塞，不能提前标记通过。

# 历史：r21三RM有限双Job与局部DPR短测

最新包为`formal_joint_try9-three-rm-r21.tar.gz`，覆盖固定目录`/home/fmsh/experiment`。
命令见`r21_three_rm_board_commands.md`：先完整断电冷启动局部DPR短测，回传复核后再次冷启动，
开展三RM的8Job/102节点联合运行。M2全部CPU，Soft ImageMake使用RP1；不继承旧RTA余量。
通用Runtime局部DPR并发尚未验收/开放；不能把短测结果或API重叠当作算核并行证明。
下文仅保留历史命令，不作为r21入口。

# 历史：r20有限双Job与RP阶段交接

最新包为 `formal_joint_try9-two-jobs-r20.tar.gz`，固定安装到 `/home/fmsh/experiment`。
完整安装、冷启动、预检查、8Job/102节点启动及回传命令见 `r20_finite_rp_handoff.md`。
本轮必须显式使用独立 `--release-plan config/experiments/four_rm_two_jobs.json` 和
`--device-mode rp-phased --npu-mode real`，不是修改原冻结合同来启用无限周期实验。
下文保留历史版本命令，不能误作本轮入口。实际运行必须完整断电后上电，不删除lease。

# 历史：四RM单Job与独立FFT/NPU验证

当前双RP定向候选增量包：`dual_rp_try9-phase-r19.tar.gz`，在r18安装上只新增分阶段探针，
不替换正式运行二进制。先NMS＋ImageMake，再经审核开展FFT/IFFT＋ImageMake，
无NPU、无程序内DPR。每阶段实际运行前必须完全断电再上电；命令见`dual_rp_handoff_board_commands.md`。
候选未板测，不将阶段保持或API重叠写成算核并行。

当前r18增量包：`formal_joint_try9-real-npu-r18.tar.gz`，覆盖已安装r17。
本轮仅切换真实NPU，保留r17运行时、同一合同及串行保护；完整安装/冷启动/预检查/执行命令见
`r18_real_npu_comparison.md`。实际运行前必须完全断电再上电；不删除lease、不自动重试。

上一版r17增量包：`formal_joint_try9-runtime-r17.tar.gz`，覆盖已安装r16。
本轮区间Buffer租约、分阶段门禁、事件驱动及完整板端命令见 `r17_runtime_mechanisms.md`。
实际运行前必须完全断电再上电，固件/flags由用户准备；不删除lease，不启动周期实验。

当前增量包：`formal_joint_try9-npu-timer-r16.tar.gz`，覆盖已安装r15。
新增显式 `--npu-mode timer`：CPU/FPGA/DPR真实，NPU使用冻结预算定时及参考输出，
不创建真实推理Session；原 `--npu-mode real` 保留。混合时延实验不能写作真实NPU验收。
本轮安装、冷启动、预检查、执行与回传命令见 `r16_npu_timing.md`。
硬件运行前必须完全断电再上电；不删除lease，不自动重试，不启动周期实验。

当前增量包：`formal_joint_try9-eo-reference-r15.tar.gz`，覆盖已安装r14。
最新完整安装、冷启动、四任务EO/SAR参考模式及回传命令见`r15_reference_execution.md`。

上一版增量包：`formal_joint_try9-bidirectional-r14.tar.gz`，覆盖已安装r13。
最新完整安装、冷启动、定向相位测试及日志回传命令见`r14_bidirectional_runtime.md`。
新增双向FFT帧交接及长尾计时；原四RM合同不变，独立相位场景不提供新RTA认证。

上一版增量包：`formal_joint_try9-runtime-window-r13.tar.gz`，覆盖已安装r12。
包含正式Runtime的实验性FFT/NPU计算窗口、串行后备、复用去重、时间分项和预算审计工具。
完整命令及每次硬件运行前的冷启动要求见`r13_runtime_windows.md`。
窗口模式须显式确认，尚未板测认证；不保证该负载自然出现重叠。保留r10内存诊断。
现有合同仅允许四任务各一个Job；有限周期实验等待新预算/资源约束复核合同。

最新增量包：`formal_joint_try9-memory-diag-r10.tar.gz`，覆盖已安装的r7+r8+r9。
包含只读文件参考Buffer、独立内存/首次释放诊断、分阶段入口和改进的独立并行探针。
内存审计、失败定位边界及本轮阶段命令见`r10_memory_and_startup_review.md`和
`r10_board_commands.md`。r9的RP1 M2注册继续保留；不改变冻结映射和调度安全检查。
安装时仍使用`--strip-components=1`覆盖`/home/fmsh/experiment`，不覆盖`runs/`和lease。
保留r8的FFT数值检查禁用策略；实际DMA完成及NPU数值检查仍保留。

原完整基础包：`formal_joint_try9-four-rm-probe-r7.tar.gz`，同目录提供`.sha256`。
共享目录固定为`/mnt/hgfs/ubuntu_share/experiment4.5.3/`，板端固定为
`/home/fmsh/experiment`。包包含程序、SDK、模型、SAR/EO数据及完整冻结合同；
不含BIN，用户提前准备`/lib/firmware/`六份TRY9 BIN和`flags=1`。
本页所有板端命令仅由用户手动执行；覆盖前必须确认旧实验进程退出。

## 范围及限制

- 合同标签`chapter4-four-rm-single-job-calibrated-r4-20261230`，提交
  `878969d7c20a8a99b04b67d1e43d90135d9f886d`，映射`2a7ede9ec8ea6e45`。
- 四任务各1个Job，共51节点，保持合同原周期、截止期、Offset、预留参数及准入。
- 采用`ACTUAL_FEEDBACK`、驻留复用及`ReferenceReplay`。后者仍真实执行硬件，
  不是完整SAR成像数值验收。
- 联合入口仍是W3串行后备。原并行模型RTA不是串行截止期保证；Soft可能延迟或
  暂停。本合同明确不授权周期实验，`--periodic`会被释放计划校验拒绝。
- 独立FFT/NPU程序可执行受控计算窗口，不等于通用Runtime资源级并行已完成。
  未进行板测，不承诺数值或硬件重叠成功；不重跑79组标定。

## Ubuntu构建及组包

构建产物在`build/`。GCC9随机ICE的诊断与隔离GCC10替代方案见
`soft_overrun_build_milestone.md`。主机回归使用GCC10/gold，板端包仍采用原GCC9交叉工具链。
下面是系统提供相应编译器时的构建命令；所有安全检查、Release优化均保留：

```bash
cd /home/fmsh/hc_dag_runtime_CPU_preempt
cmake -S . -B build/host/release-gcc10 \
  -DCMAKE_C_COMPILER=gcc-10 -DCMAKE_CXX_COMPILER=g++-10 \
  -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=gold \
  -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host/release-gcc10 -j1
ctest --test-dir build/host/release-gcc10 --output-on-failure

cmake -S . -B build/aarch64/release \
  -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
  -DHC_BUILD_EO_DEVICE=ON -DHC_BUILD_HOST_TESTS=OFF
cmake --build build/aarch64/release -j1
python3 tools/prepare_formal_joint_package.py \
  --build build/aarch64/release --output build/formal_joint_board_package_r10 \
  --hardware-manifest config/hardware/formal_joint_try9.json --firmware-mode external
tar -czf build/formal_joint_try9-memory-diag-r10-full.tar.gz -C build formal_joint_board_package_r10
(cd build && sha256sum formal_joint_try9-memory-diag-r10-full.tar.gz > formal_joint_try9-memory-diag-r10-full.tar.gz.sha256)
```

组包输出目录必须不存在。源码、冻结证据及运行资产只从本仓库读取，不跨仓库链接。
组包由开发端完成，板端不用重新编译。

## 覆盖安装

将压缩包及SHA文件放在固定板端目录。以下不创建工程目录、不挂载、不删除旧结果：

```bash
cd /home/fmsh/experiment
mkdir -p runs
PKG=formal_joint_try9-four-rm-probe-r7.tar.gz
sha256sum -c "$PKG.sha256" &&
tar -xzf "$PKG" --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/four-rm-probe-r7-install-check.log 2>&1
```

如果包还在用户已挂载的`/mnt`，校验前仅需`cp /mnt/$PKG /mnt/$PKG.sha256 .`。
不要删除lease、重试失败硬件操作或把覆盖安装当成恢复。SSH传输可在Ubuntu执行：
`scp "$PKG" "$PKG.sha256" fmsh@BOARD_IP:/home/fmsh/experiment/`。

## 只读预检查

```bash
cd /home/fmsh/experiment
./bin/fft_npu_overlap_board_test --root "$PWD" --inspect-only \
  --mode overlap --firmware-root /lib/firmware \
  > runs/fft-npu-preflight.json 2> runs/fft-npu-preflight.err
./bin/formal_joint_board_test --root "$PWD" --inspect-only --verify-assets \
  --single-job --sar-mode ReferenceReplay --hardware-manifest config/hardware/formal_joint_try9.json \
  --firmware-mode external --firmware-root /lib/firmware \
  --experimental-npu-dpr --acknowledge-unverified-dpr \
  --timeout-ms 300000 > runs/four-rm-preflight.json 2> runs/four-rm-preflight.err
```

两条均应返回0且`ready_for_run=true`，否则不进入写操作。预检查不初始化SDK，不写
firmware或flags。六份BIN名称、大小、SHA及静态Shell匹配条件仍有效，不检查BOOT文件。

## 独立FFT＋NPU：串行及受控重叠

最新探针增量包为`fft_npu_overlap_try9-no-fft-check-r8.tar.gz`，覆盖已安装的r7完整包。
按用户要求，不再读取FFT参考输出或进行FFT数值比较；实际输出仍保存并记录SHA。
`fft_golden_bit_exact=null`表示未验证，`passed=true`不能作为FFT数值验收。
旧`--fft-reference`参数仅兼容接收，不读取文件。DMA、超时、配置和NPU验证仍严格检查。

建议每个硬件验证从用户确认的恢复状态启动，绝不删除同启动周期lease绕过保护。
先运行串行；完成后如需单独再次运行，应依照既有恢复协议，不盲目重启进程复用硬件。
`overlap`模式自身已先执行串行对照，再在同一Session中执行一次受控重叠：

```bash
cd /home/fmsh/experiment
RUN=runs/fft-npu-$(date +%Y%m%d-%H%M%S)
./bin/fft_npu_overlap_board_test --root "$PWD" --run --mode overlap \
  --acknowledge-device-ready --acknowledge-unverified-npu-fpga \
  --firmware-root /lib/firmware --output "$RUN" > "$RUN.console.log" 2>&1
RC=$?
echo "exit=$RC output=$RUN"
cat "$RUN/result.json"
```

仅跑串行时将`--mode overlap`替换成`--mode serial`。数据使用独立PS FFT分配和
原NPU PLDDR分配；NPU真实结果比较冻结有效通道，三头原始数据再与串行逐字节比较；
FFT两次实际输出只归档，不比较参考数据。硬件或NPU验证失败即停止，不开始重叠。
`result.json`保留MM2S提交、S2MM完成、NPU RUN及层计数观测时间。若观察不到层进展，
返回非零并标记INCONCLUSIVE，不自动重试。DMA/FFT窗口不是纯FFT IP busy区间；
`pure_fft_ip_overlap_proven=false`必须保留，不从API重叠计算纯硬件重叠比例。

## 四RM单Job串行后备

仅在环境与恢复条件确认后执行。不要与独立FFT/NPU验证同时运行：

```bash
cd /home/fmsh/experiment
RUN=runs/four-rm-single-$(date +%Y%m%d-%H%M%S)
./bin/formal_joint_board_test --root "$PWD" --run --single-job \
  --sar-mode ReferenceReplay --timing-mode ACTUAL_FEEDBACK --rm-reuse \
  --hardware-manifest config/hardware/formal_joint_try9.json \
  --firmware-mode external --firmware-root /lib/firmware \
  --experimental-npu-dpr --acknowledge-unverified-dpr \
  --timeout-ms 300000 --output "$RUN" > "$RUN.console.log" 2>&1
RC=$?
echo "exit=$RC output=$RUN"
python3 tools/check_formal_joint_results.py "$RUN"
```

验收：4 Job/51节点真实完成、Hard实际deadline满足、四RM实际执行、DPR与复用
分开计数、两NPU模型、完整Trace且无遗留请求。不能用预期事件文件替代真实Trace。
资源级完整DAG并行入口尚未实现，不提供伪并行运行命令；新周期合同须另行加载。

## 回传

```bash
cd /home/fmsh/experiment
OUT="${RUN}.results.tar.gz"
EXTRA=()
for FILE in "$RUN".fpga_events.jsonl "$RUN".fpga_events.jsonl.status.json; do
  test ! -f "$FILE" || EXTRA+=("$FILE")
done
tar -czf "$OUT" "$RUN" "$RUN.console.log" "${EXTRA[@]}" PACKAGE_STATUS.json FEATURE_STATUS.json
sha256sum "$OUT" > "$OUT.sha256"
echo "已导出：$OUT"
```

FPGA异步归档是`$RUN.fpga_events.jsonl`及其status旁路文件，必须和RUN目录一同回传。
检查器支持该有界归档格式，对四RM合同要求四类真正EXECUTION COMPLETE，不把CONFIG
当计算；NPU模型事件只从canonical日志计数，避免两份native日志重复。
复制这两个结果文件回共享目录的`board/`即可。不因超时、设备失败或数值错误自动重试，
保留完整现场。不要在进程仍运行时打包不完整Trace并称其验收通过。
