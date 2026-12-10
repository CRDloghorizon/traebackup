# AIV Engine SIMT URMA 实现整理

> 基于当前代码（hixl_0327）整理，覆盖 host 侧下发、kernel 入口、VF 分发、URMA primitives 四层，
> 附关键代码片段与解释。

## 1. 总体架构

SIMT URMA 路径自上而下分四层：

| 层 | 文件 | 职责 |
|---|---|---|
| Host 下发 | `src/hixl/cs/hixl_cs_client.cc` / `src/hixl/engine/aiv_engine.cc` | 建链（多 jetty）、参数组装、kernel launch |
| Kernel 入口 | `src/ops/hixl_kernel/aiv/simt/hixl_aiv_op_simt_entry.asc` | `__aicore__` wrapper + `VF_CALL` 派生 VF |
| 协议编排 | `src/ops/hixl_kernel/aiv/simt/hixl_aiv_op_simt_urma.h` | `XferUrma`：单 lane 驱动 + 轮循环 desc 分片 |
| 设备 primitives | `src/hixl/aiv/primitives/hixl_aiv_simt_urma.h` | WQE 组装 / 落环 / DWQE 窗口 doorbell / CQE 消费 / drain |

核心设计约束（对齐 asc-comm hcomm 04/05 示例与 hcomm_simt_utils 权威注释）：

- **一个 channel 必须由一个 lane 驱动**：doorbell 发布的 head（PI）会覆盖其下全部槽位，
  包括邻居 lane 写了一半的 WQE，故 reserve 只支持单生产者；
- **jetty 数 = core 数 = grid 大小**：每 core 独占一个 jetty，跨 core 并行由 grid 承载；
- **无独立 Commit 接口**：DEFER 任务由同 lane 后续立即提交任务的 doorbell PI 一并带出。

数据流概览：

```
host: BatchAivTransferAsync → 组装 HixlAivOpParam(channel 表/desc 列表/jetty 数/err flag)
      → aclrtLaunchKernelWithHostArgs(schemMode=1, ENGINE_TYPE_AIV, blocks=jettyNum)
dev : __aicore__ wrapper(4 入口) → InitSocState → 探针(0xA5A5000E) → VF_CALL{32,1,1}
      → HixlAivSimtVf(小标量参数) → 探针(0xA5A5000D) → RunSimtOp → XferUrma
      → lane0: HixlAivSimtPostList(前 N-1 DEFER + 末条 commit) ×轮循环 → hixlDevDrain
```

## 2. Host 侧

### 2.1 建链：按 jetty 数循环建链（aiv_engine.cc）

`AivEngine::Connect` 先 URMA 后 UBMEM；直驱通道按 `jetty_num_` 循环创建，
首条失败整体降级 fallback，后续失败回退到已建成功的前缀：

```cpp
// src/hixl/engine/aiv_engine.cc:131
for (uint32_t i = 0U; i < jetty_num_; ++i) {
  uint64_t channel_ptr = 0UL;
  Status ret = engine_->CreateAivChannel(remote_engine, aiv_timeout, channel_ptr);
  if (ret != SUCCESS) {
    if (i == 0U) { ... return SUCCESS; }        // 首条失败：整体降级
    ... break;                                   // 后续失败：回退前缀
  }
  channel_ptrs.push_back(channel_ptr);
}
```

jetty 数来自选项 `OPTION_AIV_JETTY_NUM`（默认 1，上限 32，见 `hixl_options.cc:447-457`），
每 core 独占一个 jetty 分别写自己的 SQE / poll 自己的 CQE。

### 2.2 通道表登记（hixl_cs_client.cc）

多 jetty 通道指针登记进 device 侧 u64 表，`param.channel` 下发表地址（不再是单通道指针），
kernel 按 `blockIdx` 索引取本 core 独占的 jetty：

```cpp
// src/hixl/cs/hixl_cs_client.cc:1688-1701
// 登记 AIV 通道指针（追加语义，支持多 jetty：Connect 按 jetty 数循环建链）：
// kernel 按 blockIdx.x 索引取本 core 独占的 jetty
if (aiv_channel_table_dev_ == 0ULL) { ...首块分配 32 项表... }
aiv_channel_table_dev_ = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(table_addr));
void *table_slot = reinterpret_cast<void *>(aiv_channel_table_dev_ + idx * sizeof(uint64_t));
// 写入 channel_ptr 到 table_slot
```

### 2.3 参数组装（BatchAivTransferAsync）

```cpp
// src/hixl/cs/hixl_cs_client.cc:1051-1072
HixlAivOpParam base_param{};
// channel 表地址下发（多 jetty：kernel 按 blockIdx.x 索引取本 core 独占的 jetty；
// 单 block 场景即取表首元素，语义向后兼容）
base_param.channel = aiv_channel_table_dev_;
base_param.op_desc_list_addr = PtrToValue(handle->dev_op_desc_buf);
base_param.mem_type = aiv_args->mem_type;
base_param.compute_mode = aiv_args->compute_mode;
base_param.is_get = is_get ? 1U : 0U;
// jetty 数（= blocks = grid 大小）：SIMT URMA kernel 侧 desc 全局 stride 分发依赖该值
base_param.reserved[2] = aiv_args->blocks;
// 错误上报地址（per-slot err flag device 地址，kernel 侧非 OK 状态写入）
base_param.reserved[0] = static_cast<uint32_t>(error_addr);
base_param.reserved[1] = static_cast<uint32_t>(error_addr >> 32);
```

- `HixlAivOpParam`（[hixl_aiv_op_param.h](file:///m:/hixl0828/hixl_0327/include/hixl/aiv/hixl_aiv_op_param.h)）是 host/device 共享 ABI：
  `channel` / `op_desc_list_addr` / `list_num` / `mem_type` / `compute_mode` / `is_get` / `reserved[20]`；
  其中 `reserved[0..1]`=err flag 地址，`reserved[2]`=jetty 数。
- desc 列表为 host 侧 `HixlOneSideOpDesc`（24B）数组的 device 拷贝，device 侧按
  `HixlDevXferDesc` 重新解释，两侧字段偏移逐位一致。
- 校验约束（`ValidateAivArgs`，行 881-904）：
  - SIMT+URMA：`blocks <= kAivMaxJettyNum`(32)，且 `blocks == aiv_channel_ptrs_.size()`（精确等于实际建链数）；
  - SIMT 非 URMA（UBMEM）：`blocks == 1`；
  - RoCE：仅 SIMD 单 block。

### 2.4 Kernel launch（LaunchAivKernel）

```cpp
// src/hixl/cs/hixl_cs_client.cc:956-981
aclrtLaunchKernelCfg cfg{};
aclrtLaunchKernelAttr attrs[3]{};
// schemMode=1(batch)：AIV 标量（__aicore__）kernel 的直驱批量调度模式，
// 配 WithHostArgs 下发为规范组合（hcomm《算子下发》文档 + HCCL 950 在产 + 本仓 SIMD 均如此）
attrs[0].id = ACL_RT_LAUNCH_KERNEL_ATTR_SCHEM_MODE;
attrs[0].value.schemMode = 1U;
attrs[1].id = ACL_RT_LAUNCH_KERNEL_ATTR_TIMEOUT;
attrs[2].id = ACL_RT_LAUNCH_KERNEL_ATTR_ENGINE_TYPE;
attrs[2].value.engineType = ACL_RT_ENGINE_TYPE_AIV;
cfg.numAttrs = 3U;
cfg.attrs = attrs;

HixlAivOpParam host_param = param;
aclrtLaunchKernelWithHostArgs(funcHandle, block_dim, handle.shared_slot->stream, &cfg, &host_param,
                              sizeof(HixlAivOpParam), nullptr, 0U);
```

要点：
- 函数选择：`[compute_mode][is_get][is_batch]` 展平索引，单条（list_num==1）走
  `DevPut/DevGet`，批量走 `DevBatchPut/DevBatchGet`；
- kernel 二进制经 LAZY_LOAD 从 lib64 加载（`libhixl_aiv_simt_kernel.o`），句柄随实例缓存；
- **入口必须 `__aicore__`**：此前 `__vector__` per-thread 入口 + WithHostArgs 组合无先例，
  实测 kernel 体从不执行（[DEAD] 全零症状根因），详见 4.x 排查记录；
- 大批量按 `kMaxKernelBatchSize` 分块多次 launch（行 1073-1083）。

## 3. Kernel 入口（.asc）

### 3.1 `__aicore__` wrapper + VF_CALL

四个算子入口为 `__aicore__` 标量 wrapper（`[[bisheng::core_ratio(0,1)]]`），
wrapper 内经 `VF_CALL` 派生 32 线程 VF（对齐 simt_jetty Mixed 与 HCCL aivrma 在产
`aclshmemi_udma_fill_wqe_simt_v4_wrap` 模型）：

```cpp
// src/ops/hixl_kernel/aiv/simt/hixl_aiv_op_simt_entry.asc:147-157
extern "C" [[bisheng::core_ratio(0, 1)]] __global__ __aicore__ void HixlAivSimtDevPut(HixlAivOpParam param)
{
  // SoC 状态初始化（simt_jetty Mixed 先例：标量上下文 spawn VF 前必须 InitSocState）
  AscendC::InitSocState();
  SimtWrapperProbe(param.channel, 0xA5A5000EULL);       // tag=14 wrapper 探针
  const uint64_t errFlagAddr = static_cast<uint64_t>(param.reserved[0]) |
                               (static_cast<uint64_t>(param.reserved[1]) << 32U);
  AscendC::Simt::VF_CALL<HixlAivSimtVf>(AscendC::Simt::Dim3{HIXL_AIV_SIMT_THREADS, 1, 1},
      param.channel, param.op_desc_list_addr, errFlagAddr, param.list_num,
      param.mem_type, param.is_get, param.reserved[2]);
}
```

（Get/BatchPut/BatchGet 三个入口结构完全相同。）

### 3.2 VF 小标量签名

VF 参数为小标量集（3×u64 + 4×u32），**不以 104B `HixlAivOpParam` 结构体按值过 VF_CALL**——
所有 VF_CALL 先例（simt_jetty / 05 perftest / 本仓 perftest）均为指针+标量小参数，
大结构体按值传参无先例，疑似超出 VF 参数编组上限导致 VF 永不派生（实测症状：
wrapper 探针在而 VF 探针缺席）。VF 内栈上重建 param 供 Xfer* 复用：

```cpp
// hixl_aiv_op_simt_entry.asc:79-110
__simt_vf__ __launch_bounds__(1024) inline void HixlAivSimtVf(uint64_t channel, uint64_t descListAddr,
    uint64_t errFlagAddr, uint32_t listNum, uint32_t memType, uint32_t isGet, uint32_t jettyNum)
{
  // TODO(temp): [AIVDBG] VF 入口 magic 探针（tag=13）：VF 派生成功标志（覆盖 wrapper 的 0xA5A5000E）
  if (threadIdx.x == 0U && channel != 0ULL) {
    ... hixl::aiv::simt::HixlAivSimtStwt64(...dbgEnt->reserve + 32U, 0xA5A5000DULL);
  }
  HixlAivOpParam param{};          // 栈上重建，供 Xfer* 复用
  param.channel = channel;
  param.op_desc_list_addr = descListAddr;
  ...
  param.reserved[0] = static_cast<uint32_t>(errFlagAddr);
  param.reserved[2] = jettyNum;
  const uint32_t status = RunSimtOp(param, threadIdx.x, HIXL_AIV_SIMT_THREADS, block_idx);
  // 状态上报：lane0 将非 OK 状态写入 err flag device 地址，host 侧判非零
  if (threadIdx.x == 0U && status != HIXL_DEV_OK && errFlagAddr != 0ULL) {
    *reinterpret_cast<__gm__ volatile uint8_t *>(errFlagAddr) = static_cast<uint8_t>(status);
  }
}
```

### 3.3 协议分发

```cpp
// hixl_aiv_op_simt_entry.asc:57-71
__simt_callee__ inline uint32_t RunSimtOp(const HixlAivOpParam &param, uint32_t tid, uint32_t threads,
    uint32_t blockIdx)
{
  switch (param.mem_type) {
    case HIXL_AIV_MEM_TYPE_URMA:
      // jetty 模型：blockIdx 即本 core 独占 jetty 的索引
      return op::simt::XferUrma(param, tid, blockIdx);
    case HIXL_AIV_MEM_TYPE_UBMEM: return op::simt::XferUbmem(param, tid, threads);
    case HIXL_AIV_MEM_TYPE_ROCE:  return op::simt::XferRoce(param);
    default: return HIXL_DEV_INVAL;
  }
}
```

### 3.4 探针三态判别（[AIVDBG] 临时插桩）

| reserve+32（host dump 的 cqeSlot dw0） | 含义 |
|---|---|
| `0x00000000` | wrapper 未执行（launch/调度层问题，plog + dmesg 定位） |
| `0xA5A5000E` | wrapper 已执行、VF 未派生（VF_CALL/Dim3/参数编组/schemMode 问题） |
| `0xA5A5000D` | VF 已派生（进入 XferUrma，后续看 tag=12 快照与 CQE 轮询） |

wrapper 探针（tag=14）普通写 + `DataCacheCleanAndInvalid` 回刷；VF 探针（tag=13）stwt 写。
定位完成后整段删除。

## 4. XferUrma 编排层

单 lane 驱动 + 轮循环 desc 分片（[hixl_aiv_op_simt_urma.h](file:///m:/hixl0828/hixl_0327/src/ops/hixl_kernel/aiv/simt/hixl_aiv_op_simt_urma.h)）：

```cpp
// hixl_aiv_op_simt_urma.h:33-72
__simt_callee__ inline uint32_t XferUrma(const HixlAivOpParam &param, uint32_t tid, uint32_t blockIdx)
{
  // 单 lane 驱动：非 lane0 不触碰通道（多生产者会以覆盖邻居半写 WQE 的 PI 发布）
  if (tid != 0U) {
    return HIXL_DEV_OK;
  }
  ...
  // channel 表：param.channel 为 host 下发的表地址，blockIdx 即本 core 独占 jetty 的序号
  __gm__ const uint64_t *table = reinterpret_cast<__gm__ const uint64_t *>(param.channel);
  const HixlDevChannel ch = static_cast<HixlDevChannel>(table[blockIdx]);
  const uint32_t jettyNum = param.reserved[2];
  if (jettyNum == 0U || jettyNum > 32U || blockIdx >= jettyNum) {
    return HIXL_DEV_INVAL;
  }
  // TODO(temp): [AIVDBG] 入口活性打点（tag=12）
  hixl::aiv::simt::HixlAivSimtDbgSnapshot(hixl::aiv::simt::HixlAivSimtEnt(ch), 0U, 0U, 0U, 12U);
  ...
  const uint32_t opcode = (param.is_get != 0U) ? hixl::aiv::prim::URMA_OP_READ
                                               : hixl::aiv::prim::URMA_OP_WRITE;
  // 轮循环：每 core 每轮处理连续 32 条（全局 stride = jettyNum*32），末轮 active < 32；
  // 批内前 N-1 条 DEFER、末条立即提交（一次 doorbell 整批带出，对齐 05 perftest "Last" 策略）
  for (uint32_t base = blockIdx * 32U; base < param.list_num; base += jettyNum * 32U) {
    const uint32_t remain = param.list_num - base;
    const uint32_t active = (remain < 32U) ? remain : 32U;
    const uint32_t st = hixl::aiv::simt::HixlAivSimtPostList(ch, desc_list + base, active, opcode, 0U);
    if (st != HIXL_DEV_OK) {
      return st;
    }
  }
  // 收尾：lane0 阻塞排空本 jetty（cqTail 追平 wqeCnt）
  return hixl::aiv::simt::hixlDevDrain(ch);
}
```

要点：
- **单 lane**：lane0 独占串行发布/排空，其余 lane 直接返回（`IsDrivingLane` 约束）；
- **desc 分片轮循环**：core b 每轮认领 `[base, base+active)`，全局 stride = `jettyNum*32`；
- **"Last" 提交策略**：`HixlAivSimtPostList` 内部前 N-1 条 DEFER 落环、末条立即提交，
  一次 doorbell 整批带出；
- 须显式 `hixl::aiv::simt::` 限定——Simd/SIMT 同名接口分属 `hixl::aiv` 与 `hixl::aiv::simt`，
  非限定查找会命中 SIMD 的 `__aicore__` 版本（不可由 `__simt_callee__` 调用）。

## 5. 设备 Primitives 层（hixl_aiv_simt_urma.h）

### 5.1 游标模型

与 SIMD 的 ChannelEntity 内嵌游标不同，SIMT 游标由 host 侧 AivChannelManager 在 HBM slab
中分配独立单元（建链时写入 Sq/CqContext 指针域，本层只读消费）：

```
sqCtx.ubJfs.headAddr → __gm__ uint64_t：低 32 位 curHead（生产 BB 自由计数），
                                          高 32 位 wqeCnt（已生产 WQE 数 = 期望 CQE 数）
sqCtx.ubJfs.tailAddr → __gm__ uint32_t：已完成 BB 自由计数
cqCtx.ubJfc.tailAddr → __gm__ uint32_t：已消费 CQE 数
```

### 5.2 WQE 组装（lane 私有栈）

WQE 在 lane 私有栈上组装为 128B（16 个 u64 word，= 完整 DWQE 窗口），位域语义与 SIMD 路径一致；
关键差异：`w0[15:0]` 为 **nextHead（PI）** 而非 SIMD 的 sqeBbIdx——SIMT 无独立 st_dev doorbell，
硬件从窗口 WQE 头部取 PI，一次发布 head 之前的全部 DEFER 任务：

```cpp
// hixl_aiv_simt_urma.h:315-352（节选）
__simt_callee__ inline void HixlAivSimtAssembleWqe(const SimtWqeParams &p, uint64_t *wqe /* 16 words */)
{
  uint32_t flag = 5U | (1U << 3) | (0U << 4) | (p.cqe << 5) | (p.inlineEn << 6);
  uint32_t w0 = (p.nextHead & 0xFFFFU) | (flag << 16) | (1U << 28) | (1U << 29) | (p.owner << 31);
  uint32_t w1 = (p.opcode << 8) | ((p.inlineMsgLen & 0x3FFU) << 22);
  ...
  wqe[0] = static_cast<uint64_t>(w0) | (static_cast<uint64_t>(w1) << 32);
  wqe[2] = p.rmtEidL;
  wqe[3] = p.rmtEidH;
  wqe[5] = ... rmtAddr ...;
  // sgeNum==2（立即提交）：SGE[0]+SGE[1] 落 wqe[6..9]；sgeNum==0（inline）：载荷复用 SGE 区，
  // 立即提交再以 NOP WQE 填 wqe[8]（凑满 128B 窗口后 doorbell 才可发布）
}
```

- owner 位 = 相位取反（首圈写 1，对齐 hcomm V310）；
- 未用 word 不清零（对齐 hcomm：NIC 只读 SQE 头描述到的字段，stale 字节不消费）。

### 5.3 发布核心 PostWqe

```cpp
// hixl_aiv_simt_urma.h:518-589（节选）
__simt_callee__ inline uint32_t HixlAivSimtPostWqe(HixlDevChannel ch, uint32_t opcode, uint64_t rmt,
    uint64_t localVa, uint32_t len, bool defer, ...)
{
  ...
  // token 查表（远端 MR 覆盖性查找）→ 余量检查 → 栈上组装 → 落环 →（立即提交）窗口发布 → 游标推进
  const bool commit = !defer;
  const uint32_t bbCnt = commit ? HIXL_AIV_DWQE_BB_CNT : 1U;   // 立即 2 BB / DEFER 1 BB
  // DEFER 须额外预留发布它的 2-BB DWQE 空间（对齐 hcomm ReservePost 的 extraFreeBbCnt）
  const uint32_t requiredFreeBbCnt = bbCnt + (commit ? 0U : HIXL_AIV_DWQE_BB_CNT);
  st = HixlAivSimtEnsureSqSpace(ent, requiredFreeBbCnt);
  ...
  p.nextHead = curHead + bbCnt;   // w0[15:0] = PI
  p.owner = (HixlAivSimtOwnerBit(curHead, jfs->sqDepth) == 0U) ? 1U : 0U;
  p.sgeNum = (inlineEn == 1U) ? 0U : (commit ? 2U : 1U);
  if (p.sgeNum == 2U) {
    // 立即提交：载荷拆两段填满 128B 窗口（"An immediate WQE must fill the DWQE window"）
    const uint32_t firstLen = len / 2U;
    p.sgeLen = firstLen;  p.sgeVa = localVa;
    p.sgeLen2 = len - firstLen;  p.sgeVa2 = localVa + firstLen;
  }
  uint64_t stage[HIXL_AIV_DWQE_SIZE / sizeof(uint64_t)];  // 16 word = 128B
  HixlAivSimtAssembleWqe(p, stage);
  // WQE 总是先落 SQ 环（NIC 始终从环读；窗口仅为 doorbell 触发）
  HixlAivSimtCopyStageToSq(jfs->sqVa, jfs->sqDepth, curHead, bbCnt, stage);
  if (commit) {
    HixlAivSimtRingDoorbell(jfs->dbVa, stage);   // PI=nextHead 覆盖之前全部 DEFER 任务
  }
  HixlAivSimtStoreSqCursor(jfs->headAddr, curHead + bbCnt, wqeCnt + 1U);
  return HIXL_DEV_OK;
}
```

### 5.4 DWQE 窗口 doorbell（128-bit write-through）

窗口 = `dbVa - 0x80` 处完整 128B staged WQE（两个 BB），无独立 PI 载荷——PI 由 WQE 头
`w0[15:0]=nextHead` 承载。**窗口与 SQ 环均须 128-bit write-through store（asc_stwt）写，
普通 64-bit 写会被 NIC 观察到丢字**：

```cpp
// hixl_aiv_simt_urma.h:393-403
__simt_callee__ inline void HixlAivSimtRingDoorbell(uint64_t dbVa, const uint64_t *stage)
{
  const uint64_t windowVa = dbVa - HIXL_AIV_DWQE_DB_OFFSET;
  HixlAivSimtThreadFence();  // 先 fence：SQ 环写序先于窗口写被硬件观察
  constexpr uint32_t kTotalWords = HIXL_AIV_DWQE_SIZE / sizeof(uint64_t);  // 16
  for (uint32_t i = 0U; i < kTotalWords; i += 2U) {
    HixlAivSimtStwt128(windowVa + i * sizeof(uint64_t), stage[i], stage[i + 1U]);
  }
  HixlAivSimtDcciLine(windowVa);                        // 失效两个 cache line
  HixlAivSimtDcciLine(windowVa + HIXL_AIV_WQEBB_SIZE);
}
```

落环同样走 stwt（`HixlAivSimtCopyStageToSq`），2-BB WQE 落在环末槽时拆段回绕到环基址。

### 5.5 CQE 消费

判据与 hcomm SIMT PollCq 三方对齐：**owner ≠ phase** 判有效（首圈硬件写 owner=1）、
threadfence + dcci 失效 CQE 行后重读（UDMA 异步写 CQE 不通知 core 缓存，不失效则首次读入的
空槽旧值被永久命中）、SQ tail 推进用环距离公式（天然跳过 NOP 段）、24bit 普通写 CQ doorbell：

```cpp
// hixl_aiv_simt_urma.h:412-476（节选）
uint32_t phase = HixlAivSimtOwnerBit(cqTail, cqDepth);
uint32_t dw0 = *dw0Ptr;
while (((dw0 >> 2U) & 1U) == phase) {   // owner == phase ⇒ 硬件尚未写
  HixlAivSimtThreadFence();
  HixlAivSimtDcciLine(reinterpret_cast<uint64_t>(dw0Ptr));
  dw0 = *dw0Ptr;                        // 超限返回 HIXL_DEV_TIMEOUT
}
uint32_t status = (dw0 >> 24) & 0xFFU;
...
// SQ tail 推进：entryIdx 为完成的 BB 自由计数，环距离 +1（计入完成 BB 本身）
const uint32_t advance = ((completedSlot + jfs->sqDepth - sqTailSlot) & sqMask) + 1U;
HixlAivSimtStore32(jfs->tailAddr, sqDone + advance);
HixlAivSimtStore32(jfc->tailAddr, cqTail + 1U);
HixlAivSimtStore32(jfc->dbVa, (cqTail + 1U) & 0xFFFFFFU);   // CQ doorbell（24bit 掩码）
```

错误 CQE 也要回收游标 + doorbell，防止 CQ 卡死。

### 5.6 批量发布与收尾

```cpp
// hixl_aiv_simt_urma.h:654-686（节选）
// 两遍处理保证批量原子性：第一遍全量校验（reserved/len/token 覆盖），任一失败整批拒绝；
// 第二遍前 cnt-1 条 DEFER 落环，最后一条立即提交整批带出
for (uint32_t i = 0; i < cnt; ++i) {
  bool defer = (i + 1U < cnt) || ((flags & HIXL_DEV_FLAG_DEFER) != 0U);
  st = prim::HixlAivSimtPostWqe(ch, opcode, descList[i].remote, descList[i].local,
                                descList[i].len, defer, 0U, 0U, 0ULL);
  ...
}
```

```cpp
// hixl_aiv_simt_urma.h:776-800
__simt_callee__ inline uint32_t hixlDevDrain(HixlDevChannel ch)
{
  // 阻塞排空：循环消费 CQE 直至全部已提交任务完成（cqTail 追平 wqeCnt）
  for (;;) {
    uint32_t st = prim::HixlAivSimtConsumeOneCqe(ent);
    if (st > 1U) { return st; }   // REMOTE_FAULT / FATAL / TIMEOUT
    ...
    if (cqTail >= wqeCnt) { return HIXL_DEV_OK; }
    if (++spin > HIXL_AIV_MAX_RETRY_TIMES) { return HIXL_DEV_TIMEOUT; }
  }
}
```

### 5.7 接口面与预留

公开 Device API（[hixl_dev_simt.h](file:///m:/hixl0828/hixl_0327/include/hixl/aiv/hixl_dev_simt.h)）第一版完整实现：
`hixlDevPut/Get`、`hixlDevPutList/GetList`、`hixlDevDrain`、`hixlDevQueryOutstanding/ChannelInfo/Error`、
`hixlDevGetPtr`；
签名冻结预留（恒 `NOT_SUPPORT`，随二期启用）：规则稀疏 copy_param 重载、`Gather/Scatter`、
`PutImm`、`SignalPut/SignalWait`、`Quiet`、UBMEM 直访族、`AtomicAdd`。

SIMT 特有约束（文件头契约）：
1. 每个接口由单 lane 调用，句柄为 lane 私有状态，不得跨 lane 共享；
2. 同一通道不得携带来自多个 lane 的 DEFER 任务（PI 无法区分各 lane 的基本块）；
3. 同一通道不得被 SIMD 与 SIMT 双路径混驱（游标存放位置不同）；
4. SQ 余量不足时接口内部轮询 CQE 释放空间并重试，超限返回 BUSY 且不改 SQ head。

## 6. 调试观测设施（TODO(temp)，定位后删除）

| 设施 | 位置 | 用途 |
|---|---|---|
| wrapper 探针 tag=14（0xA5A5000E） | entry.asc | wrapper 执行标志 |
| VF 探针 tag=13（0xA5A5000D） | entry.asc VF 入口 | VF 派生成功标志 |
| 入口活性 tag=12 | XferUrma 入口 | 区分"未进 XferUrma"与"卡在后续" |
| CQE 等待 tag 阶梯 0/1/2/3 | ConsumeOneCqe | 等待前/自旋中/超时/命中 |
| `HixlAivSimtDbgSnapshot` | primitives | 112B 状态快照（CQE 槽、游标、SQ/窗口 word）经 stwt 落 reserve，host `aclrtMemcpy` 可见 |

快照须先集齐栈镜像再统一 stwt 落 reserve——普通 GM store 驻留写回 cache，
host 侧 SDMA memcpy 不可见（dcci 若为 invalidate-only 会直接丢脏行，host 读到全零即 [DEAD] 假象）。

## 7. 关键经验（[DEAD] 排查结论，2026-10-01）

1. **入口限定符与 launch API 必须配对**：`__global__ __vector__`（per-thread）只配 `<<<>>>` 启动；
   `aclrtLaunchKernelWithHostArgs + schemMode=1` 必须配 `__aicore__` 入口（本仓 SIMD、
   hcomm《算子下发》、HCCL 950 在产三处先例交叉验证）；
2. **VF 参数必须是标量小参数集**，大结构体按值过 VF_CALL 无先例；
3. **标量上下文 spawn VF 前必须 `AscendC::InitSocState()`**（simt_jetty Mixed 唯一先例）；
4. ccec 需补 `-D__CCE_AICORE__=310 -D__DAV_C310__`（VF_CALL 宏体被 `SPLIT_CORE_VEC` 包裹）；
   判别技巧：`strings` 部署 .o 查 `_ZN12_GLOBAL__N_113HixlAivSimtVfEmmmjjjj` 符号——
   在 = 宏门开（问题在运行时 spawn 层），缺 = 空展开；
5. kernel 是 LAZY_LOAD 从 lib64 加载：host 改 ABI 后 kernel .o 未同步部署会以
   TIMEOUT/FAILED 等"看似代码回归"症状出现，排查第一步比对设备侧与 build_out 的 md5/时间戳。
