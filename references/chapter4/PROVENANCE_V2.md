# 正式 v2 冻结交接来源

- 远程：https://github.com/Ocamyyyy/research2-v2.git
- 标签：chapter4-formal-dual-soft-20261229-v2
- 标签对象：6ab4e33334fe7b92e43b1d8e544ea4c750e11eca
- 解引用提交：167a0c14f8695eb932bd55deae16de5c800c07e7
- 包路径：handoff/chapter4/formal_dual_soft_20261229_v2
- manifest SHA256：70a51eeb9816710e1a118944f31a7b1b60707c097cf0f2b5b909799d97b79004
- runtime_interface SHA256：8a15e7900abb66ee15d00cfa18a0d0790567fddfab7c9c4dfa5b4ea1700901e6
- 本次主线②远程 main 核对值：c166919f088753ef8691d203e3fb1c1c170e163e，与本地基线一致。

完整复制92个 manifest 载荷及 manifest/SHA256SUMS，不修改冻结文件。
QHA/91834、mapping_id=72ee495fa78ee209；7处SAR资源映射变化，EO RTA11949ms、
SAR RTA88384ms，SAR最低路径余量1616ms。旧版包和旧算法回归继续保留。
运行配置切换整个 v2 包，未拼接旧版路径预算或仅更换 mapping 字段。

冻结算法源码与 v1 相同；本轮不运行优化搜索、长窗口仿真、MATLAB/Python数值实验。
包自带 Python 校验器使用 Python3.9 的 Path.is_relative_to；Ubuntu20.04 Python3.8
需仅在校验进程内提供等价兼容方法，不能修改冻结载荷。C++ loader 独立校验固定SHA、
完整载荷、路径、清单及模型结构。源仓库许可边界沿用 PROVENANCE.md，不把SHA当许可证。
