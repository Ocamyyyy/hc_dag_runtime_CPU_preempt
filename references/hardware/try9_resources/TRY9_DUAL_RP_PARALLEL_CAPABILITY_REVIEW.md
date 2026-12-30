# TRY9双RP独立计算能力只读复核

日期：2026-12-30。唯一工程：`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222`。本轮没有修改工程、RTL、IP、XDC、DCP或发布物，没有启动Vivado、综合、Implementation、位流生成、仿真或板测。

## 1. 最终结论：保留单DMA和统一active_route

**本轮目标是两个RM的自主计算并行，DMA搬运可以按阶段串行，不是优化MM2S/S2MM双向并发吞吐。** 按此目标，不建议先增加DMA，也不建议先拆分输入/输出选路。

1. **NMS已经具备输入装载、内部计算、输出搬运三阶段解耦的结构。** 箱子装入本地存储后自主计算；完整mask已有本地缓存。RP0 Guard从3切2仅关闭stream，不断言RM复位；NMS继续计算，结果被保持，Router看不到被隔离的输出valid。因而可以用现有统一active_route切到ImageMake，之后在RP0仍为2时切回，再开3回收NMS结果。无需修改Router、NMS或增加mask FIFO。
2. **ImageMake已有独立处理与静态Writer路径。** 本代输入被100MHz接收端完全消费后，可以保持其run/stream/writer，使它继续尾部处理、填充及HP2写回，同时把共享DMA分配给RP0。现有接收计数及input_done可提供交接依据，不是必须先新增CDC empty接口。
3. **FFT/IFFT有流式算法存储和反压接口，但不能据此证明反压时整个帧一直在计算。** 保持run、关stream可保持接口状态；XFFT nonrealtime可能因输出阻塞而暂停流水。先用同样的阶段协议确认自主计算区间；如果实际算核因输出反压停住，首选静态局部输出捕获FIFO，不先拆方向或增加DMA。
4. 以上是RTL及接口条件推导，**不是双RP同时计算板测PASS**。尤其不能把NMS结果等待回传、FFT流水停顿或Writer等B响应的时间，都算作有效算术并行。

|优先级|方案|是否改统一选路|是否需要新硬件|
|---|---|---|---|
|首选A|现有Guard保run、隔离stream，单DMA分阶段复用|不改|不需要；先由主线②按协议评估|
|按需B|FFT静态出口捕获FIFO，允许暂不回传而继续当前帧|仍不改|只有证实反压限制计算时才实施；NMS暂不需要|
|备选C|独立TX/RX选路|改变选路|仅在后续目标要求一边持续输入、另一边持续回传且现有保持/缓冲不够时考虑；不是当前计算并行的必要条件|
|最后备选D|RP1第二输入DMA|更大改造|本轮不建议|

## 2. 身份绑定与证据边界

父配置、静态BB、NPU/W3 OOC均实际核验SHA；六份归档D_native BIN、对应发布原生BIT、六个逻辑OOC及六个标准物理RM DCP也已核验。BIN与发布BIT的e字段按32bit字序转换逐字节相符，RP0尾部为24B NOP、RP1为8B NOP，均与各自历史清单一致。详见READONLY_EVIDENCE.json及RM_IDENTITY_BINDING.csv。

|对象|SHA256|
|---|---|
|NPU/W3 OOC|`0f281d3d143616fc97e2419d0af53ae2c5d11fd671430e9f05fb996f992420db`|
|impl_nms_imagemake完整DCP|`4b8bade1968325118e31c617d6eea860583bcb8530ae1677a0f4610fffb20a00`|
|静态BB DCP|`afd71d2b26b919053682cf65b107690749a56b9b61e2f1fe5b28efb212581d0f`|

相关当前RTL、BD、XCI与可对应的try9既有源码归档一致，没有混用try12/try13观测/ECO结构。本轮没有重新打开DCP做网表查询，也没有重新做PR Verify。历史try9_B/BOOT.bin及部分native_BIT临时路径当前缺失，使用清单中明确登记的归档BIN与release_native_BIT，不伪称临时文件仍在。

r18四任务、51节点闭环按用户提供的最新事实记录；本轮未取得r18当前provider代码、板端BOOT/ELF绑定及逐阶段原始时间戳，不能声称已审计其具体锁实现，更不能将串行闭环扩展为计算并行验收。

## 3. Router的idle不是“两个RM计算完全结束”

实际代码为：

```verilog
// TOP
rp0_idle   = !r0_s_valid && !r0_m_valid;
rp1_idle50 = !r1_50_s_valid && !r1_50_m_valid;
// Router
safe_switch = rp0_idle && rp1_idle && !s_valid && !rp0_m_valid && !rp1_m_valid;
```

依据：TOP:95；TOP:96；ROUTER:16。

它没有NMS/FFT计算busy、ImageMake active、Writer outstanding或NPU/W3 busy输入。其目的在于避免正在可见端口上的数据被组合切换送错目标；帧中VALID空隙、CDC尚有积压时仍可能满足，所以它也不是全局排空保证。

**只保持RP0 stream开放时**，NMS结果一旦valid，切到RP1后Router使其ready=0，又要求所有RP输出valid=0才允许切回，确有返回限制。但当前Guard已提供合法保持方式，不必直接改Router判据：

```text
RP0 Guard=2：run=1 / stream=0
  rp_aresetn仍为1，RM时钟继续，配置状态保持
  输入valid=0，RM输出ready=0
  Guard向Router的输出valid=0
  RM内部可保持待输出结果；Router可在公共通路排空后切走和切回
```

关键代码：`rp_aresetn = run_resetn & run_sync`只由run产生复位；`stream_active`另外控制输入/输出握手。关闭stream不重置run同步器，也不清NMS/FFT状态。配置req/done的隔离条件同样是rp_aresetn，不是stream。G0:86；G0:131；G0:144；G0:195；G0:198。

因此本轮不是把“两个RP全idle”改成另一句宽松条件，而是建立**输入完整交付→保持运行但停靠输出→安全复用公共搬运通路→切回后恢复输出**的现有协议。即便Router允许commit，软件也必须先证明帧/代次和在途状态可交接。

## 4. RM逐项复核

### 4.1 NMS：原生三阶段解耦最明确

输入为6个头字＋3N个数据字。nms_axis_compute的LOAD阶段把箱子组织到1280bit×512的本地箱存储；每箱80bit，最大8192箱约80KiB逻辑存储。末输入后COMMIT写入完成的组，并产生core_start，随后COMPUTE不再读取外部AXIS输入。RM_NMS:113；NMS_CORE:99；NMS_CORE:67。

核心mask写入`masks[0:127]`，共128×64=8192bit=1KiB。`core_ready=(state==COMPUTE)&&(mask_count<masks_q)`与外部m_axis_tready无关；收齐全部mask后才进入EMIT。外层RESULT_HEADER的8个字及结果mask索引，仅在真实输出valid&&ready时推进。关闭RP0 stream时，核心继续比较并收集全部mask，输出阶段保持，而不是把正在进行的计算复位。NMS_CORE:20；NMS_CORE:66；NMS_CORE:117；RM_NMS:130。

RM的core_rst_n由aresetn和外层OFF/HEADER状态决定，**不直接接stream_enable**。正常输入已经完成的WAIT_CORE/RESULT_HEADER/RESULT_MASK状态中，Guard=2不会把它拉低。不能把空ARM取消时的run=0复位流程用于这里。RM_NMS:28。

最大结果为8字头＋256个32bit mask字＝1056B。现有完整mask缓存足以支撑计算后延迟输出，暂不需要额外mask FIFO。配置done只确认ARM并持续到最终结果消费，不是独立计算完成状态；若需要观察“仍在计算”还是“结果已就绪”，当前GPIO不足以直接区分。

### 4.2 FFT/IFFT：输入完成后的状态可保留，持续计算范围尚不能定量

rm_fft把输入直接接XFFT，外围没有完整输入帧队列或多任务缓存。XCI为pipelined_streaming_io、nonrealtime、natural_order、convergent_rounding、aresetn=true、aclken=false；输出ready真实接入XFFT。RM_FFT:57；RM_FFT:65；FFT_XCI:118；FFT_XCI:133。

末输入被接受后有内部算法/重排及输出过程。Guard=2不改变FFT aresetn、mode或配置握手，但使输出ready=0；按非实时AXIS接口可以停等保留状态。然而反压可能传播到内部CE而暂停流水，不能从“有BRAM/支持ready”推出“整帧计算能一直完成”。本轮未启动新仿真，也没有这一并发条件的板测数据。

未选Router及关闭Guard还会把输入data/keep/last置0，虽然valid也为0，仍应针对真实已冻结XFFT验证长时间无输入及输出停顿下的首/末帧数据。已有FFT异构DPR恢复异常另案处理；本方案试验期间不执行DPR、不增加复位/配置次数，不把DPR失败当成本并行协议的必然后果。

单帧2048/4096个32bit复数输出为8KiB/16KiB。只有当原生反压确实使计算无法与ImageMake重叠时，才增加局部捕获FIFO，见第6节。

### 4.3 ImageMake：可自主处理尾部，写回不占S2MM

两次32bit握手组成64bit输入组，处理/填充流水输出pad流。普通m_axis_tvalid固定为0；输出为pad→RP1 Guard→静态Writer→collecting_fifo→AXI64桥→HP2→PSDDR，与Router普通回传mux无关。RM_IM:27；IM_CAND:60；G1:61；TOP:177。

在本代输入完成后，内部处理、右/底padding、Writer FIFO和已接受AXI写事务仍可能未完成。保持RP1 run=1、stream=1、writer=1、quiesce=abort=0时，route改变不会复位它们。**GPIO opcode1同时写route和RP1这些控制位**；只写route/commit而把其它payload位清0，会人为撤销运行条件，不能归咎于Router本身。CMD:49。

已有输入排空证据来自Guard之后100MHz侧实际axis_valid&&axis_ready：service检查2G个字及最后TLAST，维护input_done/input_words；RM还记录input_frame_done/half_valid。结合本代MM2S完成、正确长度且无额外提交，可证明本帧输入已交付，不能只靠50MHz端口暂无valid或DMA Idle。TOP:180；SERVICE:65；SERVICE:104。

## 5. 保留统一active_route的执行时序

### 5.1 NMS先输入，与ImageMake独立计算

```text
共享搬运槽1：route0、Guard0=3，NMS ARM并装载完整输入
  为任何提前输出预先建立合法的NMS S2MM结果上下文
→ MM2S本代输入完成后，Guard0=2（不复位，不重ARM）
→ route1：共享搬运槽2，给ImageMake输入
  [NMS用本地箱存储比较并收集完整mask] 与 [ImageMake处理] 可重叠
→ ImageMake输入在100MHz侧完整交付，保持其run/writer
→ Guard0仍为2时切回route0，再Guard0=3
→ 共享搬运槽3：完成NMS结果回收；ImageMake独立Writer可继续
```

三阶段的数据搬运按槽安排，**不以MM2S/S2MM同时传数据获得收益**。同一DMA可能保留尚未完成、暂时不发生握手的NMS S2MM上下文；该上下文仍归NMS所有，不可重置、换Buffer或交给ImageMake。预先建立接收上下文，是为在CPU关闭stream之前可能出现的输出提供正确收容，而不是强迫双向传输优化。不能假定“尚未编程S2MM就一定ready=0”。

若NMS在关闭stream前已经全部完成，功能仍可交接，但不计NMS计算并行；若仅部分输出已接收，应保留同一S2MM上下文至最后TLAST，不能重新从结果头开始收集或丢弃已接收字。当前同步duplex API若坚持等待TX和RX都结束才返回，必须由主线②拆成阶段操作；这是软件生命周期表达问题，不先改路由结构。

### 5.2 FFT先输入，与ImageMake重叠

```text
route0、Guard0=3：配置并输入一个完整FFT帧，接收上下文已建立
→ 输入完成，Guard0=2，保留运行/配置状态
→ route1输入ImageMake，FFT状态保持并在原生反压允许范围内继续
→ ImageMake输入交付后，Guard0=2时切回route0
→ Guard0=3，完成同一帧输出回收；ImageMake Writer继续
```

这套现有协议可检验状态保持及是否有真实FFT计算重叠，但不能提前保证整帧一直算完。如果反压只使FFT等待输出、没有有效重叠，不把任务驻留时间记为计算加速；优先评估出口捕获FIFO。

### 5.3 ImageMake先输入的零硬件方案

先完成ImageMake输入并确证交付，在保持其run/stream/writer的情况下切route0，启动FFT或NMS。可利用的只是ImageMake尾部处理/Writer窗口。若等Writer frame_done后才释放DMA，窗口已为0；若实际尾部短于控制/初始化开销，也没有有用收益。

## 6. 最小局部缓冲与可选观测

NMS已有完整结果缓存，不添加重复mask FIFO。对FFT，**若需要在Guard0=2时继续捕获结果，FIFO必须处于RM原始输出与Guard输出隔离之间，或等价地区分“捕获”和“对外回传”门控。** 简单放在Guard被屏蔽后的dma_m_*侧，stream=0时FFT ready仍为0，不能解决停算。

推荐候选位置：`RP0 RM原始AXIS输出 → 静态捕获有效门控/FIFO → 原Guard的rp_m_* → Router`。FIFO向RM提供空间ready；Guard=2只阻断FIFO向共享通路输出，不阻断本代合法结果捕获。输入捕获必须由静态run/本代capture_enable控制，DPR/run=0期间禁止消费RP毛刺。保持84bit RP边界，不改FFT算术、NMS、配置握手或复位语义。

成本上还可先评估把同一捕获FIFO放在FFT RM的算法外包装层，仍位于Guard之前：仅改rm_fft包装和重综合该RM，冻结XFFT底层IP及NPU；若在原Pblock内可容纳、静态锁定和PR兼容得到确认，可能只需重实现FFT相关配置。不能提前承诺可复用原BOOT/部分文件。静态侧方案则可冻结FFT RM OOC，但必须重建新静态Shell。两者均是后续必要性明确后才提交的候选，本轮不实施。

4096深、DATA32/KEEP4/LAST1的逻辑存储为151552bit＝18.5KiB；实际BRAM、FWFT可用深度和旁路寄存器须后续确认，不能按16KiB数据量直接报物理BRAM用量。一次只接纳已准入的一帧，保存TLAST/计数/epoch；输出最后字写进FIFO不等于S2MM/PSDDR完成。DPR或下一任务前必须排空并处理该静态FIFO，不能复位RM后把上代队列误当清空。

若需要论文级“两个算核确实同时工作”的证据，可选最小静态观测：RP0实际输入末握手、Guard前原始output_valid/最后输出握手、RP1输入/最后pad事件及Writer最后B完成时戳或快照。NMS在正常无错误包下原始结果valid可界定mask已备齐；当前GPIO config_done无法区分计算和等输出。这些是观测建议，不是实现计算并行的先决硬件修改；本轮不添加监测器。

## 7. 重叠时间的可核实估计

没有r18本代输入结束、计算结果就绪、Writer最后B及Guard/路由交接的同源时间戳，不能给可靠的实际毫秒收益。

|组合/时序|可用区间|定量边界|
|---|---|---|
|NMS先装载、再ImageMake输入|NMS末输入后的本地比较，与ImageMake输入/处理的交集|取决于箱数、数据分布与控制开销；大N更值得评估，小N可能交接前已结束。完整mask保持时间不是计算时间|
|FFT先输入、再ImageMake|FFT末输入后剩余运算与ImageMake处理的交集|原生反压是否冻结及何时冻结未知；不能把整个停靠时间当算术重叠|
|ImageMake先输入|输入交付后至尾部处理/Writer完成|可能很短，先测是否足以覆盖切换及RP0准备；不等于整帧ImageMake时间|

参考工作量：32bit@50MHz单方向输入2048/4096点的理想下限为40.96/81.92μs，不是FFT自主计算时长。NMS输入为24+12N字节；输出为32+4×ceil(N/32)字节。若ImageMake G=640×352且每组两个32bit输入，输入1802240B，理想MM2S下限9.0112ms；这段时间可作为“NMS先装载”的候选重叠区间，但不是保证的并行收益。

尾部量级：collecting_fifo为616×64，每项512bit有效数据，最多4096B有效数据；桥另持64B，总4160B已缓存有效数据，不含未产出的算法/padding。桥一笔理想接收间隔为11个100MHz周期（1个接收、1个AW、8个W、1个B），65笔理想约7.15μs。**它只是无反压下的缓冲工作量参考，不是尾部上界、板测耗时或可获得收益。** DDR竞争/B等待可延长尾部，同时拖慢另一任务。FIFO_XCI:417；BRIDGE:21；BRIDGE:35。

典型单图像关系下末有效像素后还可能输出`padr+padb*(width+padl+padr)`个padding点；处理流水、channel配置和背压另计。padding=0时尤其不能假定剩余一个整帧时长。

主线②可先记录软件观测时刻及每代结果，不新增硬件：输入完成确认、Guard2读回、route ACK、另一任务输入开始/末交付、Guard3、各自结果完成。轮询时刻仅给事件观测边界；只有任务时间重叠而无计算活动证据时，应报告阶段重叠，不写成两个算核全程同时运算。

## 8. NPU并行的硬件与软件边界

NPU专用硬AI、PLDDR及CDMA与共享AXI DMA不是同一个计算/搬运模块。TOP的Router和两Guard没有NPU busy/W3 busy输入。W3 busy仅由本命令AW/B计数控制，不是RTL全板执行锁。W3:5；W3:15；TOP:97。

|限制|性质|正确边界|
|---|---|---|
|同一共享DMA的完整搬运槽|硬件唯一通路|按阶段串行，不能两任务同时提交同一通道；等待结果的上下文也不可覆盖|
|统一Router|通路选择|现有Guard停靠可支持本轮计算解耦；不必为此先拆TX/RX|
|RP0/RP1的本地运算与NPU硬核|实例/资源分离，无显式全板busy联锁|结构允许并行；真实并行数值及带宽影响尚待验收|
|HP0共享DMA、HP1 CDMA、HP2 Writer、HP3 NPU服务|共享PSDDR竞争|不同接口不等于无限带宽，缓冲区及cacheline所有权必须分离|
|NPU与CDMA/DetPost的PLDDR访问|共享Native存储域＋私有访问顺序|不得覆盖活跃INPUT/FTMP/输出；W3不证明全局排空|
|GPIO shadow/seq|软件共享控制|命令及响应快照短锁；保留RP0低3位和另一任务控制状态|
|NPU Session/MMU/模型配置|软件及私有核合同|同Session单提交者，执行中不重装MMU/模型或复位|
|AXI DMA Reset|真实全引擎影响|SDK明确reset one channel resets the whole engine，停靠结果仍在时禁止用Reset重用DMA|
|DPR/设备恢复|独立生命周期风险|本轮固定配置并行不开放活跃计算时DPR或全局恢复|

证据：DMA_DRIVER:289；NPU:1449。NPU计算保持模型与PLDDR缓冲不变时，RP0使用独立PSDDR区，或RP1把下一帧准备到另一PSDDR区，没有发现必须串行的直接RTL条件；仍须包含Runtime/DetPost实际使用的PSDDR目标区，不能只核对一个INPUT地址。下一帧向同一PLDDR INPUT上传要等既有所有权及可见性条件，不能把预处理完成等同可覆盖NPU内存。

W3只修复PLDDR→PSDDR局部AXI写完成；device.reset(1)不是全局内存屏障，私有NPU跨任务访存顺序不能由W3推导。r18全局保护可能承载这些条件，不能只因没有硬件全板busy就删除它。主线②应细化搬运槽、RP驻留/执行、GPIO短锁、Writer帧、CDMA命令、NPU Session和具体PS/PL缓冲区所有权；本轮不修改其代码。

## 9. 备选改造及成本，不作为本轮首选

|备选|仅在何种情况下考虑|范围/成本|
|---|---|---|
|静态状态快照/输入末握手代次|当前接口不足以可靠形成调度交接账本或证明活动区间|TOP/命令读回小范围增加状态；不改RM，不必先改Router选路|
|FFT出口捕获FIFO|实测原生反压使有用计算区间不足，且需要暂存整帧结果|TOP/静态捕获门控、FIFO及生命周期读回；仍保留统一active_route|
|独立MM2S/S2MM选路|未来要求另一RM持续输入同时必须回传本RM，不能等到搬运槽切回，且缓存也不能满足|改变Router/CMD/TOP及读回协议。对本轮“串行搬运＋计算并行”没有已证实必要性，暂不实施|
|第二输入DMA|未来必须两个输入引擎同时供数且前述方案不足|新DMA/OOC、互连、控制映射及普通RP1软件适配；本轮不建议|

四个HP均已使用，没有可直接宣布空闲的HP。若最后确需新增RP1 MM2S-only DMA，优先评估共享HP0，axi_smc两SI变三SI、GP0互连四MI变五MI；不迁移NPU HP1/HP3和Writer HP2。现有双向DMA OOC参照为1623 LUT、2087 FF、2 BRAM Tile、0 DSP；当前axi_smc为2713 LUT、3881 FF；RP1输入CDC为114 LUT、218 FF。这些是现有OOC报告值，**不是新DMA或新互连增量、不是严格上界**。实际FIFO BRAM、物理布局及新增资源须后续实现确认，不报无依据精确工期。

## 10. 是否值得重新生成硬件

**现阶段建议不重建。优先让主线②评估当前Guard停靠协议，先NMS/ImageMake，再FFT/ImageMake，观察是否存在有效计算重叠。** 不再把拆分TX/RX、加第二DMA或完整数据平面重构作为当前目标。

如果NMS协议因当前软件duplex阻塞/每任务Reset而串行，先解决软件阶段状态表达；如果FFT证明状态保持但因反压停算，再提交局部捕获FIFO方案。若需要新状态读回，可单列最小观测版本，不同时混入多项行为改动。

任何静态FIFO/状态/选路改动都产生新Shell，需要顶层综合、父/子原生Implementation、时序/DRC、九配置PR Verify与六标准RM一致性、新完整BIT/HDF及配套部分文件；不能与旧try9部分位流混用。未改六RM及NPU/W3/MIG等OOC优先冻结复用，不能因重做静态物理实现而无差别重新综合NPU。保留原频率、算法、复位/配置语义及Pblock；实际时序/资源通过前不承诺实现成功。

源码ID的完整路径、行数、SHA、XCI字段、现有IP资源及身份核验结果见READONLY_EVIDENCE.json。详细操作及安全边界见TRY9_SINGLE_DMA_HANDOFF_PROTOCOL_DRAFT.md。本轮所有并行用法仍为待验证协议，不冒充板测通过。
