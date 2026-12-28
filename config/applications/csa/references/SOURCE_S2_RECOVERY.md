# S2 完整历史定点基线恢复与 12 项解阻

2026-12-27。结论：已找到并导入符合当前正式 DAG 的完整历史 S2 输出，无需 Windows MATLAB 补生成。材料由 46/58 更新为 58/58 READY；当前硬件功能/性能状态仍为 PENDING。本轮未执行板端计算或 DPR。

## 来源和验收证据

选取源文件：

```
/mnt/hgfs/ubuntu_share/FFTTest_UserSpace/run/calibration-002/trial001/M2/s2_mixed.bin
```

calibration-002 下 M1/M2 各三次，共六个完整 S2 输出，均为 24,576,000 字节，SHA256 完全一致。另有 run/csa/s2_actual_column_major.bin 逐字节身份一致，作为旁证。

冻结 S2 输出 SHA256：

```
7e57c2d6b40d6e7d4f9bbbb043017c90b7db0e1fdb9539d59a23068dbb483984
```

该 SHA 同时匹配：

- B4 Gain24 manifest 的 source.b3_s2_actual（Gain24 在 S2 之后引入，S2 保持原样）；
- 当前 csa_runtime.json 的 accepted_stage_sha256.s2；
- 六次运行的完整输出文件、输出 SHA 清单，以及 trace 中 accepted_match=true / golden_used_as_input=false 的 S2 身份；
- 三 mapping 九次运行外部验收 CSV 中对应的 execution_pass、numeric_pass、image_pass、board_pass 和 all_stage_sha_match 均为 1。

B4 生成 manifest 的原状态是 OFFLINE_REFERENCE_READY_BOARD_NOT_RUN，板端 trace 自身的数值验收字段也不能替代外部验收。因此，本次按“冻结身份 + 完整历史文件 + 六次完整运行 + 后续外部验收”建立复用依据，没有把原 manifest 的 NOT_RUN 改成 PASS。

run/m3-safe-001/s2_mixed.bin 的 SHA 为 1e54122fef4d987e70270201a43e0aa64da5154393a62b90fa3bb0453e48aa14，属于不同的 CPU 数学结果，已明确排除。未读取当前 DPR 失败输出作为参考，也没有重新计算或复制单列生成 S2。

## 与当前合同逐项比对

|项目|核查结果|
|---|---|
|数据源|参考工程、历史部署数据和 DAGTest 当前 S2 输入文件 SHA 均为 63456507de09d90d0a95f56f4221bbb5ca83e706fcddddde7e8e16ecb3608775|
|运行配置|历史共享配置文件与当前参考配置 SHA 相同；六次 DAG_START 的 config_sha256 与该文件一致|
|S2 FFT|2048 点、正向、mode_sel=1、config_tdata=0x0D550B|
|定点缩放|XFFT convergent、schedule=0x6AA、总右移 11 位，即 1/2048；保留实际分级定点输出|
|输出顺序|natural；方位维连续、列帧优先|
|格式|每个复数 4 B，小端 int16 I 然后 int16 Q；等价 IQ32 的低 16 位 I、高 16 位 Q|
|完整尺寸|2048 方位采样 × 3000 距离列 × 4 B = 24,576,000 B|
|Batch|原有四个连续 750 列 Batch；六次历史 NODE_SUBMIT 的范围、帧数及字节偏移与当前正式 DAG 一致|
|S3 接口|接收未经 Gain24 的 S2 原始输出，由 S3 节点自行执行冻结 Gain24，再加载同列 phase1 Q1.15 系数|

格式中第 (az,rg) 个复数的零基字节偏移为 4×(rg×2048+az)。没有转置、重采样、重标度或重新划分 Batch。

## 已交付数据

完整文件：board/sar/data/S2.bin。四个切片：

|节点及对应消费者|列范围（左闭右开）|完整矩阵内字节偏移|切片字节数|文件|
|---|---|---|---|---|
|S2_0 → S3_0|[0,750)|0|6,144,000|board/sar/data/batches/S2_0.bin|
|S2_1 → S3_1|[750,1500)|6,144,000|6,144,000|board/sar/data/batches/S2_1.bin|
|S2_2 → S3_2|[1500,2250)|12,288,000|6,144,000|board/sar/data/batches/S2_2.bin|
|S2_3 → S3_3|[2250,3000)|18,432,000|6,144,000|board/sar/data/batches/S2_3.bin|

每片都与完整矩阵对应区间逐字节相等，按顺序拼接后等于完整文件，且四片 SHA 互不相同。完整 SHA 清单见 sar/contracts/s2_batches.json；机器可读来源、拒绝候选和验收证据见 sar/evidence/S2_RECOVERY.json，部署包同步包含这些文件。

板端执行接口继续读取完整矩阵并按原 DAG byte_offset 取片，切片文件用于独立数据交付、审计和后续接口接入。不要把单片路径直接替换到要求完整矩阵的 C CLI 参数中；非零 Batch 的偏移合同保持不变。

S2 FPGA 的 golden 指向完整历史 S2，S3 CPU/FPGA 的 input 指向同一原始 S2。没有把已乘 Gain24 的历史 s3_gain24_input_column_major.bin 当作 S3 原始输入，避免重复乘 24；该文件只用其既有冻结 SHA 作格式/阶段旁证。

## 离线验证和状态

141 项离线检查通过，包含所有 30 个 CPU 节点完整 Batch 的功能检查；新增 S3_0..3 使用恢复的输入、节点内 Gain24、phase1 系数和原 B4 S3 黄金输出，四个 Batch 全部严格逐字节通过。S2 FPGA 的四片黄金数据只作离线身份检查，没有以主机测试代替板端数值验收。

恢复程序逐字段比较原先 46 个 READY 入口，确认其输入、黄金、系数、增益、规模和状态没有改变。补齐的 12 项为 S2_0..3 FPGA 四项及 S3_0..3 CPU/FPGA 八项。所有 58 项 data_ready=true，计时状态仍为 PENDING；已知异构返回 FFT 的 BLOCKED_NUMERIC 限制保持原样。

sar/recover_s2.py 提供可重复的只读审计和导入流程；sar/prepare_inputs.py 在后续运行时会保留通过冻结 SHA 检查的已导入 S2。初始 inputs.json 和 46/58 清单保留作历史证据。没有生成新的当前板测时间或更改既有数值基线。

## 部署和人工测试

新版部署包 sar-dag-v1-s2-try9b.tar.gz 保留旧包，不覆盖旧包归档。先检查并列出补齐节点计划：

```bash
cd /home/fmsh/DAGTest
sha256sum -c sar-dag-v1-s2-try9b.tar.gz.sha256
tar -xzf sar-dag-v1-s2-try9b.tar.gz
python3 board/sar/run.py --check
python3 board/sar/run.py --node S2_0 --resource fpga
python3 board/sar/run.py --node S3_0 --resource cpu
python3 board/sar/run.py --node S3_0 --resource fpga
```

上述计划命令均不访问 FPGA。CPU 手动测试示例：

```bash
python3 board/sar/run.py --node S3_0 --resource cpu --warmup 2 --repeat 20 --execute
```

FPGA S2 仍要求原 fft-resident 完整诊断启动和既有准入；FPGA S3 要求原 m2-native 启动及 M2 初始化。每条独立 FPGA 命令遵守全新完整启动、租约及失败即停规则。完整命令见 SAR_DAG_CALIBRATION.md，本次仅补材料，不改变 DPR 运行能力声明。
