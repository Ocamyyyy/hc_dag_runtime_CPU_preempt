# 四RM合同与FFT/NPU探针：软件验证记录

## 完成项

- Soft加速器超预算暂停与结算重评估已独立提交`eb93176`。
- 新冻结合同的manifest身份、82项清单、51节点、四RM、释放计划和标定预算匹配。
  独立Python3.11.18、numpy2.4.6、scipy1.17.1原样执行上游`--steps 0 --check-rta`
  返回`MODEL_INTEGRATION_CHECK_OK`；没有运行QHA或实机。
- 主机完整CTest **32/32**。`runtime_feedback`和`fft_npu_probe_protocol`各重复
  **20/20**；`formal_device_runtime`在下述测试夹具修正后重复**20/20**。
- `build/aarch64/soft_overrun_m1`使用GNU9、Release、真实本地EO SDK完整构建至100%，
  包括独立探针、正式联合入口、已有FFT/FPGA Manager与标定入口。
- ELF为AArch64，设备程序RPATH为`$ORIGIN/../lib`；没有执行板端程序。
- 结果检查回归覆盖FPGA旁路归档及receipt、重复native模型日志的单一来源计数，
  并拒绝M2只有CONFIG没有EXECUTION COMPLETE的伪完成记录。部署导出命令同步包含旁路文件。

## 回归中发现并修正的测试条件

`formal_device_runtime`原合成CONFIG预算为1ms，但测试主动保持该请求未完成，
等待三个Soft Job进入就绪状态。在较慢的一次调度中，这已真实超过声明预算，
触发保守模式正确的永久Soft门禁，因而等待批次的测试超时。
控制协议夹具现将此合成CONFIG预算设为50ms，仍保留200ms未来Hard释放、
同一预算扣减、批次中途失败和预留继承断言，并增加超时现场输出。
没有修改板端标定参数、冻结预算、运行时超预算检查或FormalScheduler算法。

## 编译器稳定性仍未解决

实际观察到GNU9以及隔离GNU10在不同标准头随机SIGSEGV，另有BFD ld崩溃。
GCC10交叉编译、沙箱外构建以及分离预处理均不能确定消除；独立Clang10也在标准头解析
时崩溃，其预处理复现文件已保存在诊断目录。不能将问题简单归为
GCC9源码缺陷，也不能声称已找到根因。最终GNU9依赖一致的增量构建成功，但经历
了失败后的恢复；这不是“干净构建始终稳定”的证据。
原诊断日志、失败记录、完整成功构建及CTest日志在`build/compiler_diagnosis/`。
替代工具链只下载/解包在忽略的`build/`，没有安装或更改系统默认编译器。
本部署包选择GNU9产物，不选择未经标定的其他编译器产物。

## 未完成与板测边界

- FFT/NPU探针使用真实硬件入口，但尚无本程序板测结果。串行数值、受控重叠数值、
  层计数证据和实际超时仍需用户验证；不把DMA窗口当作纯FFT IP busy时间。
- 通用DAG的资源级并行、按Buffer的缓存所有权、DPR局部分区排空及细粒度DMA/CDMA
  生命周期仍未完成。联合入口保留串行后备，不提供伪并行配置。
- 新功能合同不授权周期部署；其并行模型RTA不是W3串行截止期证明。
- 51个真实节点完成、四RM切换、双模型、无deadline miss及Trace完整性仍须板测。
- 历史79组原始标定未修改或重跑；若采用探针或后续分域改变API路径，应仅针对受影响
  FFT/NPU组合进行数值、计时及并发验证，不自行降低现有保守预算。
