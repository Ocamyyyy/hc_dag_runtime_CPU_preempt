# r25：QHA93608真实CPU跨核修复与周期候选准备

## 修复范围

冻结mapping_id仍为4c31c2b7d7e6b532，manifest仍为ef219a2be95a982cfd1f152f90f0925f83f82cc3888b5b26834e920792821b08。
不改预算、周期、deadline、offset、任务优先级或上游算法；不重跑映射搜索、不改r24原始结果。

原EoCpuContext把整个Job固定至首次执行核心；现改为每次节点验证实际亲和性，使用每Job原子执行权进行release/acquire顺序交接。
不持有跨安全点的全局mutex；非法重入立即拒绝，不在Worker内阻塞等待同一上下文。真实CPU安全点抢占和BufferLease均保留。
Prepare/Decode为CPU1，两个ImageMake、Join、NMS为CPU0。两个ImageMake在同一Worker顺序执行，共享ticket/样本容器不会同时写入。
每Job独立DagRuntime、ticket、可写Buffer和输出目录；不同Job允许并发。作用域退出和异常路径均释放上下文执行权。

DagRuntime只读图像、量化表及参考资产改为进程内固定根目录的共享只读对象，首次初始化之后不再重复设置OpenCV全局线程数、不逐Job重复读取资产。
首次加载仍发生在正式epoch之前。改变进程资产工作目录会被拒绝，不跨数据集错误共享缓存。Job可写图像、模型调用状态、tensor、检测框和计时样本不共享。
未移除lease持久化、缓存同步、Rec/RP互斥或任何设备失败检查。

## 真实CPU专项

validation/host/eo_cpu_adapter_check.cpp使用SDK启用的AArch64构建及QEMU运行，两个真实CpuWorker分别绑到可用的物理核心。
严格按逻辑CPU1 Prepare → CPU0两ImageMake/Join → CPU1 Decode → CPU0 NMS执行。
RGB与C4张量对照已有冻结字节；Decode使用已有合法Hard640参考原始head，与同一真实CPU算子的单独参考路径比较，NMS输出同样比较。
两个并发Job、两轮重复、旧单核路径、真实算子被更高优先级独立Job Prepare抢占并恢复，以及上下文退休均检查。
这不是Mock，也不是板端性能或真实NPU推理验收；不初始化NPU Device，不执行MMIO/DMA，不把参考head称为本次推理结果。
专项复跑曾遇到BufferLease元数据try-lock的合法RESOURCE_BUSY，测试现仅对尚未接纳的元数据竞争进行有界等待，不重试计算失败或设备操作。一次GCC9内部编译器Segmentation fault的日志保留，单线程重编通过，没有删除测试或安全检查。

```bash
cd /home/fmsh/hc_dag_runtime_CPU_preempt
cmake --build build/aarch64/soft_overrun_m1 --target eo_cpu_adapter_check -j1
qemu-aarch64-static -L /usr/aarch64-linux-gnu \
  -E LD_LIBRARY_PATH="$PWD/vendor/dagtest/lib" \
  build/aarch64/soft_overrun_m1/eo_cpu_adapter_check "$PWD/data/eo"
ctest --test-dir build/host/soft_overrun_gcc10 --output-on-failure -j1
```

## 应用级映射预检查与审计

预检查新增application_mapping_executable、application_mapping_errors及CPU上下文策略。
除逐节点实现、RP/RM白名单、功能/Buffer合同外，CPU capability还必须匹配节点实际物理核心。
同一Hard EO DagRuntime的无依赖CPU节点若映射至不同核心，会在实验开始前被拒绝；有DAG先后关系的跨核合法，不退回Job级单核限制。
这一限制反映当前CPU adapter的实际可重入能力，不改变冻结合同。

审计SAR CPU/FPGA路径：请求按节点函数、阶段、Batch区间及明确RP白名单绑定，无新增Job级固定CPU要求；阶段参考输入与真实前驱完成分开。
Hard EO跨CPU、CPU/FPGA ImageMake至Join均由显式Buffer交接；私有CPU DagRuntime与真实设备Session分开，NPU实际输入租约继续保护。
Soft EO CPU算子按请求私有Buffer执行，无Job级单核限制；RP1 ImageMake410、RP0 class-aware NMS441及静态NPU20仍按原实际能力白名单检查。
已注册不等于任意映射均可执行，未来引入新的上下文并发组合仍需补充校验。

## 结果语义

trace_healthy/trace_failed只描述Runtime与FPGA Trace；data_archive_healthy描述归档IO；compute_outputs_complete描述真实计算输出是否完整；task_failed描述Job失败。
失败停止后，部分SAR输出可以归档成功但计算不完整，不再冒充Trace队列溢出。
窗口报告明确window_closed、actual_observation_us和统计作用域；提前退出时正式窗口吞吐量为null，只能查看明确标记的部分观察数据。
summary列出未释放Job、未完成节点和未执行节点数量；jobs.csv补齐NOT_RELEASED记录，仿真对齐表另外标记未执行，参考314行不是完成计数。
real_npu_completed_nodes仅计实际成功完成的330/420节点，InputUpload322单列；选了real模式但未执行推理时npu_hardware_inference=false。
没有完整执行时，hard_deadline_validation明确为INCOMPLETE_EXPERIMENT_NOT_VALIDATED，不以miss=false宣称可调度性成立。
新工具对r24原始Trace派生导出，正确识别2个失败Job和32个未释放Job，原回传文件不变。

## 验证、部署及边界

主机完整CTest包含34 Job/314节点成功闭环及新增提前失败语义回归；覆盖SAR未完成输出的独立归档状态和不安全上下文映射拒绝。
本轮完整CTest 54/54通过，24.31秒；4项重点测试分别连续3次通过。真实CPU QEMU专项连续3轮通过，每轮含4个跨核并发/重复Job、单核回归及一次真实算子抢占/恢复。
SDK启用的AArch64映射只读预检查确认real_function_bindings_complete及application_mapping_executable为true，硬件未执行。主机缺少FPGA Manager和设备节点，ready_for_run不作为板端放行结果。
QEMU全量资产SHA预检查曾因仿真开销达到90秒超时，未输出报告；改为SDK映射预检查与本机独立资产校验分开验证，66份本地资产共593822327字节SHA通过。板端命令仍保留--verify-assets，不绕过实际校验。
真实CPU专项日志、完整CTest和AArch64构建日志随增量包归档；实际通过数以日志为准。
增量包依赖已安装r24完整资产，仅更新ELF、工具和说明，不重传SAR/模型/BIN，不覆盖runs或lease。
MODEL_EXPERIMENT_READY=true、DEPLOYMENT_APPROVED=false保持；原物理/仿真资源差异、NMS441未获停靠认证及活跃Writer/DPR保护未变。
用户完整冷启动、预检查成功后，手动直接开展300001ms候选窗口；本轮不自动启动硬件实验。
