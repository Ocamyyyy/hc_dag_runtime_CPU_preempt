# RPTest 双驻留串行切换证据快照

用户提供板测结果后，从 `/home/fmsh/RPTest/docs/TRY9_DUAL_MODEL_ABA_BOARD_REVIEW/`
只读复制 README.md、review.json、SHA256SUMS.txt，内容和 SHA 保持不变。
这里仅存小型验收元数据；没有复制模型、输入、原始三头输出或回传压缩包。
未重新运行板端程序，也未独立重做原始 BIN 比较。比较结论来自该 SHA 固定清单的验收记录。
SHA256 是完整性标识，不是密码学签名或硬件身份认证。

参考实现为 RPTest `b1/manual/dual_model_try9` 的 0.1.1 程序。
RPTest 当前目录不是 Git 工作树，因此以逐文件 SHA 固定，而不编造 commit。
以下源码本轮只读调查，尚未复制为运行时驱动；不能将本证据快照当成驱动接入完成。

| 参考源码/元数据 | SHA256 | 职责 |
|---|---|---|
| main.cpp | 88c945b6ad15fbeb9a268a9a1e4fc92800218fd38341d82c4c872be80ab01e31 | Model::apply/run/activate，Device 单次初始化、原 Session 复用 |
| device.hpp | 3c9876cccdecbab9b811fc0a60af7583d3b2c7ac38281b1d105a8023a70d0ea6 | SDK Device/MemRegion 到受保护 C 访问层的桥接 |
| ownership.c | 6454bffffe39b535c78ec33b8774f27785ecfd26835034d0e49f2d519bbd9310 | dual_policy_derive/resume、分段不重叠检查 |
| dual.h | e6aba6734a02a1d2f0a371dce54d5dbc673d8670e5f5219d51b909c0fb7897a1 | 双驻留策略与局部事务检查接口 |
| MODELS.json | 8e2c0148549cf0882faa99132aa2636de7c1dad5f7ca0e866ff700ad5f44ab8c | 两种模型真实输入/输出形状及值身份 |
| hw/core.c | 4beb4707a30969869b712c344f20411338c6acb6fc2d340c7acb5cc52cd5f2ee | 单 Device 上的受保护分配与实际硬件控制 |
| hw/npu_policy.c | 8b1dcb582bba8c2d3f5718fb1c28e1ba5c608386732d2fc57402d35f7c8b6e2f | MMU/clear/RUN/层数等原有核验 |

## 含义与接入约束

- A 是 352×640 / 80 类 Soft 模型，HardOp 526、view(2,3)，输入 901120B；
  三头 1351680/337920/84480B，NCHWc32。
- B 是 640×640 / 单类别 Hard 模型，HardOp 527、view(3,4)，输入 1638400B；
  三头 204800/51200/12800B，NCHWc32。A 不是 Hard 模型。
- 同一个 Device、全局单调分配器、两个独立 Session；各 apply 一次，A2 不重建 A。
  MMU 表与 SDK 内部缓存是共享状态；模型切换不得只改一个 model_id。
- 前一次 forward/ready、完整三头搬运、缓存所有权归还及局部最后读命令完成后才切换。
  所有 Session、分段、Buffer、lease 继续持有；出错保留隔离，不能物理释放/自动重试。
- 本次 DPR=0、RP 计算=0、固定输入、单次 A→B→A，通过不等于任意模型、并发、压力或 DPR 通过。
- 后续接入应迁移真实 SDK 会话/策略到已有设备适配层，使 Hard InputUpload→NPU 的租约
  与 Soft 输入上传/推理保持一致，串行使用同一 NpuBackend 资源20；不能调用参考 main 或解析日志。
- 必须审计现有 `vendor/dagtest` 与参考 hw 的共享符号/全局 allocator/policy，不能把第二套
  Device、分配器或硬件 worker 直接链接进现有进程。真实最小源码闭包迁移及许可来源记录仍待完成。
- 现有 Session 后 DPR 保护、W1=UNPROVEN、Native_global_drain=false、physical_free_allowed=false 保持。
  用户正在验证 Session 中/后的 DPR；现状是验证中，不得将暂时门禁写成平台不支持或永久限制。

板端 inspection 展示验收事实和未接线状态，**不会**依据 JSON 的 PASS 自动开放运行。
