# CSA Typed DAG / ExecutionBackend 冻结合同

本合同依据当前C实现；节点和Buffer以`csa_dag_spec.json`为权威机器接口。
`csa_node_capabilities.json`有30个节点、58项可用资源能力，
`csa_timing_profile.json`引用MATLAB已验收的九次板端实验。
这不是主线②RuntimeManager或主线④DFX实现。

## 主线①读取

读取DAG的`nodes[].id/type/stage/batch_index/range/inputs/outputs/predecessors/successors`。
区间均为零基、右端不含；offset/length单位为Byte。
S4/S8的全文件extent不能解释成一个连续tile，实际访问由`layout_access`定义：
列地址`4*(rg*2048+az)`，补零行地址`4*(az*4096+548+rg)`。
32×32 tile，尾部24列，S8仅裁剪548..3547并转置。

列Batch各750帧、行Batch各512帧；仅S4和S8存在必要的全局布局屏障。
全部S3完成才可释放S4，全部S7完成才可释放S8；不增加其他依赖。

能力按node_id/resource匹配。function_number是逻辑功能号：S2=100、S3=110、
S4=200、S5=120、S6=130、S7=140、S8=210、S9=150、S10=160。
`physical_rp=null`；`static-pl:fft0/m2_0`不是物理RP编号。
FPGA能力共享一个DMA硬件会话，调用方必须串行化访问。

计时按mapping、node_id、resource、版本身份与环境分组，不能把CPU或FPGA
所有样本无条件混合。90条记录各有3次同Batch观测统计；27条跨Batch统计仍在
`calibration/mainline1_timing_profile_candidates.json`。
`raw_dag_samples`保留9次总耗时；`raw_node_samples`保留270个原始节点观测，
由另行导入的真实回传Trace提供，而非从min/median/max反推。
每个样本保留run_id、原Trace路径、事件序号及原始测量字段。
全部9份Trace已与MATLAB的run_id/总耗时对应并通过现有独立执行审计器。
`wcet_us`和`conservative_bound_us`均为null，实测最大值不能用于声称严格时间上界。
所有`*_us`均为CLOCK_MONOTONIC微秒。node elapsed是真实start/end区间；
分项可能重叠，不能求和当作端到端时间或纯FPGA核延迟。

## 主线②调用

直接编译链接本目录的现有实现及根目录已验证的适配代码，复用
`include/csa_typed_dag.h`中的`struct csa_execution_backend`：

```c
probe(context);
supports(context, node);
open(context);
submit(context, &request, &token);
wait(context, token, deadline_monotonic_us, &result);
/* 失败时有界 cancel；最后 close。每次调用必须检查返回码和result.status。 */
```

构造器：`csa_cpu_fft_backend_create`、`csa_cpu_m2_backend_create`、
`csa_fpga_backend_create`。FPGA正式桥接使用`csa_fpga_formal_bridge.h`，
Batch按全局frame index调用`csa_fpga_execute_frame`；系数与增益使用同一全局索引。
S4/S8复用根目录`csa_layout.h`文件转换API。Backend内部没有新调度策略。

当前submit在调用线程同步执行，wait采集结果；不能把接口名称解释为异步并发。
CPU超时是检查点/结果采集检查，不支持强制抢占；FPGA按硬件阶段有界轮询。
request/node/slice及内存地址必须在采集/取消前保持有效；一个Backend context
只允许一个在途token。不能重用旧token或按未完成节点释放后继。

所有权：FILE→CPU→BACKEND→DEVICE（FPGA）→CPU→FILE。
CPU路径不打开DMA/GPIO/Switch；FPGA适配器负责cache clean/invalidate、先S2MM后MM2S、
清旧IOC及新IOC+Idle检查。失败立即停止，不自动重试；不能证明DMA停止时
Buffer进入QUARANTINED，禁止CPU同步、复用或释放给后继。
独立Trace审计工具为`tools/audit_execution_trace.py`；保留事件、正常退出及quarantine证据。

## 冻结数值及尺度

little-endian packed int16：低16位I、高16位Q，Natural Order。
CPU KISS FFT 131.1（仓库内双精度实现）依次采用：S2 `fft/2048`、S5 `fft/4096`、
S7 `2*ifft4096`、S10 `ifft2048`，末端RNE/sat16。
FPGA S2/S5/S7/S10配置依次为0x0D550B/0x15550C/0x15520C/0x0D540B；
schedule依次为0x6AA/0xAAA/0xAA9/0x6AA。CPU FFT不宣称Xilinx逐级bit-exact。
M2是Q1.15复乘、33位有符号累加、RNE右移15位及int16饱和。

S3输入融合Gain24，S7输入融合Gain32；S10输入融合逐列增益。
增益使用安全int32乘法，禁止负数左移；检测到增益饱和立即失败，不提交该帧。
M1/M2保留冻结增益表；M3显式选择`peak-safe-pow2-v1`，保存3000项
`s10_gain_actual_u32.bin`及逐列决策。最终幅度恢复必须使用实际表：
`physical = S10*16384/(3*actual_gain[column])/130.91270830585114`。
不得为了bit-exact替换实时前驱输出或修改验收门限。

## 来源和缺项

MATLAB交接JSON/CSV完整保留原始字节及SHA；九次执行/数值/图像PASS来自交接报告，
本次没有重新执行板测。另从已有VM共享回传数据导入9份完整Trace、环境/退出日志及
一份去重后的M3实际增益表，位于`calibration/raw_runs/`，来源和SHA见
`returned_trace_sources.json`及`RETURNED_SHA256SUMS`。不复制大型阶段BIN。
M1/M2历史ELF为56182690aa579110ca6ed43f3efcdb879fece5be697b423d40d1554b18d906d5，
M3为2589de88966ab61d82c06d2cb8f3a76b639055f9fbf3a60b30bf5b6ca1f26545，
均取自当次Trace，不能用当前ELF身份回填。历史编译命令未记录，保持NOT_RECORDED。
原MATLAB包未汇总的分项统计仍为null，即使Trace保留了该原始字段；不补造独立DMA/cache时间。
当前重构建验证另行记录，不替代历史测量条件。
