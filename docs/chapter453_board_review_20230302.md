# 4.5.3 首轮四任务单Job回传复核

## 证据与结论

原包：`/mnt/hgfs/ubuntu_share/experiment4.5.3/board/joint-results-20230302-131144.tar.gz`。
SHA256：`23489521cb8b3ad1c18031b26be37bb69269aabe5b7dad150e890472da5818c1`，本轮实际校验通过。
板端日期为2023年，调度统计使用单调时钟相对实验epoch，不根据墙钟日期判定响应时间。
回传命令/计划对应当前17c7ca5部署方案，实际模式CONSERVATIVE_COMPATIBLE、ReferenceReplay；回传未包含ELF SHA，不能独立认证板端可执行文件身份。

| 任务 | 完成节点 | 结果 |
|---|---:|---|
| Hard EO | 8/8 | 完成，逻辑响应7.751423秒，未超过15秒截止期 |
| Hard SAR | 11/31 | 失败，S5_1计算请求在应用适配层被拒绝，随后S6_0提交失败 |
| Soft EO 1 | 0/6 | 已释放，未启动计算；结束时取消 |
| Soft EO 2 | 0/6 | 已释放，未启动计算；结束时取消 |

共19/51节点、1/4 Job完成，experiment_exit=1，未超实验时限。
失败Job的deadline_miss=false不代表它满足了Hard截止期，更不代表联合实验通过。
本轮未新增板端操作，未以ReferenceReplay结果宣称SAR数值通过。

## 首要计算错误：共享Session误用EO单图范围约束

`events.jsonl`中S5_1的BACKEND_COMPLETE为error_code=2003：

```text
EO nodes represent one image, not CSA Batch ranges
```

请求4418，function_id=120，配置100，输入为S4参考Batch切片。
此请求报告的应用执行区间仅20微秒；RP0 FFT配置已成功，但没有进入该Batch的真实DMA/FFT循环。
`src/applications/eo.cpp`中共享EoSession::Impl::execute原先在CSA分支前无条件要求begin=0/end=1。
SAR合法Batch（例如S5_1的512..1024）因此提前返回失败，后面的CSA执行分支不可达。
这不是由日志证明的FFT数值故障、DMA超时、固件SHA错误或BOOT不兼容。

已最小修正该边界：共享FPGA的CSA合同允许非空Batch；EO/NPU仍要求单图，CSA后续节点/帧合同验证保留。
没有改DMA时序、FFT算法、配置字或硬件完成判据。joint_rp_protocol增加同一边界函数回归。
针对性主机回归joint_rp_protocol实际1/1通过；首次构建遇到GCC内部段错误，重试后该目标构建及测试通过。
这只验证共享入口的范围路由与既有软件协议，不代表真实FFT Batch或完整联合板测已通过。
前一轮驻留/余量反馈扩展仍在工作区验证中，本次未将其作为已验收功能提交、推送或重新部署。

S6_0的status=2为INVALID_REQUEST，并非设备完成错误。
失败S5_1的输出与S5_0共享阶段存储；BufferLease::finish失败路径清空该存储有效区间，
ReferenceReplay仍检查真实前驱的lifetime_dependencies，因此存在后继提交拒绝的源码因果路径。
原日志未区分CpuBackend每个INVALID_REQUEST检查点，不能仅凭status=2宣称唯一确认了该二次拒绝分支。
退出过程中S5_1最终FAIL还被标记为logical reservation cancelled，首个BACKEND_COMPLETE原始错误不能被该取消覆盖。

## 独立安全门禁：实际计量超过冻结预算

首条BUDGET_OVERRUN出现在约5.186秒，Hard EO ImageMake_0，11>10 tick。
在SAR报错前Soft安全接纳已经关闭，不能把两个Soft未启动全部归因于SAR失败。

| 节点/操作 | 冻结预算 | 本次实际计量 |
|---|---:|---:|
| EO ImageMake_0 CPU服务 | 10ms | 16.616ms |
| EO Join CPU服务 | 2ms | 8.952ms |
| EO InputUpload设备API | 113ms | 385.844ms |
| EO NPU设备API | 31ms | 185.078ms |
| SAR S2_0 CPU服务 | 830ms | 1137.095ms |
| SAR S4_global CPU服务 | 326ms | 1969.506ms |
| SAR S5_1配置API | 365ms | 1724.924ms |

CPU采用processor_service_us，不以含等待的墙钟时间替代；设备API和纯计算/配置传输不是同一口径。
需审计移植实现、SDK/模型切换、健康检查、文件及Trace开销与冻结预算的边界，不能通过关闭超限检查或擅自增大参数掩盖。
完成首要Batch修复也不能据此承诺下一轮两个Soft必定能获准执行。

## Trace过载

归档状态：accepted=49305，written=49305，lost=4487，queue_capacity=4096，complete=false。
已有记录中PREDICTION_UPDATE=15727，PREDICTION_REPLAN=15725，SCHEDULER_DECISION=5241，
BUDGET_OVERRUN=1252，RUNTIME_SAFETY_GATE=1129。
相同节点超限与相同门禁原因被重复记录，增加控制/写盘负担。
未提交的反馈扩展工作区正将重复超限按节点、重复门禁按原因去重，不解除门禁；预测重规划触发和服务事件频率仍需后续有界化验证。
CSV导出拒绝不完整Trace是正确的保护，不应将lost事件忽略后宣称完整实验数据。

## 已确认与未验证

预检查无错误；CPU0/1计算、CPU2控制/设备绑核成功。
两个初始Bypass、任务内NMS及FFT四次CONFIG有实际恢复记录。
仅观察到一次Hard640推理，Soft352实际推理0次；RP1 ImageMake未在本次任务阶段运行。
不能声称已完成双模型联合切换、51节点闭环或DPR/NPU实际计算重叠验收。

## 后续部署约定

共享目录仅放压缩包及SHA：`/mnt/hgfs/ubuntu_share/experiment4.5.3/`。
板端压缩包及安装根目录统一为`/home/fmsh/experiment`，不创建新的版本化安装目录。
先确认旧实验进程退出；对具有单层顶级目录的当前包，在该目录执行：

```bash
cd /home/fmsh/experiment
PKG=formal_joint_board_package-17c7ca5-try9.tar.gz
sha256sum -c "$PKG.sha256" || exit 1
tar -xzf "$PKG" --strip-components=1 -C /home/fmsh/experiment
sha256sum -c SHA256SUMS
```

上述仅说明旧包的覆盖解压方法，不是要求重跑含已知缺陷的旧程序。
后续新包替换PKG文件名即可。保留runs、原始回传、lease及受保护Buffer现场，不使用tar删除选项或清理命令。
