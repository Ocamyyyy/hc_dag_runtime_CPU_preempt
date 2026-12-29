# 第四章正式场景冻结与主线②部署交接

本包版本：`chapter4-formal-dual-soft-20261229`。
算法及正式实验来源 Commit：`935d289f65eeee7122b74fe019c458a7202c3321`。
云端仓库：https://github.com/Ocamyyyy/research2-v2
交接分支：`chapter4-real-pilot-handoff-20261228`。
最终交付版本由同名Git标签定位；完整Commit SHA使用 `git rev-parse chapter4-formal-dual-soft-20261229^{commit}` 取得（最终交付消息同时给出实际SHA）。SHA不能嵌入其自身提交内容，标签是本README与最终提交之间的稳定关联。

## 一、已经冻结的唯一正式部署候选

使用完整384候选预算结束后的 **QHA / Search Seed 91832**，按最低训练BOUND_UPPER选定。没有根据Soft验证、RM覆盖或板端展示替换winner；没有新增M2覆盖约束。LLH-only的较低训练上界仅属对照，未替换本包QHA方案。

|Task ID|任务|周期/ms|相对截止期/ms|Offset/ms|优先级|节点/边|
|---:|---|---:|---:|---:|---|---|
|0|Hard EO|15001|15000|0|高，priority=0|8/8|
|1|Hard SAR|90001|90000|0|低，priority=1|31/36|
|2|Soft EO 1|15000|无硬Deadline|7300|在线Soft策略|6/5|
|3|Soft EO 2|15000|无硬Deadline|14800|在线Soft策略|6/5|

编号越小Hard优先级越高。两个Soft流共享同一类型的DAG和参数，拥有独立task_id、Job编号、输入及Buffer所有权；不是复制一份Job同时执行两次。每流最多3个活跃Job，按原过载丢弃规则处理。Soft为Hard-Safe约束下的best effort和AoI/进度效用，没有每个周期请求必完成的保证。

正式模型窗口 **[0,900001) ms**，从0初始化，未假定进入稳态。两个Hard周期互质，H=1350105001ms，不展开整个H。RP0/RP1初始明确加载Bypass，设计级驻留功率分别0.154/0.304mW；必须由Backend在t=0前实际确认，不能当成未配置或免费初始化。

## 二、主线②读取顺序

1. `scripts/verify_bundle.py`：校验全部文件SHA、RuntimeManager规范化SHA、合同引用和必需Schema字段。
2. `frozen_scenario.json`：任务实例、时间单位、优先级、服务要求、策略权重、窗口及禁用能力。
3. `runtime_interface.json` + `runtime_interface.schema.json`：Hard逐节点固定映射，Soft已选实现，路径响应界/余量、资源及功耗口径。接口中一tick=1ms；原测量注册表单位ns，向上取整后的需求已在节点合同中给出。
4. `deployment_input.json`：完整备选实现、数据依赖、API需求/活动区间、重配置及参数共享关系。所有可执行来源引用相对本包根目录。
5. `contracts/`：冻结`dagtest-rt-v1-pilot-20261227-r1`的三类图、输入资格、Buffer、Backend及测量证据。原`optimizer_parameters.json`的applications路径属于原工程索引；完整参数已嵌入`parameters/timing_registry.json`及deployment_input，无需读取缺失的外部execution_parameters.json。
6. `parameters/`：完整RTA结果、路径初始余量、最终映射、能力/活动参数、均值与经验保守值、资源兼容和环境信息。
7. `runtime_code/src/`：本次原调度器逐字节快照；同名源码可在仓库`src/`找到。在线移植模块与适配边界见`RUNTIME_ADAPTATION.md`。
8. `benchmark/`：已经完成的正式QHA仿真基准；不需要在Ubuntu重跑搜索或900s窗口。

原始证据可能保留Windows来源路径文本；它们仅是溯源，不是运行时依赖。部署入口和合同引用不读取任何Windows绝对路径。原始镜像、模型文件及bitstream本体不在本包中，主线②按合同中的SHA和输入资格绑定自己的Linux资产。

## 三、资源与映射

- CPU逻辑0/1执行计算；控制CPU逻辑2不参与节点映射。测量CPU_workers为物理0/1、control_core为2；主线②须显式确认自己的affinity，不能直接把逻辑ID当成已验证的物理绑定。
- 测量CPU频率1000000kHz、OpenCV/OMP/OpenBLAS线程数均1，输入预加载、工作区及Buffer驻留。改变这些条件需要重新核对参数适用性。
- RP0=10，仅FFT/IFFT、NMS；RP1=11，仅M2、ImageMake；NPU=20静态单资源；Rec=99共享互斥。
- Hard节点在所有Job中使用相同资源。Hard FPGA每次完整DPR；NPU非抢占、零DPR，不请求Rec。
- 本场景Hard EO的RP0 NMS资格为最多8192候选框且整数框条件已满足；超限不得静默截断，也不得在线临时改CPU后继续声称原RTA成立。应拒绝超出合同的输入或使用另行验证的映射/降级合同。
- Soft ImageMake固定RP1，两流的NMS选择CPU；CPU节点实例在线选择CPU0/1，NPU固定20。不得在Backend按方便自行换成另一实现。
- Soft FPGA复用由实际resident身份与准入判断决定；在线FPGA动作先扣减/重规划，NPU使用更新后的同一余量再准入。

## 四、仿真基准与能耗口径

本包是已经完成的模型结果，**不是板端硬实时认证或实测功耗**。900.001s内Hard EO完成60个、SAR10个，deadline miss=0；两Soft流完成60和59个，共120请求，末尾1个在途、0丢弃。

实际计算启动：FFT60、NMS60、ImageMake119、M2=0。RP0正常调度中跨功能切换60次；RP1只使用ImageMake。DPR121次，Soft复用118批。`configuration_events.csv`按config_end更新resident，保留同RM自重构和Bypass初始加载；不能把所有DPR都当成功能切换。

Hard RTA界EO11949ms、SAR88380ms，最小任务余量3051/1620ms；逐路径数据以JSON/CSV为准。完整逐Job响应及deadline检查、Soft完成率/响应、资源时间线、预算日志、驻留区间和切换序列均已提取。

Hard-only长期功率界 **[849.250101,856.420971]mW**，10000事件边界预算后仍为PARTIAL，无EXACT。它不包含Soft新增功耗，不能覆盖或替代混合窗口整机功耗。NPU项只是配套PL及活动估计，不是NPU硬核实测功耗；活动时间分离和功率假设保持原样。

`soft_utility.json`给出可由完成事件精确复算的AoI完成改善量、首次有效结果后的AoI和吞吐。逐动作完整策略评分未保存在原实验中，明确为N/A；不拿事后AoI指标伪装原策略总分。

## 五、真实Backend的安全前提

执行需求是隔离条件下观测尾部加25%的经验保守估计，**不是证明WCET**。本次冻结的是固定确定时长模型；其中minimum_e=e仅用于该仿真模式，不能在真实可变时长条件下把上界当最早开始下界。

测量时设备IO锁、DDR、控制核、通知、模型切换及Buffer租约尚无整机并发证明。软件互斥不证明DDR隔离；若Backend全程串行设备调用，与本包并行资源模型不同，须明确建立占用/阻塞界或隔离条件，不能直接继承整机硬实时结论。NPU Session不构成禁止DPR的条件。

真实提前完成回调、Hard驻留跳DPR与信用回收尚未实现；本包不启用。Soft驻留复用已实现，并在准入时按rec=0直接计费，不存在一笔可再次退还的DPR余量。完整说明见下一文档。

## 六、Ubuntu独立校验与极小集成

```bash
git fetch origin
git fetch origin tag chapter4-formal-dual-soft-20261229
git switch --detach chapter4-formal-dual-soft-20261229
git rev-parse HEAD
cd handoff/chapter4/formal_dual_soft_20261229
python3 scripts/verify_bundle.py
python3 scripts/runtime_entry.py --steps 20

# 可选：只重新核对本映射的正式RTA，无搜索、无大窗口
python3 -m pip install -r requirements-offline-check.txt
python3 scripts/runtime_entry.py --check-rta --steps 20
```

loader可以将整个包复制到仓库外后运行，不依赖父仓库实验目录。它先校验SHA，再加载已冻结RTA及原始预测调度器，初始化四任务。此入口是模型集成检查，不是Backend完成回调实现。

主线②无需移植QHA、LP、驻留证书和EXACT循环检测。它应消费固定映射与RTA结果，移植/复用在线状态、预测调度、统一准入和事务式资源更新。关键函数及准确行号见`implementation_map.json`，机器可读能力状态见`runtime_adaptation_contract.json`。不得先启用尚未闭合证明的余量回收机制。

`manifest.json`列出全部payload文件及SHA；`SHA256SUMS`另覆盖manifest本身。生成的pycache不属于payload。发布Git标签和最终消息中的Commit SHA用于固定整包版本，不覆盖历史第二/三章或前次实验。
