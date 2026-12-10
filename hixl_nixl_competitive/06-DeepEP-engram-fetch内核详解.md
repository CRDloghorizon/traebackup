# DeepEP engram_fetch 内核详解

> 对象：`deep_ep/include/deep_ep/impls/engram_fetch.cuh`，engram（远程 KV 记忆）读取的数据面主角。
> 位置：`m:\commlib\DeepEP\deep_ep\include\deep_ep\impls\engram_fetch.cuh`
> 配套：`engram_fetch_wait.cuh`（延迟等待）、`csrc/kernels/elastic/engram.hpp`（JIT 启动）、`common/handle.cuh`（Gin 封装）、`common/compiled.cuh`（水位常量）。

---

## 1. 一句话定位

**这个 kernel = "每 QP 一个 CTA，CTA 内每个 warp 串行拉取一段互不重叠的 entry；用共享计数器做 WQE 攒批、768 水位触发隐含 doorbell，最后 per-peer flush 一次并记下最后一个句柄；FP8 的 SF 本地收集不走网"。** 同步（wait、句柄覆盖、流序）全在下一层 wait kernel 与 buffer 的 hook 编排里。

## 2. 模板参数（编译期常量，全部来自 Python 侧配置）

| 模板参数 | 含义 | 与上层的对应 |
|---|---|---|
| `kNumQPs` | QP 数量（每 QP 一个 CTA） | Python `num_qps`（0=全部分配） |
| `kNumEntriesPerRank` | 每 rank 能存的条目数 | `num_cpu_bytes / hidden_bytes` |
| `kNumHiddenBytes` | 一条 entry 的字节数 | `hidden × itemsize`（bf16=2） |
| `kNumSFPacks` | 一条 entry 的 FP8 缩放因子包数（4B/包）；0 表示非 FP8 | `sf` 的 pack 数 |
| `kNumEntriesPerToken` | 每 token 拼几条 entry | `indices` 的第二维 |
| `kNumRDMAPeers` | RDMA 直连 peer 数 | `num_rdma_ranks`（非 hybrid）或 `num_scaleout_ranks`（hybrid） |
| `kNumRanksPerRDMAPeer` | 每个 RDMA peer 背后几个 rank | `num_scaleup_ranks` |
| `kIntraRankStorageStride` | CPU 段里每个 rank 槽的字节步长 | `num_cpu_bytes` 对齐后 |
| `kNumThreads` | 线程数 | 1024 = 32 warp |
| `team_t` | 通信 team | `ncclTeamTagRail`(hybrid) / `ncclTeamTagWorld`(非 hybrid) |

**核心一手货**：`kNumRDMAPeers × kNumRanksPerRDMAPeer = 全部 rank 数`。RDMA 平面上的一个 *peer* 在 hybrid 模式下等于"对端节点"，每个 peer 内部容纳 `kNumRanksPerRDMAPeer` 个物理 rank（节内 rank 共享一个 RDMA peer）。

## 3. 运行时参数

```cpp
engram_fetch_impl(nccl_dev_comm, nccl_window,   // NCCL 设备通信 + 对称窗口
                  storage,                     // 本端 window 的 CPU 段基址，远端数据从它的偏移读
                  fetched,                     // 本端 GPU 输出 tensor（HBM）
                  indices,                     // [num_tokens, kNumEntriesPerToken] int32
                  last_gin_requests,           // 每个 (QP, peer) 一个 16B flush 句柄
                  sf_table, fetched_sf,        // FP8 缩放因子 源/目标（非 FP8 时舍弃）
                  sf_token_stride, sf_hidden_stride, num_tokens)
```

- `storage` 用**对称 window 的内存指针**——对远端 peer 的 NIC 而言，同一偏移就是它 CPU 段里的对应数据。这就是"一个指针到处读"的原理。
- `fetched` 是普通 GPU tensor，直接当 RDMA GET 目的地址（GPUDirect，NIC 直写 HBM）。

## 4. 代码行为分阶段

### Phase 0 —— 每个 CTA 绑定一个 QP（L29-41）

```cpp
qp_idx = blockIdx.x;                                        // block → QP 一一对应
gin = NCCLGin(comm, window, qp_idx, NCCL_GIN_RESOURCE_SHARING_CTA);  // CTA 独占该 QP
```

- **每 CTA = 1 QP**，`blockIdx.x` 直接用做 QP 下标，天然按块划分出口。
- `num_requests_per_peer[kNumRDMAPeers]` 是 **CTA 共享计数器**（`__shared__`），先清零（`thread_idx < kNumRDMAPeers` 的线程）再 `__syncthreads()` 让可见。

### Phase 1 —— warp 级发 GET（L44-90）

核心是 `elect_one_sync()` 让**每个 warp 只推一个线程出来干活**：

```cpp
if (ptx::elect_one_sync()) {
  #pragma unroll 4
  for (int i = global_warp_idx; i < num_tokens*kNumEntriesPerToken; i += kNumQPs*kNumWarps) {
     ...
     gin.get<team_t, ncclCoopThread, ncclGin_SegmentMixed>(...);
  }
}
```

**work 划分**：总任务 `num_tokens × kNumEntriesPerToken` 条 GET，按 `kNumQPs×kNumWarps` 步进**轮转分给所有 warp**。`global_warp_idx = qp_idx*kNumWarps + warp_idx`，每个 warp 负责一条对角上的任务序列，互不重叠。

**每个条目的四步**：
1. **读路由信息**：`__ldg(indices+i)` 取远程条目全局 id（不经缓存直读 HBM）。
2. **译码 owner**：`owner_rank = global_idx / kNumEntriesPerRank`，`local_entry = global_idx % kNumEntriesPerRank`——一条 entry 在哪个 rank 的第几个槽。
3. **路由到 RDMA 平面**：`peer_idx = owner_rank / kNumRanksPerRDMAPeer`（远端节点号）、`intra_peer_rank_idx = owner_rank % kNumRanksPerRDMAPeer`（节点内 rank 号）。
4. **算字节偏移**：`src = intra_peer_rank_idx*kIntraRankStorageStride + local_entry*kNumHiddenBytes`——CPU 段内的相对偏移，喂给 `gin.get`。

然后发 GET，核心点在与计数器：

```cpp
const auto request_idx = atomicAdd_block(num_requests_per_peer + peer_idx, 1);
issue_rdma_get(i, peer_idx, src_byte_offset,
   (request_idx % kGinQPFlushDepth == kGinQPFlushDepth-1) ?
       0 : ncclGinOptFlagsAggregateRequests);
```

- `atomicAdd_block` 对该 peer 的计数 +1，**用返回值作 request_idx**（每 warp 全局唯一序号）。
- 每 `kGinQPFlushDepth`(768) 条**丢弃聚合 flag（发裸 GET）**顺带触发隐含 doorbell；其余 767 条带 `AGGREGATE` 标记**只入队不响铃**（攒批省 MMIO）。
- `ncclGin_SegmentMixed` 告诉台端"这个 GET 的源可能在 host 段"，走对应 MR。

**SF 收集（仅 FP8，L78-88）**：同一 loop 内，从 `sf_table[global_idx]` 逐 pack `__ldg` 到 `fetched_sf`，按 `sf_token_stride`/`sf_hidden_stride` 布局（支持 TMA 对齐 col-major）。**SF 不走网络**。

### Phase 2 —— 发布剩余（L91-105）

```cpp
__syncthreads();                       // 正确性关键
// 只对发过流量的 peer 做 flush_async
if (ptx::elect_one_sync()) {
  for (int i = warp_idx; i < kNumRDMAPeers; i += kNumWarps) {
     if (num_requests_per_peer[i] > 0)
        gin.flush_async<team_t, ncclCoopThread>(i, &last_gin_requests[...]);
     else
        *last_gin_requests[...] = int4(0,0,0,0);   // 哨兵
  }
}
```

- **`__syncthreads()` 是正确性关键**：确保所有 warp 的 GET 已入队，然后才 flush，否则会把未发的 WQE 漏掉，fetch 数据缺失。
- **每 peer 只 flush 一次**：`flush_async(peer)` 语义是"提交这个 QP→该 peer 的所有聚合 GET"，中间 768 触发隐含 flush 无需单独 wait，**只记最后一个句柄**，wait kernel 等它即覆盖全部。零流量 peer 写 `int4(0,0,0,0)` 哨兵，wait 阶段跳过，避免对无效句柄 wait。

## 5. 为什么是"整个 CTA 一个 warp 干活"？

`elect_one_sync` 一次只出一个线程，**每个 warp 串行执行整个循环**。刻意为之：
- 每条 entry 数据量大、流量细（一条可能仅 256B），没必要把单个 entry 拆分到多线程/多 warp——反而延道、加剧 budget。
- 单线程 `gin.get` + `#pragma unroll 4` 流水化，让**每次 GET 的 WQE 写入（不是数据搬运）**重叠起来。

### 5.1 `elect.sync` 底层语义：选举 + warp 屏障二合一

`elect_one_sync` 的实现在 `common/ptx.cuh`，核心是一条 PTX 指令 `elect.sync`：

```cpp
__forceinline__ __device__ int elect_one_sync() {
#ifndef DISABLE_SM90_FEATURES
    int pred = 0;
    asm volatile(
        "{\n"
        ".reg .b32 %%rx;\n"
        ".reg .pred %%px;\n"
        "      elect.sync %%rx|%%px, %1;\n"      // 选举一条 lane
        "@%%px mov.s32 %0, 1;\n"
        "}\n"
        : "+r"(pred) : "r"(0xffffffff));
    return pred;
#endif
}
```

`elect.sync` 把两件事合二为一：
1. **选举**：参与调用的所有线程里，只有一条 lane（通常是 lane 0）被选中，后续接续执行 `if` 里的循环。
2. **同步**：其余线程**停在指令处等待**，直到 warp 里所有线程都到达，随后一起放行。

#### warp 的执行模型

```
warp 32 线程到达 elect.sync
   │
   ├─ lane 0 被选出 → 执行 if 里的循环（逐个发 gin.get + SF 收集）
   │
   └─ 其余 31 线程 → 在 elect.sync 原地等待（不执行循环体）
        │
        └─ lane 0 循环结束 → elect.sync 放行 → 32 线程汇合继续
```

**其余 31 个线程不是空转忙等**，而是**被 `elect.sync` 指令硬件阻塞**（让出状态：不占执行单元、不产生内存访问），就在下一次任务交接点等着被唤醒。当选线程执行期间整条 warp 逻辑不会错位——这正是"cooperative"语义的来源。

#### 与 `__syncthreads()` 的层级区分

- `elect.sync` 是 **warp 内**同步（`__syncwarp` 级别），保证 32 lane 在同一处集合。
- `__syncthreads()` 才是 **跨 warp / CTA 级**屏障。

#### 为何单线程发 GET 反而"低成本"

即便只有 lane 0 在发 `gin.get`，`ncclCoopThread` 这类协作原语通常仍要求**整个 warp 参与**才能推进——`elect.sync` 恰好让整个 warp 保持在同一处集合，逻辑上闭环。数据脸小（一条 entry 可能仅 256B），让单线程逐个调度打进 WQE 攒批，比让 32 线程抢批更省、更不易碰撞共享计数器 `num_requests_per_peer`。

## 6. 与 launch_runtime 的配合

`engram_fetch.cuh` 只是**一个 `__global__` 模板**。真正的 `launch` 在 `engram.hpp`：把上面所有模板参数实例化、`grid = num_qps` 启动，并**返回 wait kernel 的 hook**（封装 `engram_fetch_wait_impl`）。

## 7. 三个基础概念

### 7.1 CTA 是什么

**CTA = Cooperative Thread Array，协作线程数组**，CUDA 官方术语，即 thread block（线程块）：
- `NCCL_GIN_RESOURCE_SHARING_CTA` = "这个 Gin QP 由一个 CTA 独占使用"；`blockIdx.x` 即 CTA 编号，每 CTA 绑一 QP。
- 一个 CTA 内共享 `__shared__` 内存、能一起 `__syncthreads()`、共用同一 blockDim/gridDim——engram 正是靠这些让一个 block 的 32 warp 共用一个 QP 和一套计数器。

### 7.2 `__ldg` 是什么

**LDG = Load from Global memory，只读路径的全局内存加载**（`__ldg(指针)`）：
- 读的是全局内存（HBM/显存），不是寄存器也不是共享内存。
- 走 **read-only data cache**，为"多线程常读同一块只读数据"优化，命中率高、带宽好。
- engram 里 `indices`（哪些 token 要哪几条记忆）是只读路由表，用它最合适；SF 表读取（L87）也用了 `__ldg`。

### 7.3 SF 收集是什么、为什么不走网络

**SF = Scaling Factor，缩放因子**。 FP8 存低精度数，要表达真实 float 值需每个数配一个缩放因子（`实际值 ≈ fp8整数 × scale`）。DeepEP 按条目给一组 SF，一个 entry 对应 `kNumSFPacks` 个 pack（每 pack 4 字节）。

**"SF 收集"** = fetch 时把每个 token 请求的若干条记忆对应的 SF 包，**从 SF 表里挑出、按输出布局写进 `fetched_sf`**：

```cpp
if constexpr (kNumSFPacks > 0) {
    src = sf_table + global_idx * kNumSFPacks;          // 读该 entry 的 SF 包
    dst = fetched_sf + token_idx*sf_token_stride + entry_idx*kNumSFPacks*sf_hidden_stride;
    for (p = 0; p < kNumSFPacks; ++p)
        dst[p * sf_hidden_stride] = __ldg(src + p);     // 逐 pack 搬运到目标布局
}
```

它和 RDMA GET 并行发生但在同一 loop 里：数据本身走网络（`gin.get`），SF 则在 GPU 上本地拼装。

**SF 不走网络的原因**——SF 表是**全局复制（replicated）**的，不是分布的：
- 在 `engram_write` 那一步，每个 rank 都拿到**完整的、全部条目的 SF 表**（一次全局 all-gather），所以 `sf_table` 每个 rank 本地都有全量副本，想要哪条 entry 的 SF，**直接本机 `__ldg` 即可**，无需去远端拉。
- 两个理由不把 SF 也分散走 RDMA：
  1. **显存 vs 带宽划算比**：SF 很小（每 pack 4B，是元数据）。若也分散，每次 fetch 要额外发一条 RDMA GET，把**细粒度传输次数翻倍**——engram 已受"大量细粒度 RDMA"之苦（768 水位线即为此），SF 走网会加剧队列压力、增加延迟。
  2. **SF 表很小**：`num_total_entries × num_sf_packs × 4B`，远小于记忆数据。全量复制到每 rank 的显存代价微乎其微，却能**省掉一半 RDMA 通信与同步**。这是"用一点本地显存换取大量网络延迟"的典型 trade-off。

## 8. 数据源可以是 GPU 也可以 CPU 吗？区别何在

**可以。** `gin.get` 的吉点不是"这是不是内存"，而是**"这段内存在 NCCL window 里属于哪一段"**。NCCL symmetric window 是 `[workspace | GPU 段(HBM) | CPU 段(sysmem/pinned)]` 拼成的一段连续 VA，注册时每段分别归属不同 MR。`segment_t` 告诉 NIC **这次 GET 的源落在哪一段、用哪块 MR**。

```cpp
// handle.cuh L127-143
template <typename team_t, typename coop_t = ncclCoopThread, typename segment_t = ncclGin_SegmentDevice>
void get(void* src_ptr, void* dst_ptr, ...) {
    gin.get(TEAM_WORLD_RAIL(), src_rank_idx,
        nccl_window, reinterpret_cast<int64_t>(src_ptr) - lsa_base_ptr,   // window 相对偏移
        nccl_window, reinterpret_cast<int64_t>(dst_ptr) - lsa_base_ptr,
        num_bytes, coop_t(), ncclGin_None(),
        ncclGinOptFlagsDefault | extra_options, segment_t());
}
```

### 三种 segment 取值

| segment_t 取值 | 含义 | 谁用 |
|---|---|---|
| `ncclGin_SegmentDevice`（`get()` 默认） | 源在 **GPU 段（HBM）** | dispatch/combine 普通张量传输 |
| `ncclGin_SegmentSysmem` | 源在 **host 段（pinned sysmem）** | 显式断言源只在 CPU 段时 |
| `ncclGin_SegmentMixed` | **源可能在 device 段也可能在 sysmem 段，NIC 自动判定** | **engram_fetch** |

### 为什么 engram 用 Mixed 而非 Sysmem

engram 的 `storage` 在 buffer.hpp 里映射时，offset=0 保持 GPU 段可写存储，真正丢数据的 CPU 段落在 `gpu_bytes + ...` 之后，每条 entry 的 `src_byte_offset` 都落在这个混合区间。用 Mixed 最省事——**不需要在 kernel 里区分每条到底在 HBM 还是 host**，NIC 端到端按偏移自动走对 MR。代价是 Mixed 可能在 NIC 侧多一次段归属判断（极短），换来上层不用操心内存类别。

### GPU 段 vs CPU 段做数据源的本质区别

| 维度 | 源在 GPU 段（SegmentDevice） | 源在 CPU 段（SegmentSysmem/Mixed） |
|---|---|---|
| MR 类型 | GPUDirect RDMA MR，NIC 与 HBM 裸 DMA | pinned sysmem MR，NIC 与 host RAM DMA（配 fabric handle/dmabuf 也可直接访） |
| 远端 NIC 读取路径 | 远端 HBM → PCIe → 远端 NIC → fabric → 本端 NIC | 远端 host RAM → PCIe → 远端 NIC → fabric → 本端 NIC |
| 中间有无 host CPU 参与 | 无（GPUDirect） | 数据路径无 CPU 参与，但物理在 RAM，受主机内存带宽/容量约束 |
| 典型用途 | dispatch/combine 的 token、专家权重 | engram 的 KV 记忆（卸载到 host，省 GPU 显存） |
| 带宽上限 | HBM 带宽（高） | 主机 PCIe/内存带宽（通常低于 HBM） |

**一句话**：数据源 GPU 或 CPU 都合法，差别只在"注册在哪一段 MR"以及"NIC 从 HBM 还是 host RAM 去 DMA"。engram 刻意放 CPU 段（Mixed），是用**主机的海量 RAM 换取 GPU 显存**——记忆量远大于专家权重，放 HBM 太贵；dispatch/combine 的 token 量小、要求低时延高带宽，放 GPU 段（Device）走 GPUDirect。

## 9. 相关链接

- 配套 wait kernel：`engram_fetch_wait.cuh`（等最后一个句柄，覆盖该 QP→peer 全部 get）
- Gin 封装：`common/handle.cuh`（get/flush_async/wait，segment 默认 Device）
- 常量：`common/compiled.cuh`（kGinQPFlushDepth=768、kGinQPDepth=1024）
- 更宏观的 engram 数据流与同步分析见文档 `04-DeepEP-engram实现分析.md`