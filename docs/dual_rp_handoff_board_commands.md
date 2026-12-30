# TRY9固定双RP分阶段候选：先NMS，再FFT/IFFT

## 状态与架构

本轮已实现软件接口，**尚未上板，不宣称两个算核已并行**。
最新Windows材料已本地化并逐文件SHA固定于`config/hardware/dual_rp_handoff.json`：
`TRY9_DUAL_RP_PARALLEL_CAPABILITY_REVIEW.md`、`TRY9_SINGLE_DMA_HANDOFF_PROTOCOL_DRAFT.md`、
`READONLY_EVIDENCE.json`。新材料修正旧审计的完整串行判断，不改硬件或冻结调度合同。

入口`dual_rp_handoff_board_test`是独立真实硬件试验，不运行Scheduler/RuntimeManager，
不替换r18正式入口。复用同一个EoSession及既有FPGA-only初始化，不创建NPU Session、
不实例化NpuTimingBackend，不发CONFIG，不写flags，不执行DPR或设备恢复。
一进程只有一个控制线程，绑定CPU2并检查返回值及实际核；Session整段独占仍保护外部使用者。
入口拒绝已配置为shared-device的通用运行时Session，不能借此绕过FormalScheduler派发或已有资源租约。
这不是通用Runtime已完成细粒度派发；通过定向板测后才安排异步Worker接入。

### 复用及修改位置

- `vendor/dagtest/dag/dual_rp_handoff.h`：显式阶段状态/原RX身份/时间和Writer快照。
- `vendor/dagtest/dag/image_hw.c:dag_dual_rp_*`：复用既有IM配置、mailbox、Guard和DMA原语。
  两任务数据和参数在启动前准备，RX先于RP0 TX；只等待MM2S即可停靠并转交下一MM2S。
- `vendor/dagtest/dag/nms_hw.c:dag_nms_handoff_prepare`：使用原route0/arm、分配及包合同；
  停靠后没有再次ARM，不覆盖原S2MM地址/长度。原dag_nms_run不变。
- `vendor/dagtest/hw/linux_w3.c:cache_sync_buffer`：五个独立64B对齐、含前后guard的真实物理范围。
  启动前完成CPU填充及for-device同步，不在其它设备写入时同步整池；sysfs描述符由唯一控制者使用。
  MM2S与S2MM仍用原dma_prepare/submit/wait，不Reset全DMA，不为ImageMake重新准备/停止RX。
- `src/applications/eo.cpp:EoSession::dual_rp_probe`：统一所有权、失败隔离、阶段调用及真实时间返回。
  失败保留原事务和所有硬件Buffer；不回收未知在途AXI、不重试、不删除lease。

RP0结果DMA完成即记录其完成、释放该通道事务；Writer最后B/计数另行等待。
**本轮CPU数据可见性保守地统一到两任务硬件均完成后**，才同步各自范围、查canary、取回结果。
不在Writer仍写入时临时清全局cache_device伪装整池归CPU；也不声称已实现下游提前消费。
原pool marker作为外部旧API保护保留，此候选只在独占且无SDK/CDMA访问时工作。

## 测试序列与证据边界

同一进程先串行基准，再候选交接；任一步硬件或数值失败立即停止，无后续交接或自动恢复。

1. NMS输入/输出，ImageMake输入/输出/不活动B区均私有、不重叠；先完整准备IM参数。
2. RP0 RX→TX，检查本代MM2S IOC/长度；保留仍在途或已结束但尚未回收的同一RX上下文。
3. Guard2写入/读回；route1请求保持RP1 run/stream/writer=111（payload0x3D），核对ACK和错误。
4. 只准备/提交ImageMake MM2S，不碰S2MM；检查新MM2S以及RP1接收端RM bit5、half_valid=0、
   C4.input_done、C8=0、E0=409600、E8=204800（本例640×320）。
5. RP0仍Guard2时请求route0（payload0x3C），再Guard3；等待原RX完整长度和结果身份。
6. 独立检查Writer完整帧、accepted/done增量12800、outstanding0、错误0、稳定状态及最后B条件。
   原生时间戳是**轮询观测边界**，不是物理B或纯IP忙碌周期的精确时刻。
7. 按具体Buffer及guard范围for-CPU，同步后核对所有canary、不活动B、输出头和数值。

NMS默认4096框，可用`--boxes 1..8192`，不截断。输入为确定的重复框对，含同类抑制及跨类保留，
复用原整数IoU oracle，不模拟NMS；串行/交接分别用seq1/2。ImageMake使用真实test1上半帧
RGB和已冻结Hard640 tensor前819200B，全字节比较，不调用NPU。

FFT默认mode1、2048 forward及已有8192B输入/参考；**必须先在本次固定配置上通过串行bit-exact**。
此新保持实验不沿用SAR的免数值策略；基准失败就停止，不追加DPR/reset、不跳过比较。
其它FFT/IFFT模式须显式提供匹配模式的输入/参考文件及SHA，长度按2048/4096验证。
同一FFT模式在串行→交接之间不再次初始化；停靠中绝不改变mode/config_req。

输出`result.json`、两次实际RP0/ImageMake BIN、`device/hardware/run.jsonl`。
该日志含DUAL_RP_PHASE、CACHE_RANGE_SYNC、本代DMA长度、Guard/路由及Writer计数。
当前没有可直接观测的NMS arithmetic_busy/原始result_valid或FFT内部busy。
成功状态为`PHASE_HANDOFF_NUMERIC_PASS_COMPUTE_OVERLAP_UNPROVEN`，
`arithmetic_overlap_proven=false`；不将停靠区间、结果保持、Writer等待B或API重叠当算术并行。
可据回传确定是否需要额外观测/FIFO，本轮不新增任何硬件候选功能。

## Ubuntu构建

```bash
cd /home/fmsh/hc_dag_runtime_CPU_preempt
cmake -S . -B build/host/soft_overrun_gcc10
cmake --build build/host/soft_overrun_gcc10 -j1
ctest --test-dir build/host/soft_overrun_gcc10 --output-on-failure
cmake -S . -B build/aarch64/soft_overrun_m1
cmake --build build/aarch64/soft_overrun_m1 --target dual_rp_handoff_board_test formal_joint_board_test fft_npu_overlap_board_test runtime_calibration_board_test -j1
```

## 覆盖安装

增量包`dual_rp_try9-phase-r19.tar.gz`覆盖已有完整r18。只新增定向程序及其证据/工具，
不替换原r18正式运行二进制、不含模型/位流/大型数据、不覆盖runs或lease。
包及SHA放进固定目录后：

```bash
cd /home/fmsh/experiment
mkdir -p runs
sha256sum -c dual_rp_try9-phase-r19.tar.gz.sha256 &&
tar -xzf dual_rp_try9-phase-r19.tar.gz --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/dual-rp-r19-install-check.log 2>&1
```

**首次真实试验前必须完全断电再上电。阶段A完成后，阶段B也必须另一次完全断电再上电。**
每阶段内部的串行与交接在同一个进程、同一固定配置中连续进行，不在两者之间重启/PR。
不要删除lease、使用warm进程复用未知现场或自动重试。

## 阶段A：NMS＋ImageMake

用户事先完成既有固件/flags准备，且确认其它硬件实验进程已退出。
本阶段要求固定RP0=NMS、RP1=ImageMake；程序不会自动把FFT改成NMS。
如果冷启动初始是FFT＋ImageMake，需要在任何探针/Session启动前，用户按原已验证流程
**手动一次性选择NMS**；这属于试验前固定配置准备，不是程序中的DPR或并发PR：

```bash
FLAGS=$(cat /sys/class/fpga_manager/fpga0/flags)
FLAGS_OK=no
case "$FLAGS" in 1|0x1|00000001) FLAGS_OK=yes;; esac
test "$FLAGS_OK" = yes &&
echo 'b07d25c2d228b1743687c6f68fb8dd53c62610841c51b433038c7ec239a3c3ed  /lib/firmware/rp0_inst_rm_nms_partial.bin' | sha256sum -c - &&
printf '%s\n' rp0_inst_rm_nms_partial.bin > /sys/class/fpga_manager/fpga0/firmware
cat /sys/class/fpga_manager/fpga0/state
```

不挂载/复制固件、不重复设置flags，不加载新的Shell。确认上述固定状态后：

```bash
cd /home/fmsh/experiment
RUN=runs/dual-rp-nms-$(date +%Y%m%d-%H%M%S)
ARGS=(--root "$PWD" --stage nms --boxes 4096 --firmware-root /lib/firmware --output "$RUN")
./bin/dual_rp_handoff_board_test "${ARGS[@]}" --inspect-only > "$RUN.preflight.json" 2> "$RUN.preflight.err"
echo "PREFLIGHT_RC=$?"
cat "$RUN.preflight.err"
```

仅当预检查退出0、ready_for_run=true且用户确认固定配置，执行一次：

```bash
./bin/dual_rp_handoff_board_test "${ARGS[@]}" --run --acknowledge-fixed-config-and-candidate-protocol > "$RUN.console.log" 2>&1
RC=$?; echo "RUN_RC=$RC OUTPUT=$RUN"
cat "$RUN/result.json"
python3 tools/check_dual_rp_handoff_results.py "$RUN" --root "$PWD" > "$RUN.check.json"
CHECK_RC=$?; echo "CHECK_RC=$CHECK_RC"
if test "$RC" -eq 0 && test "$CHECK_RC" -eq 0; then printf '%s\n' "$RUN/result.json" > runs/dual-rp-stage-a-passed.path; fi
```

先回传结果审核；未通过不启动阶段B。即使程序成功也不要把它写成算核并行已证明。

## 阶段B：FFT/IFFT＋ImageMake（仅阶段A通过后）

另一次完全断电再上电，用户确认固定RP0=FFT、RP1=ImageMake（已确认的初始组合）。
程序不进行DPR来修复FFT数值。默认用现有mode1向量；若基准不适用/失败，保留证据停止。

```bash
cd /home/fmsh/experiment
A_RESULT=$(cat runs/dual-rp-stage-a-passed.path)
RUN=runs/dual-rp-fft-$(date +%Y%m%d-%H%M%S)
ARGS=(--root "$PWD" --stage fft --stage-a-result "$A_RESULT" --fft-mode 1 --firmware-root /lib/firmware --output "$RUN")
./bin/dual_rp_handoff_board_test "${ARGS[@]}" --inspect-only > "$RUN.preflight.json" 2> "$RUN.preflight.err"
echo "PREFLIGHT_RC=$?"
cat "$RUN.preflight.err"
```

仅预检查通过后，按阶段A相同的`--run --acknowledge-fixed-config-and-candidate-protocol`及结果检查命令执行。
其它模式通过`--fft-mode`、`--fft-input`、`--fft-reference`、`--fft-input-sha256`、
`--fft-reference-sha256`明确选择；文件位于部署根目录内，禁止用未匹配模式的黄金数据。

## 导出（两阶段各自执行）

本次实际BIN总量约1.6MiB，必须回传以独立比较；不套用旧SAR的排除*.bin模板。

```bash
OUT="${RUN}.results.tar.gz"
find runs -maxdepth 1 -name "$(basename "$RUN")*" ! -name '*.tar.gz' ! -name '*.sha256' -print0 |
tar --null -czf "$OUT" --files-from=-
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

失败也导出，不自行重试。只读检查不需重启；实际运行的冷启动要求不能省略。
本轮不运行NPU并行、DPR/非目标RP并行、51节点旧版本或周期实验。
