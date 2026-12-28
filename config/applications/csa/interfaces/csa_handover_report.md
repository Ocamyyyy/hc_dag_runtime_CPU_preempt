# 双Backend与九次标定交接

MATLAB原始交接包已迁入`../calibration/`，7份JSON/CSV、README及实验总结
均通过原SHA256SUMS.txt校验。导入过程中没有修改任何原始数值或文件内容。

M1/M2/M3各3次执行、数值与成像验收PASS，资源数依次为10/20、2/28、30/0
（CPU/FPGA）。M3使用peak-safe-pow2-v1，14列增益8192→4096，零饱和，
三次实际增益表和最终图像一致。这些是交接报告中的真实实验结论。

九次DAG均值：M1 59,878,030 us，M2 71,641,233.33333333 us，
M3 60,533,661 us。它们含I/O、适配及控制开销，不是核计算时间或WCET。

接口生成：`python3 tools/freeze_handover.py --write`；只检查：
`make handover-check`。工具编译并运行实际C DAG构建器导出30节点32边，
根据C能力生成58项节点/资源能力，按原始CSV导入90条逐Batch统计。
生成文件写入`interfaces/`，当前测试同时验证原示例与C生成器没有漂移。

主线①入口为本目录三份JSON；主线②入口为现有C Backend API，见
`csa_execution_contract.md`。接口没有实现RuntimeManager、DFX或WCET分析。

原MATLAB小包未包含Trace。已另从既有VM共享回传目录导入九份原始Trace、
环境/正常退出等小型日志，及一份去重后的M3实际增益表，不复制阶段BIN。
逐一核对run_id和DAG总耗时与MATLAB表一致，全部通过独立执行轨迹审计。
现已保留270个原始节点样本及全部9次的原始ELF/配置/映射身份，
每条已报告统计与真实样本重统计一致；没有根据统计值反推样本。
来源索引及校验和为`../calibration/returned_trace_sources.json`和`RETURNED_SHA256SUMS`。
原MATLAB包原始字节和校验和未修改。历史编译命令、独立DMA/cache/core时间及WCET仍未提供，
保持NOT_RECORDED/null；大型数值产物仍在原验收归档，软件交接不复制它们。

正式源代码、配置、五个运行数据文件和build/csa的清理前后SHA审计见
`../../../docs/cleanup/freeze_audit.json`；清理明细及外部恢复方法见
`../../../docs/csa_project_cleanup_report.md`。
