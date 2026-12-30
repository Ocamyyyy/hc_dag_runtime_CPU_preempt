# 校准R4四RM单Job合同接入

## 冻结来源

- 仓库：`https://github.com/Ocamyyyy/research2-v2.git`。
- 标签：`chapter4-four-rm-single-job-calibrated-r4-20261230`。
- 实际下载提交：`878969d7c20a8a99b04b67d1e43d90135d9f886d`。
- manifest SHA256：`bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480`。
- 本地完整字节快照：`references/chapter4/calibrated_r4_four_rm_single_job_20261230/`。
- 映射：`2a7ede9ec8ea6e45`。不是旧QHA/91834映射，也不是正式能耗优化胜者。

独立参考clone在忽略的`build/research2-v2-four-rm-single-job`，没有覆盖运行时或旧
冻结历史。本地包保留manifest要求的证据和在线模型源文件，以便完整性及差分检查；
它们不编译、不链接、不作为C++运行时或硬件执行器。没有拷贝离线优化工程或大型资产。
原仓库与冻结文件未修改；来源为用户明确指定的研究交接，未额外推定第三方许可证。

## 完整性与兼容性

冻结清单使用CRLF：Linux直接`sha256sum -c SHA256SUMS`会把行尾CR作为文件名一部分。
用`sed 's/\r$//' SHA256SUMS | sha256sum -c -`核验**82/82**通过；只转换校验器输入，
没有重写冻结文件或改变manifest SHA。`FrozenDeployment::load`同样仅剥离清单行尾CR。

新manifest没有旧版`bytes`字段，但每个payload均有固定SHA。只有本次确切manifest
身份允许这一格式，旧版仍要求size和SHA；依然拒绝多余文件、遍历、symlink和缺失条目。
功能场景没有周期实验窗口；加载器从单Job计划建立有限释放范围，不更改T/D/O。
Hard的`max_active_jobs:null`不被错误转换成Soft容量限制。

Ubuntu20.04默认Python3.8不支持上游验证脚本的`Path.is_relative_to`，运行时入口还使用
`int | str`，需要Python3.10或更新版本。独立Python3.11仅解包到忽略目录
`build/python_contract_check`，按发布资产SHA核验，并安装numpy/scipy。
在该解释器下，原`verify_bundle.py`与`runtime_entry.py --steps 0 --check-rta`
均已通过，返回`MODEL_INTEGRATION_CHECK_OK`及33764/94578响应界。
命令使用`-I -B`，没有修改冻结脚本、系统Python或在冻结目录生成字节码。
本仓库C++校验已核对全包、31/36＋8/8＋两份6/5模型、四RM映射、现有最新标定的
`proposed_scheduling_demand_ns`及目标RM配置预算；未额外增加25%裕量。

## 任务及释放

|任务|节点/边|周期ms|截止期ms|Offset ms|实际释放上限|
|---|---|---:|---:|---:|---:|
|Hard EO|8/8|60001|60000|0|1|
|Hard SAR|31/36|180001|180000|0|1|
|Soft EO1|6/5|60000|Best effort|7300|1|
|Soft EO2|6/5|60000|Best effort|14800|1|

`single_job_release_plan.json`由Model加载并核对T/O及51节点，释放上限在
`formal_pilot_release_counts`和`run_formal_experiment`执行。既有有限释放预算规则、
统一路径账本、超预算暂停/重评估、真实完成反馈、RM复用及异步Trace不被替换。
旧版本周期能力仍存在，但这一功能合同的`--periodic`必须拒绝。

## RTA及硬件边界

冻结并行资源模型响应界为EO **33764ms**、SAR **94578ms**，不作为当前W3串行
实现的响应时间证明。`w3_applicability.json`明确`serial_hard_deadline_guarantee_proven=false`、
`periodic_deployment_approved=false`、`all_51_nodes_completion_guaranteed=false`。
板端必须保留Hard-Safe准入，不能通过忽略设备锁保证Soft完成。

默认配置已指向此包并显式固定manifest身份；51个实际节点绑定复用已有应用、Backend
和Buffer工厂，不调用交接Python调度循环。初始真实Bypass加载仍在Job epoch前执行。
本次没有运行板端；最终须检查51实际完成、四RM、deadline、DPR、双模型和Trace。
独立FFT/NPU程序先验证最小受控计算通路，完整DAG资源级并行尚未交付。
