# 第八阶段第二软件里程碑：实例选核、批次及新版Soft EO数据接口

第一里程碑已合并为91f8cea；本增量不改FormalScheduler的效用/准入公式，不重做RTA，
不运行板端程序，也不改变现有NPU/DPR硬件门禁。

## 通用运行时

- NodeInstance::selected_resource_id/selected_cpu_core与execution_resource/execution_cpu
  保存本实例调度选择；TaskTemplate不改。Dispatcher按实际选核提交，Runtime完成身份
  校验及Trace也使用这个选择，避免把CPU1真实结果当作旧CPU0映射的非法回调。
- formal_dispatch将Soft就绪队列按release/Ref稳定排序；两个空闲CPU上的原有效用选择
  实际到达两个CpuBackend和原两个CpuWorker，不增加线程池。
- formal_commit_action在首个CONFIG或SUBMIT被接受后提交整批统一准入报价，所有成员
  纳入同一逻辑RP预约。后续成员逐个真实submit，不再逐成员重新扣账或重新配置。
- formal_continue_batches保持整批RP不可抢占预约，RESOURCE_BUSY等待，不重复提交；
  每个已接受执行仍各自恰好完成一次。最后成员成功后才释放批次；失败时未提交成员
  失败收敛，不伪造COMPLETE，不归还已扣路径预算或未来预留。
- 实际Backend回调仍只投事件；CONFIG结果按独立ID及目标校验。配置成功只解锁SUBMIT，
  不能直接完成节点。配置和执行失败均暂停Soft准入。
- BATCH_COMMIT/MEMBER_COMPLETE/MEMBER_FAIL/ABORT/COMPLETE扩展机器可读Trace。

## 应用适配

`src/applications/eo.cpp`保留旧5节点/440兼容入口，新增build_soft_eo_formal_task及
bind_soft_eo_formal_payloads（6节点、5边）。JPEG、宽输入、张量、三头、候选、掩码和
最终结果均为有所有权的独立Buffer，图中的生产/消费切片共享对应Storage，不使用黄金结果。

- 400：AArch64启用本地EO/OpenCV包时，实际JPEG decode及BGR0 LE16裁剪打包；不初始化
  NPU、不使用硬640模型准备路径。无本地OpenCV时不注册该CPU实现。
- 410/430：复用原352模型量化及80类解码，允许合法零检测结果；410在完整行边界设置安全点。
- 441：调用原class-aware Q15=16384 CPU NMS，只输出计数及256个u32掩码，不重复gather。
- 450：按掩码收集原index/class/score/model框及(x*3,y*3+12)源坐标，36字节ABI，支持零检测。
  无效计数、乱序、掩码与候选数不一致或越界位均返回失败，不截断候选。
- 420 NPU和Soft FPGA ImageMake/NMS仍未注册真实实现。新binder不伪造头，不绕过其失败；
  因此这里不是完整Soft EO实机闭环，也没有把硬EO的Session作为352模型实现。

复用来源（只读核对，未修改原工程）：
- RPTest/b1/manual/fullrm_w3/pack.c，SHA256
  7100364b3659946b534b14d0705428ee4a11a2b92c42f981adc701b3e2dd47f3；
  原1920x1080、origin(0,12)、stride3及B/G/R/0 LE16逐字节布局。
- DAGTest/rtcal/src/soft_main.cpp，SHA256
  66fc05c7beeb6042ede78505f9d1a449002c26b288312ee117e30054bcb3cafc；
  Soft::cpu_nms/result的分离及结果布局。数值核心仍是已本地化numeric.c。

config/applications/eo、soft_eo原型指向本地冻结8/8、6/5图；legacy_graph保留历史来源，
没有改冻结JSON或其SHA。实际正式映射需要显式EoMapping与合同资源ID绑定，不能将
旧40/41/50暗中当作10/11/20。旧板端入口也不能据此冒称已验收新的三任务正式联合实验。

## 本次新增验证范围

validation/host/formal_device_runtime_test.cpp：两个真实CPU并行算术验证动态映射和
物理核；三个Soft Job的FIFO批次、一次扣账/一次配置、未来Hard Job预留继承；中间
成员失败时后续不提交；CONFIG不能完成Job；独立NPU候选不能重复花掉FPGA已承诺的同一路径余量。
设备部分使用显式ControlledDriver，只验证软件事件协议，不代表FPGA/NPU实测。

原sar_eo_runtime_test增加6/5模型、真实CPU Mask/Result、源坐标和合法零候选测试。
新JPEG准备仅交叉编译，不在主机回归中假装具备AArch64 SDK或真实推理结果。

## 仍需完成，不能提前宣称保证

CPU安全点最大间隔、完整Soft CPU按tick效用重选、控制开销/时钟离散化界及实时优先级
仍待标定/对照。全局失败状态和Trace/账本长期内存还需要有界化；没有完整整机差分证明。
RM重用仍须真实身份、restartable和隔离恢复证据，不能仅凭READY自认证。NPU两个模型
的持久会话/输入租约/切换及受控DPR必须按各模型硬件证据集成；现有安全门禁保留。
认证节省和可用于新Soft接纳的回收量仍为0；不得把主机测试或交叉链接解释为Hard-Safe实机保证。

## 实际验证与构建

- 完整CTest为9/9通过，0.30s；保持此前8项回归，新增formal_device_runtime。
- online_runtime和formal_device_runtime各连续20次通过，共40次，4.39s。
- 五个AArch64目标编译链接成功且逐一核对ELF/机器类型：四个原板端入口及chapter4_runtime_inspect。
- 真实CPU Mask/Result支持不同类别保留及零候选；原352模型的图、Buffer及CPU实现不冒充真实NPU结果。
- 没有运行板端程序、模型准确率/成像质量实验，没有重建Vivado或修改外部冻结工程。

```bash
cmake --build build/host/stage8-recovered -j2
ctest --test-dir build/host/stage8-recovered --output-on-failure --timeout 15
ctest --test-dir build/host/stage8-recovered -R 'online_runtime|formal_device_runtime' --repeat until-fail:20 --output-on-failure
cmake --build build/stage8-board-recovered -j2
```

资产仍由独立包管理，新增内容仅源码/配置/文档/主机回归；不提交数据、模型或SDK二进制。
