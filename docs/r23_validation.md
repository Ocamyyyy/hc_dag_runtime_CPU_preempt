# r23软件验收报告

## 验证边界

基于r22提交`7ac549d`增量修改。未改冻结映射、RTA、原预算、标定原始记录或W3/硬件协议；没有启动板端程序。
所有下述Mock/Fake记录只证明软件协议，不能写作真实CPU/RP/NPU联合板测通过。

## 实际结果

| 项目 | 结果及证据 |
|---|---|
| 完整主机CTest | 52/52通过，18.91秒，`build/r23_ctest_verified.log` |
| 六组重点回归各重复3次 | 18次通过，24.96秒，`build/r23_window_repeat.log` |
| 现有合同300001ms计划 | 5/2/5/5，共17 Job，冻结合同不改 |
| 明确标识的34Job开发配置 | 精确300001逻辑tick计划10/4/10/10，34个唯一身份；半开边界L处不释放 |
| 34Job完整Runtime回归 | 缩放时钟、3秒实际窗口，324节点完成，Job/请求/Hard预测全部退休；不代表300秒实机运行 |
| 窗口末在途Hard请求 | 手动异步Backend保持未完成至关闭窗口，之后真实回调；窗口不伪造miss或取消，排空后退休 |
| SAR槽位与Buffer生命周期 | 一个槽位连续安全复用6个Job；持有输出或归档引用时竞争申请失败，归档后容量释放 |
| Soft队列容量 | 复用runtime_feedback的3请求/2接收/1拒绝回归，Hard和现有Job不被拒绝分支删除 |
| 输出文件 | 34Job测试实际执行窗口检查器和Trace导出，检查8种必需CSV/JSON文件存在 |
| 结果检查器负例 | 重复回调、Hard丢弃等记录返回失败；不把窗口协议验证称为设备数值认证 |
| 合同兼容 | 固定单Job、有限双Job、三RM及双模型相关原回归均通过；周期授权合同无需功能覆盖开关 |
| AArch64 | `formal_joint_board_test`编译链接完成；ELF64、Machine AArch64 |

52项包含原CPU/FPGA/NPU异步协议、抢占、路径反馈、资源保护与配置复用回归，没有跳过安全检查来取得通过。
缩放34Job运行窗口为300000逻辑tick，身份集合与精确300001tick计划相同；半开边界另行直接测试，不能将缩放实验伪写成物理300001ms实验。

## AArch64构建与工具链风险

```bash
ulimit -s 65536
MALLOC_PERTURB_=85 cmake --build build/aarch64/soft_overrun_m1 \
  --target formal_joint_board_test -j1
aarch64-linux-gnu-readelf -h build/aarch64/soft_overrun_m1/formal_joint_board_test
```

成功日志：`build/r23_cross_retry3.log`。
ELF SHA256：`8556a047e8520f55259b3e4204c23ca64e2c43b274e95a791bd29c2ac2a3e1ff`。

Ubuntu AArch64 GCC9.4交叉编译器在前三次构建中间歇发生内部Segmentation fault：

1. `frozen_deployment.cpp`，标准库string_view.h；`build/r23_cross.log`。
2. `eo.cpp`，标准库basic_string.h；`build/r23_cross_retry1.log`。
3. `eo_device_driver.cpp`，标准库hashtable.h；`build/r23_cross_retry2.log`。

单线程重试逐步完成这些翻译单元，最终目标完整链接成功。没有删除源码、改变优化目标或关闭安全检查。
调高编译进程栈不是已确认的根因修复（调高后仍出现一次其他翻译单元的ICE）；工具链间歇稳定性风险仍在，应独立追踪。
成功的增量目标构建不等同一次性干净构建必然稳定，不能隐去前三份失败日志。

## 提交后使用边界

使用说明及完整参数见`docs/r23_periodic_window.md`。本轮不要求用户启动板测。
最终合同尚未到达；`config/runtime/final_periodic.json`只是预留示例路径，不存在且不可用于正式运行。
新合同必须带相互匹配的执行参数、映射、RTA及初始路径余量，不能混用r22临时映射和新预算。
正式Job数量由合同周期与Offset及[0,L)推导，不硬编码34；旧single_job_only默认门禁保留。
SAR容量检查以按deadline完成及归档余地为条件，不是新的DDR/文件系统WCET或RTA证明；异常积压时失败收敛，不静默丢Hard任务。
对极大窗口保留调度器65536项动作身份保护及手工非结构化8192项身份上限，不声称无限时长无条件可运行。
