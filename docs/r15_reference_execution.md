# r15：EO参考中间结果驱动与有界Trace归档

## 实验边界

沿用现有五层结构、正式四RM单Job合同、51节点、固定映射和实际完成反馈。
不修改主线①调度/RTA算法、冻结预算、位流或79组历史标定。
当前仅准备四任务各一个Job；本轮没有运行硬件或周期实验。

新增`--eo-mode Normal|ReferenceReplay`，默认Normal，SAR仍单独由`--sar-mode`控制。
ReferenceReplay仍逐节点执行真实CPU算子、FPGA事务及双模型NPU，所有实际输出独立可写；
只把后继输入绑定到已验证参考，不用参考输出伪造Backend成功或省略DMA。
该模式不作为EO/SAR端到端数值验收或新的硬实时安全认证。

## 参考数据及增量复用

清单位于`config/applications/eo_reference.json`，包括固定图片、模型JSON/RAW、
原始三头C32输出、输入张量、宽帧及SHA256/长度；仅适用于Hard test1 640×640及Soft case-A 352×640。
两个Soft流共享同一只读参考，Job状态、实际执行输出及Buffer租约保持独立。

原始三头来自RPTest已核验的TRY9双模型A→B→A回传包：
`0ae9d50b0c1f0fb389d1b4c709670e8c1596c0f2b96730763eb224a59ac84ae8`。
九份新增BIN位于独立资产路径`data/eo/replay/`，不提交Git；资产组为`eo-reference`。
Hard输入回读与现有`test1.host-cast.c4`逐字节一致；Soft输入回读与原case-A tensor一致，JPEG也相同。
本次仅离线核验已有证据，没有重新运行推理或计算黄金数值。

| 节点输入 | ReferenceReplay来源 |
|---|---|
| Hard ImageMake上下半帧 | 已冻结test1 RGB对应半帧 |
| Hard Join / InputUpload | 已验证Hard输入张量的半帧 / 完整视图 |
| Hard NPU | **本Job真实InputUpload产生的活租约token，不回放旧token** |
| Hard Decode | B1原始三头输出 |
| Hard NMS | 用既有真实CPU Decode在初始化阶段从B1三头推导并封存 |
| Soft Prepare / ImageMake / NPU | 固定JPEG、原case-A wide、A1输入回读 |
| Soft Decode | A1原始三头输出 |
| Soft NMS / Result | 既有CPU Decode及class-aware mask算子初始化阶段推导并封存 |

实现集中复用`src/applications/eo.cpp`中的`EoReferenceData`和现有算子，不新增应用调度循环。
静态文件以SHA核验的只读文件Buffer共享；派生候选/mask仅初始化一次，以密封memfd共享。
不为每个Job复制完整参考矩阵。所有派生工作在实验epoch之前，明确不是DAG节点执行。
每个实际DAG节点仍通过对应Backend/Worker计算；未改DMA/Router/缓存同步协议。

输入文件读取仍可能进入完整节点API，不能隐去；设备侧参考读取记录为
`component_reference_input_read_us`。全Job引用绑定耗时只在根节点记录
`eo_job_reference_binding_us`，不要按节点重复累加。CPU需求仍使用实际线程服务时间。
现有经验预算不会因引用参考数据而自动调小。

## 计算完成、依赖与物理释放

新增的是既有`ExecutionProgress`中的`COMPUTE_COMPLETE`，不是第二次完成回调。
NPU必须先通过原`eo_done`的真实完成/epoch/缓存/CDMA代数/错误及控制器健康检查，才发进度事件。
它的边界包含必需输出回传，不冒充纯NPU计算时长。随后仍执行原trace检查、lease fsync/rename及错误检查。

| 事件 | Normal | ReferenceReplay |
|---|---|---|
| COMPUTE_COMPLETE | 记录，不提前推进 | 校验身份和只读后继输入后可激活后继 |
| NODE_READY | 最终完成后 | 可早于生产者物理释放；标记参考来源 |
| 最终Backend回调 | 释放资源、完成节点 | 同样是唯一物理完成/失败结算点 |
| JOB_COMPLETE | 所有节点真实完成 | 同样等待所有已接受请求收尾，不以参考就绪冒充完成 |

CPU和FPGA保留原完整完成边界，尤其不省略MM2S/S2MM、DMA完成、接口排空和输出同步。
NPU新增早就绪点在原安全检查之后、同步持久化之前；租约持久化**没有删除或改为不检查错误**。
后继CPU使用独立只读参考，可在收尾期间运行；相同NPU、共享保护域及真实输出Buffer仍占用。
如收尾随后失败，即使后继已计算，也将Job判失败，保留在途请求并排空，不报告完整成功。

Runtime仍是唯一依赖推进者，设备线程只投递事件。不依赖NodeInstance裸指针。
去重依据request/job/node/resource；早就绪不增加物理完成节点数，最终回调不再次递减前驱。
Job及Buffer直到已接受请求全部结算后才释放。

Hard预测表可以标记计算依赖已满足，但物理尾部继续作为固定资源占用保留。
收尾期间不提交新的设备动作、不认证新增时间信用；CPU仍按原优先级和可抢占规则派发。
收尾结束后，以完整真实API需求结算正/负反馈，再恢复正常准入，不提前退款、不重复回收。
这是一条保守的参考实验保护，不宣称已完成尾部占用下的最优并行或新的RTA证明。

## r14溢出修复

r14约15.3秒停止，Trace队列4096条满并丢失41条，不是已证明的设备死锁。
M2完整API3295.486ms，其中lease fsync2148.650ms，真正firmware sysfs写入89.296ms。
这些分项不能混为纯配置口传输，也不能据此删除必需的持久化。

r15归档线程每批最多256条/约256KiB写入，保持原顺序、完整JSON行及最终fsync和错误检查。
主运行Trace采用16384条/16MiB有界容量，另有最多一个有界写出批次，不在控制线程等待磁盘。
CPU服务快照按10ms采样并保留最终快照；每次服务反馈和超预算扣减仍照常处理。
抢占/恢复、提交、完成、路径账本、初始预测和提交预测不省略。
重规划/调度开销摘要减少服务tick触发的重复记录，实际调用次数/累计/最大耗时继续保留。
所有路径扣减、回收和承诺账本事件逐条保留，不通过静默丢弃它们维持实验。
若磁盘仍长时间阻塞超过有界容量，仍明确报Trace不完整并停止，而不是伪称完整。

## Trace和CSV

`tools/export_runtime_trace.py`导出新增字段：

- `eo_mode`、`eo_reference_manifest_sha256`、`eo_reference_inputs`（Buffer格式/范围/来源SHA）。
- `ready_us`、`compute_complete_us`、`physical_resource_release_us`，相对同一实验epoch。
- `backend_resource_release_monotonic_us`：Backend归还资源的观测点。
- `physical_resource_release_monotonic_us`：Runtime收到最终结果后的可用点，可能晚于Backend。
- `device_api_us`和回调/控制处理延迟仍分别记录；Job响应时间等待物理结算。

物理设备采样继续在`device/formal_device.jsonl`，保留RUN、层计数、真实FFT DMA及fsync等分项。
NPU RUN区间与API重叠不是纯计算并行证明，仍需当前实例的硬件进展证据。

## 安装与冷启动

软件验证：主机CTest 39/39通过（8.37秒）；6项协议/反馈/归档/参考回归各连续20次，
共120/120通过（25.60秒）。包含真实CPU算术的早就绪/物理占用分离、尾部失败、重复进度、
拒绝回调、只读共享及8000条并发归档完整性测试。AArch64全部目标编译链接通过。
主机另核验16项参考资产并确认未执行硬件；这些不等于板端51节点或新模式数值验收。
新增九份资产总计6384640字节；派生候选/mask密封数据约1.12MiB，跨Job共享。

增量包：`formal_joint_try9-eo-reference-r15.tar.gz`及同名`.sha256`，直接放共享根目录。
覆盖已安装r14，不重复创建工程目录，不覆盖历史runs或lease：

```bash
cd /home/fmsh/experiment
mkdir -p runs
PKG=formal_joint_try9-eo-reference-r15.tar.gz
sha256sum -c "$PKG.sha256" &&
tar -xzf "$PKG" --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/r15-install-check.log 2>&1
echo "INSTALL_RC=$?"
```

要求返回0。**每次硬件测试前必须完整断电冷启动**，普通reboot不代替该要求。
旧进程已退出后执行`sync; poweroff`，再由用户断电、上电，按原流程准备六份TRY9固件及flags=1。
不要删除lease、重复跑上一次受保护现场，或在同一启动中先跑其他硬件测试。
本包不挂载、不复制位流、不写flags。

## 四任务各一个Job

首轮保留原冻结Offset，不使用r14的定向相位修改；在Bash执行：

```bash
cd /home/fmsh/experiment
RUN=runs/r15-four-reference-$(date +%Y%m%d-%H%M%S)
BIN="$PWD/bin/formal_joint_board_test"
set -- --root "$PWD" --single-job \
  --sar-mode ReferenceReplay --eo-mode ReferenceReplay \
  --sar-reference-storage file --timing-mode ACTUAL_FEEDBACK --rm-reuse \
  --device-mode fft-npu-window --acknowledge-unverified-compute-window \
  --hardware-manifest config/hardware/formal_joint_try9.json \
  --firmware-mode external --firmware-root /lib/firmware \
  --experimental-npu-dpr --acknowledge-unverified-dpr \
  --timeout-ms 300000 --output "$RUN"
if "$BIN" "$@" --inspect-only --verify-assets > "$RUN.preflight.json" 2> "$RUN.preflight.err"; then
  "$BIN" "$@" --run 2>&1 | tee -i "$RUN.console.log"
  RC=${PIPESTATUS[0]}
  echo "$RC" > "$RUN.exit-code"
  echo "RUN_RC=$RC OUTPUT=$RUN"
else
  echo PREFLIGHT_FAILED
  cat "$RUN.preflight.json" "$RUN.preflight.err"
fi
```

Normal对照需另一次冷启动，把`--eo-mode`改为Normal。
SAR是否Normal独立选择；当前建议继续ReferenceReplay，不混称完整SAR数值验收。
不要执行周期实验或重新标定79组参数。

## 导出和回传

```bash
python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/csv" \
  --device-log "$RUN/device/formal_device.jsonl"
OUT="${RUN}.logs.tar.gz"
find "$RUN" -type f ! -name '*.bin' ! -name '*.jpg' ! -name '*.png' -print0 > "$RUN.return-files"
find runs -maxdepth 1 -type f -name "$(basename "$RUN").*" \
  ! -name '*.tar.gz' ! -name '*.sha256' -print0 >> "$RUN.return-files"
tar --null -czf "$OUT" --files-from="$RUN.return-files"
sha256sum "$OUT" > "$OUT.sha256"
echo "RESULT=$OUT"
```

先回传日志包和SHA，保留原始实际输出及失败现场。
若归档状态不完整，CSV工具会拒绝把它当成完整实验；仍应回传原始日志，不修改状态文件绕过检查。
