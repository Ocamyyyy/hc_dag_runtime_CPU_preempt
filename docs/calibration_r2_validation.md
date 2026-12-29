# TRY9 calibration r2 软件验收记录

基线：4cbecdf2f45f22af54270e517cb069916affa906。开始时工作树干净，未覆盖其他未提交成果。
本轮不修改Scheduling/Runtime算法、RTA、冻结映射、历史结果、Vivado或原DAGTest/RPTest。
当前实际执行反馈、提前完成回收、延迟超限Soft保护及承诺账本保持原实现；独立标定不依赖其准入。

## 功能矩阵

| 项目 | 软件状态 | 真实板端状态 |
|---|---|---|
| SAR 27组合、CPU0/1、RP0 FFT/IFFT、RP1 M2 | 全部注册；原CSA frame/gain/布局复用；真实共享M2回调接通 | 本轮未测 |
| Hard EO 17组合 | CPU NMS注册；两半帧FPGA输出经真实Buffer交给CPU Join | CPU API在QEMU验证，RP/NPU未实测 |
| Soft EO 13组合 | 352模型真实入口、CPU节点、RP1 ImageMake、RP0 class-aware mask | 本轮未测 |
| CONFIG 18组合 | 源RM预准备、真实目标DPR与同RM只读Worker探针分开 | 本轮未测 |
| MODEL 4组合 | 单Device、双驻留Session；源推理排除、目标完整API与选择耗时记录 | 本轮未测 |
| 六份BIN身份 | 本机实际文件与TRY9清单的长度/SHA六项一致，M2 config200 | 板端仍须逐项核对 |
| 生命周期/失败隔离 | 同RP互斥、Rec串行、恰好回调、排空关闭；探针失败RP ERROR | 原保护保留，需新板测 |
| 续测与持久化 | 每样本fsync；只继承同binary/plan/硬件/资产下完整1+3组合；失败现场不删除 | 用户手动执行 |

同RM探针借用CONFIG Worker，走FpgaBackend/IFpgaDeviceDriver，但不申请Rec、不写firmware、不发送CONFIG或NODE_COMPLETE。
它短暂占用既有RP状态机控制槽（EXECUTING→READY/ERROR）；不是一次计算，实际DPR计数为0。
身份依据成功加载的SHA记录和局部排空，而非假定存在独立可读的RM密码学标识。
不通过取消NPU门禁、删除lease、移除W3锁或另开物理设备Session获得表面通过。

## 实际软件验证

- `cmake --build build/host/stage8-recovered -j1`：通过。
- `ctest --test-dir build/host/stage8-recovered --output-on-failure`：26/26通过，最终8.78秒。
  包含新增calibration_runner_cli（79身份/过滤/续测/错误）、calibration_backend（Worker探针/无DPR/失败）、原全部回归。
- device_workers、calibration_backend各连续20次通过，共40次小规模生命周期回归。
- `cmake --build build/stage8-board-recovered -j1`：全部AArch64目标编译链接通过。
  新入口同时含dag_shared_m2_frame、dag_shared_hard_image、dag_nms_run、dag_soft_npu及真实Backend符号。
- AArch64入口通过qemu-aarch64-static只读检查：sdk_linked=true，79/79注册、六份位流身份字段、hardware_executed=false。
- AArch64 eo_cpu_adapter_check通过QEMU执行实际CPU Prepare/ImageMake/Join/NMS及私有CpuBackend路径；未执行NPU/MMIO。
- 六份本机BIN长度/SHA全部匹配config/hardware/formal_joint_try9.json；不提交或打包BIN。

编译期间虚拟机GCC9多次在标准库头文件发生internal compiler error（SIGSEGV/Illegal instruction）。
另出现一次ld以signal 11内部崩溃；仅对此类工具链内部故障进行有界重试，保留build/calibration-*.log等日志；没有忽略源码/未定义符号等正常链接错误或测试失败。
实际发现的NMS C/C++链接声明及旧五位流测试期望已修正并重跑验证。

## 数据交付边界

目前没有79组合的真实样本，不生成或填充伪造实测参数。
tools/calibration_report.py可根据samples.jsonl/CSV生成79项覆盖、统计CSV和主线①parameter_classes/ns兼容结构的parameters.json。
完整采集需要316个成功样本（79×4），预热不进入正式统计；经验估计采用3次正式样本最大观测值加25%。
CPU采用线程服务时间，设备采用获得W3锁后的完整API；未知纯IP或传输分量标-1，模型选择与初始化分开。
参数仍需回传审查，再由主线①重新RTA/优化；最小观测不是理论BCET，经验上界不是理论WCET。
W3保护及文件型SAR全局变换的非CPU等待仍是实际适用条件，不能由串行标定推出任意设备并行安全。
