# SAR 31节点输入回放（不是结果回放）

## 实际实现与适用范围

`build_sar_task`在原30节点CSA实现上增加真实CPU `S11_Merge`，与正式合同的31节点、
36条边一致；旧`build_csa_task/bind_csa_payloads`保留兼容。两个数据模式使用**同一份**
任务图、映射、CpuBackend/FpgaBackend和原CsaFpgaDeviceDriver，只有输入绑定不同。
没有改FFT/M2算法、寄存器时序、DMA/缓存同步、调度策略、Vivado或位流。

- Normal：实际S2输出→S3→…→实际S10输出→S11。
- ReferenceReplay：仍先真实执行并成功完成前驱，后继才可提交；计算输入改为冻结的
  对应前驱输出。每个节点仍真实计算，所有输出写入独立的新Job文件。
- 回放缓存从不产生ExecutionResult、CONFIG事件或调用advance_dag；设备/CPU失败
  仍失败Job，不会因为参考输入VALID而继续推进。
- S11复用本仓库既有`csa_layout_transform_fds`，以零padding几何执行完整列→行归并。
  它与DAGTest `rtcal/src/sar_cpu.c::rt_s11`具有相同无损排列，未另写FFT或DMA实现。
  新增CPU逻辑功能号220；不注册不存在的FPGA S11。

**当前完整正式在线调度/双RP动态Driver仍未接完**（见stage7_progress.md）。本扩展不
绕过已有Session/DPR隔离门禁，也不把旧静态CSA驱动冒称为双RP动态驱动。
现有板端入口可人工验证静态CSA profile的真实SAR链；未来动态驱动沿用同一Payload。
数据模式不决定是否CONFIG、复用RM或是否接纳Soft，不修改这些模块的行为。

## 参考材料及完整索引

数据采用独立包而非Git二进制：先按`docs/repository_assets.md`恢复sar与sar-reference组。
以下清单/来源说明保留在版本库；实际bin及可再生成的frames.csv只保留在本地或资产包。

`config/applications/csa/references/manifest.json`记录19份完整资产，31个节点的输入/
输出切片、Batch SHA、独立CPU FFT参考、系数/增益切片。
`frames.csv`记录**49,384行**，包括每个矩阵帧的节点、Batch、全局帧号、文件、字节偏移、
长度和SHA256。固定输入/系数/gain的node_id表示消费者；阶段输出表示生产者。
局部帧号为全局帧号减去Batch起点。S4/S8/S11是单个全局节点，其CSV帧指数据行/列，
不是新增DAG节点或多次完成事件。矩阵连续存储+切片索引，避免复制成数万小文件。

| 资产 | 数量/布局 | 来源 |
|---|---|---|
| S2_input、phase1/2/3、gains | 5份，原data/sar复用 | 已冻结RADARSAT-1输入、Q1.15相位及LE u32增益 |
| S2、S3、S8、S9、S10 | 各3000列×2048 complex IQ16 | 历史已接受定点/CModel数据，不是当前DPR输出 |
| S4、S5、S6、S7 | 各2048行×4096 complex IQ16 | 冻结B4/B5/B6参考；S4左右各548补零 |
| S2/5/7/10_CPU_math | 4份独立CPU数学RNE输出 | 已有DAGTest long-double参考；**不是FPGA bit-exact输出** |
| S11_Merge | 2048行×3000 complex IQ16 | 仅对可信S10做无损列→行重排，没有调用FFT或硬件 |

S3读取未经Gain24处理的S2，再由真实算子乘24，避免双倍增益；S7保持Gain32；
S10保持冻结逐列增益。新31节点板端入口关闭额外peak_safe变体，两种模式一致。
S4/S8均使用完整前驱矩阵，S11输入是四个S10 Batch对应的完整列矩阵。
CPU和FPGA算术参考保持分离，不能将各独立节点参考拼成“任意混合链数值等价证明”。

来源索引完整副本`SOURCE_INPUTS.json`的SHA：
`e2659dfc50a6c51bb89bc607b7b5c32e21fe975aac98ee13b90dc8bc1551cf96`。
`SOURCE_ACCEPTED_STAGE_CONTRACT.json`保存原已接受阶段SHA；准备工具对S2至S10
逐项交叉核对该合同，不能仅凭当前目录下某份新输出与自填SHA就将其登记为可信参考。
`SOURCE_S2_RECOVERY.md`记录历史S2冻结SHA、六次完整运行、外部验收及拒绝CPU数学
S2替代定点S2的证据。其历史READY/PENDING状态没有被本程序升级为当前板测PASS。
数据的使用/再分发权限仍需项目所有者确认。

准备工具仅供一次性只读外部来源拷贝，本仓库配置/编译/运行均不依赖外部仓库：

```bash
python3 tools/prepare_sar_references.py --source-root /home/fmsh/DAGTest \
  --source-index-sha256 e2659dfc50a6c51bb89bc607b7b5c32e21fe975aac98ee13b90dc8bc1551cf96
```

已有资产逐文件核对；不匹配拒绝覆盖。没有用当前异常FFT输出生成任何参考，
没有重跑完整CSA、MATLAB、图像质量或检测精度实验。

## Buffer与计时

`SarReferenceData::load(manifest,data_root)`在实验前逐文件验SHA并复制到Linux memfd，
再次验SHA后施加WRITE/GROW/SHRINK/SEAL密封。加载14份运行输入，共364,392,160字节
（约347.5MiB）；S11期望输出及CPU数学输出不进入运行输入缓存。

- `job_view()`为每个Job保留独立FD/租约包装，底层只读页可复用，实际输出文件不可复用。
- `BufferStorage::from_sealed_file/write`及BufferLease共同拒绝参考缓存作为可写输出。
- Replay另保留`InvocationPayload::lifetime_dependencies`实际前驱Buffer只读租约，
  **不读其数值**。因此原有Actual Buffer有效性、生命周期与保守的整Buffer冲突约束
  不因回放而被绕过；数据就绪不能替代DAG就绪。
- 原DMA仍先从Payload读取输入，再走原设备Buffer、缓存同步和完成检测。密封不是
  DMA/IOMMU安全证明；设备超时/错误仍隔离实际DMA/输出并保留设备恢复门禁。
- 只读缓存不直接作为DMA目的地址；硬件失败不会把它充当“恢复后的实际输出”。

预加载不在Job/节点计时内，打印REFERENCE_PRELOAD；绑定在释放前完成，记录
job_reference_binding_us（**每Job一次，不能按31个节点重复求和**）。
submit_call_us单独记录提交/租约开销。实际CPU服务时间、Backend墙钟、真实DMA包络
和结果反馈计时范围不减去复制/准备时间，不将整体DMA/FFT时间伪称纯FFT IP时间。

memfd已预加载但**没有mlock**，pinned=false；不能据此宣称压力下无swap/page fault。
板端需先检查内存余量、锁页额度和真实数据驻留条件；不得在内存不足时静默改为逐节点
从SD读取。参考缓存、每Job输出、SDK及共享DDR均需纳入正式实验的内存/干扰审计。

## 构建与本机验证

```bash
cmake -S . -B build/host -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host -j1
ctest --test-dir build/host --output-on-failure --timeout 30
# 额外一次实际资产/内存预加载检查及真实CPU S11布局验证，不启动FFT或FPGA：
./build/host/sar_reference_replay_test "$PWD" --verify-assets

cmake -S . -B build -DHC_BUILD_HOST_TESTS=OFF -DHC_BUILD_EO_DEVICE=ON \
  -DCMAKE_C_COMPILER=/usr/bin/aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/aarch64-linux-gnu-g++
cmake --build build -j1
```

EO_DEVICE=ON需要先恢复独立eo-sdk包。普通源码构建及默认七项C++回归不读取完整SAR包；
`--verify-assets`是恢复数据后才手动执行的额外验收，不属于默认CTest。

新增主机测试在validation/host，控制测试中的门控Backend明确标为HOST_INTERFACE_ONLY，
不链接进板端验收替代硬件。测试以真实CPU加法区分实际/参考输入，用独立CPU barrier
确认已就绪参考不会提前释放后继；失败时参考存在也不能完成Job。完整资产检查另外
通过同一个CpuBackend执行真实S11，不作完整SAR或FPGA数值验收。

### 本次实际验证（2026-12-28）

- 普通CTest：7/7通过，0.22s，保留原有算子、Backend、Runtime及正式算法内核回归。
- sar_reference_replay、runtime_release、sar_eo_runtime各连续20次通过，共60次，0.80s。
- ASan+UBSan：7/7通过，1.27s；detect_leaks=0，不宣称完成泄漏认证。
- 完整14份输入验SHA并密封预加载364,392,160字节；本机一次preload_us=14554094。
  该时间只是当前虚拟机数据加载测量，不是板端实时上界或节点执行时间。
- 真实CpuBackend执行完整S11布局，输出SHA匹配独立的可信S10无损排列参考；
  没有启动FFT、FPGA、DMA或板端程序。
- AArch64原四个板端目标及只读调度检查器均编译链接成功；运行时板端程序的
  RPATH=$ORIGIN/../lib，部署不依赖虚拟机源码目录。
- 主机门控测试后端仅用于证明事件/Buffer行为，不代表真实FPGA完成或成像验收。

## 板端手动入口（本轮没有上板运行）

部署包`build/sar_reference_package/`包含AArch64程序、内部库、config及数据；
内部可用硬链接节省虚拟机空间，但**没有外部软链接/挂载运行依赖**。复制到SD后
是独立文件，先检查SD空间及SHA，再sync/退出目录并安全卸载相关分区。

```bash
# 虚拟机：仅复制，不运行AArch64程序；或使用scp -r传输相同包
sudo mkdir -p /media/fmsh/EXT4/home/fmsh/hc_sar_reference_board
sudo cp -a build/sar_reference_package/. /media/fmsh/EXT4/home/fmsh/hc_sar_reference_board/
sudo chown -R 1000:1000 /media/fmsh/EXT4/home/fmsh/hc_sar_reference_board
# 在该目录sha256sum -c SHA256SUMS后sync；退出目录再按实际挂载分区卸载
```

以下**只能由用户在开发板执行**，必须先确认静态设计/profile、输入与当前系统匹配。
本入口不是正式三任务双RP联合调度入口，不得在任意动态Shell上盲用csa-static确认。

```bash
cd /home/fmsh/hc_sar_reference_board
sha256sum -c SHA256SUMS
free -h; ulimit -l
./bin/sar_eo_runtime_board_test --inspect-only --application sar \
  --topology config/runtime/measured_three_core.conf \
  --timing config/applications/sar_reference_runtime.conf \
  --sar-data-mode ReferenceReplay --sar-reference-manifest config/applications/csa/references/manifest.json

mkdir -p logs
set -o pipefail
# M1是真实CPU/静态FPGA路径；先确认csa-static，不会自动加载位流
sudo ./bin/sar_eo_runtime_board_test --run --application sar --sar-mapping M1 \
  --topology config/runtime/measured_three_core.conf \
  --timing config/applications/sar_reference_runtime.conf \
  --sar-data-mode ReferenceReplay \
  --sar-reference-manifest config/applications/csa/references/manifest.json \
  --sar-reference-root data --confirm-profile csa-static --output logs/replay-001 \
  2>&1 | tee logs/replay-001.log
```

Normal对照使用完全相同参数，只将数据模式改成Normal、输出改成新的logs/normal-001。
同样提供参考manifest可保持预加载内存条件相同；Normal仍消费实际中间输出。
M3是实际CPU路径，不启动FPGA；M2是已有另一静态FPGA映射。两个数据模式均不改变映射。

验收看实际NODE/JOB SUMMARY及`runtime-trace.jsonl`：31节点真实完成、失败不推进，
输入来源/偏移/manifest SHA、实际Backend、开始结束/CPU核、设备状态均可追踪。
CONFIG/RM载入/复用由实际Backend负责，回放不制造CONFIG事件；当前静态路径无DPR，
字段rp/config=-1不能被描述成已展示动态重配置。完整动态RM事件导出仍随正式集成推进。
ReferenceReplay Job完成只证明该次真实执行/控制闭环完成，**不证明端到端SAR数值正确**。
Normal同样不会在常规调度期间偷偷运行黄金对比，最终成像验收另行执行。
