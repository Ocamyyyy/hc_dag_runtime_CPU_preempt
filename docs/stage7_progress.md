# 第七阶段：正式算法移植第一里程碑（未完成整机在线集成）

## 1. 本次边界

本提交完成正式交接的 **C++ 预测/统一准入/效用内核、配置读取与通用释放基础**。
**没有完成用户要求的全部十二项交付；不能将其称为完整正式在线调度器。**
`RuntimeManager::set_scheduler()` 仍接原 BaselineScheduler；新 FormalScheduler
尚未替换实际分派。不存在“选择 Baseline 就自动获得第三章保证”的隐式降级。
`chapter4_runtime_inspect --run` 明确返回失败，不启动 Backend。

前阶段原有脏工作树先独立保存；大资产清理后该提交为 `296cc83`（原`c18d6b0`
保存在本地bundle中），本阶段另行提交；未覆盖旧成果。清理说明见repository_assets.md。
没有运行任何板端程序、DMA、DPR、SDK推理、长窗口实验或离线搜索。

后续同轮补充的SAR输入回放已推进31节点builder、共享CPU/FPGA Payload及真实S11静态路径，
详见sar_reference_replay.md。硬EO8/8、软EO6/5和正式双RP在线协议仍待接完，不因缓存而伪造就绪/完成。

## 2. 固定参考与实际任务

已通过远程 `git ls-remote` 确认交接分支存在，并克隆到独立参考目录；
SHA 为 `8cddf3bcf70299b9098b9e36d494c21c979d5ca8`。
来源和 SHA 见 `config/scheduling/chapter4/PROVENANCE.md`。

| task_id | 任务 | 节点/边 | 周期/截止期/偏移（tick=1ms） |
|---|---|---|---|
| 0 | Hard EO 640×640 单类 | 8/8 | 15007 / 15000 / 0 |
| 1 | Hard SAR | 31/36 | 120011 / 120000 / 0 |
| 2 | Soft EO 640×352 80类 | 6/5 | 60000 / **null** / 7300 |

更换 Soft 30000/9000 场景必须使用新交接接口及其独立 SHA，不在调度器硬编码替换。
Soft 当前合同未规定相对截止期，不能凭空设置为周期；普通 Runtime 采用
`deadline_us=0` 表示不向 Backend 施加人为绝对截止期。

`Contract::load` 校验文件 SHA、协议、资源域、DAG/外部节点名、局部图 SHA、
Hard 映射能力/需求、RTA路径及初始余量。只导入已有RTA，不运行QHA/RTA搜索。
`instantiate_template` 将合同投影到原 TaskTemplate/NodeTemplate，必须逐节点
提供真实 function_id、物理CPU、RP/镜像绑定。缺少绑定直接拒绝；不自动把旧
30/32、7/7、5/4应用构造器当作新图，也不生成假实现。

## 3. 五层增量结构与移植语义

| 层 | 新增/扩展 | 作用 |
|---|---|---|
| Model | scheduling_contract.h/.cpp | pin配置、分析视图、原TaskTemplate投影，绝不访问设备 |
| Scheduling | formal_scheduler.h/.cpp、soft_policy.cpp | 正式预测、窗口、账本及纯决策内核 |
| Runtime | runtime_manager、runtime_trace、chapter4_inspect | 释放、上下文等待、已有事件闭环、JSONL和只读入口 |
| Backend | CpuBackend、ExecutionResult | 增加线程CPU服务时间，不改变算子/队列/回调契约 |
| Device/Application | 保留不动 | 原DMA/SDK/FPGA Manager流程及板端门禁未改 |

### 已移植并测试的部分

- `predict_hard` 对照 `hard_schedule.generate_static_hard_schedule`：同刻事件处理，
  `(task,job,node)`固定优先级，CPU区间抢占截断/剩余需求，NPU不可抢占，唯一Rec，
  每边界至多一次Hard FPGA提交；Hard FPGA仍按每节点完整配置预测。
- 剩余状态支持已完成节点、已获得CPU服务量及已执行区间、固定在途RP/NPU/Soft占用；
  在途节点须带原始起点。不可把预测结束当实际完成；调用者提供真实快照。
- `waiting_windows`、`assess` 对照 `unified_admission`：有效下界、LST+1半开窗、
  同一路径窗口并集、RP释放额外低优先级Rec carry-in、NPU不计Rec、跨未来释放。
- `commit` 单一FPGA/NPU账本、带版本报价、重复/过期/篡改报价拒绝。
  未来预留按 `(task,release,path)` 保留，Job物化时转入，重规划不清空已承诺预算。
- Soft CPU逐核贪心、FIFO FPGA batch前缀、AoI/进度/队列/复用/占用效用及确定性
  tie-break对照 `policy.py`。FPGA commit 后必须重新预测再 `select_npu`，不能
  使用同一旧报价独立放行两类设备。
- `record_overrun` 暂停**内核**的Soft准入。Runtime仅记录超限观测，尚未接此门禁。

交接接口当前将minimum_e/minimum_r设成上界相等的固定时长模型，不是已证明BCET。
若实际节省低于该导入下界，内核记录 `TIMING_LOWER_BOUND_VIOLATION` 并停止Soft接纳，
不能一边突破原EST假设、一边宣称原等待窗口证书仍有效。可变时长线上运行需要
主线①确认合法下界/剩余界及重规划语义；本次提前完成小测试使用显式合法的[3,8]需求，
不将其说成现有真实固定参数已完成可变时长认证。

这些是算法内核，不是新的Runtime/线程池，也不是离线优化器。
FormalScheduler/ResidencyLedger 由唯一控制线程持有，本身不承诺多写者线程安全。
`assess`仅验证安全预算，**不是资源占用、Buffer资格或驱动准入授权**。

### 尚未移植/连接的在线协议

上游 `runtime.py` 的 Hard Job续建、统一 `select_and_commit/replan` 全事务、Soft
CPU一tick实际执行、抢占/恢复反馈、批次多Job逐一结算、动态CPU选择到Dispatcher，
以及物理资源/CONFIG准备阶段与预测账本的对应尚未组成在线闭环。
不能将本次几个函数的差分通过扩展为整个130001tick仿真或板端时序等价证明。

## 4. 通用Runtime改进

- 周期释放共同使用Runtime单调时钟epoch，绝对计划释放时刻不被处理延迟替换。
  新PayloadFactory在释放线程提供每Job独立Buffer/参数；不在控制事件循环读大文件。
  factory失败仍创建并失败该Job，不静默丢掉Hard释放。stop可打断长周期等待。
  ReleaseTimer线程启动时同步检查控制核affinity；须先启动Runtime，并在停止Runtime/
  关闭设备前先停止所有ReleaseTimer。PayloadFactory只应绑定预分配上下文，不执行DAG计算。
- 即使上下文容量占满，也先创建Hard Job/节点实例并记录原释放时刻；
  `CONTEXT_WAIT`只限制后端上下文准入，不再把Job实例化推迟到前一个Job结束。
  原始deadline不延后；到达时已过期的节点仍按原失败路径处理。
- `submit_soft_job(task,payloads,input_context)` 返回排队Job ID；验证LO任务、图、
  输入所有权入口，复制模板，经同一JOB_RELEASE/依赖/Backend路径执行。
  这不是Backend ACCEPTED，也不是安全接纳许可。Buffer签名仍由原Registry/Backend检查。
- ExecutionResult/NodeTrace新增 `processor_service_us`，使用线程CPU时钟；
  原 `actual_exec_us` 继续是单调墙钟包络。没有假造CPU抢占事件或纯FFT IP耗时。
- `trace_snapshot/write_trace`：release/ready/submit/complete/fail/context/超限JSONL；
  文件输出在调用者线程，事件循环仅内存记录。未实现完整论文统计/设计功率积分。

回调仍只投事件，身份核对/去重在现有Runtime线程，失败Job仍排空已接受的请求。
Trace内存与已结束Job/预算记录当前不会自动压缩，长期实验需有界落盘/归档策略。

## 5. 三核及硬件真实阻塞

新增 `config/runtime/measured_three_core.conf`：逻辑CPU0/1→Linux物理0/1，
控制/设备线程→2，housekeeping→3（只检查保留核心，不改系统IRQ配置）。
旧three_core.conf保留兼容。现有affinity返回值和sched_getcpu校验保留；
未设置/证明Linux实时优先级、内核抢占或通知上界。

| 条件 | 实际证据/当前状态 | 下一步 |
|---|---|---|
| CPU抢占 | CpuWorker运行闭包至结束；CpuBackend::is_preemptable=false | 设计真实可反馈服务量的抢占方案；不可用排队优先级冒充抢占 |
| SAR新节点 | DAGTest rtcal/src/sar_cpu.c::rt_s11，sar_main.cpp | 同轮补充已复用本地布局函数接通S11及31节点binder；动态双RP执行仍待接通 |
| Hard EO拆分 | rtcal/src/hard_main.cpp::Hard::join/upload/run | 分离原合并JoinTransfer；InputUpload→NPU保持同一SDK INPUT租约 |
| Soft EO真实路径 | rtcal/src/soft_main.cpp::Soft::image_fpga/npu/fpga_nms/result；bp_session_forward_uploaded/head/consumed | 真实模型/参数/Buffer专属适配；不得用硬EO顶替 |
| DPR | rtcal/src/rm.c::rt_rm_reload仅pre-Session；文件明确不代替scoped session_dpr证明 | 接入有证据的session_dpr、Guard、隔离、加载、恢复和身份确认 |
| NPU双模型 | 两套模型/SDK均实际存在，但本仓库未管理双模型切换与INPUT租约 | 实现持久会话所有权、切换开销、失败隔离；不能每节点盲目reload |
| 设备互斥 | 当前DEVICE_IO_LOCK/进程guard保护比理论物理并行域更保守 | 显式计入或隔离额外串行等待，不能当作硬件天然限制或删除保护 |

当前原适配器资源号40/41/50与正式10/11/20不是自动别名。
模型配置读取成功不表示相应实际Registry绑定已存在。
NPU Session后禁止DPR仍是**当前工程门禁**，不是最终算法永久限制；
正式合同的资源并行模型不能作为移除门禁的实机证据。
SAR异构返回FFT的数值门禁保留。Hard FPGA NMS原实现仍拒绝>8192，未加截断回退。

## 6. 三种模式及回收边界

三种Mode当前仅用于算法内核/账本及只读检查参数，不是已接通的板端运行模式。

- Baseline：预测仍保守计入每个Hard FPGA配置；余量只扣减。
- ConfigReuse：ResidencyLedger提供真实成功且restored回调后的精确shell/RP/RM/bitstream
  身份匹配；begin/失败/reset失效，唯一在途Rec、配置ID去重。尚未接真实Driver/Dispatcher。
- SlackReclaim：两种候选节省分开记录；只针对已成功完成且计量边界一致的Hard节点、
  对应路径、同Job一次；**认证量与接纳使用量恒为0**。没有开放用户布尔参数自签证书。

所有模式保留Soft扣减与未来预留。没有从预测提前量生成证书，没有把Rec改善重复
加给其他路径，没有将不同路径或不同Job的余量相加。
没有实现可启用的认证回收/消融实验开关；需要先由主线①确认剩余响应界及预算不变量。

## 7. 构建、验证与板端只读部署

```bash
cmake -S . -B build/host -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host -j1
ctest --test-dir build/host --output-on-failure --timeout 30

cmake -S . -B build \
  -DCMAKE_C_COMPILER=/usr/bin/aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/aarch64-linux-gnu-g++ \
  -DHC_BUILD_HOST_TESTS=OFF -DHC_BUILD_EO_DEVICE=ON
cmake --build build -j1
```

本机GCC9偶发标准头internal compiler error，保留失败日志；串行重试及限定
编译器子进程CPU（如`taskset -c 0 bash -c 'ulimit -s unlimited; cmake --build build -j1'`）
用于规避环境不稳定，不改算法、不影响开发板程序亲和性。

只读入口（本机使用build/host，板端使用包内bin）：

```bash
./build/host/chapter4_runtime_inspect \
  --interface config/scheduling/chapter4/runtime_interface.json \
  --sha256 23a818c1c728888cf88f24cd02dc81d301129aaa02fd7ae88e479abd673870b0 \
  --mode Baseline --predict
```

只读取内部文件并生成模型预测，不访问/sys、/dev、SDK或运行Backend。
`--mode SlackReclaim`仍然shadow；`--run`返回非零。当前没有可以负责任提供的
三任务真实联合调度执行指令；旧sar_eo程序是前阶段合同，不替代本阶段验收。

`build/chapter4_inspection_package/`只包含只读检查器、合同/配置、README及SHA清单。
可复制到SD任意独立目录（不是软链接/挂载依赖），或手动：

```bash
scp -r build/chapter4_inspection_package user@BOARD:/home/user/
# 以下由用户在板端执行；不需要sudo
cd /home/user/chapter4_inspection_package
sha256sum -c SHA256SUMS
./bin/chapter4_runtime_inspect --interface config/scheduling/chapter4/runtime_interface.json \
  --sha256 23a818c1c728888cf88f24cd02dc81d301129aaa02fd7ae88e479abd673870b0 \
  --mode Baseline --predict > prediction.json
```

差分夹具用独立参考checkout和Python>=3.10生成，正常CTest只读已提交夹具，不依赖
网络、Python、参考仓库或SDK。Ubuntu20.04自带Python3.8不支持冻结实现的类型语法，
本次仅在/tmp使用独立Python3.11.10，没有改系统Python或参考源码。

```bash
python3.11 validation/host/generate_chapter4_fixtures.py \
  --reference /path/to/pinned-reference \
  --interface config/scheduling/chapter4/runtime_interface.json \
  --output validation/host/fixtures/chapter4/oracle.json
```

夹具核对commit及源文件与Git blob一致；包含3份完整Hard预测（含CPU抢占/多Job）、
24组窗口快照、72次有顺序的FPGA/NPU扣减（含未来预留）、6组CPU/FPGA效用选择。
另测提前完成、服务量保留、在途NPU、失败/超限、回收去重、配置身份失效及释放生命周期。
这不是完整上游在线仿真的差分验收；后者仍是下一里程碑首要工作。

### 本次实际结果

- 干净重编后普通CTest：6/6，0.31s；包含原四项回归。
- runtime_release、sar_eo_runtime各连续20次通过，共40次，1.55s。
- ASan+UBSan：6/6，0.66s，detect_leaks=0，不作泄漏认证。
- 开发过程中曾因编辑公共Trace布局时增量构建混用旧对象触发ASan越界；
  已清理三个构建树重编，再重新链接/验证当前源码。原失败日志保留，未忽略失败。
- AArch64：原四个板端程序及chapter4_runtime_inspect全部编译链接；未执行板端程序。
- 检查器正确输出8/8、31/36、6/5，Soft deadline=null；--run和错误SHA均exit=1。
- 当前CMake/有效交叉编译命令没有外部源码仓库依赖。git diff --check通过。
