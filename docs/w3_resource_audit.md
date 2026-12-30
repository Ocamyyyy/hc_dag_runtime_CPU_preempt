# W3资源冲突审计及未完成的并行通路

## r18后更新

最新匹配RTL复核已修正下段“必须双RP idle”的笼统结论，仅对显式Guard2、原S2MM保留、
RP1接收端完整交付的候选流程开放独立定向板测。见`dual_rp_handoff_board_commands.md`。
候选软件不等于板端已验证能力，通用Runtime仍保留原保护，NPU/DPR不混入首次实验。

当前结论与资源约束以`try9_resource_parallelism_review.md`和
`config/hardware/w3_resource_constraints.json`为准。已核对TRY9发布合同明确要求
单DMA、独占route及切换前双RP idle；独立Writer并不自动授权后台切route。
已有`fft-npu-window`已接入通用Runtime/Backend的受控FFT计算窗口，不仅是独立探针；
r18仍选择serial对照。下文为早期审计记录，其中“通用路径尚未实现”不能据此否认后续的受限窗口，
也不能把该窗口扩大为M2/ImageMake/DPR通用并行。本轮未修改硬件或删除保护。

本文件记录实际实现，不把独立Worker、异步在途或API窗口重叠称为硬件计算并行。
通用DAG入口没有删除native安全检查，没有改变DMA顺序、cache同步或全局排空条件。
独立板测探针的受限例外及证据边界见下节，不等同通用资源分域完成。

## 独立FFT/NPU计算探针

`test/fft_npu_overlap_board_test.cpp`复用`EoSession::fft_npu_probe`，不启动Scheduler、
RuntimeManager或DAG循环，不另建硬件Session。串行对照通过后，显式授权的重叠模式
在原SDK真实RUN写入之后观察非零未完成层数，再复用共享FFT路径启动单帧DMA。
SDK回调通过provider mutex串行进入，受控FFT不重入SDK、模型切换或CDMA；
NPU独立使用既有PLDDR分配，FFT使用PS独立source/destination分配。引用在整个
forward完成及探针disarm前保留，出错保留硬件lease并隔离。

仅在该线程局部、单次显式arm的计算窗口中，`dag_shared_ready`接受NPU仍在计算所
产生的pending/clean状态，仍检查MIG、租约、command、DMA、Writer、GPIO和canary。
窗口结束恢复原NPU状态，普通FFT/M2/DPR仍受原保护。PS staging arena仍是整池同步，
在这一受控序列中没有并行CDMA回调；这不是通用按Buffer缓存所有权已经实现。

记录的是RUN store、层进展和MM2S/S2MM硬件事务观测，不是两个Worker API窗口。
FFT纯IP busy及精确重叠比例没有可用信号，因此不声称已经证明纯IP周期重叠。
若没有足够层进展证据则INCONCLUSIVE并返回非零；硬件或NPU数值失败不继续探测、不自动重试。
按用户后续要求，FFT数值不参与本探针验收，只归档实际输出；这不表示FFT数值正确。
仍待用户板测，不改变以下完整DAG冲突矩阵，也不解除全局DPR排空条件。

## 冲突矩阵

H=真实资源必须互斥；S=当前软件/接口保护导致串行；D=仅在共享可写Buffer时冲突；
U=物理可能独立但尚未具有可安全并发调用的native接口。对称矩阵。

| 操作 | CPU私有上下文 | RP0 FFT/NMS | RP1 M2/ImageMake | DPR0 | DPR1 | InputUpload | Hard/Soft NPU |
|---|---|---|---|---|---|---|---|
| CPU私有上下文 | D | D | D | 无 | 无 | D | D |
| RP0 FFT/NMS | D | H:RP0/DMA/Router | H:DMA/Router；S:cache池 | H:目标RP | U/S:全局排空 | S:W3状态/cache池 | U/S:W3状态/cache池 |
| RP1 M2/ImageMake | D | H:DMA/Router | H:RP1/MM2S | U/S:全局排空 | H:目标RP | S:W3状态/cache池 | U/S:W3状态/cache池 |
| DPR0 | 无 | H | U/S | H:RP0/Rec | H:Rec | S:租约/全局排空 | U/S:全局排空 |
| DPR1 | 无 | U/S | H | H:Rec | H:RP1/Rec | S:租约/全局排空 | U/S:全局排空 |
| InputUpload | D | S | S | S | S | H:CDMA/SDK INPUT | H:NPU模型/INPUT/CDMA |
| Hard/Soft NPU | D | U/S | U/S | U/S | U/S | H | H:同一NPU/Device/MMU |

RP0 FFT和NMS的互斥不仅来自RP0，还来自相同AXI DMA与Router。
RP1 ImageMake的Writer输出独立于S2MM，但MM2S输入、Router和缓存协议仍共享；
现有API没有暴露“输入已排空而Writer尚未完成”的可交接阶段，不能提前释放整个Batch。

## 实际证据

- `src/applications/eo.cpp:EoSession::Impl::execute/configure`：整个native调用持有
  `Impl::mutex`；这是一项额外软件串行化，不能解释成硬件天然串行。
- `src/device/eo_device_driver.cpp:Impl::loop`：四Worker本身独立；目前不能越过
  Session/native约束。`execute_async`的RP/NPU占用保持到实际回调前。
- `vendor/dagtest/dag/shared_device.c:dag_shared_ready`：读取全局`w3_current`、
  `b.npu_pending`、`command.active/error`、`hw.cache_device/clean/input_drained`，
  要求两个RP的GPIO就绪位及Writer计数满足条件。不能仅去掉C++锁就并发。
- `vendor/dagtest/hw/transport.c:w3_transport`、`platform_w3.c`：CDMA也修改
  同一个`Hardware::clean/cache_device`与缓存同步域，并共享`W3Context::command`。
- `vendor/dagtest/hw/linux_w3.c:cache_sync/buffer_upload/buffer_download`：
  所有权是整个arena的单个布尔值，不是每个Buffer或每条传输通道的租约。
- `vendor/dagtest/dag/runtime.cpp:DagRuntime::resource/record/run_npu`：
  NPU API内部再次持有共享resource；任务票据、samples容器、Job/模型状态不是
  并发容器。`dag_soft_npu`包含选择、上传、forward、等待及回传，不是纯forward接口。
- `vendor/dagtest/hw/provider.c`：SDK回调修改同一W3Context的pending、span、
  epoch、command和故障状态；部分状态不是atomic，也没有分域同步。
- `vendor/dagtest/dag/shared_dfx_transport.c:dag_shared_load_partial`：DPR前要求
  全局DMA quiet、Writer安全及全局GPIO排空；快照和非目标RP一致性校验读取共享协议。
- `vendor/dagtest/dag/shared_rp_protocol.c:fft_init`：RP0模式位和RP1序列位共享
  `Protocol::shadow`；并发读改写不能无保护。
- `ExecutionRegistry::try_acquire_domain`还持有应用注册的共享设备域；它也是
  独立于Session mutex的串行保护，不能只删其中一层便宣称通路独立。

## 当前已实现与边界

CPU0/CPU1私有上下文与设备可异步执行。提交端采用非阻塞Buffer租约，冲突返回
RESOURCE_BUSY；设备共享域在Runtime侧优先级派发，不累计低优先级锁前队列。
CONFIG、RP0、RP1、NPU仍独立Worker，真实回调后才释放对应生命周期。

**通用Backend/Runtime路径尚未实现FPGA计算与NPU前向重叠，以及非目标RP计算与DPR重叠。**
独立受控FFT/NPU探针已提供实际板测通路，但尚未取得硬件通过证据。
目前保留的串行后备是上述可变状态和缓存合同的限制，不是“因为同一个Session”。
不提供一个无条件忽略`npu_pending`、全局quiesce或cache所有权的通用并行开关。

安全拆分的最小后续工作是：分离NPU上传/纯forward/输出三个生命周期并提供Worker
阶段事件；将缓存所有权从arena布尔值改为经硬件约定支持的范围租约；隔离或同步
W3故障、command、trace容器；再将各阶段声明为RP、DMA/Router、CDMA、NPU、Rec的
具体资源集合。没有完成这些接口前，不能将现有完整NPU API按“只占NPU”建模。
这会实质影响API边界，按用户要求只针对受影响的FFT/NPU组合开展定向复测，
不重跑79组，也不修改原始样本或冻结的独立标定数据。

现有Worker主机测试只能验证受控Session替身的并发、同RP互斥与配置串行，
不能作为真实W3分域已经完成的验收。4.5.3部署说明中的串行后备仍有效。
