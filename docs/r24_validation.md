# r24软件验收与复现

## 已完成

| 验收项 | 实际结果与范围 |
|---|---|
| 冻结身份 | ff5ea2f4c74cce041cae3038f0de7e813ecad7aa，manifest ef219a2be95a982cfd1f152f90f0925f83f82cc3888b5b26834e920792821b08 |
| 冻结文件 | 220条SHA通过；上游副本与本地化副本的原版校验器结果一致 |
| 原版校验器 | VERIFIED，RTA_RECOMPUTED、ENERGY_RECOMPUTED、PATH_SLACK_EQUAL均true；不是重新搜索映射 |
| 冻结反馈测试 | 原版7项通过，未修改算法快照 |
| 主机完整回归 | 53/53通过；含旧正式合同、异步协议、余量反馈、Buffer区间、容量拒绝及生命周期测试 |
| 新合同运行时闭环 | 34 Job、314节点，四流身份独立；Mock缩放时钟，窗口关闭、排空及在线Job/请求/预测状态退休通过 |
| 对照工具 | BUDGET和MEASURED_REFERENCE各314节点；合成导出样本逐身份对齐及DPR/复用区分通过，不是板测记录 |
| AArch64 | GCC9.4、Release、HC_BUILD_EO_DEVICE=ON，真实本地SDK编译链接；RPATH为$ORIGIN/../lib |
| 硬件实验 | 本轮未启动，不能据主机测试或交叉编译宣称Hard截止期、真实并行或资源模型认证通过 |

5个重点测试曾各连续运行3次通过。最终完整回归日志及交叉构建日志随部署包validation_reports归档。
构建过程中发生过主机汇编器内部Segmentation fault，原日志保留在build/r24_host_build.log；单线程重试成功，没有删除安全检查或跳过失败测试。
SAR槽位回归曾暴露测试对weak_ptr.expired与底层容量析构顺序的竞态，测试现等待容量令牌实际退休；生产所有权释放语义不提前、不取消容量检查。

## Ubuntu编译及打包

本仓库本地SDK和独立数据资产须已恢复；不跨仓库链接，不把模型/SAR矩阵/SDK二进制提交Git。
当前验证缓存为build/host/soft_overrun_gcc10和build/aarch64/soft_overrun_m1，分别为主机与AArch64，不混用。

```bash
cd /home/fmsh/hc_dag_runtime_CPU_preempt
ulimit -s 65536
MALLOC_PERTURB_=85 cmake --build build/host/soft_overrun_gcc10 -j1
ctest --test-dir build/host/soft_overrun_gcc10 --output-on-failure -j1 > build/r24_ctest.log 2>&1
MALLOC_PERTURB_=85 cmake --build build/aarch64/soft_overrun_m1 -j1 > build/r24_cross_verified.log 2>&1
python3 tools/prepare_formal_joint_package.py \
  --build build/aarch64/soft_overrun_m1 \
  --hardware-manifest config/hardware/formal_joint_try9.json \
  --firmware-mode external --formal-periodic-package \
  --validation-log build/r24_ctest.log --output build/r24_formal_joint
cd build/r24_formal_joint
sha256sum -c SHA256SUMS
cd ..
tar -czf formal_joint_try9-qha93608-r24.tar.gz r24_formal_joint
sha256sum formal_joint_try9-qha93608-r24.tar.gz > formal_joint_try9-qha93608-r24.tar.gz.sha256
```

打包输出目录须为新目录；已有成功包不应覆盖。完整包包含模型、输入、参考数据、真实SDK动态库和冻结合同，因此明显大于仅更新ELF的增量包。六份BIN不在包内，仍由用户预准备。

## 放行边界

本包只准备300001ms有限窗口研究候选。MODEL_EXPERIMENT_READY=true不等于DEPLOYMENT_APPROVED；后者原值false不变。
53项回归不构成314个节点全部派发时刻与冻结Python逐事件相同的证明；物理W3保护及保守设备剩余需求是显式差异。
新映射没有继承旧四RM或临时三RM的RTA/初始余量。新RTA来自同一冻结manifest；它的并行模型与实际资源差异仍须结合板测和主线①复核。
Hard SAR的4402ms分析余量不能被当作当前额外共享阻塞的认证预算。
操作命令见r24_formal_periodic_commands.md；必须完整断电再上电、只读预检查通过后由用户手动启动，不删除lease、不自动重试。
