# 第四章新QHA正式部署冻结包 v2：主线②集成入口

冻结标签：`chapter4-formal-dual-soft-20261229-v2`。分支：`chapter4-real-pilot-handoff-20261228`。
仓库：https://github.com/Ocamyyyy/research2-v2 。

本次正式采用 QHA/91834，mapping_id=`72ee495fa78ee209`。这是完整384唯一候选搜索结束后，10次QHA重复中最低BOUND_UPPER的可行候选，没有功能覆盖约束，也没有按Soft结果重选winner。其他方法可以并列相同上界；没有全局最优证明。原标签`chapter4-formal-dual-soft-20261229`和提交`51323ca00819b0d93b9d08925987faafca226166`保留。

本README的最终Commit由上述不可覆盖标签确定：`git rev-parse chapter4-formal-dual-soft-20261229-v2^{commit}`。构建基线Commit与发布Commit分别记录，不能在提交自身内容中嵌入其自身SHA；交付消息提供实际发布SHA。

## 1. 主线②首先更新哪些内容

切换到本包的完整`runtime_interface.json`及相应参数表，不能只更新mapping字段。新RTA为EO11949ms、SAR88384ms；SAR初始路径余量最低1616ms（旧版1620ms）。逐路径以`parameters/hard_rta_full.json`、`parameters/path_slack.csv`为准。原在线算法源码不变，无需移植新的搜索或准入算法。

`parameters/mapping_changes.csv`给出7处SAR节点变化；`parameters/final_mapping.csv`给出全部51个计算模板节点；`parameters/grouped_mapping.json`提供分组视图。Hard EO映射不变。Soft仍由同一名义负载均衡规则选择：两个ImageMake用RP1，两个推理通路用静态NPU，其余CPU实例在线分配。

## 2. 冻结场景

|任务ID|任务|节点/边|周期ms|截止期ms|Offset ms|优先级|
|---:|---|---|---:|---|---:|---|
|0|Hard EO|8/8|15001|15000|0|0，高|
|1|Hard SAR|31/36|90001|90000|0|1，低|
|2|Soft EO 1|6/5|15000|best effort|7300|在线Soft策略|
|3|Soft EO 2|6/5|15000|best effort|14800|在线Soft策略|

逻辑CPU0/1用于计算，CPU2用于控制；RP0=10（FFT/IFFT、NMS）、RP1=11（M2、ImageMake）、静态NPU=20、共享Rec=99。物理核心绑定及频率、线程数、Buffer与输入规模按`contracts/workload_and_environment_contract.json`核对，逻辑ID不自动等于板端物理核心。

两RP初始为Bypass，须在t=0前确认实际配置和版本；驻留假设为0.154/0.304mW。完整模型窗口为[0,900001)ms，不表示已进入稳态。NPU不请求Rec；NPU Session不禁止DPR。

## 3. 两阶段板端入口

1. 四任务各一个Job：读取`single_job_release_plan.json`。保持首次Offset，只在Backend释放源对每个task_id施加`max_releases=1`；总共51个计算节点。**不修改**离线合同的T/D、路径预算及未来保留规则。模型loader的20步检查并不模拟板端的释放门控；该门控由主线②执行。
2. 正式周期运行：读取`periodic_release_plan.json`，使用原周期与Offset，窗口[0,900001)ms，独立Job编号与Buffer命名空间，每Soft流最多3个活跃Job。

两个阶段均消费同一完整接口。主线②提供Backend实际完成事件、CPU剩余工作、状态版本、模型切换、Buffer释放及Trace采集。真实提前完成和DPR节省的安全信用回收须按`RUNTIME_ADAPTATION.md`完成，不得把上界当下界或重复退款。无需重新跑QHA。

## 4. 已有仿真基准与设计级功耗

新候选已有完整窗口，未为本次交接重复运行。Hard完成70、零超期；Soft119/120、零丢弃、末尾1个在途。FFT/IFFT60、NMS60、ImageMake119、M2零；RP0功能切换60，DPR操作121，Soft复用118。功能切换与重配置次数分开统计，不把初始化加载视为实际计算。

Hard-only长期功率界为**[848.617731,855.771145]mW**，10000事件边界后仍为PARTIAL，无EXACT。相对TIME_FIRST参考的模型节能区间为**[3.962763%,4.765541%]**。相对旧QHA部署上界下降0.649826mW（0.075877%），区间重叠，不能声称真实长期功率严格更低。

`parameters/energy_summary.json`和`hard_energy_components.csv`列出CPU、NPU配套PL、RM驻留、RM动态、DPR五项。保持50%活动时间假设，不把完整API时间当纯计算时长；NPU仅估算配套PL，不是完整硬核实测功耗。Hard-only功率界不包含Soft新增功耗，不替代混合整机能耗。

`benchmark/`提供逐Job响应、资源Trace、resident、DPR序列、共享路径扣减、Soft批次、复用、已实现AoI指标。缺失历史逐动作评分保留N/A。本包是模型结果与设计估算，不是开发板实测或整机硬实时认证。

## 5. 读取顺序与可移植性

1. `scripts/verify_bundle.py`校验SHA、候选身份、最低QHA上界、完整映射、RTA/路径预算、能耗和实际Trace。
2. `frozen_scenario.json`、`runtime_interface.json`、Schema、release_plan。
3. `deployment_input.json`、`contracts/`及`parameters/`：31/8/6合同、全部备选能力和活动参数。入口均使用包内相对路径；原测量origin文字只作溯源。
4. `runtime_code/src/`、`implementation_map.json`、`RUNTIME_ADAPTATION.md`：原在线算法及关键函数定位。主线②移植状态/预测/准入/扣减/重规划；离线QHA、LP、证书、EXACT无需搬到板端。
5. `candidate_identity.json`、`source_manifest.json`、`evidence/`：源搜索、收敛曲线、10次QHA摘要及新Trace指纹。原大缓存和pickle不发布。

合同中的经验保守预算来自测量条件下观测值加裕量，不是证明WCET。DDR/CDMA、设备互斥、NPU模型切换、通知及Buffer等待尚需Backend给出实际占用界或隔离条件，不能由本包SHA校验推导出板端保证。

## 6. Ubuntu获取和独立加载

```bash
cd /path/to/research2-v2
git fetch origin chapter4-real-pilot-handoff-20261228
git fetch origin tag chapter4-formal-dual-soft-20261229-v2
git worktree add --detach ../research2-ch4-v2 chapter4-formal-dual-soft-20261229-v2
cd ../research2-ch4-v2
git rev-parse HEAD
cd handoff/chapter4/formal_dual_soft_20261229_v2
python3 scripts/verify_bundle.py
python3 scripts/runtime_entry.py --steps 20

# 可选：重算本候选RTA并比对所有路径，无搜索、无长窗口
python3 -m venv .check-venv
. .check-venv/bin/activate
python -m pip install -r requirements-offline-check.txt
python scripts/runtime_entry.py --check-rta --steps 20
```

`runtime_entry.py`是模型加载检查，不连接实际硬件。主线②RuntimeManager应以本包根目录为相对路径基准加载接口和release_plan，不能继续引用旧路径余量表。后续板端适配不修改该只读冻结包；修改请在独立分支与Backend配置中记录。
