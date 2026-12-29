# 四任务真实单Job实验

完整操作命令以 [4.5.3部署与运行命令](chapter453_deployment_commands.md) 为准：
板端固定 `/home/fmsh/experiment` 覆盖安装、启动后手动准备BIN与flags、SAR固定ReferenceReplay。
首轮真实回传失败情况及修复边界见 [回传复核](chapter453_board_review_20230302.md)。

## 状态与边界

`formal_joint_board_test --run --single-job` 已实际调用 `run_formal_experiment`，不再无条件拒绝。
QHA/91834、mapping_id=72ee495fa78ee209、四个原周期/Deadline/Offset与未来预留不变；
首轮仅释放8+31+6+6=51节点。默认 ReferenceReplay、CONSERVATIVE_COMPATIBLE；
没有启用认证余量回收或Hard配置复用，没有修改FormalScheduler/RTA。

这是可手动启动的实验软件，不是板级验收或硬实时安全证明。首轮真实联合板测未通过，不能报告51节点验收完成。
初始完整配置由用户确认为TRY9 FFT+ImageMake；不读取、校验或部署BOOT文件。
默认外部固件模式：部分位流由用户在板端准备至 `/lib/firmware/`，不复制进源码仓库或部署包。
Ubuntu缺少BIN不阻塞组包；板端在任务集启动前核对五份所需BIN的名称、大小、SHA，不混用TRY13资产。
预准备文件不等于提前将所有RM依次加载；执行期间仍按调度请求真实DPR。

## 实际结构

```mermaid
flowchart TB
  CFG["v2冻结合同 / QHA映射 / 31-36、8-8、6-5 / 独立Buffer"] --> R
  R["ReleaseTimer: 每任务一次<br/>RuntimeManager / FormalScheduler / Dispatcher"] --> CPU
  R --> FPGA
  R --> NPU
  CPU["原CpuBackend + CpuWorker 0/1<br/>私有EO上下文 / CSA与Soft真实CPU算子 / 安全点"]
  FPGA["原FpgaBackend / RPStateManager<br/>独立CONFIG与SUBMIT / 共享Rec"] --> DRIVER
  NPU["原NpuBackend<br/>Hard640 / Soft352"] --> DRIVER
  DRIVER["原EoDeviceDriver<br/>CPU2四Worker: CONFIG/RP0/RP1/NPU<br/>有界队列 / 一个物理会话 / W3保护仍保留"] --> HW
  HW["原W3 DMA/CDMA/PS allocator + 双驻留SDK<br/>RP0 FFT或NMS / RP1 ImageMake / FPGA Manager"]
  CPU & HW --> EVENTS["实际完成 / 数据可见 / 失败隔离<br/>逻辑预算释放 / 预测及路径账本 / Trace写盘CPU3"]
  EVENTS --> R
```

- 不并排初始化旧静态CSA Driver与EO Driver：CSA `csa_fpga_execute_frame` 的硬件回调
  绑定同一W3硬件会话，保留原增益、帧、方向和长度合同。每Batch重新选路/配置FFT模式，
  不是每节点无条件复位DMA。所有帧及输出同步成功才返回完成。
- 352 ImageMake复用原ImageMake控制链及最大352行一次分配的Buffer；320半帧用独立视图。
  采用已验证352均值128、比例1016、B/G/R/0输入与14080个Writer事务判据。
- CONFIG复用RPTest目标排空、隔离、Manager写入、状态检查和非目标保持检查；
  RP1恢复run/kind/Writer；RP0释放目标复位，清除FFT模式缓存并重置NMS ARM记账。
  FFT模式配置/NMS ARM在下一次真实SUBMIT进行。CONFIG不推进DAG。
- 四个设备Worker独立派发，但EoSession/W3全局状态仍通过工程锁串行保护DMA/CDMA/Router/配置/模型操作，
  **不表示硬件天然不能并行**，也不证明DPR与NPU计算重叠。排队及额外阻塞可能造成预算超限；
  保留原超限/Soft暂停机制，不承诺本轮板测必然全部通过。
- Hard CPU调用独立Job的CPU-only原节点API，不再持有硬件Session mutex计算或让控制线程算节点；
  Soft两流拥有独立JPEG/输出Buffer。CPU使用真实行/帧安全点；OpenCV解码/resize、qsort仍有
  不可分割段，最长最坏界未认证，不能宣称完全满足理想CPU抢占模型。
- 双模型共享一个Device、两个驻留Session。Hard上传/Input租约与推理分开，Soft不能覆盖
  未消费Hard INPUT；三头真实回传后才成功。失败隔离，不自动复位/重试/删除lease。
- 初始化在计时前完成：用户手动准备位流及flags=1；程序只读确认flags，SDK/Buffer一次初始化、
  参考数据预加载、两次真实Bypass CONFIG及RP READY检查。外部模式从不复制固件、挂载SD卡/tmpfs或写flags。
- 退出先排空所有接受请求并归档，再沿RPTest的受保护退出方式跳过SDK全局析构；
  保留原Session/Buffer/lease，不声称物理free或全局排空。SIGINT停止新调度，等待在途API收敛。

## Ubuntu构建

先按 `docs/repository_assets.md` 恢复本仓库内SDK和数据；不跨仓库构建。

```sh
cmake -S . -B build/host/stage8-recovered -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host/stage8-recovered -j1
ctest --test-dir build/host/stage8-recovered --output-on-failure
cmake -S . -B build/stage8-board-recovered \
  -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
  -DHC_BUILD_EO_DEVICE=ON -DHC_BUILD_HOST_TESTS=OFF
cmake --build build/stage8-board-recovered -j1
```

可选本机AArch64 CPU-only验证（QEMU不是板测，不调用Device初始化/启动DMA）：

```sh
cmake --build build/stage8-board-recovered --target eo_cpu_adapter_check -j1
qemu-aarch64-static -L /usr/aarch64-linux-gnu \
  build/stage8-board-recovered/eo_cpu_adapter_check "$PWD/data/eo"
```

## 硬件与资产准备

`config/hardware/formal_joint_try9.json` 记录用户确认的初始FFT+ImageMake状态；
不要求BOOT文件或其SHA。五个D_native部分位流的大小/SHA逐项在该JSON中。
用户在板端手动挂载SD卡，将六份BIN复制到 `/lib/firmware/` 并设置Manager flags=1。
本次只检查/使用下面五份，M2可以留在该目录，不参与本次QHA映射。无需将这些文件复制到Ubuntu仓库：

```text
/lib/firmware/rp0_inst_rm_fft_partial.bin
/lib/firmware/rp0_inst_rm_nms_partial.bin
/lib/firmware/rp0_inst_rm_bypass_partial.bin
/lib/firmware/rp1_inst_rp1_imagemake_partial.bin
/lib/firmware/rp1_inst_rp1_bypass_partial.bin
```

运行还需要 `data/sar`、`data/sar_reference`、`data/eo`（含soft模型/输入），由独立资产包恢复。
打包工具复制并校验这些真实运行资产及已链接AArch64库；不要求板端拥有构建用静态SDK库。

本轮使用TRY9，不切换TRY13，也不根据BOOT文件自动判断版本。部分位流的兼容来源及SHA检查保留，
不通过修改SHA冒充兼容；原有冷启动/设备独占/MIG/Writer/GPIO检查保留。
不自动修改BOOT、设备树或驱动。为保持冻结合同，任务集计时前仍真实加载并确认两RP Bypass；
这与上电初始FFT+ImageMake是两个不同阶段，不能把初始FFT误记为Bypass。

## 生成部署包

```sh
python3 tools/prepare_formal_joint_package.py \
  --build build/stage8-board-recovered --output build/formal_joint_try9_external_package \
  --hardware-manifest config/hardware/formal_joint_try9.json --firmware-mode external
```

输出目录必须全新。默认external模式不查找或复制Ubuntu BIN，完整复制软件、库、模型及数据。
`PACKAGE_STATUS.json` 的 deployment_assets_complete=true 表示软件/数据齐全，
external_firmware_verification仍为REQUIRED_ON_BOARD_NOT_CHECKED_ON_HOST，不能冒充板端位流已通过。
仅保留显式 `--firmware-mode bundled` 的旧可选打包行为，本次不使用。

```sh
cd build/formal_joint_try9_external_package
sha256sum -c SHA256SUMS
cd ../..
# SSH方式：
ssh fmsh@BOARD 'mkdir -p /home/fmsh/experiment'
scp -r build/formal_joint_try9_external_package/. fmsh@BOARD:/home/fmsh/experiment/
# 或SD卡已由桌面挂载时（不创建新的mount或依赖虚拟机软链接）：
sudo mkdir -p /media/fmsh/EXT4/home/fmsh/experiment
sudo cp -a build/formal_joint_try9_external_package/. /media/fmsh/EXT4/home/fmsh/experiment/
sync
```

由用户安全卸载所有相关分区、弹出SD卡并在匹配的完整Shell冷启动板端；不要删除旧lease尝试绕过门禁。

## 板端只读预检查

```sh
cd /home/fmsh/experiment
sha256sum -c SHA256SUMS
cat PACKAGE_STATUS.json
unset LD_PRELOAD LD_AUDIT
sudo env LD_LIBRARY_PATH="$PWD/lib" ./bin/formal_joint_board_test \
  --root "$PWD" --inspect-only --single-job --sar-mode ReferenceReplay --verify-assets \
  --firmware-mode external --firmware-root /lib/firmware \
  --hardware-manifest config/hardware/formal_joint_try9.json \
  --experimental-npu-dpr --acknowledge-unverified-dpr \
  > preflight.json
python3 -c 'import json; r=json.load(open("preflight.json")); print(r["preflight_errors"]); assert r["ready_for_run"]'
```

授权参数在inspect模式也不会初始化设备或写Manager。确认CPU0/1计算、CPU2控制、CPU3写盘可用，
Manager operating、/dev/mem与/dev/udmabuf0权限就绪，且资产和51个绑定全部满足。

## 用户手动执行

部署约定更新：板端统一根目录为 `/home/fmsh/experiment`，压缩包也放在此处。
确认旧实验进程已退出后，使用 `tar -xzf 包名.tar.gz --strip-components=1 -C /home/fmsh/experiment`
覆盖安装（当前交付包具有单层顶级目录），随后 `cd /home/fmsh/experiment` 校验并运行。
不要创建新的版本化安装目录，不删除旧 `runs/`、lease或受保护Buffer现场。
共享目录只新增压缩包和SHA文件，部署说明与核对报告随包交付。

**仅在上述检查通过且确认硬件版本后由用户执行，程序会实际DPR和启动DMA/NPU：**

```sh
RUN="$PWD/runs/four-one-$(date +%Y%m%d-%H%M%S)"
set -o pipefail
sudo env LD_LIBRARY_PATH="$PWD/lib" ./bin/formal_joint_board_test \
  --root "$PWD" --run --single-job --sar-mode ReferenceReplay \
  --firmware-mode external --firmware-root /lib/firmware \
  --hardware-manifest config/hardware/formal_joint_try9.json \
  --experimental-npu-dpr --acknowledge-unverified-dpr \
  --timeout-ms 180000 --output "$RUN" 2>&1 | tee joint-console.log
echo "experiment_exit=$?"
python3 tools/check_formal_joint_results.py "$RUN" | tee joint-check.json
python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/csv"
tar -czf joint-results.tar.gz joint-console.log joint-check.json preflight.json "${RUN#$PWD/}"
```

输出失败时不自动重试：保留所有lease、输出和错误现场，由用户按硬件恢复流程处理。
Normal模式仅将命令中的sar-mode改为Normal；仍不是数值验收。

## 数据与验收

- `initialization.json`：标签/映射/SHA、初始化分项、时间基准、实际初始Bypass完成后才建立epoch。
- `events.jsonl` + status：预测初始/提交版本、实际与逻辑完成、CPU服务/抢占、资源、路径预算、未来预留。
- `platform_initialization.json`：双NPU初始化完成后两次实际初始Bypass配置的时间/READY状态，
  明确included_in_job_response=false，全部发生在实验epoch之前。
- `fpga_events.jsonl`：域0 CONFIG/域1计算，类型0 CONFIG/1 SUBMIT/2 COMPLETE/3 FAIL；
  phase=INITIALIZATION_DPR为两个初始Bypass，TASK_DPR为任务期间配置；后续ID可与Runtime事件关联。
- `device/init.json`、初始化hardware JSONL：一次Device和两个Session配置。
  `device/formal_device.jsonl`：真实配置恢复、逐帧DMA/FFT、模型选择及输出完成。
  使用原light日志开关抑制逐寄存器写盘，独立保留上述操作级记录并在每请求完成前检查flush；
  末行FORMAL_DEVICE_LOG_FINAL标记归档结束。DMA/FFT是整体时间，不是纯FFT IP延迟。
- `summary.json`：4 Job/51节点、Hard截止期、失败/超时、状态退休；检查工具还核对一次Hard640、
  两次Soft352、同Device/不同持久Session及实际Bypass/FFT/NMS/ImageMake加载记录。
- `csv`：nodes/jobs/resources/logical_resources/backends/ledger等，供4.5.3绘图。

只有真实板端返回4/51、无Hard Miss、Trace完整且检查工具通过，才能宣称该运行时里程碑通过。
ReferenceReplay不证明完整SAR数值正确性；模型切换记录不证明DPR/NPU计算重叠或安全认证。

## 本轮实际验证

最新外部固件适配：完整主机CTest **21/21，9.33s**（`build/external-firmware-final-ctest.log`），
AArch64全目标构建通过（`build/external-firmware-cross.log`）。新增外部文件临时目录验证覆盖
五份文件的SHA校验、损坏拒绝、只读不改mtime；不访问FPGA。
已生成完整软件/数据包 `build/formal_joint_try9_external_package/`，约569MiB，
42项运行资产538582403B及SDK运行库，**不含部分位流BIN**。包生成返回0，SHA清单通过；
PACKAGE_STATUS显式记录外部固件需板端核验，不把主机未核验的 `/lib/firmware` 记为已通过。
初始化DPR单独写入platform_initialization.json与INITIALIZATION_DPR事件，不计入Job响应。
本轮未启动板端实验。

- 完整主机CTest 21/21通过（`build/joint-final-ctest.log`，8.88s）；协议、实验DPR门禁、
  双模型策略各连续20次通过（`build/joint-repeat20.log`）。这些不是设备执行证据。
- AArch64全目标编译链接成功（`build/joint-final-cross.log`）。QEMU CPU-only实际
  Prepare/ImageMake/Join/NMS及私有CpuBackend路径通过（`build/joint-cpu-final.log`）。
- AArch64只读入口报告 SDK已链接、51个真实函数/资源绑定齐全；未访问设备。
- 软件/数据检查包在 `build/formal_joint_board_package_incomplete/`，约569MiB，已包含
  42项真实运行资产538582403B和运行库；这些历史检查包由本次external完整部署包替代，
  新包不含BIN，板端五份BIN仍须预检查。
- 未运行板端DPR、DMA、NPU或900秒实验；交付源码版本与工作树状态以部署包PACKAGE_STATUS.json为准。
