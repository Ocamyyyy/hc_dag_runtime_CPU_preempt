# 显式授权的 NPU/DPR 实验通路

## 本次决策

按用户授权，不再以“尚未证明 NPU 与配置传输重叠”为理由阻止实现实验通路。
保守模式仍为默认；实验模式允许资源管理器通过既有 FpgaBackend::configure 提交
合法 RP/RM 的 CONFIG，包含 NPU Session 驻留空闲期间和 SDK forward 调用窗口。
不把这种实验授权标记为生产安全、Hard-Safe 保证或数值验收。

这里不是无条件关闭所有锁：同一 RP 执行冲突、唯一 Rec、RP/RM/firmware 映射、
初始化/隔离要求、DMA/CDMA 所有权及已隔离设备拒绝复用仍然有效。
“资源管理器想请求 CONFIG”不等于可以覆盖另一个节点正在使用的 RP 或同时写两次 firmware。

## 最小接线

实际组合 provider 必须同时选择两个显式选项，不能只从旧全局锁中删除判断：

```cpp
LinuxFpgaManagerPaths paths;
paths.prepare_flags_once = true;
paths.experimental_npu_dpr = true;
paths.acknowledge_unverified_dpr = true;
auto configuration_driver = std::make_shared<LinuxFpgaManagerDriver>(mappings, paths);
auto session = std::make_shared<EoSession>(output_directory, true);
```

`mappings` 继续提供显式 resource/rp/function/bitstream→basename；不得拼接名称、加载
其他 Shell 的 LED 位流，或按旧 TRY9 清单覆盖当前硬件发布物。
建议先完成配置 Driver 的 flags 一次准备，再初始化模型 Session。
已接受 CONFIG 仍由独立 Worker 异步执行，既有回调恰好一次契约不变。

Guard 状态区分：普通独占硬件所有者、显式实验 EO Session、初始化/设备准备、纯CPU、
NPU调用窗口及输出搬运。普通 FFT/CSA 或未选择实验模式的 EO 所有者不能被此开关绕过。
纯CPU计算不占用配置通道。实验 Session 的初始化、输入上传、FPGA操作及输出CDMA
不能与 CONFIG 无约束冲突。

NPU SDK forward 前开放实验窗口；真正完成原 ready/layer 判据后，输出 CDMA 等待
当前已接受 CONFIG 结束，最多10秒单调时间，再关闭窗口并独占输出搬运阶段。
这是复用 RPTest “输出搬运等待配置返回”的控制边界，不延长或伪造 NPU 硬件计算。
该阶段及排队可能增加完整 API 占用，不能省略、重复计时或宣称仍满足原时间预算。

## 第一错误与生命周期

- 实验 CONFIG 接受后失败会锁存全局 quarantine，RP进入既有 ERROR，禁止盲目重试。
- NPU异常、配置等待超时或并发设备失败不能返回成功输出；现有错误机制继续报告失败。
- 输出等待超时不表示 PCAP 已取消，也不会替设备释放仍在使用的配置令牌。
- 实验 EO Session 关闭保留 Native Session/工作区，不调用物理释放；不清 lease、保护标记
  或未知事务，不自动 reset/recover。实际现场 Buffer 和 lease 本轮未操作。
- 这套协调只在同一个运行时进程内生效，不是跨进程互斥或 Native 全局排空证据。
- 内核配置调用可能阻塞、硬件可能挂死、输出可能静默数值错误；不能保证所有问题都会
  干净地返回错误码。默认关闭实验模式，板端操作由用户手动进行，不能追加自动重试。

成功 CONFIG 会推进本地配置 generation。旧 resident-only EO Adapter 不再声称其
初始固定 FPGA RM 仍驻留；其 FPGA 再执行会要求真正的动态 RP 适配/重绑定。
NPU Session/Buffer仍保持驻留；不能通过改一个标志伪造重新加载后的 RM READY。
该 generation 仅是本进程确认 CONFIG 成功的记录，不是硬件身份探针。

## Trace

ReconfigurationResult 和 Runtime 的 CONFIG 记录携带：
`experimental_npu_dpr`、`npu_session_at_submit`、`npu_call_active_at_submit`。
`physical_compute_configuration_overlap=NOT_ESTABLISHED`：这些字段最多证明软件调用
准入上下文，不能等同于 PCAP 实际传输与 NPU 计算重叠。
原 CONFIG API/执行时间、错误码和身份不变；配置完成仍不能推进 DAG。
Native 的 `experimental_config_output_barrier` 为非加和项，包含在完整 NPU API 中。

## 入口与当前限制

```sh
./bin/formal_joint_board_test --root . --inspect-only \
  --experimental-npu-dpr --acknowledge-unverified-dpr
```

两参数必须同时提供；默认只读，单独一个参数报错。此命令只展示所选策略，不启动硬件。
**四任务入口的真实组合 provider、双模型运行时迁移和CPU适配仍未全部完成，--run仍拒绝。**
不能把一个参数开关当作已经接通51个真实节点，也不能用假 Driver 补齐缺失功能。
本轮开放的是可复用 Driver/Session 层实验准入和数据回传屏障，不提供冒充完整联合运行的命令。
旧 LED 板端程序未添加并发实验开关，避免将其专属位流误用到当前 NPU Shell。

构建/主机验证：

```sh
cmake -S . -B build/host/stage8-recovered -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host/stage8-recovered -j1
ctest --test-dir build/host/stage8-recovered --output-on-failure
cmake --build build/stage8-board-recovered -j1
```

`experimental_dpr` 使用普通文件和显式 Session 状态桩，验证默认拒绝、双重授权、NPU调用
窗口/空闲准入、纯CPU并存、配置通道互斥、输出屏障、白名单、失败隔离和回调契约；
`experimental_dpr_timeout` 独立进程验证超时隔离。它们不执行真实推理或重配置，不提供数值证据。

本轮实际结果：全量 CTest 19/19 通过，约6.1秒；上述两个实验测试各连续20次通过。
AArch64 全目标及额外 eo_cpu_adapter_check 链接通过，未执行目标程序。
GCC9 曾在标准库头中出现 internal compiler error；增量重编后通过。另发现失败编译
遗留的0字节检查目标对象，删除该构建产物并从源码重新编译后完成链接，未改动源码绕过。
日志分别为 build/dpr-ctest-all.log、build/dpr-repeat.log、build/dpr-cross-last.log、
build/dpr-cross-optional-rebuilt.log。现场 Buffer、lease、FPGA Manager和板端均未操作。
