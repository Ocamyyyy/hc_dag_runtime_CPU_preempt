# 4.5.3 四任务单Job：完整部署与运行命令

当前部署包：`runtime_calibration_try9-r2.tar.gz`。
共享位置：`/mnt/hgfs/ubuntu_share/experiment4.5.3/`，同目录提供`.sha256`文件。
运行源码版本以包内`PACKAGE_STATUS.json`为准；Worker、反馈扩展及全面标定的验收边界见`device_workers_calibration.md`。
当前优先执行79组合独立标定，完整指令见[runtime_calibration_board_commands.md](runtime_calibration_board_commands.md)。
本页保留四任务运行入口说明，独立标定完成前不要直接启动联合或周期性实验；没有声称79组合已经实测通过。

## 使用范围

- Ubuntu源码工程：`/home/fmsh/hc_dag_runtime_CPU_preempt`。
- 共享交付位置：`/mnt/hgfs/ubuntu_share/experiment4.5.3/`，只放压缩包和同名SHA文件，不再新建部署子目录。
- 板端唯一安装目录：`/home/fmsh/experiment`。压缩包也放在此目录，覆盖解压，不创建版本化安装目录。
- 测试固定使用 **SAR ReferenceReplay**、TRY9、QHA/91834映射`72ee495fa78ee209`，四任务各一个Job。
- 本文对应已提交的保守兼容入口（`CONSERVATIVE_COMPATIBLE`），不是尚未验收的反馈/余量回收开发版。
- 先修复并验证首轮回传中的CSA Batch入口问题再生成新包；不要重复运行已知有缺陷的17c7ca5旧包。
- 旧实验进程必须已退出；覆盖安装不代表硬件恢复，不删除lease，不自动复位、重试或清理受保护Buffer。

本文仅提供人工操作命令。编写、阅读或校验本文不会在开发板执行这些命令。
ReferenceReplay仍执行真实CPU/FPGA计算和DMA，仅隔离前驱数值错误传播，不是SAR成像数值验收。

## 1. Ubuntu构建与打包（已有新包时跳过）

先按`docs/repository_assets.md`恢复仓库内部SDK、模型和数据。不得跨仓库链接。
正式组包要求源代码已经提交且工作树干净，未验证的开发中修改不应进入板端包。

```bash
cd /home/fmsh/hc_dag_runtime_CPU_preempt
git status --short
test -z "$(git status --porcelain)" || { echo "停止：先核对并验证未提交修改"; exit 1; }

cmake -S . -B build/host/stage8-recovered \
  -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF || exit 1
cmake --build build/host/stage8-recovered -j1 || exit 1
ctest --test-dir build/host/stage8-recovered --output-on-failure || exit 1

cmake -S . -B build/stage8-board-recovered \
  -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
  -DHC_BUILD_EO_DEVICE=ON -DHC_BUILD_HOST_TESTS=OFF || exit 1
cmake --build build/stage8-board-recovered -j1 || exit 1

STAGING="$(mktemp -d "$PWD/build/package.XXXXXX")" || exit 1
python3 tools/prepare_formal_joint_package.py \
  --build build/stage8-board-recovered \
  --output "$STAGING/formal_joint_board_package" \
  --hardware-manifest config/hardware/formal_joint_try9.json \
  --firmware-mode external || exit 1
(cd "$STAGING/formal_joint_board_package" && sha256sum -c SHA256SUMS) || exit 1

REV="$(git rev-parse --short HEAD)"
PKG=runtime_calibration_try9-r2.tar.gz
test ! -e "build/$PKG" || { echo "同名包已存在，先核对，不能静默覆盖"; exit 1; }
tar -czf "build/$PKG" -C "$STAGING" formal_joint_board_package || exit 1
(cd build && sha256sum "$PKG" > "$PKG.sha256") || exit 1
(cd build && sha256sum -c "$PKG.sha256") || exit 1

SHARE=/mnt/hgfs/ubuntu_share/experiment4.5.3
test -d "$SHARE" || exit 1
cp -n "build/$PKG" "build/$PKG.sha256" "$SHARE/" || exit 1
cmp "build/$PKG" "$SHARE/$PKG" || exit 1
cmp "build/$PKG.sha256" "$SHARE/$PKG.sha256" || exit 1
(cd "$SHARE" && sha256sum -c "$PKG.sha256") || exit 1
echo "部署包：$PKG"
```

这里只在忽略的`build/`下建立组包临时目录，板端和共享交付目录保持固定。
external模式不把BIN放入包，仍完整部署程序、库、两个模型、输入和ReferenceReplay数据。
`deployment_assets_complete=true`不代表板端`/lib/firmware`已经核验通过。

## 2. 将部署包传到板端固定目录

以下PKG已填写本次实际交付文件名，不要选择旧的已知缺陷包。

### 方式A：Ubuntu中SD卡已挂载

```bash
PKG=runtime_calibration_try9-r2.tar.gz
cd /mnt/hgfs/ubuntu_share/experiment4.5.3
sha256sum -c "$PKG.sha256" || exit 1
mountpoint -q /media/fmsh/EXT4 || { echo "请先确认SD卡挂载位置"; exit 1; }
sudo mkdir -p /media/fmsh/EXT4/home/fmsh/experiment
sudo cp "$PKG" "$PKG.sha256" /media/fmsh/EXT4/home/fmsh/experiment/ || exit 1
(cd /media/fmsh/EXT4/home/fmsh/experiment && sha256sum -c "$PKG.sha256") || exit 1
sync
cd /
```

由用户安全弹出SD卡；若设备忙，先处理占用，不强拔。然后使用匹配的TRY9静态设计启动板端。

### 方式B：SSH可用时

```bash
PKG=runtime_calibration_try9-r2.tar.gz
BOARD=请替换为开发板IP
cd /mnt/hgfs/ubuntu_share/experiment4.5.3
ssh "fmsh@$BOARD" 'mkdir -p /home/fmsh/experiment'
scp "$PKG" "$PKG.sha256" "fmsh@$BOARD:/home/fmsh/experiment/"
```

## 3. 板端覆盖解压

板端操作使用Bash。以下假设以fmsh登录且具备sudo；已经是root则不需要再次sudo。
先确认旧实验确实结束；若有受保护现场尚待处理，不通过新目录绕过保护。

```bash
bash
cd /home/fmsh/experiment
PKG=runtime_calibration_try9-r2.tar.gz
sha256sum -c "$PKG.sha256" || exit 1

if pgrep -f '(^|/)formal_joint_board_test([[:space:]]|$)'; then
  echo "旧实验进程仍在运行，停止覆盖安装"
  exit 1
fi

sudo tar -xzf "$PKG" --strip-components=1 -C /home/fmsh/experiment || exit 1
sha256sum -c SHA256SUMS || exit 1
cat PACKAGE_STATUS.json
```

当前交付包具有单层顶级目录`formal_joint_board_package/`，故使用`--strip-components=1`。
不使用`rm -rf`、`tar --recursive-unlink`或同步删除；保留原有`runs/`、结果包和lease。
不要在程序运行期间覆盖二进制、库、模型、配置或数据。

## 4. 每次启动后：SD卡位流准备及flags设置

**以下是用户手动执行的系统写操作，不属于只读预检查。**
确认SD卡VFAT分区确实是`/dev/mmcblk0p1`且六份TRY9 D_native BIN位于其根目录。
如果设备路径或目录不同，先核对，不盲目执行。此步骤必须在SDK/设备初始化及任务释放之前完成。

先在板端进入root Bash，再执行你给出的准备命令：

```bash
sudo -i /bin/bash

mkdir -p /mnt /lib/firmware

mountpoint -q /mnt || mount -t vfat /dev/mmcblk0p1 /mnt
mountpoint -q /lib/firmware || mount -t tmpfs none /lib/firmware

cp /mnt/rp0_inst_*_partial.bin /mnt/rp1_inst_*_partial.bin /lib/firmware/ || exit 1

ls -lh /lib/firmware/*_partial.bin
sha256sum /lib/firmware/*_partial.bin

echo 1 > /sys/class/fpga_manager/fpga0/flags
cat /sys/class/fpga_manager/fpga0/flags
cat /sys/class/fpga_manager/fpga0/state

exit
```

不要在现有实验或NPU Session运行中再次复制固件或写flags。
若`/mnt`已挂载，需要确认它就是目标SD分区；`mountpoint`仅证明有挂载，不证明来源正确。
tmpfs不是永久存储，重启后通常需要重新准备BIN和flags。
同名复制可能覆盖`/lib/firmware`已有文件，因此必须在实验前确认源文件属于本次TRY9发布。
后面的预检查会按固定清单重新核对五份所需BIN的名称、大小和SHA，不通过修改清单接受错版文件。

需要的五份文件：

```text
rp0_inst_rm_fft_partial.bin
rp0_inst_rm_nms_partial.bin
rp0_inst_rm_bypass_partial.bin
rp1_inst_rp1_imagemake_partial.bin
rp1_inst_rp1_bypass_partial.bin
```

第六份M2可以复制并保留，但当前QHA映射不使用。
**复制BIN和设置flags不等于把RM加载进RP。** 不在这里手工写`firmware`节点轮流加载RM。
实际CONFIG由既有运行时经共享Rec、RP状态机及Driver发起：计时前初始化Bypass，计时后按节点需求DPR。
运行时不重复挂载、复制BIN或写flags。初始静态配置仍由用户确认是TRY9 FFT+ImageMake，不部署BOOT。

## 5. 板端只读预检查

确认已退出第4步root Bash，回到fmsh用户；以下各步骤在同一Bash终端执行。

```bash
cd /home/fmsh/experiment
unset LD_PRELOAD LD_AUDIT
sudo env LD_LIBRARY_PATH="$PWD/lib" ./bin/formal_joint_board_test \
  --root "$PWD" --inspect-only --single-job --verify-assets \
  --sar-mode ReferenceReplay \
  --hardware-manifest config/hardware/formal_joint_try9.json \
  --firmware-mode external --firmware-root /lib/firmware \
  --experimental-npu-dpr --acknowledge-unverified-dpr \
  > preflight.json 2> preflight.stderr.log
PREFLIGHT_RC=$?
echo "preflight_exit=$PREFLIGHT_RC"
cat preflight.stderr.log
test "$PREFLIGHT_RC" -eq 0 || exit 1
python3 - <<'PY'
import json
report = json.load(open('preflight.json'))
print(json.dumps(report, indent=2, ensure_ascii=False))
assert report['ready_for_run'], report.get('preflight_errors')
assert report['sar_mode'] == 'ReferenceReplay'
assert report['timing_mode'] == 'CONSERVATIVE_COMPATIBLE', '未验收的开发模式不能按此兼容实验流程运行'
assert report['deployment']['mapping_id'] == '72ee495fa78ee209'
assert report['scheduled_computation_nodes'] == 51
print('PREFLIGHT_PASS')
PY
```

只有退出码0且PREFLIGHT_PASS才继续。此步骤不初始化Device、不DPR、不启动DMA。
确认CPU0/1计算、CPU2控制/设备及CPU3写盘可用，Manager state为operating、flags为1。
NPU/DPR授权参数仅表示用户允许未认证实验，不是并发安全或实际配置传输重叠证明。

## 6. 四任务单Job真实运行（SAR固定ReferenceReplay）

运行会真实初始化设备、两个驻留NPU模型并进行DPR及DMA计算。
运行前确认此前日志已回传；固定根目录不变，`runs/`内按实验身份区分数据，避免覆盖历史结果。

```bash
cd /home/fmsh/experiment
RUN="$PWD/runs/try9-reference-$(date +%Y%m%d-%H%M%S)"
test ! -e "$RUN" || { echo "本次运行目录已存在，请核对时间与历史结果"; exit 1; }
printf '%s\n' "$RUN" > last-run-path.txt
set -o pipefail
sudo env LD_LIBRARY_PATH="$PWD/lib" ./bin/formal_joint_board_test \
  --root "$PWD" --run --single-job --sar-mode ReferenceReplay \
  --hardware-manifest config/hardware/formal_joint_try9.json \
  --firmware-mode external --firmware-root /lib/firmware \
  --experimental-npu-dpr --acknowledge-unverified-dpr \
  --timeout-ms 180000 --output "$RUN" 2>&1 | tee joint-console.log
RUN_RC=${PIPESTATUS[0]}
echo "experiment_exit=$RUN_RC" | tee joint-exit.txt
```

Hard EO与SAR在0ms释放，Soft EO1在7300ms、Soft EO2在14800ms各释放一次，共4个Job/51节点。
保持原周期、截止期及未来预留，180000ms是总实验超时，不是放宽Hard截止期。
不要运行900秒实验；不要加入自动重试或自行替换映射。
取消时按一次Ctrl+C，等待已接受请求收敛，不强杀或断电。

## 7. 检查、CSV导出及结果打包

失败也执行本节保存错误；缺少summary或不完整Trace必须报告失败，不伪造CSV或完成状态。

```bash
cd /home/fmsh/experiment
RUN="$(cat last-run-path.txt)"
cat joint-exit.txt
if [ -f "$RUN/summary.json" ]; then python3 -m json.tool "$RUN/summary.json"; fi
set -o pipefail
python3 tools/check_formal_joint_results.py "$RUN" 2>&1 | tee joint-check.json
CHECK_RC=${PIPESTATUS[0]}
echo "result_check_exit=$CHECK_RC" | tee joint-check-exit.txt

python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/csv" > trace-export.log 2>&1
EXPORT_RC=$?
echo "trace_export_exit=$EXPORT_RC" | tee trace-export-exit.txt
cat trace-export.log

FILES=(preflight.json preflight.stderr.log last-run-path.txt joint-console.log
       joint-exit.txt joint-check.json joint-check-exit.txt trace-export.log trace-export-exit.txt)
if [ -d "$RUN" ]; then FILES+=("${RUN#$PWD/}"); fi
RESULT="joint-results-$(date +%Y%m%d-%H%M%S).tar.gz"
test ! -e "$RESULT" || exit 1
sudo tar -czf "$RESULT" "${FILES[@]}" || exit 1
sudo chown "$(id -u):$(id -g)" "$RESULT"
sha256sum "$RESULT" > "$RESULT.sha256"
sha256sum -c "$RESULT.sha256"
ls -lh "$RESULT" "$RESULT.sha256"
```

本节假定板端交互式Bash未启用`set -e`：预期失败的检查命令仍需继续归档错误。
若手动启用了`set -e`，开始归档前先执行`set +e`。
检查脚本通过、51节点完成、Hard无Miss、必要DPR/模型事件及Trace完整，才可报告运行时里程碑通过。
保留所有lease与失败现场；不能将ReferenceReplay完成写成完整SAR数值验收通过。

## 8. 结果回传

SSH可用时，在Ubuntu中执行（替换IP和实际结果文件名）：

```bash
BOARD=请替换为开发板IP
RESULT=请替换为实际joint-results文件名.tar.gz
cd /mnt/hgfs/ubuntu_share/experiment4.5.3/board
test ! -e "$RESULT" && test ! -e "$RESULT.sha256" || exit 1
scp "fmsh@$BOARD:/home/fmsh/experiment/$RESULT" \
    "fmsh@$BOARD:/home/fmsh/experiment/$RESULT.sha256" .
sha256sum -c "$RESULT.sha256"
```

无SSH则由用户关机、安全取出SD卡，在Ubuntu挂载后复制：

```bash
RESULT=请替换为实际joint-results文件名.tar.gz
cd /mnt/hgfs/ubuntu_share/experiment4.5.3/board
test ! -e "$RESULT" && test ! -e "$RESULT.sha256" || exit 1
cp "/media/fmsh/EXT4/home/fmsh/experiment/$RESULT" \
   "/media/fmsh/EXT4/home/fmsh/experiment/$RESULT.sha256" .
sha256sum -c "$RESULT.sha256"
```

部署压缩包在共享4.5.3根目录，原始结果继续放现有`board/`；不增加版本化共享目录。
