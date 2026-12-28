# 代码仓库与独立本地资产包

## 清理范围

大型运行输入、参考输出、模型及预编译SDK不提交Git；本地文件不删除。
`config/assets/local_assets.json`记录每个文件的仓库内相对路径、长度和SHA256。

| 组 | 文件数 | 原始字节数 | 用途 |
|---|---:|---:|---|
| sar | 5 | 107294432 | 完整输入、相位系数、增益 |
| sar-reference | 15 | 405282496 | 冻结阶段输出、独立CPU参考、可再生成frames.csv |
| eo | 17 | 16064337 | 模型、图像、Host Cast表及原节点初始化参考 |
| eo-sdk | 24 | 55239924 | AArch64 Icraft共享库及OpenCV/codec静态库 |

合计61个文件，583881189字节（约556.8MiB），从所有三个未发布提交中排除，
不是在包含它们的提交之后简单追加删除。保留原有已发布历史，不需要force push。

保留：五层源码、所有现用板端入口与必要主机回归、冻结合同/映射、算法差分夹具、
来源/版本/SHA说明、构建所需头文件，以及约100KiB的单节点小向量和已发布单帧FFT样本。
未凭大小删除真实Backend、设备保护或未知用途的第三方源码。frames.csv可通过原
`prepare_sar_references.py`再生成，也包含在独立参考包；程序执行只需要已版本化的节点manifest。

## 从当前本地文件导出

下面只读现有资产并在忽略的build/目录生成包，不访问硬件，不运行FFT/推理，
不从外部仓库加载依赖，不上传或下载数据。导出拒绝覆盖已有包。

```bash
python3 tools/local_assets.py verify
python3 tools/local_assets.py export --group sar --group sar-reference \
  --output build/local_assets/sar-data.tar.gz
python3 tools/local_assets.py export --group eo --output build/local_assets/eo-data.tar.gz
python3 tools/local_assets.py export --group eo-sdk --output build/local_assets/eo-sdk-aarch64.tar.gz
sha256sum build/local_assets/*.tar.gz
```

包由项目所有者通过SD/scp/私有介质保存和分发，不提交远端代码仓库；SDK、模型与
数据使用/分发权仍须所有者确认。资产包不是可运行的DAG程序，也不是新的硬件发布物。

## 新检出工程的恢复

从所有者取得对应版本包后，在工程根目录执行：

```bash
python3 tools/local_assets.py restore --package /path/to/sar-data.tar.gz
python3 tools/local_assets.py restore --package /path/to/eo-data.tar.gz
python3 tools/local_assets.py restore --package /path/to/eo-sdk-aarch64.tar.gz
python3 tools/local_assets.py verify
```

只恢复明确需要的组即可，例如只运行主机CTest时一个包也不需要；单独SAR完整
资产验证只需sar+sar-reference。工具按已跟踪catalog校验包身份、成员、长度和SHA，
拒绝路径穿越、软/硬链接、额外文件及不同内容覆盖。已有相同文件保留；不同文件
直接报错。恢复中断可能留下已校验的部分文件，重复恢复会继续核验，不伪称完整成功。

包都恢复到**当前工程内部**约定路径。CMake不引用DAGTest/FFTTest_UserSpace目录。
缺包只影响对应额外验收/设备构建，不得自动切换数据模式、用Mock或黄金输出代替计算。

## 构建与部署

```bash
# 干净源码检出，不需要完整数据或SDK二进制
cmake -S . -B build/host -DCMAKE_C_COMPILER=/usr/bin/gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/g++ -DHC_BUILD_HOST_TESTS=ON -DHC_BUILD_EO_DEVICE=OFF
cmake --build build/host -j1
ctest --test-dir build/host --output-on-failure
python3 validation/host/local_assets_test.py

# 真实EO适配器交叉编译：先恢复eo-sdk
python3 tools/local_assets.py verify --group eo-sdk
cmake -S . -B build -DCMAKE_C_COMPILER=/usr/bin/aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=/usr/bin/aarch64-linux-gnu-g++ \
  -DHC_BUILD_HOST_TESTS=OFF -DHC_BUILD_EO_DEVICE=ON
cmake --build build -j1
```

默认`HC_INSTALL_LOCAL_DATA=OFF`，install不悄悄附带完整SAR/EO数据。
需要完整运行包时先恢复/验证所需资产，再显式打开该选项，或按SAR板端文档手动
组包。SDK运行库仍是已启用EO程序的必要部署依赖，不能因不入Git而从部署中漏掉。
`config/**/SHA256SUMS`和vendor/data SHA列表可能包含独立资产；恢复后才能核对全表。

原有`build/board_package`、`build/sar_reference_package`及其他本地构建/部署产物
继续留在忽略的build/下，不随代码推送。没有自动删除数据，也没有执行板端程序。

## Git历史与备份

清理前远端main确认为`6a64b06c30b89347288be7cbef2438f6dca34828`。
旧三个本地提交备份在`build/git-backups/pre-asset-cleanup.bundle`，其基线前提也是
该远端提交；`pre-asset-cleanup-refs.txt`记录原SHA，重写映射保存在同目录。
备份含大文件，只供本地恢复，不添加到Git或推送；不创建会被`push --all`上传的备份分支。
本地.git暂时仍可能保留原对象/恢复信息，不代表它们会随`git push origin main`上传。
本轮不做激进gc、reflog清空或不可逆数据删除，不自动push。

## 本次实际核验（2026-12-28）

- 原本地主机树完整CTest：7/7，0.58s。移除完整数据依赖后，单纯Buffer形状测试改用
  临时稀疏文件；它不声称执行SAR或提供数值验收。
- 仅按Git索引导出的干净源码副本不含61项资产：独立配置/从零编译，CTest 7/7，0.21s。
- 独立资产工具7项测试通过：导出/恢复、已有文件不覆盖、缺失/损坏、穿越路径、链接、
  重复成员及损坏内容不发布。干净源码副本中同样7/7通过。
- 干净源码启用EO_DEVICE但未恢复SDK时，CMake明确拒绝；恢复eo-sdk包24项并验SHA后，
  AArch64所有目标（含原四个板端程序及调度检查器）从零编译链接成功。
- 三个实际独立包导出成功，归档内61个成员逐项重新读出验证SHA；包自身SHA也核对通过。
  本地所有61项原文件再次核验完整，没有因Git清理而删除或改变二进制内容。
- 没有执行板端程序、DMA、DPR或NPU推理；没有修改调度算法、RTA、硬件时序和Backend实现。

重写后的历史提交为`296cc83`（原c18d6b0）、`e3cfa00`（原51a0108）、
`8d95fa3`（原beca558）。这些SHA变化仅来自排除资产与父提交变化；源码树差异逐提交
限定为61项资产。最后的清理提交另外包含忽略规则、独立包工具、文档及主机fixture调整。
