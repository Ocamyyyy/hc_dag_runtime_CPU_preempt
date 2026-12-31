# r21 三RM功能配置与资源保护审计

## 变更与验收边界

本轮基于r20源码提交`bb9e18d`增量实现，不修改冻结四RM包、历史回传、Vivado或独立调度算法。
`three_rm_profile.json`是主线②独立功能配置；不是主线①重新签发的RTA/能耗最优映射。
三RM联合入口与局部DPR短测均尚待用户冷启动板测。主机协议模拟不能替代实际数值及硬件安全验收。

| 项目 | 实现 | 尚待验证/限制 |
|---|---|---|
| SAR所有12个M2节点 | 真实CPU实现；S3/S6固定CPU0，S9固定CPU1 | 不再在RP1执行M2；未重新做RTA |
| Soft ImageMake | 功能410，RP1，640×352，原真实算子及独立Writer | 新通用分阶段路径需板测 |
| NMS与Soft ImageMake | 原NMS输入、Guard2、保留同代S2MM、Soft输入交付、Guard3、原结果回传 | 输入/输出必须完成、同步后才回调；不保证每轮自然触发 |
| FFT与ImageMake | 已完成帧边界接纳对端；输入交付后执行下一完整FFT帧，Writer保留 | 不停靠未完成FFT帧、不重置模式、不释放RP0节点 |
| RP0局部DPR | FPGA-only短测：RP1输入交付后保留Writer/Buffer，RP0 FFT→NMS加载与恢复 | 非目标状态保持不等于实际计算重叠；未接入通用Runtime并发CONFIG |
| RP1局部DPR、真实NPU活跃DPR | 继续原有保护 | 未验证，不开放 |

## 参数来源与安全解释

父manifest SHA256：`bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480`。
父映射`2a7ede9ec8ea6e45`；独立映射`r21-three-rm-cpu-m2-soft-rp1-v1`。
标定文件`config/calibration/parameters_for_reanalysis.json` SHA256
`0e28a38b3d06e3a81ab7b133c4404feb694686236c6df78c7e6103d88ec74db9`。

各节点从对应合法资源的`proposed_scheduling_demand_ns`向上取整到合同tick，不叠加裕量。
S3/CPU0=318420000ns→319ms；S6/CPU0=314489000ns→315ms；S9/CPU1=232652000ns→233ms；
Soft ImageMake/RP1=146575000ns→147ms。其他节点重新核对同一参数文件；动态CPU使用两合法核预算最大值。
这些仍是有限样本经验预留，不是理论WCET。

不继承旧映射的RTA结果或初始路径余量。独立功能配置重建路径/EST/LST，初始Hard路径信用置零，
实际完成后的正向信用仍须通过现有剩余需求安全包络认证；超限扣减、已承诺Soft动作、有限未来预留不删除。
最小执行/重构需求设为零，不再把观测上界当作最早完成时间的下界。
零初始信用可能推迟Soft准入；不能为了让功能测试完成直接恢复旧余量或关闭安全检查。
这只是保守功能验证入口，不声明周期可调度性证明。正式安全保证仍需新映射的独立RTA复核。

## 资源冲突矩阵

| 组合 | r20及原串行后备 | r21三RM路径 |
|---|---|---|
| 同RP计算/配置 | 互斥 | 不变 |
| 两RP配置 | Rec串行 | 不变 |
| RP0 NMS + Hard ImageMake | 同代S2MM保留交接 | 不变；扩展Soft352几何/Writer判据 |
| RP0 FFT + RP1 ImageMake | 完整帧后让出，原RP1完整API | 新帧前准备两侧私有范围，Image输入交付后下一FFT帧与Writer上下文共存 |
| FPGA MM2S/Router | 一个本代输入事务 | 不变；从不覆盖尚未完成S2MM |
| Writer/Buffer | 原请求持有至真实完成、CPU可见 | 不变；五个/三个私有范围同步，不整池提前归还 |
| DPR + 非目标RP | 通用入口等待全局排空 | 通用入口仍保护；独立短测只开放RP0目标、RP1输入已交付且无DMA在途组合 |
| DPR + 真实NPU | 原显式授权与保护 | 局部DPR短测额外禁止SDK Session已初始化及NPU pending |
| NPU与普通FPGA | 原保护 | 本轮不扩大 |
| CPU与设备 | 可并行，CPU仅持自身区间租约 | 不变 |

`EoSession`不是简单删除mutex：成对事务在同一共享Session内协调控制寄存器与缓存所有权。
Soft对端只有经原Soft准入形成action后才获得`rp_transfer_granted`，不能靠降低优先级检查绕过安全接纳。
RP0在完整计算节点期间仍非抢占；所有BufferLease、RPStateManager、Rec及失败隔离继续有效。

## 局部DPR实现及未完成项

复用`shared_dfx_transport.c`原loader/sysfs请求方式，拆出只做文件身份/flags检查及加载的transfer阶段。
`dag_shared_local_prepare/transfer/restore`仅支持RP0 NMS目标，RP1已经完整接收Hard/Soft ImageMake输入，
DMA空闲，Writer本代上下文与范围所有权仍保留。准备/恢复只写目标Guard及RP0 GPIO请求位，
保留RP1 control、固件SHA、Writer上下文，不做全局DMA Reset。加载前后绑定目标SHA与大小，禁止重复提交/恢复。
加载期间不持Session mutex；短测自身不创建真实NPU Session，也不允许其他任务进入未验证组合。
恢复后仍等待Writer最后响应、CPU范围同步及完整输出对照；失败保留lease、隔离现场，不自动重试。

**通用Runtime局部CONFIG并发尚未启用**，检查字段`local_dpr_concurrent_runtime_qualified=false`。
尚需短测回传后，将已确认边界接入异步CONFIG Worker，并复核Rec、目标RP与对端阶段占用，
不能把短测候选直接写成通用硬件能力。RP1目标/在途RP0 RX/NPU活跃组合仍须独立合同与证据。
若Writer在位流加载前已完成，只能证明结果/上下文保持，不得宣称DPR与算核计算同时发生。

## 记录与源码

- `src/applications/formal_pilot.cpp`：功能配置校验、预算更新、旧余量隔离。
- `src/runtime/formal_runtime.cpp`：保留准入，向已接纳Soft请求发放阶段资格。
- `src/applications/eo.cpp`、`vendor/dagtest/dag/image_hw.c`：Soft352及FFT完整帧阶段协调。
- `vendor/dagtest/dag/shared_device.c`、`shared_dfx_transport.c`：局部DPR分段候选。
- `test/local_dpr_board_test.cpp`：真实Soft串行参考及RP0局部DPR保持短测。
- `src/runtime/runtime_manager.cpp`：请求发起`submit_begin_us`、接受返回`accepted_return_us`分别记录；
  实际开始可早于接受返回，但不得据此声称负排队时间。历史Trace不改写。
- 原生`RP_PHASE_PAIR_*`、`DUAL_RP_PHASE`与`TRANSFER_*`、Writer完成事件保留。
  API重叠、请求在途、Writer保持、真实计算重叠分别解释，不混为并行证明。

## 本机验收记录

- 完整主机CTest：50/50通过，最终一次15.30s；包括独立三RM、8Job/102节点协议回归。
- 四项重点回归各重复10次：40次全部通过，包括三RM、Soft352/NMS/FFT阶段协议、局部DPR及CLI。
- AArch64实际SDK构建：`formal_joint_board_test`和`local_dpr_board_test`均成功，ELF机器类型183，
  运行路径`$ORIGIN/../lib`；未执行开发板程序。
- 导入/本地实现当前清单562项SHA通过；原冻结manifest SHA保持不变。
- 离线重新检查r20原回传仍通过，未改写历史文件。
- 首次主机构建遇到gold链接器signal11，原日志保留；同一代码单线程重试通过。
  首次交叉构建主入口成功，新目标在那次构建规则中未识别，重新生成后两个目标均成功。
  不将重试成功说成编译器异常根因已解决，也没有删除安全检查来规避编译。

日志在`build/r21_ctest_final.log`、`build/r21_repeat.log`、`build/r21_cross_final.log`；
增量包包含验证日志及源码工作树SHA清单。软件通过不等于新硬件路径通过。
