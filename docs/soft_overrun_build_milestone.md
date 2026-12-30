# Soft非抢占超预算保护：独立里程碑

## 实现边界

`RuntimeManager::formal_plan`在ACTUAL_FEEDBACK下发现尚未实际完成的Soft
加速器操作超过已接纳占用界时，暂停新的Soft接纳。FPGA批次结算前不清除此门禁。
操作结算后，仅删除对应的临时超预算原因，并重新执行现有反馈安全包络检查；
不清除其他故障原因，不重置当前路径扣减、已提交操作或未来预留。
不强制中断已经执行的非抢占操作，不改变冻结算法。

`validation/host/runtime_feedback_test.cpp:soft_overrun_case`通过保持真实异步
协议回调未完成，验证NPU超预算期间新FPGA请求不能进入CONFIG，结算并重新检查
后才允许继续。该测试验证软件协议，不代表硬件耗时、数值或安全认证。

## 构建诊断

Ubuntu GCC 9.4.0在干净、单线程Release构建中于多个不同翻译单元的标准库头随机
SIGSEGV，最初涉及`src/runtime/experiment.cpp`和`locale_facets.h`；还观察到
GNU ld/BFD 2.34崩溃。典型编译参数为`-O3 -DNDEBUG -std=c++17 -MD -MT ... -MF ...`。
同一源文件的独立重放能够成功，带依赖文件参数的三次重放也成功。
32MiB线程栈、禁用单进程ASLR均未消除问题；软件包完整性检查未报告差异。
尚无确定的最小触发程序，不能认定已修复GCC 9根因。

验证用替代工具链仅解包到`build/toolchain_host_gcc10/root`，未安装或修改系统默认。
Ubuntu包版本为`10.5.0-1ubuntu1~20.04`，主机链接使用系统gold；AArch64仍使用原
交叉编译器、Release优化及真实本地SDK。

## 实际验证

- `build/host/soft_overrun_gcc10`：完整构建成功，CTest **29/29**。
- `ctest --test-dir build/host/soft_overrun_gcc10 -R '^runtime_feedback$' --repeat until-fail:20 --output-on-failure`：**20/20**。
- `build/aarch64/soft_overrun_m1`：`HC_BUILD_EO_DEVICE=ON`完整单线程构建成功。
- 诊断和测试原始日志在忽略目录`build/compiler_diagnosis/`，未进行板测。

该里程碑不宣称已经完成W3资源分域、FFT/NPU硬件并行或新四RM合同验收。
