# 4.5.3 四任务实际反馈运行入口

## 范围与验收状态

本轮不运行板端实验。现有79组独立标定不等于51节点联合调度验收，
也不等于并发、数值、WCET或可变时长Hard-Safe理论证明。
旧QHA/91834冻结合同保持原样；不得替换其中执行预算后继续使用旧RTA。
新的部署必须通过manifest外部SHA固定、文件完整性、参数逐节点匹配检查。
当前仓库携带的旧v2部署不能通过新标定预算检查，这是明确的部署阻塞，
不是无条件拒绝所有 `--run`。新的兼容schema完整合同接入后无需修改执行代码。

## 数据与运行边界

- `config/calibration/parameters_for_reanalysis.json` 保存本轮统计候选，ns单位。
- `validate_reserved_demands()` 按已声明node_aliases、资源和应用比对
  `proposed_scheduling_demand_ns`；只向上取整一次，不再次增加25%。
- CPU动态选核的统一节点预算使用两个合法核预算的最大值。
- FPGA节点另比对目标RM的DPR预算。旧映射/RTA不能与新预算混用。
- 新冻结目录、manifest SHA、RTA、路径余量、周期和Offset整体加载。
  `expected_manifest_sha256` 必须来自主线①可信交接，不能以修改文件后自行
  重算SHA的方式绕过验收。

## 事件闭环和共享域

```text
周期释放(有限次数/窗口) → RuntimeManager → FormalScheduler
  → Dispatcher → CPU0/CPU1 或 CONFIG/RP0/RP1/NPU Worker(CPU2)
  → 完成/失败事件 → 身份校验 → 释放计算占用 → DAG推进 → 预测/路径账本
                       ↓
                CPU3有界异步Trace归档
```

`ACTUAL_FEEDBACK` 为板端默认，`--rm-reuse` 默认启用。
`--timing-mode CONSERVATIVE_COMPATIBLE --no-rm-reuse` 保留作对照。
实际模式不等待逻辑预算结束；完成量化最多延后至下一个模型tick，而非等待预算。

W3锁没有删除。正式入口开启单共享设备提交域：当前CONFIG/RP/NPU操作未结算时，
不向其他设备Worker累计排队；CPU仍可执行。预测器同步采用共享设备串行约束。
Hard InputUpload至NPU消费之间通过通用 `device_transaction=begin/end` 标签
保留Job级设备租约，避免另一个Job或Soft模型覆盖尚未消费的SDK INPUT。
租约出错后保持隔离，不自动重试。该保护不声称硬件天然不支持并行。

复用仍由ResidencyLedger、RPStateManager和配置白名单共同判断。物理模式通过
已有 `verify_residency_async()` 在CONFIG Worker检查，回调只投递独立驻留事件，
不发DPR、不占Rec、不推进DAG。确认耗时单列，并作为必要准备开销保留。
Soft首次驻留确认按原重配置预算保守预留；同一已接纳连续批次不重复退款。
这比完全免配置开销更保守，不能把软件确认当零成本。

## 双向账本与保护条件

CPU需求来自线程服务时间；设备与DPR最终需求来自取得共享锁后的完整API。
排队/锁等待分项保留，不把API前后的墙钟差直接当作执行需求。
运行中的设备提交后超预算先按占用滞后保守增量扣减，尚不能从Worker获得的
内部API进度不伪造；最终不自动退回未经证明的超扣部分。

- `PATH_OVERRUN_DEBIT` 按节点实例和执行/配置域累计最大超额，只扣新增部分。
- `record_saving()` 结算完成身份一次；重复回调不再结算。
- 正向回收只进入包含该节点且尚未完成的路径；按剩余需求包络限制信用。
- 已提交Soft扣减和未来Job预留不重置。路径之间、Job之间不转移余额。
- 超预算先暂停Soft；在途超预算未结算、永久故障门禁、负余额或剩余包络
  不通过时不恢复。结算后检查通过才记录 `SOFT_ADMISSION_RESTORED`。
- 安全包络保留原串行后备，并增加按优先级/资源的保守后备：高于或等于目标
  优先级的全部剩余/未来需求串行计入；较低优先级每个可能冲突节点按完整
  最大预留需求阻塞计入，包含CPU不透明调用和共享Rec。无关资源不再全部算作
  高优先级串行干扰。它仍可能很保守，且依赖预算确实覆盖执行需求、优先级提交
  和资源互斥这些条件；软件回归不是该规则的独立理论认证。
- 预测不可行时记录 `PREDICTION_INFEASIBLE` 并暂停Soft；不掩盖Deadline Miss。
  Hard剩余执行继续尝试完成，不能继续宣称原保证有效。

单Job模式为每流传入有限释放次数，不预留永远不会出现的后续Job。
周期模式保留窗口内所有已承诺及尚未材料化（包括迟到）的Hard释放预留。
窗口结束停止释放，排空已接纳任务，超时/取消停止释放并安全收敛。
每个周期Job使用独立目录和Buffer；Soft满队列只拒绝新Job。

## Trace及指标

`events.jsonl` 为相对实验epoch的微秒事件，保存初始/提交预测、实际节点、
抢占/恢复、资源、队列及账本。`epoch.json` 提供绝对单调时钟epoch。
旁路 `RUN.fpga_events.jsonl` 采用有界CPU3异步归档，绝对时间减epoch后对齐；
初始化Bypass事件单列在epoch之前，不计Job响应时间。
两类归档都有 `.status.json`，丢失/失败导致本次实验失败并停止新释放。
控制循环无状态变化时不重复导出完整预测；CPU服务按模型tick合并同值通知。

运行结束后：

```bash
python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/plots"
```

输出nodes/jobs/resources/logical_resources/ledger/soft_queues等CSV和summary。
节点 `certified_saving_us` 来自实际 `PATH_RECLAIM`，取该节点单条受影响路径上
的最大信用，不把多路径信用相加为全局预算。逐路径ledger才是准入账本依据。
summary含各流响应时间、吞吐量以及第一次成功交付之后的时间平均AoI；
第一次交付之前AoI未知，不假设为零。没有数值验收或板级功耗推断。

## 构建

```bash
cmake -S . -B build/host/joint_feedback_clean -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host/joint_feedback_clean -j1
ctest --test-dir build/host/joint_feedback_clean --output-on-failure
cmake -S . -B build/stage8-board-recovered -DCMAKE_SYSTEM_NAME=Linux \
  -DCMAKE_SYSTEM_PROCESSOR=aarch64 -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ -DHC_BUILD_EO_DEVICE=ON -DHC_BUILD_HOST_TESTS=OFF
cmake --build build/stage8-board-recovered -j1
```

## 覆盖安装

增量包覆盖已部署的r4完整资产环境。包不含模型、SAR数据、BIN和历史runs。
确认旧实验进程退出；板端目录固定，不重新创建或挂载。

```bash
cd /home/fmsh/experiment
mkdir -p runs
cp /mnt/formal_joint_try9-feedback-r5.tar.gz .
cp /mnt/formal_joint_try9-feedback-r5.tar.gz.sha256 .
sha256sum -c formal_joint_try9-feedback-r5.tar.gz.sha256 &&
tar -xzf formal_joint_try9-feedback-r5.tar.gz --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/feedback-r5-install-check.log 2>&1
```

## 接入主线①新冻结合同后手动运行

先将完整新合同放到 `references/chapter4/` 的约定目录。复制现有
`config/runtime/formal_single_job.json` 为 `formal_joint_new_freeze.json`，
只更改 `deployment_package` 和 `expected_manifest_sha256` 为实际交接值。
不得只改映射或复制新执行预算到旧runtime_interface。
参数合同也应绑定主线①最终采用的同一套参数；若仍采用本次候选快照，无需重复加裕量。

用户事先完成位流复制、flags=1及匹配TRY9初始环境准备。

```bash
cd /home/fmsh/experiment
RUN="runs/joint-single-$(date +%Y%m%d-%H%M%S)"
./bin/formal_joint_board_test --root "$PWD" --inspect-only --verify-assets \
  --configuration config/runtime/formal_joint_new_freeze.json \
  --hardware-manifest config/hardware/formal_joint_try9.json --firmware-mode external \
  --firmware-root /lib/firmware --single-job --sar-mode ReferenceReplay \
  --timing-mode ACTUAL_FEEDBACK --rm-reuse \
  --experimental-npu-dpr --acknowledge-unverified-dpr > "$RUN.precheck.json"
python3 - "$RUN.precheck.json" <<'PY'
import json,sys
report=json.load(open(sys.argv[1]))
assert report['ready_for_run'], report['preflight_errors']
assert report['calibration_budget_match']
print('PRECHECK_PASS')
PY
```

仅预检查通过后在同一终端手动执行：

```bash
set -o pipefail
./bin/formal_joint_board_test --root "$PWD" --run --single-job \
  --configuration config/runtime/formal_joint_new_freeze.json \
  --hardware-manifest config/hardware/formal_joint_try9.json --firmware-mode external \
  --firmware-root /lib/firmware --sar-mode ReferenceReplay --timing-mode ACTUAL_FEEDBACK \
  --rm-reuse --experimental-npu-dpr --acknowledge-unverified-dpr \
  --timeout-ms 600000 --output "$PWD/$RUN" 2>&1 | tee -i "$RUN.console.log"
STATUS=${PIPESTATUS[0]}; echo "JOINT_EXIT=$STATUS RUN=$RUN"
python3 tools/export_runtime_trace.py "$RUN/events.jsonl" "$RUN/plots"
tar -czf "$RUN.results.tar.gz" "$RUN" "$RUN.console.log" "$RUN.precheck.json" \
  "$RUN.fpga_events.jsonl" "$RUN.fpga_events.jsonl.status.json"
sha256sum "$RUN.results.tar.gz" > "$RUN.results.tar.gz.sha256"
```

周期实验只在单Job通过、新合同允许的窗口确认后由用户手动启动。
使用相同参数，将 `--single-job` 替换为 `--periodic --window-ms 900001`，
设置 `--timeout-ms 1200000`，使用新的runs输出身份。没有自动执行入口。

## 功能验收矩阵

| 功能 | 代码 | 软件/硬件边界 |
|---|---|---|
| ns预留预算、外部SHA完整部署 | model/scheduling_contract、frozen_deployment | 不修改旧RTA；等待新冻结交接 |
| 实际完成、路径双向记账及恢复门禁 | scheduling/formal_scheduler、feedback_envelope | 保守软件条件；无新理论安全认证 |
| CPU/RP/NPU提交与租约 | runtime/formal_runtime、dispatcher | W3未拆除；实际控制延迟需板测 |
| 异步RM确认、CONFIG/SUBMIT分离 | Dispatcher、FpgaBackend、既有Driver | 不伪造DPR或计算完成 |
| 四任务单Job/周期独立上下文 | test/formal_joint_board_test、runtime/experiment | 51节点板测由用户执行 |
| 有界Trace/有界在线状态 | trace_archive、formal_runtime、export_runtime_trace | 丢失显式失败；不等于无丢失板测通过 |

仍需真实联合验收：51节点全部完成、Hard无违例、双模型租约跨Job正确、
复用/实际DPR、路径反馈、无未结算请求、Trace完整以及最终新映射的周期性表现。
