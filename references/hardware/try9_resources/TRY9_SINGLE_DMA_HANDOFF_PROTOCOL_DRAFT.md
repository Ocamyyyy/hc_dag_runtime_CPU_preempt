# TRY9：统一Router、单DMA、RM分阶段执行合同草案

2026-12-30。只读方案；不修改工程或调度器，不执行测试。**A–D节只使用现有硬件接口；E节新增内容全部是备选，尚未实现。**

## A. 当前接口与状态语义

|接口|真实位域/作用|
|---|---|
|0x41210000 DATA1[1:0]|RP0 Guard：0=run0/stream0；2=run1/stream0；3=run1/stream1。**2不是RM复位，也不是计算暂停命令**|
|0x41200000 DATA1|低3位=RP0 mode/config_req；bit31全局seq；[30:27]opcode；[26:3]payload；所有使用者共用影子字/seq短锁|
|0x41200008 DATA2|[5:4]active_route；6 route_error；[9:8]RP1 kind；3 combined_error；13 command_ready；14 response_toggle；15 command_error|
|0x40400000+0x00/0x04|MM2S控制/状态，本代输入完成与Idle/错误；Idle不是本次提交发生过的证明|
|0x40400000+0x30/0x34|S2MM控制/状态，同一结果帧上下文保持到最后TLAST及DDR完成；不在停靠期间Reset|
|RP1 mailbox 0x80|bit5 input_frame_done；4 half_valid；3 cand_done；2 protocol_error；1 active；0 rm_idle|
|RP1 mailbox 0xC4|bit9 cancelled；8 recovering；7 frame_done；6 pad_done；5 input_done；4 frame_active；3 pr_allowed；2 write_error；1 bridge_idle；0 write_service_idle|
|mailbox 0xC8|错误汇总，正常应0|
|mailbox 0xE0 / 0xE8|本代input_words / expected_groups，正常应2G/G且G>0|
|mailbox 0xCC/0xD0/0xD4|累计submitted/completed/outstanding；结合本代基线，不单独视为任务完成|

邮箱0x80/C4/E0等不是CPU物理MMIO，须用现有RP1 GPIO配置邮箱和opcode7完整32bit回读。不能直接读0x41200000+C4。RM 0x80的低位拼接共6位，input_frame_done位号为**5，不是6**。RM_IM:111；SERVICE:71。

`config_done`对FFT仅表示配置握手，对NMS仅表示ARM及其包生命周期，均不表示内部计算已结束。Guard=2时done可保持可读，不能把done高当作仍在计算的证明。

## B. NMS＋ImageMake：优先验证，零RTL改动

### B1. 开始前的完整上下文

- 固定NMS＋ImageMake驻留，无DPR、全局恢复、MMU/模型改动并发；确认实际BOOT/部分文件属于同一try9 Shell。
- NMS输入/结果PSDDR、ImageMake输入/Writer输出PSDDR互不重叠，按cacheline及Writer实际64B写触达范围隔离。CPU/device缓存所有权分别移交。
- 为NMS建立合法结果接收Buffer及同一S2MM上下文，再开始输入，避免CPU关stream之前已有输出却无正确收容。不能假设未启动S2MM必然ready=0。
- DMA接口需允许“等待MM2S完成但保留尚未结束的S2MM”，不能阻塞到双向均完毕才返回，也不能每个新任务先Reset DMA。S2MM停等期间仍归NMS所有，即使当前没有数据在搬。
- 为减少NMS开始后再做大量MMIO配置的开销，可在测试计时前先完成ImageMake参数、Writer范围及Buffer准备，但不提前把未执行的计算记为活跃。ARM仍遵守原准入和任务代次；若已有RP1任务未完成，不覆盖其配置。

### B2. 输入、计算停靠与复用搬运槽

1. route0、RP0 Guard=3；按原协议NMS ARM并提交6+3N字，长度24+12N B，保持配置req/mode，等待本代MM2S完成/Idle且无DMA错误。完整输入最后握手后核心会自行COMMIT/COMPUTE，不另发core_start。
2. 有序写RP0 Guard=2并读回控制值2。**不写0、不重ARM、不清NMS、不改mode/config_req、不Reset DMA。** RTL据此关闭stream并保持aresetn/时钟。NMS内部计算/完整mask收集继续，输出ready=0，送Router的valid被屏蔽。
3. 在GPIO影子/seq短锁下发opcode1切route1，并保持RP1需要的run=stream=writer=1、quiesce=abort=0。payload=0x3D。等待实际active_route=1且route_error/command_error为0。command_ready只是邮箱就绪，不能替代路由ACK。
4. 使用预先准备好的ImageMake参数，完成合法ARM并提交本代MM2S输入，不为它重新配置S2MM。共享GPIO全部更新继续保留NMS低3位；NMS的S2MM上下文、已接收字及结果Buffer不动。
5. 此阶段NMS使用本地输入比较并缓存mask，ImageMake进行输入处理/填充，Writer经HP2写PSDDR。若NMS已完成则只是结果保持，不计那一段为NMS计算；但结果仍可安全等待回收。

### B3. 返回与独立完成

6. 等本次ImageMake MM2S完成；通过邮箱确认本代0x80.input_frame_done=1、half_valid=0、protocol_error=0；C4.input_done=1、无recovering/cancelled/write_error，C8=0，E0=2G、E8=G。只允许一帧合法输入，无额外MM2S提交。这样本代所有字已在100MHz端交付，不能仅凭源端valid=0推断CDC排空。
7. 保持RP1 run/stream/writer和当前参数，**RP0仍是Guard=2**；发opcode1切route0（payload=0x3C），等待active_route=0且错误0。因为RP0输出仍被Guard屏蔽，现有Router允许切回，即使NMS原始结果valid已经为1。
8. 确认仍是同一NMS结果S2MM上下文，写RP0 Guard=3；等待其同步释放后自然握手，收齐同一结果包。不要重新配置/ARM、不要丢弃可能已进入DMA的前几个字。若S2MM在停靠前已完成，直接按该结果代次验收，不再重收。
9. NMS按本代S2MM长度/TLAST、结果头seq/错误和CPU参考验收；ImageMake独立等待Writer本代frame_done、错误0、真实B完成及CPU同步后验收。两个任务分别结束，不以Router切换宣告任务完成。

这里的GPIO写法是现有真实编码：

```c
// 临界区内维护整字shadow及全局seq；低3位必须保持。
uint32_t p = to_rp1 ? 0x3d : 0x3c;
gpio_shadow = (gpio_shadow & 7u) | ((next_seq & 1u) << 31)
            | (1u << 27) | (p << 3);
gpio_write_data1(gpio_shadow);
// 有序读DATA2，确认目标active_route及route_error=0。
```

若旧API把“切route”写成payload=4或5，会同时清RP1 run/stream/writer，必须避免。RP0控制寄存器在独立GPIO，不能与共享GPIO低3位混为一处。

## C. FFT/IFFT＋ImageMake

### C1. 原生保持能力试验的阶段协议

先确保本版本/本模式的正确无新增DPR FFT基准。route0、Guard3，配置握手完成后提交一个完整FFT输入帧；输出接收上下文事先建立。输入完成后Guard2停靠，保持模式及配置req，不额外复位/配置。

按B节切route1给ImageMake输入；此时FFT输出被反压，状态应保持，但可能停止内部流水，尚不能保证整帧持续完成。ImageMake输入交付后，Guard2下切回route0，再Guard3完成同一帧S2MM，做全帧bit-exact比较。不增加FFT自加载或任何DPR次数来恢复结果。

如果该流程数值正确，只证明这一停靠/恢复条件可用；若没有可观测计算活动，不能将整个停靠时间算作FFT计算并行。若发生数值错误，保留原始数据和控制序列，不放宽标准或通过追加复位重试掩盖。

### C2. 只有必要时才加局部捕获FIFO

目标是计算输出先存下来，搬运等统一路由切回再进行。因此FIFO要在**Guard隔离之前的静态RM出口**捕获，而非仅在Guard后面加缓存：

```text
RM输出 -- 本代capture门控 --> 静态结果FIFO -- 原Guard --> Router --> S2MM
          ready=可接纳空间         Guard2时暂停对外回传
```

capture条件必须独立于stream但受run、任务epoch和非DPR状态约束；run0/DPR期间禁写，防止不确定RP信号污染静态队列。有效容量至少一帧4096个DATA/KEEP/LAST；具体名义深度、FWFT和BRAM用量不能未验证就承诺。

新增状态最少包括本代captured_count、output_last_captured、queued_count、drained、overflow/error。它们是拟议状态，不是当前寄存器。producer完成不等于PSDDR可读；最终仍等同一S2MM的消费完成。下一任务、DPR或错误恢复前按代次清理队列，不以RM局部复位代替静态FIFO排空。

## D. ImageMake先输入的更保守零硬件顺序

ImageMake正常ARM及输入，先满足B3第6项的接收端交付条件。不要等Writer完成，也不要关闭RP1 run/writer或置quiesce/abort；此时RP0无旧待输出帧且通路干净，切route0启动FFT/NMS。可利用的是ImageMake尾部处理/写回，与RP0的计算交集。

这一方式不需要先让RP0停靠，但收益可能很小。Writer若已经完成则本次不计有效重叠；若只是等B而算术已完成，应报告写回与计算重叠，不报告两个算核同时运算。

## E. 所有权、异常和边界

|资源/状态|必须保留的拥有关系|
|---|---|
|共享DMA搬运槽|输入/输出搬运按阶段交接；等待中的结果上下文仍是其原任务的所有物|
|RP0 LIVE_PARKED|run保持；可能正在计算，也可能结果就绪；当前接口不能一概标记COMPUTING|
|RP1任务/Writer|直到本代真实frame_done及输出所有权移交，不随route0选择而结束|
|GPIO命令/响应|短锁保护seq、低3位、其它任务控制和32bit快照，不必等整个任务完成|
|DMA Reset|全引擎动作；停靠中或另一帧在途时禁止用于新任务初始化|
|NPU Session/MMU/模型|单提交者，执行中不改地址/配置；全板保护不能未经当前软件审查就删除|
|PSDDR/PLDDR区域|按真实读写范围和cacheline分配，不覆盖活跃INPUT/FTMP/输出；W3不能作为Native全局屏障|
|DPR/设备恢复|本轮并行评估不执行；独立安全验收后再讨论|

任一计数/长度/seq不符、DMA/Writer错误、route_error、异常复位或代次冲突都停止新任务；在途结果和Buffer继续隔离。不能强行清错、丢FIFO、Reset整个DMA或重启NPU来使另一个任务“看似正常”。停靠等待应有有限、与计划阶段相符的超时，不能无限禁用超时，也不能把预期等待搬运槽误判为核心挂起。

独立TX/RX选路只在未来需求超出“串行搬运＋内部计算并行”、且现有停靠/局部缓存不能满足时讨论；本草案不新增任何此类opcode或寄存器。第二输入DMA同样不是当前实施建议。

实施前由主线②确认当前provider能表达各阶段及保留DMA上下文；本轮不修改软件、不执行板测。若以后新增捕获FIFO或状态读回，必须另建候选、冻结NPU及未改RM OOC，并完成新Shell完整物理/PR/位流一致性验收后再板测。
