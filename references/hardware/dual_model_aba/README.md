# try9 双驻留模型 A→B→A 板测核验

**结论：VERIFIED_TWO_RESIDENT_SESSIONS_ABA_BIT_EXACT_PASS。** 三份压缩包、43份回传文件均通过SHA和长度检查；原始三头BIN已独立重新逐字节比较。仅离线读取证据，没有新增板端操作。

BOOT：6fe3d0d3f9bd532fb1994245cb992dc1afc5dda1e47d15bfee2818874cefbf9e，初始FFT+ImageMake；ABA Boot ID：634ac0f6-2204-459f-9f66-b31701883558。A单独、B单独、ABA来自三个不同Boot，未将其冒充同一会话；ABA三次推理确在单一进程/boot内完成。

| 推理 | 真实输出合计B | 对应单模型原始输出比较 | RUN到层数完成/ms | forward就绪/ms |
|---|---:|---|---:|---:|
| A1 (A) | 1774080 | 三头全部bit-exact，差异0字节 | 3.478 | 6.434 |
| B1 (B) | 268800 | 三头全部bit-exact，差异0字节 | 5.987 | 8.606 |
| A2 (A) | 1774080 | 三头全部bit-exact，差异0字节 | 3.476 | 7.874 |

以上耗时是本次诊断记录，受读取/日志及软件开销影响，不作为正式性能标定。

确认同一个Device只初始化1次；两个独立Session各apply1次。A2的Session身份与A1完全相同，不是卸载重建或重新apply。两个模型共10个物理分段已重新核对互不重叠，保留维护区。板端全量读取检查确认B创建后A权重/指令摘要不变，完整ABA后两模型不可变段保持。

MMU是共享状态：B使用不同的表，返回A后恢复为与首次A相同的表；每次RUN前原策略均已核对MMU实际读回、当前模型逻辑/物理分段及clear。不能用输入回读正确代替此项证据。

| 模型 | JSON读取/ns | Session创建与apply/ns | INPUT PLDDR byte |
|---|---:|---:|---:|
| A | 1659376620 | 1385870316 | 8036672 |
| B | 1699603620 | 1346225696 | 25718528 |

本次全程DPR=0、RP计算任务=0。原模型A的ImageMake/DetPost未知节点警告对应未执行的节点，实际视图只有HardOp。B为640×640 RawHeads硬件输入，非把352×640输入重复送入同一个模型。

**验收边界**：本次只证明指定模型和固定输入下，双Session驻留、串行A→B→A切换与单模型输出一致。B比较参考为本轮真实单独运行，不冒称独立算法黄金。未验收并发、多轮压力、任意模型、卸载重建、Session后DPR或全局事务排空。W1=UNPROVEN；physical_free_allowed=false；Native_global_drain=false；所有Buffer和lease保持保护。

原始包：
- A.p_f7zblq.tar.gz；SHA256=9f324a801699eb556165039a3e5d88b5cfd8529c3492b9c87906ccf45bfddd3b；Boot ID=bb7e03ee-6905-4c54-bf39-caa1cd2fb4db
- B.m6p1esq8.tar.gz；SHA256=c891d0f8ff53c9b6f28fbe299ef013357ff5659e4c9b3102422dbe0fa0427076；Boot ID=fac4ea5f-0409-4b91-a996-aa4b477e5f6b
- ABA.v2uugz_8.tar.gz；SHA256=0ae9d50b0c1f0fb389d1b4c709670e8c1596c0f2b96730763eb224a59ac84ae8；Boot ID=634ac0f6-2204-459f-9f66-b31701883558
