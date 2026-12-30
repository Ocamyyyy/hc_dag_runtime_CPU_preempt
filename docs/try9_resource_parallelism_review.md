# TRY9资源级互斥审查：双RP最低目标被当前路由合同阻塞

## 2026-12-30新RTL复核已更新此结论

下面保留早期审计过程，不再作为候选协议的最终否决依据。Windows提供的匹配TRY9复核已确认：
Guard2可保RP0运行并屏蔽其输出valid；RP1接收端input_done/字计数可支持候选交接。
软件已提供固定NMS/FFT＋ImageMake分阶段接口和独立板测入口，尚未板测通过。
最新说明、边界与命令见`dual_rp_handoff_board_commands.md`；旧串行路径不变。
没有新增DMA、Router、FIFO或硬件寄存器，不将Guard2停靠时长作为计算并行时间。

## 结论与本轮边界

基线：r18已通过的真实NPU版本（当前提交e5b8031）。本轮没有删除任何Runtime、Registry、
Session、Guard、缓存或SDK保护，没有改变DAG、固定映射、预算、RTA和调度方法。
**本轮没有实现或宣称实现双RP计算并行。先报告实际硬件协议阻塞，不继续无效地拆外层锁。**

找到并本地化的TRY9接口合同有比“共享一个Session”更直接的限制：

- `references/hardware/try9_resources/TRY9_B_FULLRM_HARDWARE_INTERFACE.md:70`：只有一个DMA，
  route0/1互斥，不支持两个RP并发提交DMA，也没有RP0→RP1串联。
- 同文件`:106`：切路由前完成旧DMA和RM输出、确认CDC无残余；边界valid/idle不能替代算法完成。
- 同文件`:793`：切route要求两个RP idle；非目标RP状态保留是驻留合同，不是单DMA并发合同。
- 同文件`:39`：ImageMake的Writer经PS HP2输出，确实与S2MM不同；但这不解除上述route切换条件。
- 同文件`:989`记录上游Router RTL路径与SHA；本轮未取得与实际TRY9绑定的RTL/BD原件，
  不将发布文档的引用冒充本地独立RTL验证。

六份D_native BIN的文件名、大小、SHA与现有`formal_joint_try9.json`逐项匹配。
原始文档/清单从RPTest只读复制到本仓库，其SHA与来源在`w3_resource_constraints.json`中记录。
不要求用户重新校验BOOT，不修改或打包位流，不改静态Shell。

## 修改前后资源矩阵

H=物理共享资源/发布协议要求；S=现有软件保护；E=仅已有显式受控实验窗口。
本轮修改前后运行时约束相同；新增机器可读审计合同，不是假装已经替换全局锁的资源管理实现。

| 操作组合 | 必要资源/冲突 | 当前额外保护 | 目前结果 |
|---|---|---|---|
| RP0 FFT/NMS 与 RP1 M2 | H：同一MM2S、S2MM、Router，切换要求双RP idle | S：W3 Session、arena、GPIO/mailbox | 不支持同时流式执行；帧间交接只能时分复用 |
| RP0 FFT/NMS 与 RP1 ImageMake | H：同一MM2S/Router；ImageMake输出是独立Writer | S：全局clean/cache_device/active及整池同步 | 输入/旧RM输出未排空不能切路由；Writer后台重叠未获合同授权 |
| 同一RP计算与DPR | H：目标RP/Guard | S：全局排空 | 必须互斥 |
| 两RP同时DPR | H：唯一Rec | S：共享GPIO/快照 | 必须互斥 |
| 非目标RP计算与DPR | 目标隔离可能局部独立，但需证明共享通路不受影响 | S：dag_shared_ready全局DMA/Writer/邮箱排空、控制shadow | 尚未开放；不能改名成独立域即声称可并行 |
| FPGA 与 NPU上传/回传 | AXI DMA HP0与CDMA HP1物理不同 | S：同一PS arena缓存所有权、W3 command/lease、Session | 默认完整API串行；不能将S说成物理单总线 |
| RP0 FFT 与 NPU独立计算 | 独立PL DDR/NPU核；FFT仍独占AXI DMA/Router及PS arena | E：已实现RUN后窗口，SDK/CDMA前重新收回 | 仅已有fft-npu-window条件下可试；不是任意RP/NPU并行 |
| 两NPU模型 | H：一个NPU核、Device/MMU和INPUT消费身份 | S：单NPU Worker/Session turn | 非抢占串行，双驻留不等于双核 |
| CPU私有计算 与 设备 | Buffer重叠读写才有数据冲突 | 现有区间租约及真实W3协议各自保护 | 已可异步执行，不退回整Buffer锁 |

## 阶段生命周期与不能提前释放的原因

1. 数据/参数准备：普通私有CPU Buffer不需要RP执行权；现有BufferLease按区间申请。
   但物理u-dma-buf staging并不是同一种Buffer，不能由文件区间不重叠推导其缓存所有权独立。
2. DMA输入：FFT/NMS/M2/ImageMake共同占用MM2S/Router。`dma_wait`检查本次IOC和长度；
   MM2S结束不是旧RM输出已空的证明。
3. 内部计算与输出：FFT/M2通过同一路由回S2MM，必须保持目标route；没有另一路标识的返回缓冲协议。
   ImageMake确有独立Writer，但当前控制协议未允许在RP1仍busy/Writer排空前切到RP0。
4. Writer：必须保持到frame_done、accepted=done、outstanding=0、最后AXI B及稳定快照。
   不能把MM2S IOC当Writer完成，也不能提前复位/关闭writer取得表面并行。
5. 缓存与释放：`linux_w3.c:cache_sync`实际写offset=0、size=arena.used，使用单一cache_device。
   即使硬件能开放某个Writer尾段，仍需具体范围/缓存行所有权，以及sysfs描述符更新的短临界区。

### 对应源码

- `src/runtime/formal_runtime.cpp:formal_dispatch`：serial_device_domain和Job级INPUT租约；
  在控制线程拒绝冲突，不让Soft请求在底层锁前无界排队。
- `src/backend/execution_registry.cpp:ExecutionRegistry::try_acquire_domain`：注册域令牌也是一层保护。
- `src/applications/eo.cpp:EoSession::Impl::execute/configure`：mutex、NpuTurn、整API保护；
  已有FFT帧边界handoff会交出Session，再在NPU真实RUN窗口进入，并保留route identity核查。
- `vendor/dagtest/imagemake/image_hw.c:im_frame`：MM2S提交→MM2S完成→Writer最后B/快照→cache回CPU；
  没有中途释放路由的API，途中还修改共享Protocol、gate、clean、active和input_drained。
- `vendor/dagtest/dag/shared_device.c:route/dag_shared_ready`：全局DMA、Writer、GPIO、command和cache条件。
- `vendor/dagtest/dag/shared_rp_protocol.c:fft_init`及`vendor/dagtest/imagemake/protocol.c:cfg/control`：
  RP0模式与RP1序列共享shadow，邮箱低/高响应需完整原子事务，不能只给寄存器写加独立短锁。
- `vendor/dagtest/hw/provider.c`：provider_mutex串行SDK回调；进入/退出真实计算窗口有epoch、
  clear和INPUT验证，不可泛化为任意SDK调用都能与另一个Worker并发。
- `vendor/dagtest/hw/transport.c:w3_transport`：CDMA使用独立硬件，但修改同一command、pending、cache和完成代次。
- `vendor/dagtest/dag/shared_dfx_transport.c:dag_shared_load_partial`：PR前排空和Writer last-B条件保留。

## 发给主线④的最小复核需求

不要求重新设计算子或擅自改Vivado。先请核对：

1. 当前与六份D_native匹配的Router RTL/BD是否仍要求两RP idle；如不是，请给出匹配版本和修订合同。
2. 若要允许ImageMake Writer尾段与RP0重叠，需明确哪个可读状态证明RP1输入/CDC已完全消费、
   Router可安全提交，而Writer/桥仍可独立继续到最后B。还需规定如何保持run/stream/writer/gpio shadow。
   现有合同没有该授权，软件不能自行推测。
3. FFT/M2若需真正同时计算，而非轮流执行完整帧，需独立输入/回传DMA与路由，或有可证明的
   每RP缓存/自主启动/输出身份协议。仅在帧边界换锁不会增加物理通路。
4. 明确非目标RP运行时DPR对静态Router、Writer、CDC及共享GPIO的保留条件。

以上回复前不提供A/B危险并行开关，不用新的诊断循环反复测试已知不合法的切换。
主线①现阶段应按当前serial完整API约束解释r18数据；新并行资源模型必须经过实现、定向板测和RTA复核。
`w3_resource_constraints.json`描述真实现状和阻塞项，不被偷偷加载为新的调度策略或宣称新RTA证明。

## 构建、部署与手动检查

本轮仅增加证据、审计合同、只读检查工具及主机回归，没有新的板端计算程序。
保留既有`formal_joint_board_test`和`fft_npu_overlap_board_test`；不另写第二套DMA/Backend。

Ubuntu：

```bash
cmake -S . -B build/host/soft_overrun_gcc10
cmake --build build/host/soft_overrun_gcc10 -j1
ctest --test-dir build/host/soft_overrun_gcc10 --output-on-failure
cmake -S . -B build/aarch64/soft_overrun_m1
cmake --build build/aarch64/soft_overrun_m1 --target formal_joint_board_test fft_npu_overlap_board_test runtime_calibration_board_test -j1
```

审计增量包`try9_resource_constraints_audit.tar.gz`覆盖已有r18，**不替换任何板端二进制，也不意味着并行功能已完成**。
无需为了安装或只读检查重启，不触碰lease和历史runs：

```bash
cd /home/fmsh/experiment
mkdir -p runs
sha256sum -c try9_resource_constraints_audit.tar.gz.sha256 &&
tar -xzf try9_resource_constraints_audit.tar.gz --strip-components=1 -C /home/fmsh/experiment &&
sha256sum -c SHA256SUMS > runs/resource-audit-install-check.log 2>&1
python3 tools/inspect_w3_resources.py --root "$PWD" > runs/w3-resource-audit.json
echo "AUDIT_RC=$?"
```

检查只读源证据，不访问MMIO/sysfs，也不声称检查了板端当前硬件状态。
`--stage A`或`--stage B`返回3，明确说明合同阻塞；这不是失败的硬件试验。

阶段C已有真实验证入口（**不是本轮新增能力，不要求用户重复先前未改版本**）。
仅用户决定开展新定向试验时，必须先完全断电再上电，准备既有固件/flags，不删除lease：

```bash
cd /home/fmsh/experiment
RUN=runs/fft-npu-controlled-$(date +%Y%m%d-%H%M%S)
./bin/fft_npu_overlap_board_test --root "$PWD" --inspect-only --mode overlap --frames 8 --firmware-root /lib/firmware
```

仅预检查通过、用户显式确认风险并决定执行后，才手动执行：

```bash
./bin/fft_npu_overlap_board_test --root "$PWD" --run --mode overlap --frames 8 \
  --acknowledge-device-ready --acknowledge-unverified-npu-fpga \
  --firmware-root /lib/firmware --output "$RUN" > "$RUN.console.log" 2>&1
echo "RC=$? OUTPUT=$RUN"
cat "$RUN/result.json"
```

该入口验证真实DMA及当前RUN层进展并对照NPU结果，FFT数值策略仍按用户要求关闭。
未捕获证据应为INCONCLUSIVE；不得用API重叠代替硬件证据，不自动重试。
阶段D的四任务单Job命令继续见`docs/r18_real_npu_comparison.md`，不重复运行未修改的r18来充当双RP验收。
