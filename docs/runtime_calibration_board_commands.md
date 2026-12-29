# TRY9全面独立标定操作手册

## 范围与边界

本包：`runtime_calibration_try9-r2.tar.gz`，配套同名`.sha256`。
软件提供79组合真实入口：SAR27、Hard EO17、Soft EO13、RP配置/驻留18、双模型4。
每组合1次预热、3次正式执行，串行通过CpuBackend/FpgaBackend/NpuBackend及既有Worker。
不受冻结周期、Deadline、QHA映射限制，不启动四任务调度或900秒实验。
原正式调度器、实际完成反馈、超限保护、余量账本与映射不更改。
未执行本轮实机标定，不将主机回归、交叉编译或QEMU运行写成硬件验收。

W3全局会话保护保留。CPU0/1计算，控制及CONFIG/RP0/RP1/NPU Worker均CPU2。
正式Runtime的CPU3异步Trace不改变。独立Runner在API计时结束后同步持久化样本，避免失败丢失。
失败立即停止；没有自动重试、Mock、黄金输出代算或受保护lease清理。
所有相位/布局/增益及模型来自部署资产；SAR只将已核验参考输入绑定到真实算子，实际输出另外存放。
ReferenceReplay下调度/节点完成不等于SAR端到端成像数值验收。

## 1. Ubuntu构建与打包

```bash
cd /home/fmsh/hc_dag_runtime_CPU_preempt
cmake -S . -B build/host/stage8-recovered \
  -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host/stage8-recovered -j1
ctest --test-dir build/host/stage8-recovered --output-on-failure
cmake -S . -B build/stage8-board-recovered \
  -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
  -DHC_BUILD_EO_DEVICE=ON -DHC_BUILD_HOST_TESTS=OFF
cmake --build build/stage8-board-recovered -j1
python3 tools/prepare_formal_joint_package.py \
  --build build/stage8-board-recovered --output build/calibration_r2_package \
  --hardware-manifest config/hardware/formal_joint_try9.json --firmware-mode external
tar -czf build/runtime_calibration_try9-r2.tar.gz \
  --transform='s,^calibration_r2_package,formal_joint_board_package,' \
  -C build calibration_r2_package
(cd build && sha256sum runtime_calibration_try9-r2.tar.gz > runtime_calibration_try9-r2.tar.gz.sha256)
cp build/runtime_calibration_try9-r2.tar.gz* /mnt/hgfs/ubuntu_share/experiment4.5.3/
```

打包目录必须不存在；重打包使用build内新的临时目录，不删除原包或历史实验结果。
真实SDK、SAR参考、EO模型等需先按config/assets/local_assets.json恢复本仓库内的独立资产。
包不携带BIN、BOOT或设备树；仅附六份位流清单。主机端缺少BIN不阻塞external模式打包。

## 2. SD卡或SSH传输，固定目录覆盖解压

共享目录仅放压缩包和SHA，不为版本创建新的共享文件夹。
使用SD卡时将这两个文件复制到用户可读分区，板端复制到`/home/fmsh/experiment`。
SSH可用时将BOARD_IP换成实际IP：

```bash
scp /mnt/hgfs/ubuntu_share/experiment4.5.3/runtime_calibration_try9-r2.tar.gz* \
  fmsh@BOARD_IP:/home/fmsh/experiment/
```

覆盖前确认旧程序已经退出；不要覆盖runs/、lease或其他受保护现场。

```bash
sudo mkdir -p /home/fmsh/experiment
sudo chown fmsh:fmsh /home/fmsh/experiment
cd /home/fmsh/experiment
sha256sum -c runtime_calibration_try9-r2.tar.gz.sha256
sudo tar -xzf runtime_calibration_try9-r2.tar.gz \
  --strip-components=1 -C /home/fmsh/experiment
sha256sum -c SHA256SUMS
```

## 3. 开机后用户准备六份局部流与flags

静态Shell必须匹配TRY9B-D-NATIVE-SIX-20261224，初始为用户已确认的FFT+ImageMake。
不要求校验BOOT文件，也不自动修改硬件工程、系统配置或设备树。
首次初始化仍使用已验证的ImageMake冷启动约定；若恢复现场不匹配，请先由用户恢复合适板端状态。
root下按已有板端SD分区操作（设备名不同时由用户调整）：

```bash
sudo -i /bin/bash
mkdir -p /mnt /lib/firmware
mountpoint -q /mnt || mount -t vfat /dev/mmcblk0p1 /mnt
mountpoint -q /lib/firmware || mount -t tmpfs none /lib/firmware
cp /mnt/rp0_inst_*_partial.bin /mnt/rp1_inst_*_partial.bin /lib/firmware/
ls -lh /lib/firmware/*_partial.bin
sha256sum /lib/firmware/*_partial.bin
echo 1 > /sys/class/fpga_manager/fpga0/flags
exit
```

六份必需：RP0 FFT/NMS/Bypass；RP1 M2/ImageMake/Bypass。
运行时只读确认flags，不重复挂载、复制或写flags。入口严格核对每份basename、长度、SHA，禁止混用同大小不同Shell位流。
M2为config200，2517280字节，SHA256为
`135cf9ef0767de9ee66de032d3e72f26647ca27b26d8d617d183f62bad2db922`。
其余五份见config/hardware/formal_joint_try9.json。

## 4. 只读预检查

```bash
cd /home/fmsh/experiment
sudo ./bin/runtime_calibration_board_test --root "$PWD" --inspect-only --verify-assets \
  --firmware-root /lib/firmware \
  --experimental-npu-dpr --acknowledge-unverified-dpr
```

预期：expected_cases=79、six firmware SHA/size均匹配、sdk_linked=true、全部registered=true、ready_for_run=true。
inspect返回0只表示完成报告，请检查errors数组为空；不会初始化设备、加载BIN、启动DMA或创建输出目录。
显式授权参数不是NPU/DPR安全认证，所有硬件错误继续隔离且停止。

## 5. 一次完成79组合

不设置CPU频率/驱动，不自动清理旧lease。确认板端状态及内存/磁盘容量满足条件后，由用户手动执行：

```bash
cd /home/fmsh/experiment
mkdir -p runs
RUN="runs/calibration-$(date +%Y%m%d-%H%M%S)"
set -o pipefail
sudo ./bin/runtime_calibration_board_test --root "$PWD" --run --family all \
  --output "$PWD/$RUN" --firmware-root /lib/firmware \
  --experimental-npu-dpr --acknowledge-unverified-dpr \
  2>&1 | tee "$RUN.console.log"
STATUS=${PIPESTATUS[0]}
echo "CALIBRATION_EXIT=$STATUS RUN=$RUN"
if test -f "$RUN/samples.jsonl"; then
  sudo python3 tools/calibration_report.py --plan config/calibration/try9_runtime.json \
    --journal "$RUN/samples.jsonl" --output "$RUN/review"
fi
```

接受当前请求后Ctrl+C只停止新提交，等待当前硬件调用完成/超时并排空关闭；不要强杀进程或删除lease冒充恢复。
错误退出后保留failure.json、samples.jsonl、operations.jsonl及device/；不自动重新加载/重试或放宽硬件超时。
先看error_message及失败阶段，未知设备恢复状态不允许盲目继续。

## 6. 分任务与续测

--family支持SAR、HardEO、SoftEO、CONFIG、MODEL、all；--case可选择一个完整case_id。
单组合例如`--case 'CONFIG:r11:M2->ImageMake'`，箭头等字符必须用引号保护。
例如首轮仅测SAR（不是四任务联合运行）：

```bash
cd /home/fmsh/experiment
sudo ./bin/runtime_calibration_board_test --root "$PWD" --run --family SAR \
  --output "$PWD/runs/calibration-sar" \
  --experimental-npu-dpr --acknowledge-unverified-dpr
```

续测使用新runs归档，不覆盖原始数据。仅继承同一binary/plan/硬件清单/资产SHA下完整成功的1+3组合。
中断/失败的组合在用户显式恢复后重新预热并测1+3，不把残余有效样本与不同进程冷热状态混为一组。
新进程仍须通过原生lease/设备准入；`--acknowledge-device-ready`不清lease、不复位、不越过隔离。
如原生状态不允许重入，需要由用户按硬件恢复规程（必要时重启匹配Shell）准备后再续测。

```bash
cd /home/fmsh/experiment
sudo ./bin/runtime_calibration_board_test --root "$PWD" --run --family all \
  --resume-from "$PWD/runs/calibration-sar" --acknowledge-device-ready \
  --output "$PWD/runs/calibration-resumed" \
  --experimental-npu-dpr --acknowledge-unverified-dpr
sudo python3 tools/calibration_report.py --plan config/calibration/try9_runtime.json \
  --journal runs/calibration-resumed/samples.jsonl --output runs/calibration-resumed/review
```

## 7. 判据、计时和结果回传

完整首次运行期望316条成功样本（79×(1+3)），但这不是当前已获得的板测结果。
execution_report.json应success=true、failed_cases为空；review/calibration_status.json应sample_coverage_complete=true。
每个节点校验真实状态/帧数/Buffer有效性；所有源RM必须READY且config匹配，再测目标操作。
同RM复用走CONFIG Worker只读排空/身份检查，不实际DPR、不占Rec，统计reuse_check_us；不能把它当作真实加载样本。
真实切换的device_api_us包含完整加载/恢复；分段configuration_load_call_us仅是加载调用窗口，不是纯配置传输时间。
CPU以processor_service_us为主要参数，设备以获得W3锁后device_api_us为主要参数；queue/shared_wait单列，避免RTA重复计入。
MODEL组合源推理不计时，目标Hard计上传+推理两个完整API之和，Soft计真实352上传+推理/回传API。
model_select_us为原activate/prepare_invocation操作，模型/Device初始化仅一次，另存device/init.json；不得用两次推理差值冒充切换开销。
review/parameters.json使用主线①parameter_classes/ns命名及经验裕量字段，57节点参数、18配置和4模型组合分开。
最小观测不是BCET，max+25%不是理论WCET；完整覆盖也需回传审核，不自动覆盖冻结RTA/映射或宣称硬实时保证。

```bash
cd /home/fmsh/experiment
# RUN保持本次实际目录，若重新登录请先恢复该变量。
sudo tar -czf "$RUN.results.tar.gz" "$RUN" "$RUN.console.log"
sha256sum "$RUN.results.tar.gz" > "$RUN.results.tar.gz.sha256"
# SSH方式，在Ubuntu执行（路径替换为板端打印的实际RUN）：
# scp fmsh@BOARD_IP:/home/fmsh/experiment/runs/calibration-*.results.tar.gz* \
#   /mnt/hgfs/ubuntu_share/experiment4.5.3/board/
```

SD方式复制结果包和SHA到SD卡可读分区，sync后由用户安全卸载；Ubuntu放到现有共享board目录。
不删原始结果、lease、设备日志，不擅自启动并发、四任务周期或900秒实验。
