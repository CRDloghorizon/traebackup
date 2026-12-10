# DeepEP Elastic Buffer 的 Engram（远程 KV 存储）实现分析

> 分析对象：`m:\commlib\DeepEP`（DeepEP V2，NCCL Gin 后端）。
> 背景：DeepEP 的 elastic buffer 支持 engram 负载的读取与卸载，是 GPU 侧单边远程内存读取（remote fetch）的参考实现。本文件夹聚焦 hixl/nixl 竞争力对比，DeepEP 作为第三方标杆架构收录于此（nixl 的 `examples/device/ep` 即对标 DeepEP）。

---

## 1. 问题定义与总体架构

engram 的本质：**每个 rank 把本地记忆条目（entries，如 KV-cache）卸载进 NCCL symmetric window 的 CPU 段（host RAM），供其他 rank 通过 GPU 发起的 RDMA 远端拉取**。

- 卸载 = `engram_write`：GPU tensor → 本地 CPU 段
- 读取 = `engram_fetch`：按 `indices [num_tokens, num_entries_per_token]` 从任意 rank 的 CPU 段拉回 GPU，每个 token 的多个 entry 沿 hidden 维拼接

### 1.1 分层结构

| 层 | 文件 | 职责 |
|---|---|---|
| Python 封装 | `deep_ep/buffers/elastic.py` | `engram_write`/`engram_fetch` 对外 API + 容量估算 |
| C++ Buffer | `csrc/elastic/buffer.hpp` | 对称内存布局管理、写/读编排、QP 分配、异步 hook |
| JIT 启动 | `csrc/kernels/elastic/engram.hpp` | 按参数模板化生成并编译 fetch/wait kernel |
| GPU Kernel | `deep_ep/include/deep_ep/impls/engram_fetch.cuh` / `engram_fetch_wait.cuh` | RDMA `gin.get` 远端读取 / 延迟等待 |
| RDMA 封装 | `deep_ep/include/deep_ep/common/handle.cuh` | `NCCLGin`：get/put/flush_async/wait 的 team 化封装 |
| 内存分配 | `csrc/kernels/backend/symmetric.hpp` | GPU+CPU 混合对称内存（CUDA VMM）建立与跨进程共享 |
| NCCL 接入 | `csrc/kernels/backend/nccl.cu` | window 注册、dev comm/QP 创建、LSA 指针获取 |

### 1.2 内存布局

```
每个 rank 的 symmetric window（一次 ncclCommWindowRegister，VA 连续）：
[Workspace][GPU buffer …][CPU 段: seg(scaleup#0) | seg#1 | … | seg#N]
```

- GPU 段：workspace + fetch 接收区（`fetched` tensor 直接 from_blob 在 buffer 上）
- CPU 段：hybrid 模式下每个 scaleup rank 各占一段（`scaleup_rank_idx * num_cpu_bytes`），每 rank `engram_write` 写自己那段；节点内所有 rank 通过 FD 导入共享同一物理内存
- 容量估算 `get_engram_storage_size_hint`：每 entry 按 `hidden * itemsize` 对齐 32B（LDG.256），整体对齐 2MB

## 2. 卸载：`engram_write`（csrc/elastic/buffer.hpp）

1. 前置 GPU barrier（确保之前 fetch 已结束）
2. 记录 `num_entries`/`hidden`，FP8 时保存全局复制的 scaling factor 表
3. `cudaMemcpyAsync` DtoD 把 storage 拷到 `buffer + gpu_bytes + scaleup_rank_idx * cpu_bytes`（目标物理上是 NUMA 钉死的 host 内存）
4. 后置 barrier，保证全 rank 可见

FP8 的 SF 不走网络：`engram_write` 前由上层 `all_gather_into_tensor` 把 SF 全量复制到每个 rank，fetch 时本地 `__ldg` 读取。

## 3. 读取：`engram_fetch` 三段式

### 3.1 issue kernel（engram_fetch_impl）

- `blockIdx.x` = QP 索引（`NCCL_GIN_RESOURCE_SHARING_CTA`，每 block 独占一个 QP），1024 线程 = 32 warp
- warp 级 strided 循环遍历 `token × entry`（`elect_one_sync` 后每 warp 单线程执行）：
  - `global_idx → owner_rank = idx / entries_per_rank`，`local_entry = idx % entries_per_rank`
  - hybrid：`peer_idx = owner / num_scaleup_ranks`（RDMA 对端节点），`intra_peer_rank_idx = owner % num_scaleup_ranks`（节点内 slot）
  - 源偏移 = `gpu_bytes + intra_peer_rank_idx * cpu_bytes + local_entry * hidden_bytes`（window 相对偏移，全 rank 对称）
  - 目的偏移 = `fetched + i * hidden_bytes`（flattened index 唯一决定，天然无写冲突）
- `gin.get<team_t, ncclCoopThread, ncclGin_SegmentMixed>` 发 RDMA READ；`SegmentMixed` 提示源可能在 host 段
- 每 768 条强制裸 post 一次（隐式 flush，见 §5/§7）
- FP8：同循环内从本地 `sf_table[global_idx]` 读 SF，按 row-major 或 TMA 对齐 col-major 布局写 `fetched_sf`
- 收尾：对每个有流量的 peer `gin.flush_async`，16B `ncclGinRequest_t` 句柄存入 `last_gin_requests[qp * num_peers + peer]`；无流量 peer 写全零 `int4` 哨兵

### 3.2 延迟 wait kernel（engram_fetch_wait_impl）

`engram_fetch` 返回 hook（lambda）；hook 被调用时才在**当前计算流**上启动 wait kernel（grid = num_qps，每 block 1024 线程）：线程按 peer 分摊，`__ldg` 读 16B 句柄，全零跳过，否则 `gin.wait(req)`。**等待最后一个 flush 的句柄即覆盖该 (QP, peer) 之前全部 get**。

### 3.3 输出

hook 返回 `(fetched, fetched_sf)`：`fetched [num_tokens, hidden * entries_per_token]` 直接是 buffer 起始处的 GPU tensor 视图。

## 4. CPU 段如何注册到 NIC 的 MR

DeepEP 自己不做 `ibv_reg_mr`，只负责把内存准备成"可注册"形态，交给 NCCL window 机制。三步：

### 4.1 分配：CUDA VMM 而非 cudaMallocHost（symmetric.hpp）

```cpp
prop.type = CU_MEM_ALLOCATION_TYPE_PINNED;              // 物理钉死
prop.location.type = CU_MEM_LOCATION_TYPE_HOST_NUMA;    // GPU 所属 NUMA 节点
prop.requestedHandleTypes = POSIX_FD | FABRIC;          // FABRIC 优先，POSIX FD 兜底
```

- `PINNED + HOST_NUMA`：RDMA 要求物理页常驻；`CU_DEVICE_ATTRIBUTE_HOST_NUMA_ID` 保证 CPU 段与 GPU/NIC 同 socket，PCIe DMA 路径最短
- `FABRIC handle`：VMM 内存注册给 rdma-core 的现代通道（dmabuf 风格）；`cumem_create_with_fallback` 注释明确 "mirrors ncclMemAlloc logic"
- GPU 段额外 `gpuDirectRDMACapable = 1` 并校验 `GPU_DIRECT_RDMA_WITH_CUDA_VMM_SUPPORTED`

### 4.2 拼连续 VA + 跨进程共享

- `cuMemAddressReserve` + `cuMemMap`：把 GPU/CPU 物理分配拼成一段连续 VA `[GPU | CPU]`（window 注册只接受一个 `(ptr, size)`）
- hybrid：全节点 rank 经 `dist.all_gather_object` 交换 `(pid, fd)`，`pidfd_open`/`pidfd_getfd` 借入邻居 FD，`cuMemImportFromShareableHandle` 把全节点 CPU 段按 rank 顺序映射进自己 VA 尾部 → **同一物理内存在节点内所有 rank 的 window 中位于相同偏移**

### 4.3 注册：ncclCommWindowRegister（nccl.cu）

```cpp
ncclCommWindowRegister(comm, ptr, num_bytes, &window, NCCL_WIN_STRICT_ORDERING);
ncclGetLsaDevicePointer(window, 0, nvl_rank_idx, &mapped_window_ptr);
```

- **集合调用**（内部 bootstrapBarrier）：NCCL 对每块 NIC 建 MR（host 段 pinned MR/fabric handle，GPU 段 GPUDirect RDMA），跨 rank 交换基址与 rkey
- 之后所有 Gin 操作用 **window 相对偏移**寻址（`handle.cuh`：`ptr - lsa_base_ptr`），同一偏移在所有 rank 的 window 上对称有效
- `ncclGetLsaDevicePointer` 取 NVLink 邻居 window 指针：**NVLink peer 直接指针访问，仅跨 scaleout 走 Gin/RDMA**
- 辅助 env：`NCCL_ELASTIC_BUFFER_REGISTER=1`、大 buffer 时 `NCCL_WIN_STRIDE`（4GiB 对齐）

### 4.4 数据面效果

RDMA READ 是 one-sided：请求方 NIC 直接从远端 MR 拉数据。fetch 时偏移落在 scaleout 对端 window 的 host 段（owner rank 的 CPU 段），远端 NIC DMA host RAM → fabric → 本端 NIC 直写 HBM。**0 CPU 参与、数据面 0 SM**（README "0 SM Engram"）。

## 5. Gin 聚合 / FLUSH 底层语义

### 5.1 为什么聚合：doorbell 开销

RDMA verb 每 post 一个 WR：写 64B WQE 到 SQ + MMIO doorbell 写 NIC BAR。engram 每 entry（hidden=128 时 256B 数据）就一次 DB，MMIO 延迟与串行化成为瓶颈。`ncclGinOptFlagsAggregateRequests` = **WQE 攒批**：只写 WQE、不响铃。

### 5.2 flush 触发方式

- **显式**：`gin.flush` / `gin.flushAsync(team, peer, request)` —— 一次性提交整批；`flushAsync` 返回 16B（= `int4`）request 句柄，供 `gin.wait(request)` 等待
- **隐式**：post 一条**不带**聚合 flag 的 get，顺带提交之前攒的批次。kernel 用它做防溢出：

```cpp
(request_idx % kGinQPFlushDepth == kGinQPFlushDepth - 1) ? 0 : ncclGinOptFlagsAggregateRequests
```

### 5.3 队列深度水位

- `kGinQPDepth = 1024`（`ncclDevCommCreate` 的 `ginQueueDepth`）：每 QP 聚合暂存队列深度
- `kGinQPFlushDepth = 768`（3/4）：每 peer 计数（`atomicAdd_block` 的共享计数器）到 768 强制隐式 flush，余量 256 吸收并发 warp 的计数-落笔竞态（详见 §6.3/§7.2）

### 5.4 其他相关参数（nccl.cu）

- `ginContextCount = num_allocated_qps`、`ginExclusiveContexts = true`：QP 独占，`blockIdx.x` 即 QP 号
- `ginConnectionType`：hybrid → `NCCL_GIN_CONNECTION_RAIL`（按 rail 连对端同位 rank），否则 `FULL`；对应 kernel 模板 `team_t`（`ncclTeamTagRail`/`ncclTeamTagWorld`），决定 `num_rdma_peers`
- `ginTrafficClass = sl_idx`（RDMA service level）
- doorbell 由 GPU 直接 MMIO 写 BAR（kernel-initiated，GDA/KI 路径，对应 `EP_GIN_GDAKI_DEBUG`）

## 6. 完整数据流图

### 6.1 两端对称 window（控制面前提）

```
        每个 rank 的 window —— 一次 ncclCommWindowRegister 注册为对称 MR，VA 连续
┌─────────────────────────────┬─────────────────────────────────────────────────┐
│         GPU 段 (HBM)        │            CPU 段 (host RAM, PINNED+NUMA 钉死)     │
│  [workspace][buffer…]       │  seg(scaleup#0) │ seg#1 │ … │ seg#N               │
│      ▲                      │                  ▲                               │
│      │                      │                  │ 每个 rank engram_write 到      │
│ RDMA READ 的                │              自己的 seg（gpu_bytes +               │
│   目的端 = fetched 落地点    │              scaleup_rank_idx*cpu_bytes）         │
└──────┼──────────────────────┴──────────────────┼────────────────────────────────┘
       │                                         │
   A 的 window                              B 的 window
   （gin.get 传 window 相对偏移，            （B 的 NIC 用 rkey 查 MR，
    同一偏移在所有 rank 上对称有效）             偏移落在 host 段 → ncclGin_SegmentMixed）
```

### 6.2 fetch 数据流时序图（与代码行为对齐）

```mermaid
sequenceDiagram
    autonumber
    participant W as issue kernel 的 warp<br>(elect_one_sync 选举单线程)
    participant CNT as block 共享内存<br>num_requests_per_peer
    participant REQ as last_gin_requests<br>(16B × qp × peer)
    participant SQ as Gin 聚合暂存队列<br>QP-b 到 peer 深度 1024
    participant NA as NIC-A
    participant NB as NIC-B 持 MR
    participant RAM as B 端 host RAM<br>CPU 段 engram storage
    participant HBM as A 端 HBM<br>fetched
    participant WK as wait kernel<br>hook 触发

    rect rgb(232, 242, 255)
    Note over W,CNT: 阶段① issue：每 block 独占 1 个 QP，32 个 warp 并行
    W->>CNT: 计数器清零 + __syncthreads()
    loop i 以 num_qps × num_warps 为步进遍历 token × entry
        W->>CNT: request_idx = atomicAdd_block(cnt[peer])
        alt 常规条目（计数未触水位线）
            W->>SQ: 写 64B WQE（带 AGGREGATE，只入队不响铃）
        else 第 768 条（水位线触发）
            W->>SQ: 写 WQE（裸 post，无聚合标记）
            W->>NA: doorbell MMIO —— 隐式 flush 提交此刻已落笔的整批
        end
        W->>W: FP8：__ldg 本地 SF 表，写 fetched_sf（独立 tensor，不走网）
    end
    W->>W: __syncthreads() —— 全 block WQE 落笔完成且可见
    loop 每 warp 认领若干 peer（warp_idx 步进）
        alt cnt[peer] 大于 0
            W->>NA: flush_async(peer)：doorbell 提交零头并登记完成追踪
            W->>REQ: 写入 16B request 句柄
        else cnt[peer] 等于 0（该 peer 无流量）
            W->>REQ: 写全零 int4 哨兵
        end
    end
    Note over W: issue kernel 立即结束，不等待任何数据
    end

    rect rgb(255, 247, 230)
    Note over NA,RAM: 阶段② NIC 数据面：与 A 的后续计算完全重叠，0 SM、0 CPU<br>多 QP × 多 peer 的队列并行，图中只画一条队列
    SQ-->>NA: PCIe DMA 批量取走整批 WQE
    loop 每条 WQE 对应一条细粒度 READ（大量并发在途）
        NA->>NB: RDMA READ 请求包（rkey + 双端 window 偏移 + len）
        NB->>RAM: 查 MR：VA 到 PA，命中 host 段
        NB->>RAM: PCIe DMA 读 entry
        RAM-->>NB: entry 数据
        NB-->>NA: READ 响应包（带数据）
        NA->>HBM: PCIe 直写 fetched（GPUDirect，不经 A 的 host）
    end
    Note over NA,REQ: 全部 READ 完成，状态经 NCCL 内部完成机制<br>反映为句柄可观测的 done
    end

    rect rgb(232, 255, 236)
    Note over WK,HBM: 阶段③ 延迟隐藏窗口（任意计算 kernel）之后，hook() 被调用<br>wait kernel grid = num_qps，每 block 只等自己 QP 的句柄
    WK->>REQ: __ldg 读 16B 句柄（按 qp × peer 索引）
    alt 句柄非零
        WK->>NA: gin.wait(last_request) 轮询至完成
        Note over WK,NA: 句柄语义覆盖此 QP 到 peer 此前全部 get<br>中间的隐式 flush 无需单独 wait
        NA-->>WK: done
    else 句柄全零（哨兵）
        WK->>WK: 跳过该 peer
    end
    Note over WK,HBM: 数据就绪，hook 返回 (fetched, sf)
    end
```

### 6.3 水位线竞态放大图（同 block 多 warp 并发）

```mermaid
sequenceDiagram
    autonumber
    participant WY as warp Y
    participant WX as warp X
    participant CNT as 共享计数器 cnt[peer]
    participant SQ as 聚合暂存队列 深度 1024
    participant NA as NIC-A

    Note over WY,NA: 同一 block（同一 QP）内 32 个 warp 并发发 get<br>计数（atomicAdd）先于 WQE 落笔 —— 水位线竞态
    WY->>CNT: atomicAdd_block 返回 767
    Note over WY: warp Y 被调度延迟，第 767 条 WQE 尚未写入
    WX->>CNT: atomicAdd_block 返回 768
    WX->>SQ: 写入第 768 条 WQE（裸 post）
    WX->>NA: doorbell —— 只能提交此刻已落笔的 WQE
    WY->>SQ: 第 767 条 WQE 此刻才落笔（已错过 doorbell）
    Note over SQ: 第 767 条仍处聚合态，未被本次提交<br>由下一次水位 flush（第 1536 条）或最终 flush_async 覆盖
    Note over CNT,SQ: 安全边界：warp 串行执行，每 warp 至多 1 条已计数未落笔<br>队列占用上限 = 768 + 32 = 800，小于 1024<br>故水位取 768（3/4）而非贴满 1024
```

## 7. 单次大量细粒度访问的同步问题

engram 单次 fetch 的访问模式：`num_tokens × num_entries_per_token` 条 get（测试默认 512×24 = 12288 条），每条仅 `hidden × itemsize` 字节（如 128×2 = 256B）。同步设计围绕以下问题展开：

### 7.1 攒批与队列深度的矛盾（核心问题）

- 全部攒批（不响铃）→ 聚合暂存队列深度只有 `kGinQPDepth = 1024`，必然溢出
- 每条都 doorbell → 12288 次 MMIO，控制开销远超数据搬运本身
- 解法：per-peer 共享内存原子计数 + `kGinQPFlushDepth = 768` 水位，`(request_idx % 768 == 767)` 时该条裸 post，隐式提交整批。doorbell 次数从 O(N) 降到 O(N/768)

### 7.2 计数-落笔竞态（为什么是 3/4 水位而非 1024）

`atomicAdd` 返回计数在前、`gin.get` 写 WQE 在后，同 block 32 warp 并发。裸 post 的 doorbell 只覆盖"此刻已落笔"的 WQE，迟到者要等下一水位（第 1536 条）或最终 flush。doorbell 携带的提交数来自 Gin 内部的已落笔计数（应用侧共享计数器对 Gin 不可见），故 ring 只覆盖实际写入队列的 WQE，不会提交空槽——这是竞态不破坏正确性的根因。由于每 warp 串行（elect_one_sync 单线程循环），"已计数未落笔"至多每 warp 1 条、全 block 至多 32 条，故队列占用上限 768 + 32 = 800 < 1024，保证不溢出（见图 6.3）。

### 7.3 两处 `__syncthreads()` 的同步语义

- 循环前：保证计数器清零对所有 warp 可见
- 循环后（最终 flush 前）：`__syncthreads()` 自带 block 级内存栅栏，保证全 block 的 WQE 写入完成且可见——否则最终 flush_async 会漏掉尚未落笔的零头

### 7.4 零流量哨兵

`cnt[peer] == 0` 的 peer 不调 flush_async，而是写全零 `int4` 到 `last_gin_requests`。wait kernel 检测全零即跳过，避免对无效句柄 `gin.wait`（可能永久阻塞）。

### 7.5 句柄最小化：只 wait 最后一次 flush

隐式 flush（768 水位裸 post）不产生句柄、也无需 wait：`flushAsync` 返回的句柄语义覆盖该 QP→peer 此前发起的全部请求。因此每 (QP, peer) 只保存最后一个句柄，wait kernel 每处一次轮询即覆盖全部 get。

### 7.6 issue → wait 的跨 kernel 同步（流序契约）

`last_gin_requests` 是普通 `torch.empty` CUDA tensor：issue kernel 写、wait kernel 读，两者之间没有任何 event/barrier，完全依赖 CUDA 流序——两个 kernel 都 launch 到各自调用时刻的 `getCurrentCUDAStream()`。隐含契约：**hook 必须在保证 issue kernel 已完成的流上调用**；跨流调用无保护（代码未加 event）。

### 7.7 RDMA 写后 GPU 读的可见性

数据由 NIC 直写 HBM，wait kernel 之后的 GPU 读取依赖 `gin.wait` 的完成语义（NCCL 内部处理 GPUDirect RDMA 写后读一致性），kernel 代码中无任何显式 fence。

### 7.8 写冲突的规避（无锁的数据划分）

- 目的地址由 flattened index `i` 唯一决定（`fetched + i × hidden_bytes`），warp-strided 循环按 `global_warp_idx = qp × warps + warp` 划分，天然无重叠
- SF 写入 `fetched_sf`（独立 tensor），与 NIC 写 `fetched`（window GPU 段）无交集
- 跨 block（QP）间零同步：work 已全局划分，wait kernel 每 block 只等自己的句柄——无全局 barrier，是可扩展性的来源

### 7.9 fetch 与 fetch 之间无保护（使用契约）

`fetched` 复用 buffer 的 GPU 段，且 `last_gin_requests` 每次 fetch 重新分配。两次 fetch 不 wait 就重叠会互相覆盖且旧句柄永远无人等待。`engram_write` 有前后 barrier 保护，fetch 之间则完全依赖"先调用 hook 消费、再发起下一次 fetch"的使用契约。

## 8. 关键设计点小结

| 设计点 | 说明 |
|---|---|
| 纯 GPU 数据面 | WQE/doorbell 由 SM 生成（GDA/KI），数据搬运全 NIC DMA，CPU 与 SM 均不搬数据 |
| 对称偏移寻址 | window 相对偏移在所有 rank 对称，配合 rkey 实现 one-sided RDMA READ |
| host 卸载 | engram 存 NUMA 钉死 host 内存，节省 HBM；GPU 段 GPUDirect、CPU 段 pinned MR 同一 window 覆盖 |
| issue/wait 分离 | fetch 立即返回 hook，wait 延迟到消费前 → 与计算重叠 |
| WQE 聚合 | AGGREGATE flag 攒批 + 768/1024 水位防溢出，降低 doorbell 频次 |
| 每 (QP,peer) 一个句柄 | 只 wait 最后一次 flush 的 request，即覆盖全部 get |
| SF 本地化 | FP8 scaling factor 全量复制不走网，kernel 内 `__ldg` 收集 |
| rail 连接 | hybrid 下 `NCCL_GIN_CONNECTION_RAIL`，QP 按 rail 对位连接，配合 NUMA-local CPU 段收敛流量路径 |

## 9. 对 hixl / nixl 对比的启示（简述）

- **DeepEP 路径 = "库内嵌通信"**：内存布局（对称 window）、QP、kernel 全在同一个库内协同设计，换取极致时延与 0-SM 数据面；代价是绑定 NCCL Gin 与特定拓扑。
- **nixl 的 `examples/device/ep`、gpunetio/uccl 插件**走"插件后端 + 设备 API"路线，将 GPU 发起传输做成可选能力而非库的根基，灵活性高但缺 DeepEP 这种 window 偏移 + Gin 深度协同的聚合/水位优化。
- **hixl** 的 hcomm 批量搬移 + aicpu 设备算子（`HixlBatchGet/Put`）同为"设备侧发起"思路，可对标参考：DeepEP 的 WQE 聚合水位、issue/wait 分离、NUMA-local host 卸载与 SF 本地化是可移植的工程手法。
