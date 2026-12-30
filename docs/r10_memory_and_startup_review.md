# r10：四RM启动、内存与独立并行诊断

基线：`b08ae696d1866cd5ba78e21f0717fb0687579464`。保持r9 RP1 M2注册、
r8不进行FFT数值验收的策略。冻结合同、映射`2a7ede9ec8ea6e45`、RTA、预算和
路径余量算法均未修改。所有板端步骤由用户执行。

## r9现场能证明什么

回传`four-rm-r9-cold-20230302-125945.hang-results.tar.gz` SHA256为
`d590e5de8e5030dca22b0ed09b9f44971c29cbd746c7510d7984c49228cca3ff`，本轮核验一致。
双模型1个Device、2个Session已初始化；RP0/RP1真实Bypass加载及恢复成功，
实际初始化DPR分别744366us、517997us，不属于Job响应时间。
`events.jsonl`仅包含EXPERIMENT_BEGIN，没有JOB_RELEASE、SUBMIT或完成凭据。
JOB_RELEASE原来晚于formal_release，故不能据此判定ReleaseTimer没发事件。
没有summary或正常归档receipt。没有事发时meminfo、线程栈或OOM记录，
因此尚不能把停滞归因于OOM、死锁、FFT、NPU或某个具体算子。
最后的Session quarantine提示来自关闭路径，不是故障原因。

W3 lease按当前工作目录（联合入口切入`data/eo`）和boot_id维护；
不得只在工程根下寻找lease，更不能删除它、换目录或重启进程绕过保护。

## 内存账本：不能将虚拟映射直接相加当作RSS

| 来源 | 静态可核实数量/边界 | 实际归属与限制 |
|---|---:|---|
| SAR ReferenceReplay 14份资产 | 364392160 bytes，347.51 MiB | r9逐份复制至sealed memfd，额外Shmem；SHA读取的原文件还可能留在页缓存 |
| r10同一组参考资产 | 逻辑字节数不变；memfd复制0 bytes | O_RDONLY文件描述符；共享文件页缓存，可回收，不承诺常驻RAM |
| SAR每Job真实输出与实际gain | 281685728 bytes，268.64 MiB逻辑文件长度 | ftruncate建立普通文件，不等于立即分配268.64MiB RSS；写回产生脏页和SD I/O |
| SAR固定输入/系数/gain | 已含参考资产集合 | 不再将同一底层文件或多个shared_ptr引用重复计数 |
| SAR逐帧CPU临时数组 | 4×samples×4 bytes；2048/4096点为32/64KiB | 每个实际执行CPU调用；FFT库工作空间另计，S4/S8/S11复用已有文件布局内核 |
| SAR逐帧FPGA临时数组 | 3×bytes_per_frame | 8/16KiB每帧，共24/48KiB，不是每Batch完整矩阵复制 |
| Hard EO公开任务Buffer | 每Job6790432 bytes | 两份RGB614400、两份C4 819200、joined1638400、三头268800、候选/输出各1008008、token16；另有私有CPU DagRuntime/图像参考，内部容量须实测 |
| Soft EO公开任务Buffer | 每Job4937240 bytes + JPEG | 两任务各一Job至少9874480 bytes + 两份JPEG；不与Hard模型输入混用 |
| 双NPU模型文件 | Hard raw7892776，Soft raw8032616 bytes | 文件长度不是Session运行内存；Network、SDK主机镜像/工作区未知，分别采样RSS/PSS和PL分配清单 |
| W3 PS DMA arena | `ARENA=8MiB`映射；r9初始化PS_highwater=5801984 | 从现有udmabuf物理区映射，不再分配每Worker私有arena；回传udmabuf128MiB/CMA池192MiB是容量/预留，不能再次加到RSS上 |
| PL DDR | 两模型phy_segment_map、SDK输入/输出、1MiB维护区域 | 独立于PS RSS；地址上限不是实测物理占用，运行时分配范围才是依据 |
| TraceArchive | Runtime/FPGA各8MiB排队字节上限，共16MiB | 容量上限，不是启动时全量分配；另有容器及最多4096条/队列的元数据 |
| DAG、预测、历史 | 当前4Job/51节点；有界历史及既有退休机制 | 不复制Buffer字节；实例/字符串/预测容器额外开销依运行状态采样 |
| Worker及线程栈 | CPU2、设备4、ReleaseTimer4、Runtime、归档、诊断等 | pthread默认栈保留地址不等于RSS；以Threads/VmStk/PSS和线程栈映射实测 |
| CPU协作式Fiber | 每Fiber1MiB可用栈加2页guard | mmap按需驻留，不得按所有节点重复算完整RSS；已有安全点及服务量计量不变 |

仅参考文件的r9 memfd复制加其原文件页缓存就可能达到约695.02MiB，尚不含SDK、
实际输出脏页、系统和CMA。若再将全部SAR输出页同时视作驻留，相关逻辑集合约963.66MiB。
这是压力场景的组成估算，不是本板实测峰值；不得据此宣称OOM已确认。
实际峰值需按PSS、MemAvailable、Shmem、CmaFree、cgroup和PL独立账本核验。

## ReferenceReplay优化与完整性

`SarReferenceData::load`默认VERIFIED_FILE：启动前仍核对全部文件尺寸、SHA、根路径；
持有O_RDONLY描述符和共享advisory flock，不复制364392160字节至memfd。
`BufferStorage::read`在读前后检查inode/size/mtime/ctime，修改时返回失败。
布局算子直接使用fd，因此在布局函数前后也核验身份。文件不可作为写Buffer，
真实输出仍为各Job私有文件，实际前驱完成和Buffer依赖不能被参考数据跳过。

普通文件不具有memfd内核强制seal：实验期间禁止修改、覆盖、删除参考资产。
元数据检查不是对恶意并发写者的密码学防护；O_RDONLY/advisory flock也不会禁止root写入。
保留`--sar-reference-storage sealed-memory`作为显式旧策略，不建议在未知内存容量板上盲试。

SHA校验仍在epoch前；首次/缺页后的实际pread、SD读取及元数据检查发生在Backend API中，
不从实际执行时间中扣除，也不增加或降低冻结预留预算。CPU服务量与I/O墙钟等待仍分开。
帧式CPU/FPGA请求额外输出`reference_read_us`（各参考read调用的实际墙钟时间，
含pread与身份检查），作为完整API时间的非加性子项；失败帧也保留已计量部分。
S4/S8/S11的文件读取与布局/写出混在原内核内，无法可靠拆分，字段保持-1，
完整布局API时间照常记录，不伪造纯磁盘活动时间或增量相对旧版的差值。
必须关注现有时间预算是否适用；本变更需要参考读取/布局受影响组合的定向时序复核，
不是重新开展79组合标定。无扩大Swap、drop_caches、强制清缓存操作。
文件缺页/阻塞pread也可能延长CPU帧间安全点的到达延迟，不能仅因CPU服务量较低就
认定可抢占阻塞仍符合原测量条件。该风险须在后续定向时序检查中单独观察，
不能用本机通过或file模式ready_for_run宣称冻结RTA已经覆盖新的存储等待。

## 独立即时诊断

`RUN.diagnostics.jsonl`不使用TraceArchive：O_EXCL/O_APPEND单行直接write，
CPU3上独立监测线程每2秒采样；控制检查点同时写`DIAG ...`至stderr。
每条记录含单调时间、PID/TID/实际CPU、meminfo、status（RSS/HWM/Swap/Threads）、
PSI、direct reclaim/allocstall/oom_kill计数及cgroup v1/v2限制/事件。
心跳增加smaps_rollup（PSS）和最多64个线程的comm/wchan（超出明确标记截断）；
wchan不能单独证明某把mutex的所有者。`tools/memory_diagnostics.py`独立只读采样并获取当前boot的dmesg。
不读取或写入设备寄存器、固件、flags，不依赖SDK回调才能记录。

覆盖Backend/模型前后、参考加载前后、每Task Payload、Runtime握手、ReleaseTimer工厂、
入队、Job锁/实例创建、formal_release、路径初始化、首次预测/提交、shutdown/join/Trace关闭。
首次提交与预测只诊断一次，避免无状态变化的派发重试产生日志风暴。
启动握手超过10秒会重复报告等待；心跳包含最后检查点年龄。
shutdown/join若受驱动或内核阻塞影响，仍可能无法按用户态超时退出；不能安全detach活请求。
本轮没有用强杀、伪造完成或删除lease来制造“有界退出”。

直接write可避免stdio/异步Trace积压，但仍受SD/内核I/O影响；不逐条fsync，
正常关闭时fsync，因此断电可能丢失最近页缓存内容。没有用户态方案能保证内核完全阻塞时写盘。

## 分阶段入口及边界

- `--diagnostic-stage initialize`：真实初始化、参考验证、四Task Payload准备，未释放Job即关闭；
  summary使用stage_passed，不把它标成51节点完成。
- `--diagnostic-stage first-submit`：保留冻结四Task首次释放参数；观察首个真实ACCEPTED提交后停止释放并排空。
  不是精确单操作隔离，轮询间可能有其他合法在途请求；诊断关闭可能取消未提交节点。
- `--diagnostic-stage full`：默认，四任务51节点完整联合入口，不改映射、Offset或预算。
- 所有实际硬件`--run`彼此间都需要用户按既有协议完成完整冷启动。仅inspect或只读内存脚本不消耗硬件lease。

## 独立FFT/NPU探针

保留NPU真实三头数值对照、FFT DMA/错误/超时检测，FFT原始输出仍保存但不做数值验收。
此前NPU在FFT提交前已完成，不能据API窗口宣称实际计算重叠。
本轮将已有FFT路由/模式准备提前到arm（NPU RUN前），记录
FFT_PROBE_ROUTE_READY_BEFORE_NPU_RUN；RUN钩子内仅继续真实事务。
DMA先S2MM再MM2S、完成轮询、cache同步及输出回收顺序不变。
仍以真实layer_before/layer_after和MM2S至S2MM时间戳判断证据；窗口不足返回INCONCLUSIVE，
不放宽PASS。整池缓存/command/provider/SDK回调和DPR排空保护尚未获得通用并行验证，
没有推广到Runtime或移除全局串行后备；非目标RP+DPR等组合仍待定向板测。

## 本机验收口径

本轮实际构建目录：主机`build/host/soft_overrun_gcc10`（隔离GCC10/gold），
AArch64 `build/aarch64/soft_overrun_m1`（GNU9、HC_BUILD_EO_DEVICE=ON）。
全量构建均使用`cmake --build <目录> -j1`；主机执行`ctest --test-dir <目录> --output-on-failure`。
冻结包82项SHA按只移除校验清单行尾CR的解析方式核验；原合同文件字节没有修改。

使用真实四RM冻结文件构建51节点/四RM协议回归，CPU执行小算术，设备为测试替身，
时间刻度缩放以缩短本机测试；原合同文件不变，不是板级数值、截止期或并行验收。
额外覆盖initialize/first-submit不能误报完整完成、诊断检查点、只读文件修改拒绝、
参考资产无memfd复制，以及探针路由在NPU pending前完成。
未完成板端首释放定位，未证明OOM，未证明新探针实际计算重叠或51节点完成。

本轮实际结果：主机CTest 35/35通过；四RM完整协议、initialize、first-submit、
FFT/NPU探针协议四项各重复5次通过；AArch64全目标构建与真实SDK链接通过。
恢复的全部364392160字节参考资产SHA通过，默认memfd_copy_bytes=0，已有S11真实CPU
布局输出与参考一致（不是FPGA或完整成像验收）。只读文件修改拒绝、参考IO计时字段和
CSV导出、当前boot lease只读拒绝检查均纳入主机回归。未访问开发板。
