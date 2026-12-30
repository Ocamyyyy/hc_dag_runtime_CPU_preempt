# try9_B 双RP FullRM＋静态NPU硬件接口说明

版本：`TRY9B-FULLRM-20261223-r1`；2026-12-23。面向Ubuntu测试程序及主线② RuntimeManager。本文及同名JSON是当前候选版本的软件接口入口；历史W3/V2资料保留作证据，不作为需要另行拼接的接口正文。

## 1. 版本、身份与当前状态

实际工程：`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.xpr`。交付：`D:\Workspace\SARTest\SAR_DualRP_EO_DFX_Integration_bit\try9_B`。初始RP0=NMS，RP1=ImageMake，NPU/W3静态驻留。

原生九配置Implementation/时序/路由门禁、八个原生子配置完整PR Verify、同一套六份标准物理RM的九组合及18项实际部分帧比较均已通过。现存HDPR-8等告警按实际复位证据保留，不能写成零告警。原生Run与标准组合核验是两套结果：原生最小WNS报告为0.000ns；最终标准组合报告WNS均+0.027ns、WHS均+0.050ns；不混用数值。

用户最新确认“当前位流上板重构测试通过”，记录为`PASS_USER_CONFIRMED`。未提供本次组别、逐配置/逐转换列表和原始日志，不能扩展为九组合、切换后SAR/EO数值、双RP并行或NPU活跃DPR全部通过。首轮优先C组；不要求重做已经确认的测试。

### 1.1 六种RM及真实身份编码

|软件RM标识|RP/时钟|硬件可观察身份|选择与初始化|
|---|---|---|---|
|`rp0_nms`|RP0/50MHz/84bit|输出包word6=`0x4E4D1001`，不是MMIO ID|部分BIN选择；config_req上升沿ARM每包|
|`rp0_fft`|RP0/50MHz/84bit|无独立RM ID|部分BIN选择；mode_sel0..3并重新配置|
|`rp0_bypass`|RP0/50MHz/84bit|无独立RM ID，config_done不能辨别类型|部分BIN选择；配置ACK后使用|
|`rp1_imagemake`|RP1/100MHz/267bit|kind2，邮箱0x8C=`0x494D0001`|重写全部参数；只MM2S输入|
|`rp1_m2`|RP1/100MHz/267bit|kind1，邮箱0x8C=`0x4D320001`|重新装载全部系数后处理|
|`rp1_bypass`|RP1/100MHz/267bit|kind0，无独立ID；cfg响应0|关闭Writer；双DMA透传|

**没有硬件统一的0..5功能编号。** 上表字符串是软件资源标识，不是新增寄存器值。RP0 mode仅定义FFT运算模式，不负责选择NMS/FFT/Bypass。RM选择必须绑定实际加载BIN的SHA、目标RP及软件代次；RP1再核对kind/ID，NMS核对包版本。不能把mode2当作M2编号。

### 1.2 相比try8_B的明确变化

- RP0 Bypass增加一拍弹性寄存器，50MHz下空载内部延迟增加20ns；逐拍数据、KEEP、LAST和稳态吞吐合同保持。
- FFT mode_sel=2的缩放调度为`0xAA9`，实际内部完整配置字为`0x15520C`，总右移11；理想关系为`2*ifft(x)`。不是`0x15540C/AA9`。软件仍写mode_sel=2，不把内部配置字直接写GPIO。
- NPU＋W3 OOC SHA保持`0f281d3d143616fc97e2419d0af53ae2c5d11fd671430e9f05fb996f992420db`。NPU、Dummy FF、PLL、MIG B、W3、静态MMIO、RP接口、Pblock及50/100MHz合同没有本轮功能修改。
- 本轮18份BIN是同一六种RM的三组处理版本，不是18种RM；每组各六份标准部分位流。A/B/C控制包差异见第14节，不能以FDRI相同保证所有私有控制瞬态均等价。

### 1.3 实际连接关系与时钟

|服务|实际通路|接口/时钟|
|---|---|---|
|共享AXI DMA|PS HP0↔SmartConnect↔DMA↔Router↔目标Guard/RM|32bit AXIS，DMA/Router50MHz；21bit长度|
|RP1数据|Router50MHz↔双向AXIS Clock Converter↔Guard1/RP1|RP1为100MHz|
|ImageMake输出|RP1 pad语义流→Static Writer→AXI64写桥→rp1_hp1_smc→**PS HP2**→PSDDR|Writer/HP2接口100MHz；名字含hp1不表示PS HP1|
|NPU普通HP0/CDMA|AI_Mate `S_AXI_HP0`→**PS HP1**|普通AXI64，NPU侧UI200MHz|
|NPU普通HP1|AI_Mate `S_AXI_HP1`→**PS HP3**|普通AXI64，UI200MHz|
|NPU GP0|PS GP0→AXI互连M03→AI_Mate|NPU入口100MHz，进入UI200的CSR桥|
|NPU GP1|PS GP1→AI_Mate→gp1_manager|GP100MHz，后端按模块UI200MHz|
|私有AI通路|PS_AI的AI_GP、AI_HP、AI_EXHS、AI_SCAN、AI_STATUS与AI_Mate|不是上述普通GP/HP的别名，保留厂商接口|
|PLDDR|AI_Mate读写仲裁→MIG Native UI→板上DDR3|UI200MHz、512bit事务；不是AXI B响应接口|

GP监测位于NPU侧握手路径，统计该处GP0/GP1的真实AXI事件，不等于整个PS GP0上的DMA/GPIO访问总数。专用AI PLL目标860MHz及原厂Dummy FF保持；RA控制时钟为100MHz，不把RA时钟、PLL locked或普通计时器增长当作核内RUN接受证明。[BD:1–3020；TOP:35–101；NPU、CLOCK、CLOCKXCI：附录A]

## 2. 全局控制、时钟和DMA

### 2.1 地址与共享限制

| PS物理地址 | 大小/内容 |
|---|---|
| `0x40400000` | 64KiB，AXI DMA Simple寄存器 |
| `0x41200000` | 64KiB，GPIO0：ch1命令输出32bit；ch2状态输入32bit |
| `0x41210000` | 64KiB，RP0 Guard：ch1低2bit输出 |
| `0x00000000..0x3FFFFFFF` | 本工程PS HP DDR地址映射；**不是Linux可任意使用的缓冲区** |

证据：[BD:1–3020]、[BD:1–3020]。RM和Writer的`cfg_addr`是邮箱内8bit字节偏移，**不能直接加到某个PS MMIO基址访问**。

```text
GPIO/Router/DMA/RP0：50MHz
PS DDR ↔ HP0 ↔ DMA32 ↔ Router ─route0─ Guard0 ↔ RP0 FFT/NMS/Bypass
                            └route1─ AXIS CDC ↔ Guard1 ↔ RP1（100MHz）
                                                     ├M2/Bypass → CDC → DMA S2MM
                                                     └ImageMake pad → Static Writer → AXI64 → PS HP2 → DDR
```

只有一个DMA，route0/1互斥；不支持两个RP并发提交DMA，也没有RP0→RP1串联。RP1/Writer侧为100MHz（HP端以当前BD连接为准），实际BD含双向AXIS Clock Converter。C端不得改变PS时钟后继续引用当前时序结论。[TOP:1–208]、[BD:1–3020]、[BD:RP1 AXIS Clock Converter及FCLK连接]

### 2.2 GPIO输出与状态

GPIO通道偏移：DATA1 `+0x00`、TRI1 `+0x04`、DATA2 `+0x08`、TRI2 `+0x0C`。GPIO0 ch1固定全输出、ch2全输入；RP0 GPIO为2bit固定输出。可初始化TRI1=0、TRI2=0xFFFFFFFF，不能靠TRI改成与IP配置相反的用途。[BD:1–3020]、[BD:1–3020]

`0x41210000`：bit0=`stream_enable`，bit1=`run_enable`；0=隔离并复位，2=释放复位但流隔离，3=开放流。局部复位由静态Guard产生，PR期间必须保持低，随后同步释放。RP0没有软件可读的独立`pr_safe`。[G0:68–87]、[G0:96–160]

`0x41200000` DATA1：低3位服务RP0，bit[1:0]=mode、bit2=config_req；高29位服务RP1：payload[23:0]在[26:3]，opcode在[30:27]，seq在31。**整个程序用同一个锁和GPIO影子字更新，不允许RP0配置与RP1命令各自覆盖整字。** 影子字仅用于写控制字，不能代替寄存器真实读回。[CMD:25–55]

读取`0x41200008`：

| 位 | 名称 | 生命周期及软件用途 |
|---|---|---|
| 0 | RP0 config_done | 配置握手后保持；RM reset清零 |
| 1 | RP1 pr_safe | 保守单bit同步与控制联锁；还须满足任务/输入CDC排空前提 |
| 2 | writer_service_idle | 实时快照；空闲不代表无错误或已运行一帧 |
| 3 | combined_error | Writer error OR RP1 RM error；不允许屏蔽后宣称PASS |
| [5:4] | active_route | 0=RP0，1=RP1，复位3；只允许commit 0/1 |
| 6 | route_error | sticky；无软件清除口，只系统复位清除 |
| 7 | RP1 rm_idle | 实时快照 |
| [9:8] | rm_kind | 0=Bypass，1=M2，2=ImageMake |
| 10/11/12 | FIFO idle / bridge idle / mailbox idle | 实时快照，有CDC延迟 |
| 13 | command_ready | 没有待提交或等待响应的命令 |
| 14 | response_toggle | 每次邮箱响应翻转，**不是每条GPIO命令都翻转** |
| 15 | command_error | sticky；opcode6清除 |
| [31:16] | response_half | opcode7冻结响应的低/高半，或兼容模式低半 |

证据：[TOP:1–208]、[CMD:30–67]。低位遥测通过握手快照传输，并非100MHz同一时刻的总线直读；不要将过渡状态拼成“已完成”。

### 2.3 RP1控制和Router

opcode1 payload=`route | commit<<2 | run<<3 | stream<<4 | writer<<5 | quiesce<<6 | abort<<7`，每次更新全部字段；软件保存完整控制状态，通常commit=0。run控制RM复位，stream控制双向AXIS，writer控制pad通路。[CMD:49–51]、[G1:27–68]

正常配置阶段使用run=1、stream=0、q=0或1；提交数据前必须q=0。ImageMake start前先writer=1；M2/Bypass用writer=0。PR隔离阶段q=1、run=stream=writer=0。关闭writer门**不会复位静态写桥**。

路由切换先停止提交，完成旧DMA和RM输出，确认CDC无残余，再发opcode1令route=目标、commit=1，下一次控制写恢复commit=0，读active_route确认。RTL只检查边界valid和idle输入，不能代替算法/DMA完成；**commit 2或3会置route_error，不是合法隔离命令**。隔离应操作Guard。[ROUTER:16–29]、[TOP:1–208]

### 2.4 DMA寄存器与公共提交模板

| 偏移，相对0x40400000 | 寄存器 | 位/单位 |
|---|---|---|
| 0x00 / 0x30 | MM2S/S2MM DMACR | RS bit0；reset bit2；IOC使能bit12；错误中断使能bit14 |
| 0x04 / 0x34 | MM2S/S2MM DMASR | Halted bit0；Idle bit1；内部/Slave/Decode错误bit4/5/6；IOC bit12；ErrIRQ bit14 |
| 0x18 | MM2S_SA | 输入物理地址32bit |
| 0x28 | MM2S_LENGTH | 字节数，非零写入启动；最后写 |
| 0x48 | S2MM_DA | 输出物理地址32bit |
| 0x58 | S2MM_LENGTH | 接收容量字节，完成后核对实际接收长度；最后写 |

DMA=Simple、DRE=0、地址和流32bit、长度21bit。最大2097151B；完整word最大2097148B，完整ImageMake组最大2097144B/262143组。地址至少4B对齐，建议64B；长度为4B倍数，ImageMake为8B倍数。DMA LENGTH计数不是点数/64bit组数。每次MM2S最后一拍由DMA产生TLAST，因此整图只能一次提交。[DMA:274–301]；寄存器及mask定义：[DRIVER_AXIDMA:寄存器定义]。

```c
/* 所有wait均带CLOCK_MONOTONIC绝对deadline；伪代码不是现成驱动。 */
assert(exclusive_dma_owner && correct_route && rm_configured);
dma_sync_input_for_device();             // 平台验证过的缓存同步，非普通volatile
if (has_s2mm) dma_sync_output_for_device();
ack_old_irq(MM2S, 0x7000);
if (has_s2mm) ack_old_irq(S2MM, 0x7000);
/* 必要时在无任务、无写桥事务时DMA reset，等待CR.reset自行清零；会影响双通道。 */
if (has_s2mm) { write(CR_RX, 0x5001); write(DA, out_phys); write(LEN_RX, out_bytes); }
write(CR_TX, 0x5001); write(SA, in_phys); write(LEN_TX, in_bytes);
wait_new_IOC_and_no_error(MM2S);          // SR & 0x70必须0，另查ErrIRQ
if (has_s2mm) {
    wait_new_IOC_and_no_error(S2MM);
    assert((read(LEN_RX) & 0x1fffff) == expected_out_bytes);
    dma_sync_output_for_cpu();
}
check_RM_specific_completion();          // 见后文；ImageMake另等Writer/B
compare_to_golden();
```

0x5001表示RS+IOC/错误IRQ使能，可采用轮询，不代表必须使用中断驱动。旧IOC必须清除并读回确认后再启动，以免把旧完成误认为本次完成。任何DMA错误/超时均记录CR/SR/LENGTH与RM状态并停止新提交；不在AXI写事务未完成时任意复位PL。S2MM必须收到TLAST；ImageMake和M2加载系数阶段不启动S2MM。AXIS接受条件TVALID&&TREADY；反压时data/keep/last保持。[FFT:49–80]、[IMW:17–28]、[BRIDGE:32–45]

## 3. GPIO邮箱：所有RM/Writer寄存器访问的统一入口

| opcode | payload定义 | 动作 |
|---:|---|---|
| 1 | 见2.3 | 控制/路由，不产生邮箱响应 |
| 2 | write bit0；addr[8:1]；WSTRB[12:9] | 装载元数据，固定WSTRB=0xF |
| 3 | 数据低24bit | 装载wdata[23:0] |
| 4 | 数据低8bit | 装载wdata[31:24] |
| 5 | 0 | 提交一笔；忙时置command_error，不排队 |
| 6 | 0 | 清command_error，不清RM/Writer/Router错误 |
| 7 | bit2=0，bit1=capture，bit0=high | 冻结32bit响应并选半字；capture要求command_ready=1 |
| 7 | bit2=1 | 退出快照，回到last_response低16bit兼容模式 |

发每条命令都翻转seq，重复同一seq不执行。写完必须MMIO屏障并读回GPIO DATA1，保证写没有合并丢失；命令之间安排控制传播间隔。可先取保守的1μs软件间隔并在板端核实，**该数值是软件策略，不是硬件新增计时/应答保证**。[CMD:27–67]

```c
emit(op, payload) {
    seq ^= 1;
    gpio_shadow = (gpio_shadow & 7u) | ((payload & 0xffffffu)<<3)
                  | ((op & 15u)<<27) | ((uint32_t)seq<<31);
    mmio_write(GPIO_DATA1, gpio_shadow);
    mmio_write_barrier_and_readback();
    control_settle_delay();              // 尤其opcode7，无独立page-select ack
    assert(!(status() & (1u<<15)));
}
cfg_xfer(write, addr, value) {
    lock_shared_gpio_and_mailbox();
    wait(command_ready && mailbox_idle);
    emit(2, write | ((uint32_t)addr<<1) | (0xfu<<9));
    emit(3, value & 0xffffffu); emit(4, value>>24);
    old_toggle = (status()>>14)&1;
    emit(5, 0);
    wait(((status()>>14)&1) != old_toggle);
    wait(command_ready && mailbox_idle); // 四相握手必须返回空闲
    emit(7, 2); lo = status()>>16;        // capture=1,high=0
    emit(7, 1); hi = status()>>16;        // capture=0,high=1：禁止用3再捕获
    result = (lo & 0xffffu) | ((hi & 0xffffu)<<16);
    unlock(); return result;
}
```

初始化从GPIO DATA1读取shadow和seq，不假设复位0。opcode7不会改变response_toggle，不得等待一个不存在的page响应。低/高半必须在同一锁内读完；所有请求只允许一个outstanding。RM窗口0x00–0xBF要求run=1且复位释放；Writer窗口0xC0–0xFF在run=0仍可访问。目标邮箱使用系统复位，不随RM reset清空。请求未应答时不得复位/PR，也不得修改元数据尝试“取消”。[CMD:17–67]、[MB:30–78]、[TOP:1–208]

**应答不是统一错误码包装：** M2/ImageMake普通写返回0、非法地址通常1、WSTRB非F返回2，ImageMake无效start返回3；M2 start的核心故障需另读0x80。静态Writer写应答由TOP锁存该地址当时的读值，可能是写前值，**不能要求所有Writer写应答为0**；用写后读回+C8判断。RO写/非法写可置C8.bit7，C0动作ACK不表示恢复已结束。[M2W:51–68]、[IMW:78–114]、[TOP:1–208]、[SERVICE:124–147]

## 4. RP0 FFT / IFFT及Bypass

### 4.1 BIN和配置

输入/输出均为无文件头、小端交织`int16 I,Q`：第n个uint32=`(uint16(Q)<<16)|uint16(I)`；内存字节I低、I高、Q低、Q高。每样本4B，2048点8192B，4096点16384B；输出长度相同。KEEP=F，每帧恰N拍，TLAST仅第N-1拍。[FFT:49–80]、[FXCI:119–134]

| GPIO0 DATA1 mode[1:0] | 运算 | 内部24bit配置 | SCALE_SCH | 总右移 |
|---|---|---|---|---:|
| 01 | 2048 FFT | 0x0D550B | 0x6AA | 11 |
| 00 | 2048 IFFT | 0x0D540B | 0x6AA | 11 |
| 11 | 4096 FFT | 0x15550C | 0xAAA | 12 |
| 10 | 4096 IFFT | **0x15520C** | **0xAA9** | **11** |

mode和config_req经GPIO，不能把内部24bit配置字直接写到PS地址。FFT IP输入/输出分量16bit、twiddle16bit、scaled、convergent_rounding、natural_order；最大4096，运行时选择N。[FCFG:44–70]、[FXCI:119–134]

### 4.2 执行顺序

1. 锁定DMA/路由，确认旧任务完成。RP0 Guard写0，GPIO影子清config_req，确认status.bit0回0；保持静态复位/隔离完成必要PR。
2. Guard写2，等复位同步释放；设置mode并令config_req 0→1（仅改影子低3bit，不翻seq误发旧命令）。有限时等待**本次**config_done=1，清config_req。改变模式或重新加载后都从复位重配，不能复用旧done。
3. 在两侧空闲时commit route0并读回，Guard写3。按公共模板先S2MM后MM2S，各4*N B。
4. 等两通道新IOC、无错误、接收长度4*N，做cache同步后比较N个I/Q。config_done只证明FFT配置AXIS握手，不是帧结束。
5. 超时读取DMA全部状态；FFT TLAST unexpected/missing、halt等事件没有导出到软件，不能通过GPIO细分。停止新任务，查输入长度/last和配置；全通路排空后才复位重试。

证据：[G0:68–198]、[FCFG:75–100]、[FFT:57–80]。

RP0 Bypass为一拍弹性寄存器，空载内部延迟20ns；data/keep/last在背压下保持，输入BIN任意完整32bit word，输出逐字节相同、长度相等；配置请求仍能产生done，故**done不能辨别FFT与Bypass身份**。RP0没有kind/ID寄存器，软件用加载文件SHA记录和功能向量区分。可沿用上述复位→配置ACK→双DMA流程。[BY0:32–91]

MATLAB：生成原始int16交织BIN、明确FFT/IFFT/N/scaling和输出自然序。前向理想浮点参照为fft(x)/N；2048 IFFT参照为ifft(x)，4096 IFFT(mode_sel=2)参照为2*ifft(x)；两者都不能代替逐级缩放、16bit twiddle和收敛舍入的位准确黄金结果。优先与匹配XFFT配置的位准确参考逐word比较；若只作浮点精度评估，误差容限必须在数据合同中明确且单独报告，不擅自采用“±1即可”。硬件已缩放，不额外重复除N。

## 5. RP1 M2及Bypass

### 5.1 BIN、定点参考和寄存器

M2输入数据、系数、输出各为N个`{Q16,I16}`小端word，无文件头，每文件4*N B，1≤N≤4096。系数为Q1.15（例如0x7FFF=32767/32768，不能用有符号16bit表示精确+1）；数据Q标度由参考数据说明，输出沿用数据标度。KEEP=F、TLAST仅末word。

```text
accI = int64(di)*ci - int64(dq)*cq     # RTL为符号扩展后的33bit累加
accQ = int64(di)*cq + int64(dq)*ci
f = floor(acc/32768); r = acc - f*32768  # r为0..32767；不能负数截零除法
rounded = f + (r>16384 || (r==16384 && f为奇数))
out = clamp(rounded, -32768, 32767)
```

证据：[M2:219–245]、[M2:251–323]。MATLAB用int64中间值，显式ties-to-even和饱和；C用int64避免乘加溢出。输入uint16原码转signed应按位重解释，不能使用会饱和的数值类型转换。输出每word严格比较，并核对I/Q饱和样本计数。

| cfg_addr | RW | 含义及清除语义 |
|---|---|---|
| 0x00 | W | bit0 start脉冲，bit1 clear_error脉冲；clear同时使已装系数失效 |
| 0x04 | RW | bit0 load_mode；[13:1]vector_len；写值`(N<<1)|load_mode` |
| 0x80 | R | bit0 busy；bit1 load_done pulse；bit2 process_done pulse；bit3 error；[6:4]error_code；bit7 I饱和非零；bit8 Q饱和非零 |
| 0x84 / 0x88 | R | 完整32bit I/Q饱和计数；合法process start、reset、clear_error清零，输出握手时累加 |
| 0x8C | R | 固定ID=0x4D320001 |

cfg响应和cfg字保留/复位规则见第3节邮箱章节。error保持至reset/clear，busy实时；load_done/process_done各一拍，不作为必须轮询到的完成条件。错误码1=忙时start，2=长度非法/系数未装载/长度不一致，3=TLAST错误，4=KEEP错误，7=非法FSM。[M2W:44–68]、[M2:330–366]、[M2:435–627]

### 5.2 两阶段操作

1. 加载M2后保持流隔离，run=1、q=0、writer=0；等待复位释放，读kind=1及完整ID，核对Writer无残留/错误，idle时选route1。
2. **加载系数**：写04=`(N<<1)|1`并读回；写00=1；开放stream；只MM2S发送coef.bin的4*N B，S2MM保持未提交。等MM2S新IOC、无DMA错误、M2 busy=0/error=0、RM idle。核心成功装载后才允许处理。
3. **处理数据**：写04=`N<<1`并读回，写00=1；先S2MM后MM2S，长度均4*N B。等两DMA新IOC、无错误、RM idle和busy=0/error=0，核对接收长度和饱和计数，缓存同步后逐字比较。
4. 可重复第3步处理同N数据；任何RM reset、PR、abort或clear_error后，必须重新从第2步加载，不能认为BRAM残留即有效系数。
5. 核心/DMA超时或错误：先保存状态、停止新输入，不忙时反复start。确认通路排空后clear或reset，重新加载系数；无法证明CDC/DMA排空则完整系统恢复。

证据：[M2W:16–38]、[M2:330–360]、[M2:435–546]。核心系数有效位没有独立PS读取位；以成功加载流程及无错误为前提，不把可能漏采的load_done脉冲当唯一证据。

RP1 Bypass为单拍弹性寄存器，BIN为任意完整word序列，输出原样、同长度；kind=0，cfg请求一律响应0，没有有效ID。run1/q0/stream1/writer0，route1，双DMA提交。quiesce停止新输入，既有输出可排空，abort清valid；不得在未排空DMA/CDC时用abort冒充完整恢复。MATLAB参考就是输入BIN逐字节副本。[BY1:12–55]

## 6. RP1 ImageMake：640×352单帧合同

### 6.1 冻结格式及参考文件

| 项目 | 固定主配置 |
|---|---|
| 输入空间尺寸 | W=640，H=352，单帧 |
| 输入像素组 | 4×16bit lane：B、G、R、0，B/G/R为UInt8时零扩展至16bit |
| 像素/组数 | 225280；每组两个32bit word |
| MM2S提交长度 | 1802240B，一次提交；450560拍，唯一TLAST在word索引450559 |
| expected_groups | 225280=`0x00037000` |
| 通道设置 | channel_each=4，channel_times=1，即寄存器30写0x00000104 |
| 输入顺序 | y递增、每行x递增；每像素word0={G16,B16}，word1={0,R16} |
| 无padding输出 | 4通道：8bit为901120B；16bit为1802240B |

输入像素内字节为`B,00,G,00,R,00,00,00`；不是密排BGR888，也不含原EO工程的DDR解包/crossbar。两word KEEP均F，word0不得TLAST；word1仅末组TLAST。MATLAB按行序显式遍历，不能将H×W矩阵直接按默认列序`(:)`写成输入。硬件不在此接口做resize，输入需已是640×352。[IMW:17–30]、[IMW:62–74]、[SERVICE:101–104]

输出为像素交织的4lane，不是CHW三通道：8bit每像素4个原码字节；16bit每像素4个小端int16。process输出按signed解释；bypass8取输入各lane低8bit，B/G/R可作为uint8。第四输入lane为0，但process第四输出仍受Mean3/Scale3影响，不保证天然0。

正式Mean/Scale、第四lane、Padding及输入/黄金数据必须来自同一冻结模型任务配置，并逐项真实读回。本合同不把历史自测Mean0/Scale1024设成模型默认值；调用方必须提供配置值及数据SHA。[IMW:48–114]、[PROC:78–190]

### 6.2 配置表：均通过邮箱写入并完整32bit读回

| cfg | RW | 定义/640×352设置 |
|---|---|---|
| 0x00 | W | bit0 start；bit1清protocol_error；非法start返回3 |
| 0x04 | RW | bit0 continuous；bit1 process_bypass；data_type放[3:2] |
| 0x08/0x0C | RW | 输出A/B物理字节基址，独立分配并64B对齐；不是原EO 0x114/0x258 |
| 0x10 | RW | width[11:0]、height[27:16]；640×352写0x01600280 |
| 0x14 | RW | top[7:0]、bottom[15:8]、left[23:16]、right[31:24] |
| 0x18/0x1C | RW | mean lane0/1、lane2/3，各16bit原码 |
| 0x20/0x24 | RW | scale lane0/1、lane2/3，各16bit原码 |
| 0x28/0x2C | RW | padding填充lane0/1、lane2/3 |
| 0x30 | RW | channel_each[6:0]、channel_times[14:8]，固定0x104 |
| 0x34 | RW | expected_groups=0x37000，单位64bit组，不是byte |
| 0x80 | R | bit0 rm_idle；1 active；2 protocol_error；3 cand_done pulse；4 half_valid；5 input_frame_done sticky |
| 0x8C | R | ID=0x494D0001 |

lane0放低16位，lane1放高16位，后两lane在下一寄存器。每个32bit用opcode7读全；Mean/Scale各64bit需两次cfg_read，配置冻结时保持一致。未知地址通常响应1，WSTRB非F响应2；新start清input_frame_done，reset/abort也清；protocol_error需bit1或reset清，**不能靠清此位修复半组/Writer残留**。所有参数仅在非活动帧时改写。[IMW:48–114]

data_type[0]选输出8/16bit，data_type[1]不实现BGR888解包。回归采用8bit时data_type=2、16bit时3：

| 模式，continuous=0 | 04值 |
|---|---:|
| process8 / bypass8 | 0x08 / 0x0A |
| process16 / bypass16 | 0x0C / 0x0E |

process每lane：`d=wrap_signed16(input-mean)`；`p=signed16(d)*signed16(scale)`；CUT=10加第9bit舍入并饱和为signed8/16。可用int64参考`clamp(floor((p+512)/1024), min, max)`，输入减法必须先16bit回绕；不是M2的ties-to-even。MATLAB不能用会自动饱和的int16减法替代回绕：`d=mod(int64(x)-int64(mean)+32768,65536)-32768`。原始逐位定义是cut_fixed的dshift/dround/dcut；浮点标准化或`round()`默认行为不能直接充当黄金。[PROC:78–190]、[CUT:33–37]

padding不消耗输入，输出尺寸Wo=640+L+R、Ho=352+T+B；每轴非零且≤4095。逻辑输出字节S=Wo*Ho*(mode16?8:4)，实际写容量`align64(S)`，事务数`ceil(S/64)`。n2w会把尾部补成完整64B且全WSTRB有效，**尾填充不能假定为零，也不能把保护区放在S而非align64(S)之后**。只比较S个有效字节，尾部若需比较必须另有匹配RTL的参考。[PAD:77–124]、[PACK:24–78]、[N2W:49–102]

A/B选择：reset后选择位为0；每次start使用**旧选择位**决定本帧地址，continuous=1同时翻转供下一帧；continuous=0保持该位。首次A；连续且一直continuous1时A、B、A、B；切回continuous0不会自动回A。无AB当前选择状态寄存器，首轮建议reset后continuous0固定读A；start失败、abort或不确定执行次数后重新reset建立基线。[PAD:147–162]

### 6.3 单帧初始化—提交—完成

```text
停止新提交；确认旧任务/输入CDC已排空；邮箱空闲
RP1 stream=writer=run=0，q=1；保持复位完成必要PR
run=1，stream=writer=0，q=1；等复位同步释放
读kind=2、ID=0x494D0001、Writer EC=0x57520002
读C8无错误，C4显示无活动/无恢复且service_idle；否则先按第7节处理
配置A/B、宽高、padding、Mean/Scale/fill、04、30、34；逐个全32bit读回
配置D8/DC为合法输出保留区，覆盖A/B及尾写；再次读回并检查C8
闲时commit route1；确认active_route=1
取CC0、D00计数基线（必须在start前，padding可能先于DMA产生写事务）
q=0，writer=1，run=1，stream=0；清旧DMA IOC；准备输入/输出缓存和保护区
写00=1；确认响应无错误及C4.frame_active=1（本完整图会等待输入）
stream=1；只启动MM2S，SA=input_phys，LENGTH=1802240；不启动S2MM
等本次MM2S IOC、无DMA错误，再等正常完成谓词；超时不认作成功
缓存同步输出给CPU；从本帧A/B地址读取S有效字节，比对MATLAB原码
记录计数/状态/保护区及输出SHA，完成后才能安排PR或下一帧
```

正常完成谓词：RM80.bit0=1、bit5=1且active/protocol_error/half_valid=0；C4 frame_done=1、input_done=1、pad_done=1、frame_active=0、recovering=0、cancelled=0、service_idle=1、bridge_idle=1、pr_allowed=1；C8=0；E0=450560、E4=Wo*Ho、E8=225280；`uint32(CC-CC0)==uint32(D0-D00)==ceil(S/64)`，D4=0；GPIO combined_error=0。各寄存器经独立冻结响应读取，完成且停止新任务后再次核对稳定值，避免读取动态计数时拼出伪一致快照。[SERVICE:58–119]

无padding8bit预期14080笔，16bit28160笔，每笔8个64bit AXI W beat；不是450560笔写事务。最后pad或cand_done不等于最后B；只等MM2S结束也不能读回数值。[BRIDGE:21–45]、[SERVICE:108–109]

## 7. Static Writer 0xC0–0xEC与恢复

### 7.1 寄存器、状态及计数

| cfg | RW | 含义 |
|---|---|---|
| C0 | W/R0 | bit0清错误；bit1 recover/flush；分两次发动作，不同时置位 |
| C4 | R | bit0 service_idle；1 bridge_idle；2 writer_error；3 pr_allowed；4 frame_active；5 input_done；6 pad_done；7 frame_done；8 recovering；9 cancelled |
| C8 | R | 下表sticky错误来源；含桥协议错误 |
| CC / D0 | R | 累计桥接受的512bit事务数 / 累计完成数（收到B或本地错误应答） |
| D4 | R | CC-D0，桥内未完成数；正常0或1，不包括FIFO未提交事务 |
| D8 / DC | RW | 输出地址范围base / exclusive limit；均64B对齐；默认0 / 0x40000000 |
| E0 / E4 | R | 最近帧接受的32bit input word数 / pad窄项数 |
| E8 | R | 最近写34时的expected_groups静态镜像，RM reset/PR不自动清此镜像 |
| EC | R | 服务ID 0x57520002 |

frame_done正常后保持至新合法start/abort/recover；input_done/pad_done为帧保持位；recover清后两位和pad_count；E0保留到下次start或系统reset。cancelled在恢复后仍保持，下一次合法start清。CC/D0为32bit累计、模2^32回绕，局部recover/clear不清计数，只有系统reset归零。D0含本地错误事务，因此计数相等仍必须C8=0。取基线和最终值时服务必须空闲且无其它提交。[SERVICE:69–110]、[SERVICE:124–147]、[BRIDGE:63–81]

| C8 bit | 意义 | 软件响应 |
|---:|---|---|
| 0 | 窄项未按4B/8B对齐 | 停止当前帧，检查参数/地址，不屏蔽 |
| 1 | 窄项涉及的整64B事务不在D8/DC内 | 检查保留区、尾部和A/B地址 |
| 2 | 地址不是上一个+4B/8B | 检查流布局、配置是否被帧中改写 |
| 3 | 实际BVALID&&BREADY时BRESP非OK | SLVERR/DECERR均失败；不保证保存原始BRESP具体值 |
| 4 | 桥协议/最终地址对齐/4KB检查错误 | 本地DECERR不发非法AXI，不冒充bit3实际B错误 |
| 5 | ImageMake RM协议错误 | 保存RM80，复位后重配 |
| 6 | 输入KEEP/TLAST与expected不符 | 核对DMA字节数、两word组包和34 |
| 7 | 非法控制、忙时start/清错/范围写、非全字写等 | 检查操作顺序；Writer写ACK不等于成功 |
| 8 | abort取消 | 本帧失败，不能只清位后继续半帧 |

bit0–3、5–8为sticky，bit4含桥sticky；C0.bit0仅在**RM held-reset、service_idle且frame_active=0**时允许，正常C4清错误后仍需读C8确认。D8/DC只能在service_idle且非活动帧时修改；DC≤0x40000000，软件额外检查base<limit。无首次总线故障地址、首次错误时间、逐种BRESP计数寄存器；C不能虚构这些信息。[SERVICE:31–37]、[SERVICE:112–147]

### 7.2 什么才是写完成

`service_idle = n2w/FIFO空 && bridge_idle && !recovering`；本身不包含无错误/已提交过任务。`pr_allowed = service_idle && !writer_error && !frame_active`。frame_done还要求输入末组完成、最后pad已接受、RM idle、无error和非取消。[SERVICE:58–62]、[SERVICE:100–109]

写桥固定AWLEN=7、AWSIZE=3、INCR、64bit×8；最终事务地址64B对齐，显式拒绝跨4KB。一次只允许一个outstanding；AW握手→8个W握手→B握手后才回IDLE/完成计数增加。最后W、FIFO出队、桥接器接受都不是DDR写响应完成。这里是PS HP2的**AXI AW/W/B**，不是原EO的MIG Native UI。[BRIDGE:24–45]、[BRIDGE:69–81]、[TOP:1–208]

### 7.3 正常帧、可局部恢复异常、必须系统恢复

| 情况 | 允许的后续动作 |
|---|---|
| 正常谓词全部成立且数值相符 | 记录PASS；可下一帧或正常PR |
| 输入已明确消费完，Writer报错/半行残留，AXI仍能完成 | 本帧FAIL；保存证据后按以下局部recover |
| B延迟、AW/W反压尚未解除 | 继续有界等待，不能先清桥/FIFO；超时进入故障停机 |
| B永不返回、DMA/CDC状态无法确认、邮箱请求卡死、route_error | 本地流程不能证明恢复；保持隔离，走用户批准的完整系统恢复 |

局部recover步骤：

1. 停止新任务，记录DMA CR/SR/LENGTH、RM80、GPIO、C4/C8/CC/D0/D4/E0/E4。确认所有已启动输入消费完、邮箱无未完成请求；关闭stream/writer/run、保持q=1。RM reset不清静态Writer，不能认为此时已经PR-safe。
2. 邮箱写C0=2；轮询C4.recovering到0、service_idle=bridge_idle=1、frame_active=0、D4=0。恢复时停止桥接新事务，**先完成已接受的AW/W/B，再对本地n2w/FIFO复位三拍**；未提交残留可以丢弃，已接受写不能丢弃。[SERVICE:128–147]
3. 写C0=1清错误，等C8=0、C4.pr_allowed=1。这里的恢复/清错是承认取消，不是把旧帧改记为PASS；不要要求CC/D0归零，也不要忽略cancelled仍为1。
4. 等邮箱空，保持隔离完成可选PR；释放目标RM复位，重写参数，M2重装系数，ImageMake重新建立首次A基线。从新完整帧重试。

输入CDC限定：从已知空通路开始、仅本程序持有DMA/route1、无重置干扰的一次ImageMake提交，可用“本次MM2S新IOC且无错，E0==实际提交字节数/4”核对已生产/消费输入总数；正常帧另要求E0=2*expected。**中途abort或DMA强制reset后不能据原长度推定实际生产数**。本版无软件可读的AXIS CDC empty/flush接口；若消费账目不闭合，不得仅Writer flush后开新帧或PR。更不能把重载完整PL但保留活跃PS AXI事务当安全的系统复位。[TOP:1–208]、[SERVICE:101–104]、[G1:65–68]


## 8. RP0 NMS详细packet合同

源：当前imports/rp0/rm_nms.v:1–160和imports/nms_core/nms_axis_compute.v；下面附当前带行号源摘录。50MHz，84bit接口不扩展；mode_sel对NMS无功能。Guard先0→2，config_req先0再1，等待config_done（只表示ARM），清req，route0且Guard3后发送一包。

输入6word头：0=0x4E4D5331；1=软件seq；2=框数N（1..8192）；3=阈值原码0..32768（Q1.15）；4=all_classes（0同类抑制，1跨类）；5=0。后接每框3word：word0={y0_u16,x0_u16}，word1={y1_u16,x1_u16}，word2低16为class、高16软件置0。框须由CPU预先按分数排序，硬件不排序、不读score；坐标用当前CPU位准确参考同一量化尺度。x1>=x0、y1>=y0且面积<=0x7FFFFF。KEEP=F，唯一TLAST在最后框第三word；输入总字节24+12*N。

输出8word头：0=0x4E4D5231；1=seq；2=errors；3=N；4=mask word数（成功ceil(N/32)，失败0）；5=接受输入word数；6=0x4E4D1001；7=0。成功再跟ceil(N/32)个mask word，最低bit对应序号较小框，末word无效bit清0。输出总字节32+4*ceil(N/32)；错误帧只有32B，TLAST在头word7。S2MM先以成功容量提交，检查实际收到长度/头/seq/errors，不能假定错误帧也相同长度。

error bit0 magic；1框数；2阈值；3类别模式；4保留头；5KEEP；6TLAST/长度；7内部配置失败；8计算core_error。错误后会排到输入TLAST再返回；缺失TLAST可永远等待，软件必须有timeout，保存状态并停止上游，不能盲目再ARM。正常末输出握手后config_done清0；每任务重新ARM。无独立RP0 MMIO ID，响应头版本和已审核加载SHA共同绑定身份。

IoU沿原EO整数乘法/截位计算：iou_cu.v约325–353将union*threshold右移15后截取24bit，与intersection严格大于比较决定抑制；不能用浮点NMS或>=边界替代。mask位1为保留、0为抑制；仍须用冻结CPU位级参考和已有14例NMS向量逐bit核对，不直接套YOLO库默认排序/坐标/阈值规则。

提交：锁DMA/共享GPIO→隔离/ARM→route0→先S2MM后MM2S→等本次两DMA完成无错→cache同步→核对头/seq/错误/长度/mask。config_done和FPGA Manager operating都不是数值完成。


## 9. NPU与原Runtime兼容

### 9.1 host公开PL寄存器

|偏移/物理地址|寄存器|访问|复位值|含义|
|---|---|---|---|---|

|0x00 / 0x40000000|DEBUG|RW|0|普通锁存|

|0x04 / 0x40000004|DDR_CLEAR_REQUEST|RW|0|bit0请求握手自清；清统计有副作用|

|0x08 / 0x40000008|DDR_STATUS|R|UNVERIFIED/动态|31 EXHS valid;25 timer_enable;24 state;23:8 avrstate;7:4 arstate;3:0 awstate|

|0x0C / 0x4000000C|AW_LAYER|R|0|低16层数|

|0x10 / 0x40000010|AW_TILE|R|0|低24写tile|

|0x14 / 0x40000014|AR_TILE|R|0|低24读tile|

|0x18 / 0x40000018|RUN_TIMER|R|0|DDR运行计时|

|0x1C / 0x4000001C|VERSION|R|UNVERIFIED/动态|厂商prj_ver非本工程唯一身份|

|0x20 / 0x40000020|EXHS_VALID|R|0|bit0|

|0x24 / 0x40000024|EXHS_ID|R|0|低8bit|

|0x28 / 0x40000028|EXHS_ACK|RW|0|写bit0 ACK请求，读回实际ACK|

|0x2C / 0x4000002C|DISABLE_MASK|RW|0|col[3:0],row[7:4],clock[8]，1禁用|

|0x30 / 0x40000030|BIST_REPAIR|R|UNVERIFIED/动态|0 bist_err;1 bist_done;2 repair_done;3 repair_fail|

|0x34 / 0x40000034|SOFT_RESET|RW|0|bit0 NPU局部reset，非RP/DMA|

|0x38 / 0x40000038|VMA_OFFSET|RW|0|Runtime管理|

|0x3C / 0x4000003C|WB_START|RW|0|bit0一拍调试回写，非推理|

|0x40 / 0x40000040|WB_BASE|RW|0x7F000000|默认调试地址非已分配区|

|0x44 / 0x40000044|WB_SIZE|R|UNVERIFIED/动态|内部回读|

|0x48 / 0x40000048|WB_PS_BASE|RW|0x3F000000|默认调试PS地址非已分配区|

|0x4C / 0x4000004C|WB_ADDR_SIZE|R|UNVERIFIED/动态|内部回读|

|0x50 / 0x40000050|WB_ENABLE|RW|0|调试开关保持0|

|0x54 / 0x40000054|ADD_OFFSET|RW|0|PCIe支持禁用|

|0x58 / 0x40000058|PSPL_SELECT|RW|0|PCIe支持禁用|

|0x5C / 0x4000005C|CUSTOM_0|RW|0|普通锁存，不代表新增算法|

|0x60 / 0x40000060|CUSTOM_1|RW|0|普通锁存，不代表新增算法|

|0x64 / 0x40000064|CUSTOM_2|RW|0|普通锁存，不代表新增算法|

|0x68 / 0x40000068|CUSTOM_3|RW|0|普通锁存，不代表新增算法|

|0x6C / 0x4000006C|CUSTOM_4|RW|0|普通锁存，不代表新增算法|

|0x70 / 0x40000070|CUSTOM_5|RW|0|普通锁存，不代表新增算法|

|0x74 / 0x40000074|CUSTOM_6|RW|0|普通锁存，不代表新增算法|

|0x78 / 0x40000078|CUSTOM_7|RW|0|普通锁存，不代表新增算法|

|0x7C / 0x4000007C|CUSTOM_8|RW|0|普通锁存，不代表新增算法|

|0x80 / 0x40000080|CUSTOM_9|RW|0|普通锁存，不代表新增算法|

|0x84 / 0x40000084|CUSTOM_10|RW|0|普通锁存，不代表新增算法|

|0x88 / 0x40000088|CUSTOM_11|RW|0|普通锁存，不代表新增算法|

|0x8C / 0x4000008C|CUSTOM_12|RW|0|普通锁存，不代表新增算法|

|0x90 / 0x40000090|CUSTOM_13|RW|0|普通锁存，不代表新增算法|

|0x94 / 0x40000094|CUSTOM_14|RW|0|普通锁存，不代表新增算法|

|0x98 / 0x40000098|CUSTOM_15|RW|0|普通锁存，不代表新增算法|

|0x9C / 0x4000009C|CUSTOM_16|RW|0|普通锁存，不代表新增算法|

|0xA0 / 0x400000A0|HP_DISABLE|RW|0|低4bit，Runtime管理|

|0xA4 / 0x400000A4|GP0_AR_COUNT|R|0|VALID&&READY累计，GP100->UI200快照|

|0xA8 / 0x400000A8|GP0_R_COUNT|R|0|VALID&&READY累计，GP100->UI200快照|

|0xAC / 0x400000AC|GP0_AW_COUNT|R|0|VALID&&READY累计，GP100->UI200快照|

|0xB0 / 0x400000B0|GP0_W_COUNT|R|0|VALID&&READY累计，GP100->UI200快照|

|0xB4 / 0x400000B4|GP0_B_COUNT|R|0|VALID&&READY累计，GP100->UI200快照|

|0xB8 / 0x400000B8|GP1_AR_COUNT|R|0|VALID&&READY累计，GP100->UI200快照|

|0xBC / 0x400000BC|GP1_R_COUNT|R|0|VALID&&READY累计，GP100->UI200快照|

|0xC0 / 0x400000C0|GP1_AW_COUNT|R|0|VALID&&READY累计，GP100->UI200快照|

|0xC4 / 0x400000C4|GP1_W_COUNT|R|0|VALID&&READY累计，GP100->UI200快照|

|0xC8 / 0x400000C8|GP1_B_COUNT|R|0|VALID&&READY累计，GP100->UI200快照|

|0xCC / 0x400000CC|AI_TIMER_TOC_LAYER_TARGET|RW（低16bit）|0|计时停止目标层数；SDK写72合法，不是结束统计快照|

|0xD0 / 0x400000D0|AI_TIMER|R|UNVERIFIED/动态|UI域计时，非860MHz测频|

|0xD4 / 0x400000D4|AI_DONE_LAYER_TARGET|RW32|0|产生完成/IRQ比较事件的目标；不是CC别名|

|0xD8 / 0x400000D8|IRQ_MODE|RW|0|bit0，无法补出不存在的PS接线|

DDR_STATUS是DDRI:128组合状态经host采样的读回，不是原生MIG校准。bit31 EXHS valid；30:26保留；25 timer_enable；24 ddr_state；23:8 ddr_avrstate；7:4 arstate；3:0 awstate。普通读取不自动清，+04清请求有副作用；状态数字不是CNN成功码。+30读2仅bist_done=1，不代表repair_done或RUN接受。（HOST:235–275,355–366）

十个GP计数来自真实monitor_gp，VALID&&READY累加、reset清；100→200原子320bit快照自动更新，无debug enable/CPU抓取命令。多次CPU读取可能属于不同快照，读本身也造成GP流量。计数增长不等于硬核执行。（MONITOR全文件；NPU:1300–1303,1366–1406）

### 9.2 MMU

物理base0x80002000：+04 bank select bit0 reset1；+0C version reset0、释放后0x20230918；+10 test reset0；+18软reset bit0 reset0；+1C mode bit0 reset0。表各32项32bit：+20..9C logical0、+A0..11C logical1、+120..19C diff0、+1A0..21C diff1，reset0；JSON逐项展开128项。（MMU:97–342）

MMU CSR经GP100→AI UI200桥，表格式保留但写完成时刻改变；AXI B不自动等于后端提交，应读回。表无全表原子提交，NPU访存时禁止更新；局部soft reset不清整表。Runtime设备逻辑地址0x100002000不是CPU物理0x80002000，桥接不得简单截断。SDK +08完成/+14计时未由当前RTL实现，读缺省0，不轮询这些虚构握手。（AIIO:318–353）

### 9.3 私有RA及初始化

|偏移/物理地址|寄存器|访问|复位值|含义|
|---|---|---|---|---|

|0x04 / 0x40040004|RUN_RESUME|PRIVATE_RUNTIME|UNVERIFIED/动态|仅PL译码/Runtime命名已证；核内语义须匹配Runtime|

|0x08 / 0x40040008|RUN_BASE|PRIVATE_RUNTIME|UNVERIFIED/动态|仅PL译码/Runtime命名已证；核内语义须匹配Runtime|

|0x0C / 0x4004000C|RUN_SIZE|PRIVATE_RUNTIME|UNVERIFIED/动态|仅PL译码/Runtime命名已证；核内语义须匹配Runtime|

|0x10 / 0x40040010|RUN_VALID|PRIVATE_RUNTIME|UNVERIFIED/动态|仅PL译码/Runtime命名已证；核内语义须匹配Runtime|

|0x1DC / 0x400401DC|RESET_REG|PRIVATE_RUNTIME|UNVERIFIED/动态|仅PL译码/Runtime命名已证；核内语义须匹配Runtime|

|0x20000 / 0x40060000|DTYPE_BROADCAST|PRIVATE_RUNTIME|UNVERIFIED/动态|CPU0x40060000写0/1为Runtime8/16bit精度广播，核内锁存待验证|

链路PS GP0→互连→AI_Mate→gp0_manager→ai_io→PS专用AI_GP，RA word=CPU[17:2]。0x40060000写0/1对应Runtime setDType8/16精度广播；host+2C为禁用掩码，不把setEnabledMPE参数直接写进去。

私有ID0x4004004C/50/54的Runtime期望为0x464D5348/0x42595631/0x20200903，但未知reset/挂起时RO/副作用/应答保证没有芯片合同，**不纳入当前通用只读自检**。regCheck还含写操作，不能当只读函数。

区分WRITE_ACCEPTED、RUN_REQUEST_ISSUED、核内RUN_ACCEPTED。公开PL状态不能独立证明第三项；PLL locked、D0增长、RA写成功、MMU表匹配不等于执行CNN。RESET_REG、RUN_RESUME、BIST/repair、门控、RUN_BASE/SIZE编码与顺序必须匹配厂商Runtime，不按寄存器名自行拼裸启动序列。

host soft_reset为NPU服务/AI局部复位，非RP/DMA；CSR桥、MMU配置和数据面reset边界不同。完整驱动设备节点/ioctl/缓存/内存分配ABI不能由PL证明。当前BD没有ai_irq/customop_irq接PS IRQ_F2P；irq_mode置1不能补硬件接线，原IRQ wait驱动须有依据地适配，不能只改设备树虚构IRQ。

### 9.4 DetPost、DTC、事件

当前DetPost启用；参数/地址单位与模型Runtime绑定，下表用于桥接核对，不授权任意试启动。

|偏移/物理地址|寄存器|访问|复位值|含义|
|---|---|---|---|---|

|0x00 / 0x80000800|TEST|RW|0|32bit|

|0x04 / 0x80000804|RESET|RW|0|bit0|

|0x08 / 0x80000808|START|RW|0|bit0请求握手自清|

|0x0C / 0x8000080C|DONE|R/W1C|0|sticky，新start清|

|0x10 / 0x80000810|LAYERS|RW|0|3bit|

|0x14 / 0x80000814|BASE1|RW|0|27bit PL byte>>5|

|0x18 / 0x80000818|BASE2|RW|0|27bit PL byte>>5|

|0x1C / 0x8000081C|BASE3|RW|0|27bit PL byte>>5|

|0x20 / 0x80000820|WIDTH|RW|0|12bit|

|0x24 / 0x80000824|HEIGHT|RW|0|12bit|

|0x28 / 0x80000828|CH1|RW|0|7bit|

|0x2C / 0x8000082C|CH2|RW|0|7bit|

|0x30 / 0x80000830|CH3|RW|0|7bit|

|0x34 / 0x80000834|CH_STRIDE|RW|0|24bit|

|0x38 / 0x80000838|ANCHORS|RW|0|4bit|

|0x3C / 0x8000083C|STRIDE1|RW|0|30bit|

|0x40 / 0x80000840|STRIDE2|RW|0|30bit|

|0x44 / 0x80000844|STRIDE3|RW|0|30bit|

|0x48 / 0x80000848|CMP_ENABLE|RW|0|bit0|

|0x4C / 0x8000084C|THRESHOLD|RW|0|16bit原码，非NMS阈值|

|0x50 / 0x80000850|MASK0|RW|0|32bit|

|0x54 / 0x80000854|MASK1|RW|0|32bit|

|0x58 / 0x80000858|PS_OUT_BASE|RW|0|28bit PS byte>>3|

|0x5C / 0x8000085C|VALID_CH|RW|0|3bit|

|0x60 / 0x80000860|TIMER|R|UNVERIFIED/动态|计时|

|0x64 / 0x80000864|FIFO_STATUS|R|UNVERIFIED/动态|见slv_reg25精确表达式，非全局drain|

|0x68 / 0x80000868|VERSION|R|0x20220623|版本|

|0x6C / 0x8000086C|STATUS|R|UNVERIFIED/动态|内部状态|

|0x70 / 0x80000870|GT_THR_NUM|R|UNVERIFIED/动态|筛选数量|

|0x74 / 0x80000874|CMP_CH|RW|0|7bit|

|0x78 / 0x80000878|POST_NUM|R|UNVERIFIED/动态|候选数量|

|0x7C / 0x8000087C|WRITE_NUM|R|UNVERIFIED/动态|写数量|

|0x80 / 0x80000880|DATA_ARRANGE|RW|0|data_type[1:0],ar_step[31:2]|

|0x84 / 0x80000884|AW_STEP|RW|0|30bit|

|0x88 / 0x80000888|EXHS_INFO|R|UNVERIFIED/动态|内部事件|

|偏移/物理地址|寄存器|访问|复位值|含义|
|---|---|---|---|---|

|0x00 / 0x80001000|MODE|RW|0|低2bit dma_mode/dtc_mode|

|0x04 / 0x80001004|VERSION|R|0|reset后0，释放后0x20240310|

|0x08 / 0x80001008|AR_BASE|RW|0|源|

|0x0C / 0x8000100C|AW_BASE|RW|0|目的|

|0x10 / 0x80001010|SHIFT|RW|0|8bit|

|0x14 / 0x80001014|START|W|0|bit0 pulse|

|0x18 / 0x80001018|DONE|R/W1C|0|sticky新start清|

|0x1C / 0x8000101C|TEST|RW|0|32bit|

|0x20 / 0x80001020|AR_TO|RW|0|读端参数|

|0x24 / 0x80001024|AW_TO|RW|0|写端参数|

|0x28 / 0x80001028|WH_LEN|RW|0|原注释W*H-1|

|0x2C / 0x8000102C|DMA_WEN_LO|RW|0|低32bit|

|0x30 / 0x80001030|DMA_WEN_HI|RW|0|高32bit|

|0x34 / 0x80001034|CT_LEN|RW|0|布局参数|

|0x38 / 0x80001038|TIME|R|UNVERIFIED/动态|计时|

|0x3C / 0x8000103C|RESET|RW|0|bit0|

|偏移/物理地址|寄存器|访问|复位值|含义|
|---|---|---|---|---|

|0x00 / 0x80002C00|ID|R|0|6bit ID，读消费事件；无事件时可能挂住CPU|

|0x04 / 0x80002C04|VALID|R|0|bit0|

|0x08 / 0x80002C08|VERSION|R|0x24080600|版本|

|0x0C / 0x80002C0C|MASK|RW|0xFFFFFFFF|1允许事件|

EVENT+0先确认VALID=1且当前线程拥有事件才读；一次读消费，空读等待。DetPost ID5/DTC ID6；不要多线程争读。DetPost完成含请求结束及HP写B数量跟踪，但无逐BRESP软件错误码。输出为过滤记录，不能按满Tensor大小读取；PL base=byte>>5，PS base=byte>>3，使用真实分配及Runtime布局。

host_ps、PLDDR诊断DMA额外可见返回项详见JSON HOSTPS/PLDMA与raw_read_case_inventory。原PCIe/C2C当前禁用，首轮不操作；未逐项确认的支持字段用途/复位保留null，不按返回表达式自动生成初始化。


## 10. W3 CDMA寄存器合同

CPU物理基址 **0x80000000**。32位访问，保持实际Device映射、单一控制者、MMIO顺序屏障和新鲜读响应；软件内存影子不代替回读。地址译码使用局部字地址，禁止扫描未定义偏移或依赖别名。`gpx_regs.v:59–65,85–110`、`regs_parse.v:56–106`、`cdma_ctrl.sv:47` 为直接依据。

|绝对地址|名称/位域|访问、复位及副作用|
|---|---|---|
|0x80000000|bit0 soft_rst；bit1 fclk_sft_rst|写控制；不得作为W3局部取消、硬核复位或全局排空接口。读不是这两个位的有效状态回读|
|0x80000004|COMMAND[3:0]；bit8 WRITE_ERROR_CLEAR_REQUEST|RW锁存reset0；0空闲/重装，1上传PS→PL，2回读PL→PS；3遗留相位操作，本测试不使用。bit8为电平，经redge产生清错脉冲，**不自清**|
|0x80000008 / 0x8000000C|HP_READ_FROM / HP_READ_TO|RW32 reset0；PS源byte地址；TO是最后64B块起点|
|0x80000010 / 0x80000014|HP_WRITE_FROM / HP_WRITE_TO|RW32 reset0；PS目的byte地址；同上|
|0x80000018 / 0x8000001C|PL_READ_FROM / PL_READ_TO|RW32 reset0；PL源byte地址；同上|
|0x80000020 / 0x80000024|PL_WRITE_FROM / PL_WRITE_TO|RW32 reset0；PL目的byte地址；同上|
|0x80000028|遗留相位参数|RW，非W3计数/清错；不操作|
|0x8000002C～0x8000003C|未分配W3功能的ctrl_reg[11..15]|RW32 reset0；+2C可沿用独占维护合同的硬件scratch-token顺序见证，不是任务完成或drain寄存器|
|0x80000080|bit0 MIG init_calib_complete；bit1/2本CDMA控制器固定0|RO实时/同步后的镜像；低3位预期1；不是PLL/硬核RUN接受证明|
|0x80000084|bit0 HP读running；bit1 HP读error；bit2 HP写running；bit3 HP写error|RO状态；bit3=W3 ctrl_err或resp_err黏滞或；bit2归零必须结合本次提交、错误和数据校验|
|0x80000084|[5:4]PL读(error,run)，[7:6]PL写(error,run)，[15:8]FIFO诊断|bit8/9/10=HP读FIFO full/empty/werr，bit11=0；bit12/13/14=HP写FIFO full/empty/werr，bit15=0；高16为0，不作为全局排空证明|
|0x80000088 / 0x8000008C|本控制器固定0|RO；不是AW/B计数器，也不是本次运行时间|
|0x800000FC|VERSION=0x211013A1|RO；与旧版相同，不能识别W3|
|其他未定义地址|default 0xFFFFFF00等实现返回|无软件功能合同，不探测私有窗口/别名|

第二MIG镜像为0x80041080 bit0，沿用既有PLDDR诊断窗口合同；本轮不启动该窗口的诊断DMA与CDMA竞争。

### 10.1 长度、地址及实际方向

合法byte长度L>0且L%64=0，两端各64B对齐，TO=FROM+L−64，禁止32位回绕及越过各自已分配extent。总burst数N=(TO−FROM)/64+1；每burst64B，64bit AXI数据8拍。上传配置PS READ及PL WRITE，命令1；回读配置PL READ及PS WRITE，命令2，两侧长度一致。不要把TO写成末字节或排他末端。

PLDDR byte空间设计范围[0,0x80000000)，Native app_addr=byte[31:3]，本地bit31=0；CDMA寄存器仍写byte地址，不手动再除8。2GiB为板卡/MIG设计容量依据，非本轮全容量实测。具体Runtime INPUT/FTMP/参数输出物理区由实际MMU和分配表确定，不把模型逻辑地址当物理保留区。

### 10.2 AW/B完成与错误语义

实际链：AI_Mate_top → cdma → hpx_dma → mna_dma_hp；mna请求经真实mna_to_axi到普通HP AXI，普通NPU HP0连PS HP1；它不是私有AI_HP。真实BRESP一路返回候选，不是理想sink成功值。

`mna_dma_hp.v:1–25`：锁存total，33位aw_count/b_count；`ah=valid&&ready`、`bh=BVALID&&BREADY`；只有本周期更新后的an==total且bn==total才解除busy。最后B握手所在边沿更新busy，此后还需CSR/CDC可见延迟。全部AW发出不等于完成。合法AXI的B表示对应AW/W已完成接受；本模块没有独立软件可读W计数。

BRESP非0、计数越界、忙中再次start、空闲意外B均锁错；错误不提前结束命令，仍等待全部已接纳命令事务完成。ctrl_err/resp_err在软件只有组合bit3可见，不能读出具体BRESP或内部AW/B值。dma_cnt是内部计时，不是CSR事务计数。AI_Mate_top:1462用HP写状态门禁成对DDR读启动，防止忙/错时非法重启上游。

### 10.3 提交、正常完成及恢复

```text
获取整个CDMA及PS/PL extent独占；确认无遗留busy/error，MIG校准有效
COMMAND=0；有序回读/维护token证明目标侧已更新
写FROM/TO并回读，检查长度、32位地址和双方reservation
PS源上传前CPU→device同步；PS目的回读前交给device
COMMAND=1或2；有序目标侧提交见证，记录本命令generation（软件）
轮询本命令所需状态，不能把启动前旧idle当完成
PL→PS：确认本次HP写bit2=0且bit3=0，并检查关联PL读错误
CPU读取PS目的前device→CPU同步，逐字节比较/检查canary
```

短命令可能在首次轮询前结束，因此不能强求一定采到busy=1，也不能只采到一次idle即宣告成功；需要唯一命令所有权、提交见证、错误检查及本代完整数据比较。

错误恢复：停止新提交，记录status、方向、地址、长度及数据。**先等待已接纳命令自然排空到bit2=0**；若超时或尚有未知在途，Buffer隔离保留，不能强清/复位后宣布安全。已空闲且其他相关状态安全时，COMMAND=0x100（low4=0），有序新鲜回读并等bit3=0；再COMMAND=0并回读，形成下次清错/提交的新边沿。连续写相同0x100不重复触发；忙时脉冲不延后排队。不得清错与start同写。错误帧数据无效，即使busy已归零。

COMMAND=0不是abort，bit8不是flush，不取消B。错误仍有未完成事务、B丢失或独占失效时，终止本会话并按既有完整系统恢复流程处理；不能据W3作出NPU/全局drain结论。

### 10.4 NPU连续执行：W2与W1边界

NPU host基址0x40000000，与CDMA0x80000000区分。**统计清除地址0x40000004 bit0**，不是+0x10，也不是CDMA bit8。

|地址|语义及本轮要求|
|---|---|
|0x40000004 bit0|统计clear请求，硬件ack后自清。SDK写1后，C包装必须先读到本次硬件自清0及层数0，才能允许SDK后续写0|
|0x4000000C [15:0]|完成层数快照。冻结72层模型检查本次新鲜0→72，拒绝旧72/异常大于72|
|0x400000CC [15:0]|RW计时停止层数目标，reset0；SDK写72正确，不是只读统计|
|0x400000D0|计时读回，不是RUN_ACCEPTED/数据可见性证明|
|0x400000D4|RW32完成/IRQ目标，独立于+CC；保留冻结Runtime设置|

`host_ctrl.sv:233–257`及`bridge_s.v:41–92`为W2握手依据。唯一写者、时钟不停、无中途reset、初态已知和真实新鲜MMIO读回时，硬件自清观测证明目的clear和ack发生；GP100→UI200响应路径已覆盖返回低窗口，无需虚构固定等待或每帧重写MMU。5次重装仿真+RTL时延下界是已有证据，不是完整Runtime系统仿真。

`device.reset(1)`是上述统计清除，**不是硬AI核复位、MMU重建、内存屏障或generation标记**。clear不清私有核数据队列。`ddr_intf.sv:166–180`的layer marker源于上游写握手，早于Native最终MIG接纳；72层本身不证明所有写/读结束。

完成判据：本代清零已观察→本代RUN已提交→本代72层事件→三个输出Tensor经各自取回/缓存同步→全部1,774,080B按冻结三头manifest bit-exact。最后一步是可观测功能判据，不升级为全局内存顺序证明。

同一Session模型指令/权重保持分配且不可改；INPUT、FTMP和输出区全部记录实际物理extent/owner。CPU只在本次PS目的传输完成并同步后读/复用PS Buffer；PL源数据准备和NPU旧任务停止访问需另证。私有NPU是否在最终marker及输出消费后仍访问INPUT/FTMP（W1）尚未得到保证，双PS Buffer或W3不能代替该保证。

第二次forward仅作为用户控制的固定配置连续功能实验：所有已公开任务完成/错误检查、W2重装、本代输出保留及独占条件满足后才能逐级试验；若要求生产级Buffer释放、跨租户调度或DFX PR-safe，W1仍为阻塞项，需厂商顺序合同或可证明覆盖全部相关master的隔离机制。R2/R8成功仅记所测序列通过。


## 11. DPR生命周期与功能恢复

默认执行配置采用所有相关应用任务空闲的保守流程。以下是操作合同，不是发起新板测要求；新组合验证优先C组。FPGA Manager的`operating`表示加载器返回，不表示RM初始化、结果正确或其他任务状态被保持。Linux部分加载flags=1沿用已验证软件路径，具体驱动及firmware暂存由Ubuntu绑定，不凭此数字推断驱动没有全局副作用。

### 11.1 所有切换共用的前置顺序

1. 取得平台配置锁、共享DMA/Router锁、GPIO整字更新锁。停止目标RP新任务，同时阻止其他软件绕过锁改变路由或共享GPIO。记录目标RP、当前/目标RM、BOOT及BIN SHA、软件代次。
2. 完成正在使用共享DMA的任务，核对MM2S/S2MM本次IOC/Idle/错误及实际输出；完成缓存所有权移交。不得在valid或CDC有残留时停止ready、改route或reset。DMA reset不是排空证明。
3. 目标算法先正常结束。RP0 FFT/Bypass/NMS要收到完整S2MM结果及TLAST；NMS ARM ACK不是结束。RP1 M2需busy0、输出排空/无错；加载系数阶段只MM2S，须先完整结束。RP1 ImageMake需输入最后组、core idle、pad/n2w/FIFO空、最后AXI B完成、Writer frame_done/service_idle/pr_allowed且无错。
4. 邮箱command_ready=1、mailbox_idle=1，无未消费配置响应；配置与状态快照均使用新鲜读取。保存Writer累计基线和错误；静态Writer不能因RP1 reset而自动丢弃在途。W3 CDMA也须本命令完成无错，但这不是NPU或Native全局drain。
5. 不允许与未知在途NPU任务同时PR。私有核W1未闭合，marker72、device.reset(1)、CDMA bit2=0不能单独授权PR。冷启动从未提交NPU任务的受控条件，或取得其他明确隔离/厂商边界后才进入下一步；未知条件则停止，不要求强制跑下一测试。

### 11.2 RP0加载（84bit，50MHz）

- 正常结束目标任务和共享通路后，0x41210000 DATA1写0：stream=0/run=0，静态Guard隔离并保持RM reset；GPIO0低config_req清0，保持高位RP1命令/seq不变。RP0没有独立pr_safe位，软件不能伪造其确认。
- 校验BIN属于rp0_inst；调用既有FPGA Manager部分加载。失败/timeout保持隔离和reset，不提交任务、不自动重试另一BIN。
- 加载成功后Guard写2，仅释放复位、流仍隔离。遵循实际同步释放，观测本次配置握手，不只等待固定sleep。
- FFT：设置mode=00/01/10/11，对应2048IFFT/FFT、4096IFFT/FFT；config_req先0再1，等待本次config_done后清req。NMS：先清req再升沿ARM一包，config_done为ARM；Bypass也完成其握手。RP0无独立RM ID，绑定加载SHA+功能packet/数值向量，不用done辨别身份。
- 双方idle且无残留时opcode1 route=0、commit=1，再恢复commit=0；读active_route=0且route_error=0，Guard写3后才提交数值任务。沿用S2MM先于MM2S原则。

### 11.3 RP1加载（267bit，100MHz）

- 在stream/writer仍允许既有事务排空时先停止软件提交，必要时发quiesce。quiesce会阻止新AXIS接受；不能把尚未完整输入的帧卡住后当正常idle。
- 任务/Writer/邮箱均结束后，通过opcode1设置q=1、run=0、stream=0、writer=0；保持route请求及RP0低3bit正确。读新鲜GPIO bit1 pr_safe=1并确认bit2/10/11/12等相关idle和无错误。该pr_safe只覆盖设计联锁，不能覆盖私有NPU W1。
- 加载rp1_inst的已审核BIN；失败保持隔离。加载成功后run=1、stream=0、writer=0，必要时q解除以配置，核对kind和完整邮箱ID。M2 kind1/ID4D320001，ImageMake kind2/ID494D0001，Bypass kind0/响应0（无独立ID）。
- M2重写长度/模式、重新加载全部系数；PR/局部reset/abort/clear_error使旧系数有效性丢失。ImageMake重新写入并opcode7回读全部Mean/Scale、宽高、padding、A/B、通道及expected_groups；Writer的0x34镜像和累计计数不会因RM PR自动清零，必须按新任务重新配置/取基线。Bypass不启动Writer。
- 确认双方idle后选route1；M2/Bypass q=0、stream=1、writer=0；ImageMake按Writer范围/错误/帧初始化顺序使writer=1后start，最终MM2S只送输入，图像不经S2MM返回。

### 11.4 非目标RP驻留/运行边界

局部PR可保留另一RP的配置与状态，前提是控制软件不触及它的reset、abort、start、参数及GPIO相关位；这是驻留合同，不等于单DMA可并发。切route要求两个RP idle，且单DMA、共享互连/缓存/Buffer均互斥。没有已证明的私有核全局边界，不承诺NPU在后台推理时可安全PR。

RP1 M2保持系数驻留、RP0 FFT↔NMS切换：每次M2处理必须先完成、RP1 idle且无输出，保存run=1、不abort/clear/reset，不改长度或系数；GPIO整字锁防止RP0配置破坏RP1命令。切换后用已知输入校验M2数值及系数仍有效。是否成功由本次板测证明，不根据BRAM电气残留推断。

### 11.5 停止/恢复

超时、loading错误、未知BIN、route_error、DMA错误、Writer/BRESP错误、邮箱失步、校准掉低、陈旧done/数据不匹配均停止后继任务并保留状态、Buffer及版本记录。不能通过写0、flush、reset、忽略combined_error宣告安全。已在途AXI不能直接丢弃；W3清错只允许idle后，Writer按独立恢复合同执行。无法证明排空时终止本会话，按完整系统恢复流程创建新boot/session；不自动装旧部分位流。


### 11.6 非目标RP及NPU保持执行的条件

|场景|硬件设计条件|当前软件/验收边界|
|---|---|---|
|RP0重配置，RP1驻留|只写Guard0及GPIO低3位；不触碰RP1 run/abort/参数；不改变RP1时钟和静态Writer|可保持驻留；具体新组合的板测覆盖未逐项提供|
|RP1重配置，RP0驻留|只改变RP1命令高位并保持RP0 mode/config_req及Guard0；目标Writer排空|可保持驻留；M2旧系数因自身PR失效|
|非目标RP正在流式任务|不能reset共享DMA，不能commit Router，不能停非目标READY/时钟或覆盖GPIO；目标自身事务必须已排空|只具备条件性设计基础；当前不自动开启计算/PR并发策略|
|两个RP同时计算|仅本地计算、输入输出分时且严格管理背压时才有进一步实验空间|只有一个DMA和一个互斥Router；不支持两个独立DMA任务同时提交|
|RP0本地NMS计算期间向RP1切路由|Router只检查边界valid，不识别NMS算法FSM|不提供自动调度保证；默认整项DMA作业连同结果接收持锁，不利用瞬时valid0判算法空闲|
|RP1 ImageMake输入完成后Writer仍写PSDDR|Writer是静态独立服务，可继续排空；不能因另一个RP的操作复位Writer/HP/CDC|有条件重叠需单独验收；不能从DMA IOC推导Writer已结束|
|静态NPU驻留|不修改NPU、PLL、MIG、MMU、模型区和复位；加载器/配置控制包保持静态运行状态|当前重构用户确认通过，不自动证明NPU后台执行保持|
|NPU活跃时PR|还需私有核跨任务访存/W1及所有master排空/隔离合同、实测保持|PENDING；没有公开全局drain位，默认禁用|

复位、quiesce和abort不同：quiesce停止新输入，可能把未输入完的一帧停住；abort是取消，不保证DMA/CDC已经空。opcode1中的abort是保持型控制，使用后必须显式回到0。RP1 reset不自动清静态Writer累计计数和0x34镜像；关闭pad门也不取消已经接受的AXI写。

## 12. GP1/MIG诊断接口与安全检查

两地址读取同一个MIG的`init_calib_complete`，不是两颗MIG；软件A/B名称也不是历史MIG A/B管脚映射版本。

|地址|完整读访问路径|数据/应答条件|
|---|---|---|
|`0x80000080`|PS GP1→gp1_manager ASP18低支→custom/submanager最低窗口→u_cdc_cdma→UI200 gpx_regs word0x20→regs_parse|bit0为单MIG校准；本CDMA低3位正常为1|
|`0x80041080`|PS GP1→ASP18高支→gp1_ai_mate_cfg_manager的+0x1000/cam_gp1_s04→u_cdc_plddr→UI200独立gpx_regs word0x20→plddr_regs_parse|bit0来自同一校准源；正常读回1|

源域GP100MHz，目标UI200MHz。四相请求/应答及online条件控制CSR桥；gpx_regs本身不等待MIG app_rdy、Native读数据或校准成功才应答。健康时钟/复位下，校准源变0会令两CSR返回0，不必然让B读阻塞。目标接受读地址后、响应被桥取走前若发生特定复位中断，可在定向模型中形成等待；没有证据把该故障注入无条件等同于旧板端故障触发。

历史实测：PR前两地址实际返回1；RP0 Bypass后A实际返回0，B只有READ_BEGIN、无READ_END。B日志占位0不是返回0。当前用户已确认重构测试通过，旧故障机制仍不能据此倒推为已经逐项证明。[GP1:33；CFG:30–104；GPXCDC:29–66；GPXR:40–110；REGSP:108；PLPARSE:58；TOP:35–68]

安全诊断合同：

1. 只在已确认的健康会话、时钟/复位在线及已绑定BOOT/BIN情况下，按既定程序读取已知地址；禁止盲扫GP/私有RA。
2. 每次访问前记录并持久化`READ_BEGIN(address, generation, BOOT_SHA, BIN_SHA)`，真正返回后才记录`READ_END(value)`；不要把BEGIN占位填入状态比较。
3. 加载/初始化异常、A读回0或其他静态异常时，判本轮失败并按冻结停止策略保存现场，不为了凑齐两个值继续盲读B；禁止自动提交下一任务。
4. 用户态deadline只能约束能返回的轮询，不能保证从无AXI应答的阻塞MMIO中恢复。不要用固定sleep、异常信号捕获或普通read超时承诺总线安全。
5. 健康时可读取host GP计数辅助判断GP100/UI200路径的事务进展，注意读取本身增加计数，十个寄存器可能属于不同自动快照；计数变化不证明RUN_ACCEPTED。
6. 已出现读访问不返回后，不再追加其他MMIO“抢救”访问；保留日志并按操作者批准的冷恢复流程处理。不是要求重复已经通过的板测。

## 13. RuntimeManager接入合同

### 13.1 资源、锁与数据所有权

资源分别表示CPU、RP0、RP1和固定、不可抢占的NPU_STATIC。RM切换是资源配置动作；FFT mode变化是同一RM内部配置动作；不要将mode_sel、RP1 kind和软件节点ID混成同一编号。

需要协调的共享资源：平台配置锁→共享DMA/Router锁→GPIO整字及邮箱锁，以及Writer、CDMA、NPU模型/Buffer的独占锁。系统只允许一名GPIO整字所有者，统一维护当前seq、低3位和RP1控制状态。软件影子仅用于控制RMW，不能代替真实配置/状态回读。

建议维护`BOOT身份、RM BIN SHA、RP软件代次、参数profile、Buffer extent/owner、有效系数代次、在途提交和结果代次`。这些是软件元数据，不是硬件新增寄存器。PR/reset/abort等事件使对应缓存失效；不能用旧config_done、旧IOC、旧72或BRAM电气残留恢复任务。

- FFT：每次加载、复位或换mode重新配置，精确绑定缩放版本。
- NMS：每包重新ARM并校验响应seq/errors/N/长度/版本；只把DMA收到的本包结果作为完成。
- M2：系数有效性属于当前RP1代次和N；PR/reset/abort/clear后必须全量重装。
- ImageMake：全量参数、Writer范围、0x34镜像和计数基线属于本次任务；恢复后重新建立A/B起点。
- Bypass：保存真实长度和帧结果，不存在可证明算法身份的通用done寄存器。

### 13.2 联合EO通路和完成边界

`CPU生成640×352 B/G/R/0 → MM2S/Router1 → RP1 ImageMake → Static Writer/PS HP2 → PSDDR → 厂商CDMA上传 → PLDDR模型INPUT → 匹配厂商NPU Runtime → PLDDR输出 → W3 CDMA回读 → PSDDR/CPU解码排序 → MM2S/Router0/RP0 NMS → S2MM/mask`。

ImageMake只用MM2S。PS到PL上传的发生器idle不等于所有Native队列排空；同地址回读也没有公开端到端“绝不越过未提交旧写”的保证。使用既有受控profile的逐字节可见性证据、独占区间及目标Runtime内存合同，不用固定延时替代。W3只加强PL到PS的局部AXI B完成，不解决W1。

所有PS Buffer必须来自Ubuntu确认的保留/分配与DMA可达范围；设备前后执行已验证的缓存同步。`volatile`、MMIO屏障或普通msync不自动替代DMA缓存所有权操作。PLDDR逻辑Tensor地址、MMU转换后的物理byte地址和MIG Native地址是三个不同概念。

### 13.3 NPU启动、持续Session与异常

采用当前冻结、已验证的软件profile和匹配Icraft 3.6.2 Runtime/驱动桥，不按私有寄存器名自行拼裸启动。静态ImageMake已禁用，DetPost保留，完整未修改Session::apply对CustomOp的兼容性不自动成立；已完成的EO/HardOp路径与完整Runtime任意模型是不同范围。

W2：host0x40000004统计clear应观察本次硬件自清及层数0，再允许SDK后续0和本代RUN；device.reset(1)不是硬核复位或全局屏障。W1仍不提供生产级INPUT/FTMP随意复用/释放的保证。保留模型、指令、权重、临时数据与输出的实际物理extent及所有权；当前BOOT状态不能代替设备任务协议。

GP/HP仲裁可在电气层并行，但不是并发功能验收。当前RuntimeManager默认串行保守策略；NPU活跃DPR、另一RP活跃DPR及跨任务Buffer安全需要各自明确证据后才开放。不可抢占作业超时进入故障态，不将reset/flush当作已完成。


## 14. A/B/C交付与实际BOOT版本绑定

|组|参数|目录|用途|
|---|---|---|---|
|A|`-Default -bram_bist -disable_icap`|`partial/bin/A_bist`|六份候选|
|B|`-Default -disable_icap`|`partial/bin/B_default`|六份候选|
|C（当前优先）|`-disable_icap`|`partial/bin/C_icap`|六份候选|

同名文件在组目录内区分，Ubuntu暂存/加载时必须绑定完整组路径及SHA，不能仅看basename。对应处理后BIT在`partial/patched/同组`，原生参考在`partial/native`。六种RM的B/C BIT及BIN分别逐字节相同；A增加尾部CMD0x18，FAR/FDRI保持、记录的CRC写值相同。每组从同一批原生输入独立处理，RP0 Bypass复用已经校验过的同参数结果，没有串联处理部分BIT。不推断厂商私有CMD的全局影响。

### 14.1 C组实际BIN清单

|RM|文件名|字节数|SHA256|
|---|---|---:|---|
|`rp0_nms`|`rp0_inst_rm_nms_partial.bin`|2945696|`555c045cf0b44105c65f5e40f24030b9c6f42e07fd06d40dfc6a4ea207697a44`|
|`rp0_fft`|`rp0_inst_rm_fft_partial.bin`|2945696|`8e9b271a676174c79be1cd6937cef7ab243c8d25fb5132666ca30ff5e69ef0c0`|
|`rp0_bypass`|`rp0_inst_rm_bypass_partial.bin`|2945696|`fb9d3d2b945ed0be1574dc5cf0e2deee6cd533c08909eac9cdeed7d18c96e1b3`|
|`rp1_imagemake`|`rp1_inst_rp1_imagemake_partial.bin`|2517376|`1b0c82bf3004a33c894e1591ed70550bb731688c5d7e84dbd9d02934d445d2ef`|
|`rp1_m2`|`rp1_inst_rp1_m2_partial.bin`|2517376|`47f85c0ad9481fb7ba178fad7f17577755291a5a41477b0adeca65bc7a990ce7`|
|`rp1_bypass`|`rp1_inst_rp1_bypass_partial.bin`|2517376|`56b86442a7a785ccf13c02a984421f0820803ac7b30b01e3958f192f43b562d2`|

### 14.2 已发现的实际BOOT和PL载荷

用户已在try9_B生成BOOT。本轮只读取证，不制作或改写BOOT。

|对象|SHA256|结论|
|---|---|---|
|`BOOT.bin`|`53effab2febf5d46d30c8d001088e0e5cb199a4b668ceb338a1c7075c6b92d5a`|当前磁盘实物身份；Ubuntu仍核对实际启动介质|
|`output.bit`|`549f025348e607ed674b6569993aa6d21827a87df46051fcfde43275270e0f2b`|BIF指定的最终Procise PL文件，完整word-swap载荷在BOOT内唯一匹配|
|`full_nms_imagemake_procise.bit`|`f8e266c93262fc2c50aedb239780baa0c61aa4eda248dbef22398ca22dcbc316`|此前交付的一次独立Procise处理版，不能与output.bit称为同SHA|
|HDF|`9c2195e40b9a9df17ad10db56d095d3b467ad9bdb96d21569ff928dc83140728`|内嵌原生完整BIT；不是最终output.bit|

实际BOOT在byte偏移172480处唯一包含output.bit的完整字交换载荷，长度17417044B。此前一次处理版的完整载荷未在BOOT中匹配；二者FAR/FDRI相同，但output.bit多144B控制数据、控制序列不同。

Procise现有日志记录了`full_nms_imagemake_procise.bit → output.bit`再次按三参数处理，再按output.bif生成BOOT；相邻记录包含MPD_value2错误提示。**实际载荷关联PASS、处理历史提示及用户重构板测通过是三项独立事实**；不把多144B简单解释成原生/补丁差异，也不据此无条件宣告不可运行。以当前实际BOOT/output.bit的SHA绑定，不自动重做或再次补丁。

FSBL、bl31、U-Boot和DTB的本地SHA及BIF/日志见`TRY9_B_ACTUAL_BOOT_MANIFEST.json`。本轮没有独立证明全部ELF分区变换，也没有取得开发板启动介质的独立SHA读回，不能把磁盘文件名当作实际运行版本证据。用户最新确认当前重构通过已记录；组别及覆盖明细未指定。

HDF内嵌原生BIT SHA为`137315a4bb3530218d87ca34a96887aa97c4411ea7e960d83399668e55a98366`。后续BOOT如重做，应按确定的处理链明确选择最终PL文件并重新绑定，不从HDF自动误选内嵌原生文件，也不对已处理文件未经记录反复处理。


## 15. 源码、实现与交付证据索引

正文方括号中的别名/行号按下表查阅。多个寄存器由同一未变更文件定义，其精确访问表达式、复位值和源行范围同时记录在JSON的registers/source_evidence中。不同文件重名时以完整路径和SHA为准；不能只看Repository名称。

关键NPU Repository与当前ipshared/54bd生成副本逐SHA一致，NPU OOC与冻结W3身份相同。BD及TOP、寄存器叶模块相同不等于私有核行为全部可见，因此保留上述UNVERIFIED项。

|别名|实际文件|行范围|SHA256|
|---|---|---|---|
|AIIO|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\ai_io.sv`|1–356|`c7e6e7763eefd96dd0bf125d58a091419f161304dea6bae139f4615c357321d0`|
|BD|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\bd\design_1\design_1.bd`|1–3020|`c060652f99c9c21d4f13d673fae9f24e75ceb9136c71d5a3b15cfcbb79224e1d`|
|BRIDGE|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\axi64_write_bridge_v1.v`|1–85|`50773efba74b846dbdd10a6e903dbe10934eb8539376eaf1a3a8012f5873c75b`|
|BUYIPOST|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\buyi_icore_post_top.v`|1–255|`05b6a723852b8e02974f6c9921a4e0e45edfacea99db38185efb789e011eed39`|
|BY0|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\sources\rp0\rm_bypass.v`|1–83|`2adf5204018f640f9d474b57ed828aa152fba1e59d02b6921891c66394d00209`|
|BY1|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\sources\rp1\rp1_rm_bypass.v`|1–62|`a5db47a15879d2671586bce2bd97b34f38fa3245470c3ffaf8850beb4639eb05`|
|CDMA|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\cdma.sv`|1–130|`39aba5518ad84ec3debd0dfe949b69b4309b05a802ad529f2af375a4824a89be`|
|CDMACTRL|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\cdma_ctrl.sv`|1–157|`1cf34ad6321e12a2e1bf5a6c404b791d83e1f7cc4c795c1faf9dfe070330f080`|
|CFG|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\gp1_ai_mate_cfg_manager.sv`|1–117|`33e12d97ad401ef566e9480c955401aba822d31e1923cc57d72db9401402e520`|
|CLOCK|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\clkrst_wrapper.v`|1–191|`12ac71e29a585f76aec0e2e61299162a3a8b07fa6b10395f3b2e3ef89c7186f6`|
|CLOCKXCI|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\AI_CORE_CLK_DR\AI_CORE_CLK_DR.xci`|1–721|`c929a6200e066b476157c5de595ace79186798990fbf6ababd33c25783a938cd`|
|CMD|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\rp1_gpio_command_v1.v`|1–72|`81e0cec9a29ed7e7cb8cc2f208730d553f8425a80e8c4836f0e5e15d1dd96022`|
|CUSTOM|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\gp1_custom_manager.sv`|1–86|`378a786f6dba08bc17e8723e8dd6411f73579bbbe2e30992381ce807c55c62aa`|
|CUT|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\rp1_imagemake\imports\imagemake\cut_fixed.v`|1–53|`f2d48c47c2614c5fd30d89813accb76ffeabc10bee27e5b9825f1a9b51f4de92`|
|DDRDMA|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\ddr_dma.v`|1–106|`daa22ed4ed5345b5e93db3c456a8e02c8d8378102e73630c96ac8e1b434aea3c`|
|DDRI|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\ddr_intf.sv`|1–434|`2defa95c19ce94bda51ad1130c090f14c8fee8f4b71d6aa81502190717f2fe27`|
|DDRW|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\ddr_wrapper.sv`|1–200|`965b7fc0581d763c181a0ca9db68743e44da0b1f1c3e80d817459780fac1f644`|
|DEMO|`D:\Workspace\24090904\runtimeapp\runtimeapp_4in1_PLin_20240920_Icraft3_6_2\4in1_PLin\demo\src\4in1_demo.cpp`|1–633|`16bbd9580c21ab567b101bb7fc57e27000f8832d2f7c5689fbfdc2189787590a`|
|DMA|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\bd\design_1\ip\design_1_axi_dma_0_0\design_1_axi_dma_0_0.xci`|1–446|`9c1b2a19d9f9a790382aef3b6217496fe66c58f588a54873eb9eb31c002b3e17`|
|DMAXCI|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\bd\design_1\ip\design_1_axi_dma_0_0\design_1_axi_dma_0_0.xci`|1–446|`9c1b2a19d9f9a790382aef3b6217496fe66c58f588a54873eb9eb31c002b3e17`|
|DRIVER_AXIDMA|`D:\Xilinx\SDK\2018.3\data\embeddedsw\XilinxProcessorIPLib\drivers\axidma_v9_8\src\xaxidma_hw.h`|1–342|`02fdc9ab5673767b1a13a0aebbf8f6812a530f6b5f5b5ac5ae499e4792d15c1b`|
|DTC|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\dtc_ctrl.sv`|1–347|`bd42955d70e6bdb7f3d5bbcf2e043eb8e1f75b3692deca0d193505e25d0dbc3e`|
|EVENT|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\interrupt_top.sv`|1–149|`de9d8b7134a11f52484ee516517370f5aa46cf23f56a7662a083ad2473a8501a`|
|FCFG|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\sources\rp0\fft_config_ctrl.v`|1–102|`f02e6bba2a3ef6574c35ad257e1e2d783cfb8c03f9827cb34a648e59eaa688aa`|
|FFT|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\sources\rp0\rm_fft.v`|1–92|`5a175cd646791d5ea38ca61f492d469947efa797049d76934a9691e07ab8cd2e`|
|FXCI|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\sources\ip\xfft_rp0\xfft_rp0.xci`|1–206|`4d6806892c0036105a98d8055d8b405b7be1ac8fffde3d7cf69d8074d9138776`|
|G0|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\rp0_static_guard.v`|1–200|`ecadd67bdfb4331efcc8b0cf1f4e64487c90fcb9b74aead3962419aaf066121c`|
|G1|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\rp1_static_guard.v`|1–70|`94a4e2b7b134cdee920aa4fc657405fd74d8e794c071c7250ba32a727c2d4d3f`|
|GP0|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\gp0_manager.sv`|1–99|`5946dd8dbb946fd2ed21d0757ff22afd4a2948121a4bc40bae6ef876c6efeebf`|
|GP1|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\gp1_manager.sv`|1–41|`47fb2e75d6e6d13c8206cccc2c6b8efee8e641c39bde3feced38d8e828002390`|
|GPIO|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\rp1_gpio_command_v1.v`|1–72|`81e0cec9a29ed7e7cb8cc2f208730d553f8425a80e8c4836f0e5e15d1dd96022`|
|GPIOXCI|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\bd\design_1\ip\design_1_axi_gpio_0_0\design_1_axi_gpio_0_0.xci`|1–139|`62010a32613162b0507073cdad3ff15bc35815c0156df691301bb5d126d88124`|
|GPXCDC|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\npu_gpx_cdc.sv`|1–67|`302db56ebd77fa3ba3774c0d9a7e9f921fc48a94374c810529ada602c658f8a6`|
|GPXR|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\gpx_regs.v`|1–112|`6be7b1b226fb326d5cfc43324a765a5f21f3bf10ca2c6fd26b6abb2e480b0f97`|
|GUARD0|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\rp0_static_guard.v`|1–200|`ecadd67bdfb4331efcc8b0cf1f4e64487c90fcb9b74aead3962419aaf066121c`|
|GUARD1|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\rp1_static_guard.v`|1–70|`94a4e2b7b134cdee920aa4fc657405fd74d8e794c071c7250ba32a727c2d4d3f`|
|HOST|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\host_ctrl.sv`|1–741|`ec5316c13cdafd029a1bb323f54ecf4bdac800ed9d9873b73e080a51a52d08d5`|
|HOSTPS|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\host_ps_ctrl.sv`|1–513|`f59f5200ef785e5fca48be2d04582ce69c7fffee3a2e59d72b63258d117d0aa8`|
|HPFIFOCOMB|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\hpx_ddr_itcn.v`|1–111|`d46c77a2c0dde7752296392b4879ae845dd179641d2c58c6dfc7661f36eeb3a5`|
|HPREADFIFO|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\hpx_rintf.v`|1–98|`e65af0e12a85bf3c09ff35920d7f56c72fc51ae3894275c551ad306459faa5ca`|
|HPWRITEFIFO|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\hpx_wintf.v`|1–97|`0e836cd90e6aa1b9747235e31fcc1fef8e8bece2cf3c0193494cd0cd95e6f2e8`|
|HPXDMA|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\hpx_dma.sv`|1–94|`1f5f63c5fc0e707b42ed47278ff3ee2b2c4ed8113668bd9b44a55cd75fe3159e`|
|IM|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\rp1\rp1_rm_imagemake.v`|1–121|`088dc0c5d7f79f4b12303c941c89302f61cbdd6aa912080f4df16bfdedf5aae5`|
|IMW|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\rp1\rp1_rm_imagemake.v`|1–121|`088dc0c5d7f79f4b12303c941c89302f61cbdd6aa912080f4df16bfdedf5aae5`|
|IOU|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\nms_core\iou_cu.v`|1–356|`72c9143ffc157104dccc98c91d87af5f99d932649bf8d542af3c6450215e042a`|
|IOUDMA|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\nms_core\iou_dma_bram.v`|1–437|`f52f34656fe4d54f5069c48d60d3190fea6897af515c081cff3f3ab430352d6f`|
|M2|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\sources\rp1\m2\m2_phase_axis.v`|1–637|`0e9ccebf0417b395812467b8df4dad630f59e426265139d3b2b71ad8aa892fda`|
|M2W|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\sources\rp1\rp1_rm_m2.v`|1–75|`ef7848bf2ddf8ef288be6f1f9fd0a3758fe8242bd51a23391f8716ae45b539f6`|
|MAILBOX|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\rp1_cfg_cdc_mailbox.v`|1–79|`de2e54097521653d39aff86a0ee546ac8f708acdf591ddffea2789f9aaaea5c9`|
|MB|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\rp1_cfg_cdc_mailbox.v`|1–79|`de2e54097521653d39aff86a0ee546ac8f708acdf591ddffea2789f9aaaea5c9`|
|MIG|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\ip\npu_plddr_mig\npu_plddr_mig\mig.prj`|1–213|`43bc67dfa717aace0cbceda76342e437ecbc4c436f834273e378c4fb3a5a500a`|
|MMU|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\mmu_ctrl.sv`|1–349|`d655dbaec9ac7379a55a11e53780278aff4ec22e85cda6d6beb192fcced2275c`|
|MNADMA|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\mna_dma.v`|1–84|`f360727dd0d47a0fd9d0dcc26952821c4063e1bcdeb15b41927a54673e779c47`|
|MNADMAHP|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\mna_dma_hp.v`|1–26|`9409f4ca8ece933765089c5a88fd1c94cbd101d349b45540087c9a7426905381`|
|MONITOR|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\monitor_gp.v`|1–157|`1dc4be54f794852846b607d3ea3bda5f7c62e4241e39054fd00cf78b3fad134a`|
|N2W|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\nms_core\n2w_bwc_addr.v`|1–106|`c364cc448ef6e1ac30321baf864a38b9e9afa3982b684ea343c216affc01f7bc`|
|NMS|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\rp0\rm_nms.v`|1–144|`7eba0c67f4967b053562e85ab042b99c2c025d6f735580ed199cedf8145cc4e6`|
|NMSCORE|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\nms_core\nms_axis_compute.v`|1–166|`5a0479af9892ee07d096b7737b9eb0dbe84b9f3cb0e8a3259cd08cb6cf871486`|
|NPU|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\AI_Mate_top.sv`|1–2571|`e327b1e9f06eb804c520be658300ef566f996396bf27b083f9dcad0028b0e342`|
|PACK|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\image_make_static_writer.v`|1–104|`c0b2ecdc422dd3d0bd2e221a2a4e504b999cb437f6c45bf7d0c85a99bab32b5f`|
|PAD|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\rp1_imagemake\imports\imagemake\img_padding.v`|1–197|`2c0dcdeed0d599206755473bc0a990f27a91def3c5a96a371a631ffe3afe1ea8`|
|PLDMACTRL|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\plddr_dma_ctrl.sv`|1–91|`4ea7b9d5c360a9cf93185d595a0d9c13589e909fa9cc3a97dcc3e6cbd261a10b`|
|PLPARSE|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\plddr_regs_parse.sv`|1–63|`73fbb64025bc981e48bf7c7b298635962e731b963230da6bc242fc26f9f15e05`|
|POST|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\post_ctrl.v`|1–751|`545fbab9d0c991528e1cfb2625dc8ad9d2c94b5b61f451b0b28722a14172248c`|
|POSTREAD|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\post_read.v`|1–495|`23ccb8b8caeae4f961856955cf42958de329a7f9a64ac25309fd173ba208182e`|
|POSTTOP|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\icore_post_top.v`|1–530|`66e3cb43b708dc161b471b0168e81c39353bfccdf821335736918f10528ad3f9`|
|PROC|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\rp1_imagemake\imports\imagemake\image_data_processing.v`|1–306|`61d73506d423744e6357a0e58ce678b6561e3ed6bcddd0e06b90e1b97c810b3a`|
|REGSP|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\ip_repo\vendor_ai_mate_current\src\regs_parse.v`|1–113|`24493f7cdaceb450ad6eeff59f86853afe6953e9aa93b9c1fd9d5e866f6eb05f`|
|ROUTER|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\dual_rp_axis_router_v1.v`|1–32|`8e8f478a438d20086b03f37f7cb8985853322ae953c4f0dbbc63ca6c373ec8f6`|
|SERVICE|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\rp1_write_service_v2.v`|1–153|`95fb5edba9ef56c1fdfc8d7bf2429755adf992cb4b4167c6c644086c274e2e0a`|
|TIMING|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.runs\impl_nms_imagemake\top_integration_timing_summary_routed.rpt`|1–73428|`f478b105aa84799cae1282f36ac71fa4baf24624f1c9626c38529430c3a9f953`|
|TOP|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\top_integration.v`|1–208|`ca6489bf4cc5a3ad23a4a515a8da33812074a456d53750d2dc68ffbd1acdbfaa`|
|WRITER|`D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\project\NPU_NMS_IMG_EO_Manual.srcs\sources_1\imports\static\rp1_write_service_v2.v`|1–153|`95fb5edba9ef56c1fdfc8d7bf2429755adf992cb4b4167c6c644086c274e2e0a`|

实现证据位于 `D:\Workspace\SARTest\B_restore_FullRM_W3_DFX_Fix_20261222\reports`：NINE_NATIVE_RESULT_GATE.json、NATIVE_EIGHT_FULL_PR_VERIFY_RESULT.json、CANONICAL_SIX_FINAL_GATE.json、STANDARD_PARTIAL_FRAME_IDENTITY_GATE.json。六RM逻辑/物理DCP、父配置及静态BB身份完整写入本接口JSON的DCP_identity。

A/B/C逐文件生成、日志、载荷与原生输入身份见`DPR_FIX_ALL_SIX_RM_ABC_MANIFEST_20261223.json`；完整BOOT关系见`TRY9_B_ACTUAL_BOOT_MANIFEST.json`。本轮只进行源码、文件和已有产物读取，没有启动Vivado、Procise、Bootgen或板测，没有改动RTL/XDC/DCP或任何BIT/BIN/BOOT。

## 16. Ubuntu接入检查清单

- 记录实际BOOT介质SHA并与本合同磁盘BOOT绑定；选择C组完整路径和BIN SHA，维护目标RP/软件代次。
- 初始化GPIO影子/seq和全局互斥，确认Guard控制与Router当前状态；不对私有窗口盲扫。
- 按RM区分配置ACK、算法结束、DMA结束、Writer末B和CDMA方向完成，不统一用Idle判成功。
- 用opcode7同一冻结响应读全32bit，配置回读真实硬件值；参数/长度/Buffer/黄金SHA属于同一任务profile。
- 持锁管理共享DMA、Router、GPIO、Writer和CDMA；不得误认为存在两个独立DMA或硬件串联。
- 错误/取消后保存证据并确认在途边界，不能以清错、reset、固定延时或Manager operating重记为PASS。
- 当前用户确认的重构通过不自动放行九组合数值、非目标活跃保持或NPU活跃PR；按已确认范围扩展测试。
- 不修改mean/scale、FFT缩放、M2定点及NMS量化比较规则以迁就错误结果。
