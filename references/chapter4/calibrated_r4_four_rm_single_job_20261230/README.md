# 最新标定：四任务单 Job / 四 RM 功能验证合同

本包独立于正式能耗优化部署方案。映射是合法、并行模型 RTA 通过的非能耗最优功能测试方案；不纳入论文能耗比较，不替换V2或任何正式部署方案。

Hard EO优先级高于SAR。EO周期60001 ms/截止期60000 ms；SAR周期180001 ms/截止期180000 ms；两个Soft周期60000 ms、Offset7300/14800 ms。Hard响应界及逐路径预算见parameters/。初始RP均Bypass，计算CPU0/1，控制CPU2，RP0=10、RP1=11、NPU=20、Rec=99。

读取runtime_interface.json、single_job_release_plan.json，在Backend释放源为每个任务限制max_releases=1。保持离线周期、Deadline、未来预算与安全准入规则，不能用修改周期或删除预算实现单Job。合计51个计算节点；四RM在映射中覆盖，是否实际执行必须由板端完成事件核验。本包没有声称已运行板端或门控单Job仿真。

当前W3全局串行后备模型尚无完整队列/锁等待上界；本包不授权忽略实际资源锁或宣布整机硬实时。功能测试须记录实际deadline、锁等待、RM执行及DPR，不绕过在线Hard-Safe准入；资源并行模型与实际Backend条件需分别报告。预算为经验保守预留，不是证明WCET或实际执行时间下界。

所有来源为包内相对路径并附SHA。无需离线优化器，不需要在板端运行QHA。runtime_code/src为当前在线模型源码，实际设备调用、释放门控、Buffer/DDR保护、完成事件反馈由主线②接入。

Ubuntu验证及加载：
```bash
python3 scripts/verify_bundle.py --package .
python3 scripts/runtime_entry.py --package . --steps 0
```
第二条只加载合同，不执行四任务单Job。门控后应等待四个已释放Job完成或显式失败，不以固定短窗口冒充完成。

## 本次独立冻结

分支：`chapter4-four-rm-single-job-20261230`。
标签：`chapter4-four-rm-single-job-calibrated-r4-20261230`。
这是独立功能合同冻结，不是对原V2正式部署映射的替换。Git中以标签解析出的Commit为准，包内manifest.json与SHA256SUMS用于字节完整性检查。

## 当前W3串行后备模式

结论为**有条件支持功能验证输入，未获串行硬实时认证**。必须保留现有W3互斥、NPU/FPGA安全准入、完成事件和路径预算更新，并在Backend实现每任务max_releases=1的释放门控；不得通过忽略锁或绕过准入保证51节点都完成。

四任务各一个Job的W3设备占用合计59970 ms，CPU服务需求合计30199 ms。这只是固定预留时间下的工作量，不是串行响应时间界。总量小于SAR截止期不能证明EO的60000 ms截止期；包内33764/94578 ms响应界仍属于原并行资源模型。当前没有实际W3队列、锁等待与共享干扰上界，故不支持宣称当前串行模式已经满足全部Hard截止期，也不授权正式周期性部署。

串行模式下可先开展受保护的单Job功能测试，记录实际完成、deadline、锁等待及RM事件；Soft可能被延迟或拒绝。如果需要正式Hard-Safe结论，应先补充与实际W3保护域一致的阻塞分析和运行时复核。详见w3_applicability.json。

资源编号均为算法逻辑编号，不自动等同Linux物理CPU编号；主线②应核实线程绑核、W3保护域与Buffer所有权。expected_functional_events.json为待核对的映射事件期望，不是已执行Trace。

SHA校验：在本目录执行`sha256sum -c SHA256SUMS`。然后执行`python3 scripts/runtime_entry.py --package . --steps 0 --check-rta`核对并行模型RTA。它不启动板端执行。

