# HIXL MemPool Manager（DDR/NAND 融合内存池管理器）方案设计

> 版本：v1.0（方案设计稿，不含代码实现）
> 依据：`hixl` 现网公共 API（`include/hixl/hixl.h` / `hixl_types.h`）、FabricMem 池化组件、UBMEM/URMA 建链与注册模型、AivEngine 直驱架构（`hixl-aiv-arch`）、nixl 多级存储后端（DRAM/VRAM/BLK/OBJ/FILE）对比输入。
> 定位：为 hixl 通信库新增**内存池管理器（MemPool Manager）**能力——统一管理 N 个对端内存服务器的共享内存，以 1MB 粒度交织（interleave）构成连续地址池，融合 DDR（经 UBMEM/URMA 单边传输）与 NAND（经 NDS 文件 offset IO）两类介质，实现多通道传输打满带宽。

---

## 目录

1. [需求与技术分解](#1-需求与技术分解)
2. [方案可行性分析报告](#2-方案可行性分析报告)
3. [架构设计文档](#3-架构设计文档)
4. [接口文档](#4-接口文档)
5. [质量保障设计](#5-质量保障设计)
6. [实施建议与里程碑](#6-实施建议与里程碑)
7. [附录：与竞品（nixl）的差异化定位](#附录与竞品nixl的差异化定位)

---

## 1. 需求与技术分解

### 1.1 功能需求

| 编号 | 需求 | 技术含义 |
|---|---|---|
| R1 | 内存资源统一管理与分配 | 池化抽象 + 分配器（alloc/free） |
| R2 | DDR/NAND 融合访问 | 介质后端抽象，统一 IO 语义 |
| R3 | 内存交织实现多通道传输 | 1MB stripe 轮转分布到 N 个服务器，IO 并行下发 |
| R4 | 配置文件读取 N 个对端内存服务器（DDR/NAND 类型） | JSON 配置解析 + 服务器拓扑描述 |
| R5 | 每服务器共享 X GB | 每服务器容量声明与容量校验 |
| R6 | 总计 N×X GB 连续地址段作为池管理空间 | 连续虚拟地址段（pool VA space）预留 |
| R7 | 1MB 粒度均匀交织 | pool VA ↔ (server, server_offset) 的 O(1) 映射算法 |
| R8 | 红黑树实现高效内存管理 | 基于红黑树的空闲区/已分配区管理与 best-fit 分配 |
| R9 | alloc 接口供应用申请内存 | 对外分配 API，返回池内连续 VA |
| R10 | 分配的内存实际分布在 N 个服务器 | 交织保证：任意大块分配天然横跨 N 通道 |
| R11 | NAND：预创建并打开 X GB 文件，offset 表示文件内偏移，NDS 接口下发 put/get | NAND 后端 = 文件 + offset 语义 + NDS IO 通道 |

### 1.2 关键概念定义

| 术语 | 定义 |
|---|---|
| Pool VA Space | 池的连续虚拟地址段 `[pool_base, pool_base + N×X GB)`，仅是**逻辑地址空间**（本地不映射物理页），由 InterleaveMapper 翻译到具体服务器 |
| Stripe（条带） | 交织的基本粒度，固定 **1MB**；池地址按 stripe 轮转归属到 N 个服务器 |
| Stripe Group | 池 VA 中连续 N 个 stripe 构成一轮，第 k 轮第 i 个 stripe 属于服务器 i 的第 k 个 1MB 槽位 |
| Media Backend | 介质访问后端抽象：DdrBackend（UBMEM/URMA 单边传输）与 NandBackend（NDS 文件 offset IO） |
| NDS | Network Data Service，网络数据服务；本方案假设其提供基于 (server, file, offset, len) 的异步 put/get IO 接口（见 2.1.4 假设声明） |
| Pool Handle | 分配成功后返回的句柄，含 pool VA、长度、分配属性 |
| Shard | 并发控制单元：池 VA 空间按地址划分为 K 个 shard，每个 shard 独立红黑树 + 锁，降低锁竞争 |

### 1.3 地址交织模型（核心数学关系）

设：stripe 大小 `S = 1MB`，服务器数 `N`，单服务器容量 `X GB`（要求 X 为 S 的整数倍），池总大小 `T = N × X GB`。

对池内偏移 `O ∈ [0, T)`（`O = pool_va - pool_base`）：

```
stripe_id    = O / S                    // 全局条带号
server_idx   = stripe_id % N            // 归属服务器（轮转交织）
slot_idx     = stripe_id / N            // 该服务器上的第几个 1MB 槽位
in_stripe    = O % S                    // 条带内偏移
server_offset = slot_idx * S + in_stripe // 服务器内偏移（DDR：远端内存偏移；NAND：文件 offset）
```

该映射为 **O(1) 纯算术运算，无需任何条带级元数据表**；反向映射（server_idx, server_offset → O）同理 O(1)。红黑树只管理**分配区/空闲区**（区段级，数量远小于条带数），元数据规模与条带数无关。

**多通道保证**：任何 ≥ N×S（即 ≥ N MB）的连续分配，必然在 N 个服务器上各占至少一个完整条带 → 单次大块 Put/Get 天然分解为 N 路并行 IO，实现多通道带宽聚合（满足 R10）。

---

## 2. 方案可行性分析报告

### 2.1 技术可行性评估

#### 2.1.1 连续地址段预留（R6）

- 池 VA 空间为**纯逻辑地址段**（不做本地 mmap 映射），仅是一个 `[base, base+T)` 的数值区间，由分配器在其上切分。T = N×X GB 在典型规模下（如 8 × 1TB = 8TB，或 16 × 512GB = 8TB）远小于 aarch64 47-bit 用户态 VA 上限（128TB），**无地址空间瓶颈**。
- 若需本地直访（可选增强），DDR 条带可经 UBMEM Connect 导入映射（复用既有 `aclrtReserveMemAddress + MapMem` 机制，见项目既有约束）；NAND 条带不可本地映射，必须走 IO 语义。P0 阶段统一走 IO（Put/Get）语义，规避异构映射复杂性。**可行**。

#### 2.1.2 1MB 均匀交织（R7）

- 交织映射是确定性算术运算（见 1.3），无元数据表、无查表开销、无一致性维护成本。
- 与 RAID-0 条带卷同构，业界已充分验证；1MB 粒度与 NAND FTL 的大块（多 plane 顺序写）、RDMA SGE 分段、URMA 传输的最优分段尺寸（≥256KB 聚合后效率饱和）匹配度高。**可行**。

#### 2.1.3 红黑树内存管理（R8）

- 红黑树是 `std::map` / `std::set` 的标准底层数据结构（libstdc++/libc++ 均为红黑树实现）；对区间管理类问题，红黑树提供 O(log M) 的查找/插入/删除与**按序遍历**（前驱/后继访问用于空闲块合并），是伙伴系统（buddy）与空闲链表之外的最优通用选择之一。
- 分配策略采用 **best-fit + 地址有序双树**（见 3.4.2），单次 alloc/free 为 O(log M)，M 为区段数。典型 KV Cache 场景（百万级分配）下单次操作微秒级。**可行**。

#### 2.1.4 NAND 文件 + NDS offset IO（R11）

- **服务端**：`ftruncate`/预分配创建 X GB 稀疏文件（或裸块设备），保持打开状态；文件内偏移即 server_offset，与 1.3 的映射公式无缝对接。业界成熟做法（nixl FILE/BLK 后端、GPUDirect Storage、Mooncake Store 均同构）。**可行**。
- **客户端**：经 NDS 下发 put/get IO 指令。**假设声明**：NDS 提供异步、带完成回调、按 (endpoint, file_id/object, offset, len) 寻址的接口，且支持 ≥64 深度的 in-flight 窗口。若 NDS 实际为同步接口，吞吐将受 RTT 限制（见 2.4 瓶颈评估），需在详细设计阶段确认 NDS API 契约并设计批量流水封装。**有条件可行（依赖 NDS 异步能力）**。

#### 2.1.5 DDR 通道复用既有链路（R2）

- DDR 服务器共享内存在服务端经既有 `RegisterMem` 注册（VMM 方式分配，满足"必须是 vmm map addr"的驱动约束），客户端经 `Connect` 建链导入（UBMEM）/获取 RVA（URMA），传输复用 `TransferSync/TransferAsync`。
- MemPool 的 DDR 后端是**既有链路的编排层**（批量、分条带、并行下发），不改动引擎内部。**可行，复用度高**。

#### 2.1.6 多通道打满带宽（R3）

- 带宽聚合的必要条件：① 每服务器独立通道（N 路 IO 队列）；② in-flight 窗口 ≥ 带宽时延积（BDP）；③ 大块 IO 切分为条带对齐段并行下发；④ 无全局锁串行化下发路径。四点均为常规工程手段（nixl/UCX/DeepEP 已验证）。**可行**。

### 2.2 潜在风险与挑战分析

| 编号 | 风险 | 等级 | 分析与缓解 |
|---|---|---|---|
| F1 | **介质异构尾延迟**：均匀交织下，一次大块 IO 的完成时间由最慢条带（NAND，含 GC 抖动）决定，DDR 带宽被 NAND 拖低 | 高 | ① IO 完成语义改为"全部条带完成"（正确性要求）但吞吐指标按聚合统计；② NAND 后端独立深度队列 + GC 感知限流；③ 中期演进：按介质分组交织（DDR 池/NAND 池两个 interleave domain），应用按冷热显式分配（见 3.4.6 扩展） |
| F2 | **NAND 写寿命与写放大**：池化随机写可能命中任意条带 | 中 | ① 条带 1MB 对齐 + IO 强制条带对齐切分，写放大可控制在 ≤1.1；② 服务端文件用稀疏预分配避免元数据写；③ 暴露每服务器写阈值与 wear 水平统计，超限告警；④ 热数据应用层应分配到 DDR 池 |
| F3 | **单服务器故障域**：任一服务器不可用，其名下条带（约 1/N 的地址空间）不可访问，跨越这些条带的分配全部受影响 | 高 | ① 故障检测（心跳 + IO 超时双重判定）→ 池进入降级模式：受影响区段标记为 FAULTED，alloc 只从健康区段切分（红黑树支持按地址范围排除）；② 恢复后区间重新可用；③ 可靠性增强（条带级 EC/多副本）作为后续扩展，P0 不做 |
| F4 | **元数据持久性与崩溃一致性**：客户端崩溃后分配表丢失，服务器侧残留孤儿数据 | 中 | ① P0：分配表仅客户端持有，服务器无状态文件 offset 空间——客户端重启即视为池清空，文件可整体重置（适合 KV Cache 等可再生数据）；② P1：分配表周期性 checkpoint + WAL 日志到本地，重启恢复 |
| F5 | **NDS 接口契约不确定** | 中 | 详细设计阶段冻结 NDS API 假设（异步、回调、批量）；若为同步接口则封装为线程池流水线，吞吐预算下调（见 2.4） |
| F6 | **碎片化**：长期 alloc/free 交错后，大块分配失败率上升 | 中 | best-fit + 空闲块合并（Buddy 系统同款的合并策略）+ 分配粒度对齐（默认 1MB）可将外部碎片率压低；提供碎片率统计与碎片整理建议接口（P1：主动迁移式 defrag） |
| F7 | **并发锁竞争**：高并发 alloc/free 下全局红黑树锁成为瓶颈 | 中 | shard 化（默认 64 shard）+ 每 shard `std::shared_mutex`；下发路径无锁（IO 描述符一次性构建）。目标 64 线程并发下劣化 < 30%（见 4.4） |
| F8 | **与 FabricMem 资源模型冲突**：两者均为远端内存池化模型 | 低 | 明确互斥：`EnableMemPool` 与 `EnableFabricMem` 同时开启时 `Initialize` 返回 `PARAM_INVALID`（fail-fast，沿用 AivEngine 同款约束） |
| F9 | **安全与多租户**：池句柄跨进程传递、服务器文件越权访问 | 低 | P0 单租户信任域（与 hixl 现状一致）；P1 引入 pool token 校验与文件区间租约 |

### 2.3 性能预期与瓶颈评估

#### 2.3.1 带宽模型

```
单服务器有效带宽 B_i = min(介质带宽, 网络通道带宽, 服务器 IO 栈带宽)
池聚合带宽     B_agg = Σ B_i （条带并行 + 满窗口 in-flight 时）
单流大块 IO 带宽 ≈ B_agg × (1 - 尾延迟损耗)
```

典型参考值（Atlas 950 / 200G 网络规模，工程估算）：

| 介质 | 单服务器介质带宽 | 单通道网络带宽 | B_i 估计 |
|---|---|---|---|
| DDR（UB 域 UBMEM/URMA） | 100+ GB/s | 25~50 GB/s | 25~50 GB/s |
| NAND（NVMe，NDS 承载） | 7~14 GB/s（Gen4/Gen5） | 25 GB/s | 7~14 GB/s |

- **纯 DDR 池**（8 × DDR）：聚合带宽预期 200~400 GB/s，多通道并行可打满 UB 网络可用带宽的 ≥85%。
- **纯 NAND 池**（8 × NAND）：聚合带宽预期 56~112 GB/s，瓶颈在介质侧；网络不构成瓶颈。
- **混合池（均匀交织）**：聚合带宽 = Σ B_i，但**单次大块 IO 的有效吞吐受 NAND 条带拖累**；稳态下混合池更适合作为"分层池"使用（DDR 池热数据、NAND 池温冷数据），这正是 3.4.6 演进方向。

#### 2.3.2 延迟模型

| 操作 | 预期（p50） | 预期（p99） | 说明 |
|---|---|---|---|
| alloc / free | ≤ 5 μs | ≤ 50 μs | O(log M) 红黑树 + shard 锁 |
| Put/Get 元数据开销（切分+翻译） | ≤ 10 μs / IO | ≤ 100 μs | 条带翻译 O(段数)，段合并后段数 = ⌈len / (N×S)⌉×N 量级 |
| DDR 条带 IO | 10~50 μs | 200 μs | URMA/UBMEM 单边 |
| NAND 条带 IO | 100~500 μs | 1~10 ms（GC 抖动） | NDS + FTL |

#### 2.3.3 瓶颈清单（按优先级）

1. **NAND FTL GC 抖动** → 尾延迟主源；缓解：GC 感知调度、预留 OP 空间、条带对齐大 IO。
2. **NDS 栈效率**（若同步接口 → RTT 串行化）→ 吞吐主源；缓解：批量 + 流水线封装。
3. **网络通道带宽**（DDR 服务器侧）→ 8×DDR 时网络先饱和；缓解：多 jetty/多队列分通道。
4. **alloc 元数据锁**（高 QPS 小分配场景）→ shard 化后次要。
5. **服务器侧 IO 栈**（页缓存 bypass 与否）→ NAND 文件建议 O_DIRECT + 4K 对齐。

### 2.4 与现有系统的兼容性分析

| 兼容面 | 分析 | 结论 |
|---|---|---|
| hixl 公共 API（hixl.h 17 个接口） | MemPool 以**独立管理器类**（`hixl::mempool::MemPoolManager`）提供，不改动既有 17 个 API 语义；新增 `FeatureType::MEM_POOL` 能力位与 `OPTION_MEM_POOL_CONFIG` 选项键（追加式，符合"FeatureType 只允许尾部追加"的既有注释约束） | 兼容 |
| Engine 体系（Hixl/Comm/FabricMem/Aiv 四引擎） | MemPool 是引擎之上的**编排层**：DDR 后端内部按 EndpointMatcher 结果选择 UBMEM/URMA 通道，不新增第五引擎；与 FabricMem 资源模型互斥（F8） | 兼容 |
| UBMEM/URMA 组件约束 | DDR 服务端注册内存满足 VMM 约束（`aclrtReserveMemAddress + MallocPhysical + MapMem`）；建链次序（先 URMA 后 UBMEM）、memHandles 显式交换、两端 buffer 数量配对等既有硬约束全部沿用 | 兼容 |
| AivEngine 直驱路径 | P0 的 DDR 传输走 host 侧 Transfer；P2 可将条带级 Transfer 替换为 AIV 直驱（channel 指针下发），接口不变 | 兼容（演进友好） |
| CS 控制面 / EndpointGenerator/Matcher | 复用建链、鉴权、内存注册交互；MemPool 配置中的服务器 endpoint 复用 `host_ip:host_port` 格式 | 兼容 |
| llm_datadist 上层 | KV Cache 分层缓存（DDR 热 / NAND 温冷）是天然消费者；`cache_mgr` 的 `comm_mem_manager` 可增加 MemPool 后端，P2 接入 | 兼容（增量） |
| 部署形态 | 服务器侧新增 mempool 守护能力（注册 DDR / 预建 NAND 文件 + NDS 服务暴露），可与既有 hixlep/HixlCSServer 同进程部署 | 兼容 |

### 2.5 可行性结论

- **总体可行**。所有核心机制（逻辑连续 VA 池、O(1) 交织映射、红黑树 best-fit 分配、NAND 文件 offset 语义、N 路并行 IO）均有成熟的业界同构物（RAID-0、nixl FILE 后端、GDS、FabricMem 池化），且 DDR 通道 80% 以上复用 hixl 既有链路。
- **两个外部依赖需在详细设计阶段冻结**：① NDS 异步 IO API 契约（F5）；② NAND 服务器侧文件预分配与 O_DIRECT 行为。
- **主要设计张力**是介质异构（F1）：均匀交织满足需求方"统一池"的要求，但性能上建议保留**按介质分组交织**的演进开关（3.4.6），供上层按冷热分层选择。

---

## 3. 架构设计文档

### 3.1 整体架构图

```mermaid
flowchart TB
    subgraph APP["应用进程（Client 侧）"]
        UAPP["用户代码<br/>KV Cache / 框架层"]
        MPM["MemPoolManager（新增）<br/>池生命周期 · 分配/释放 · IO 编排"]
        CFG["MemPoolConfig<br/>JSON 配置解析 · 拓扑校验"]
        ALLOC["RbtreeAllocator（shard 化）<br/>best-fit 红黑树分配器"]
        MAP["InterleaveMapper<br/>pool VA ↔ (server, offset) O(1) 翻译"]
        SPLIT["IoSplitter<br/>大块 IO → 条带段合并 → N 路 IO 描述符"]
        AGG["CompletionAggregator<br/>N 路完成事件聚合 · 超时/重试"]
        STATS["PoolStats<br/>带宽/时延/碎片/介质健康"]
    end

    subgraph BACKEND["介质后端抽象 MediaBackend（新增）"]
        DDR["DdrBackend<br/>复用 UBMEM/URMA<br/>Connect→RegisterMem→GetAddr→Transfer"]
        NAND["NandBackend<br/>NDS put/get<br/>(file, offset, len)"]
    end

    subgraph NET["网络与控制面（复用）"]
        CS["CS 控制面<br/>EndpointGenerator/Matcher · 建链 · 句柄交换"]
        NDSI["NDS 服务接口"]
    end

    subgraph SRV["内存服务器侧（N 个）"]
        S0["Server 0（DDR）<br/>共享 X GB · VMM 注册"]
        S1["Server 1（DDR）<br/>共享 X GB · VMM 注册"]
        S2["Server 2（NAND）<br/>X GB 预建文件 · offset 寻址"]
        SN["Server N-1（…）"]
    end

    UAPP -->|"Alloc/Free"| MPM
    UAPP -->|"Put/Get (pool_va, len)"| MPM
    MPM --> CFG
    MPM --> ALLOC
    MPM --> SPLIT
    SPLIT --> MAP
    SPLIT --> AGG
    DDR --> CS
    NAND --> NDSI
    MPM --> DDR
    MPM --> NAND
    MPM --> STATS
    CS --> S0
    CS --> S1
    CS --> SN
    NDSI --> S2
```

**分层要点**：
- **应用层**只看到连续池地址与 Alloc/Free/Put/Get 四类原语，介质差异完全屏蔽；
- **编排层**（MemPoolManager）持有池拓扑与分配状态，是唯一的元数据权威；
- **后端层**按条带段介质类型路由：DDR 段走 UBMEM/URMA（既有链路），NAND 段走 NDS；
- **服务器侧**无池语义（P0），只暴露"共享内存区域"（DDR）或"文件 + NDS 服务"（NAND），崩溃一致性由客户端主导（F4）。

### 3.2 模块划分与职责说明

| 模块 | 位置（建议） | 职责 | 关键约束 |
|---|---|---|---|
| MemPoolManager | `include/hixl/mempool/mempool_manager.h` | 对外门面：Initialize/Finalize/Alloc/Free/Put/Get/GetIoStatus/GetStats；池生命周期与降级态管理 | 不改动 hixl.h；与 FabricMem 互斥校验 |
| MemPoolConfig | `src/hixl/mempool/mempool_config.h/.cc` | JSON 配置解析：服务器列表（endpoint/type/capacity/file）、stripe 大小、pool_base、shard 数、IO 超时与重试策略；合法性校验（容量对齐、类型枚举、ID 唯一） | 配置文件路径经 `OPTION_MEM_POOL_CONFIG` 或 Initialize 显式传入 |
| InterleaveMapper | `src/hixl/mempool/interleave_mapper.h` | 双向地址翻译（1.3 公式）；条带段切分与同服务器相邻段合并 | 纯函数、无状态、线程安全 |
| RbtreeAllocator | `src/hixl/mempool/rbtree_allocator.h/.cc` | shard 化红黑树分配器：best-fit 分配、合并式释放、地址区间排除（故障降级）、碎片统计 | 每 shard 双树（地址树 + 尺寸树），`std::shared_mutex` |
| IoSplitter | `src/hixl/mempool/io_splitter.h/.cc` | 将 [pool_va, pool_va+len) 切为条带段 → 按服务器合并 → 生成后端无关 IO 描述符列表（含每段介质类型） | 段数上界 = 2N + len/(N·S)·N；预留 batch 接口 |
| DdrBackend | `src/hixl/mempool/ddr_backend.h/.cc` | 按服务器建链（复用 CS）、远端注册内存导入、条带段 → `TransferAsync` 批量下发、in-flight 窗口管理 | 服务端内存必须 VMM 分配；URMA 先建、UBMEM 后建；memHandles 显式模式 |
| NandBackend | `src/hixl/mempool/nand_backend.h/.cc` | NDS 会话管理、(server, file, offset, len) put/get 下发、完成回调适配为统一完成事件 | 文件 offset 即 server_offset；O_DIRECT + 4K 对齐由服务端保证 |
| CompletionAggregator | `src/hixl/mempool/completion_aggregator.h/.cc` | 聚合一次用户 IO 的全部条带段完成事件（原子计数 + 最后完成者回调）；部分失败语义（首错保留 + 诸段取消）；超时与有限重试 | 用户回调线程不执行后端逻辑（防死锁） |
| PoolStats | `src/hixl/mempool/pool_stats.h` | 周期采样：每服务器带宽/时延/错误数、池占用/碎片率、NAND wear 水平（服务端上报） | 无锁计数器 + 周期 flush |
| MemPoolServerAgent（服务端） | `src/hixl/mempool/server/` | DDR：分配 X GB VMM 内存并注册共享；NAND：预建/打开 X GB 文件、暴露 NDS 服务、上报健康与 wear | 可与 HixlCSServer 同进程；P0 无池语义 |

### 3.3 数据流程图

#### 3.3.1 初始化流程

```mermaid
sequenceDiagram
    participant App as 应用
    participant MPM as MemPoolManager
    participant CFG as MemPoolConfig
    participant DDR as DdrBackend
    participant NAND as NandBackend
    participant SRV as 服务器侧

    App->>MPM: Initialize(config_file, options)
    MPM->>CFG: 解析 JSON（N 服务器、X GB、类型、文件路径）
    CFG-->>MPM: 拓扑（校验：容量 1MB 对齐、ID 唯一、类型合法）
    MPM->>MPM: 预留 pool VA 段 [base, base+N×X GB)，构建 shard 化 RbtreeAllocator（初始空闲区=全池）
    loop 每个 DDR 服务器
        MPM->>DDR: Connect(endpoint)（复用 CS，URMA 先、UBMEM 后）
        SRV-->>DDR: 共享内存导入/句柄交换（memHandles 显式模式）
    end
    loop 每个 NAND 服务器
        MPM->>SRV: 建文件检查（预建 X GB 文件已打开）
        MPM->>NAND: 建立 NDS 会话
    end
    MPM->>MPM: 并行探活（心跳 + 容量核对）
    alt 任一服务器不可达
        MPM-->>App: SUCCESS（降级模式：FAULTED 区段排除）或 FAILED（StrictInit=true 时）
    end
    MPM-->>App: Initialize 返回（池就绪）
```

#### 3.3.2 Alloc / Free 流程

```mermaid
sequenceDiagram
    participant App as 应用
    participant MPM as MemPoolManager
    participant ALLOC as RbtreeAllocator(shard)
    participant MAP as InterleaveMapper

    App->>MPM: Alloc(size, alignment, hint)
    MPM->>ALLOC: 定位目标 shard（hint 定向或轮询负载均衡）
    ALLOC->>ALLOC: 尺寸树 best-fit 查找 O(log M)
    alt 命中且剩余 > 最小粒度
        ALLOC->>ALLOC: 分裂空闲块（剩余回插两棵树）
    else 不命中
        ALLOC-->>MPM: RESOURCE_EXHAUSTED（含碎片率诊断信息）
    end
    ALLOC->>ALLOC: 地址树插入已分配节点（id/len/时间戳）
    ALLOC-->>MPM: {pool_va, len}
    MAP-->>MPM: （按需）预生成首/尾条带翻译，供 Put/Get 快速路径
    MPM-->>App: PoolHandle{pool_va, len, id}

    App->>MPM: Free(handle)
    MPM->>ALLOC: 地址树查找 O(log M) → 校验归属
    ALLOC->>ALLOC: 从地址树删除；前后邻接空闲块合并（前驱/后继 O(log M)）
    ALLOC->>ALLOC: 合并块回插两棵树
    MPM-->>App: SUCCESS
```

#### 3.3.3 Put/Get 数据流（混合介质，多通道并行）

```mermaid
sequenceDiagram
    participant App as 应用
    participant MPM as MemPoolManager
    participant SPLIT as IoSplitter
    participant DDR as DdrBackend
    participant NAND as NandBackend
    participant AGG as CompletionAggregator
    participant S0 as Server0(DDR)
    participant S2 as Server2(NAND)

    App->>MPM: PutAsync(local_buf, pool_va, len)
    MPM->>MPM: 句柄/越界校验
    MPM->>SPLIT: 切分请求
    SPLIT->>SPLIT: 按 1MB 条带翻译 → 同服务器相邻条带段合并
    SPLIT-->>MPM: 段列表[(srv0, off0, 1.5MB, DDR), (srv1, off1, 1MB, DDR), (srv2, off2, 1MB, NAND), ...]
    MPM->>AGG: 创建聚合上下文（段计数 = k）
    par 多通道并行下发
        MPM->>DDR: TransferAsync(srv0/1 段, 批量 op_descs)
        DDR->>S0: URMA/UBMEM 单边写（满窗口 in-flight）
        MPM->>NAND: NdsPut(srv2, file, offset, buf, len)
        NAND->>S2: NDS IO 指令下发
    end
    S0-->>DDR: 条带段完成
    S2-->>NAND: 条带段完成（含 GC 抖动延迟）
    DDR-->>AGG: 计数递减
    NAND-->>AGG: 计数递减
    alt 全部完成
        AGG-->>App: 回调/GetIoStatus=COMPLETED
    else 任一段失败（重试耗尽）
        AGG-->>App: FAILED（首错码 + 段定位信息）
    else 超时
        AGG-->>App: TIMEOUT（已下发段尽力取消）
    end
```

**GetAsync 同构**，仅方向相反（远端 → 本地）。`PutSync/GetSync` 为 Async + 阻塞等待的封装。

### 3.4 关键算法设计

#### 3.4.1 交织映射与段合并（InterleaveMapper + IoSplitter）

**翻译**（O(1)，见 1.3 公式）。

**切分与合并**：对 [O, O+len)：
1. 按 stripe 边界切成条带段：段数上界 `⌈len/S⌉ + 1`；
2. **同服务器相邻条带段合并**：连续多轮中归属同一服务器且服务器内偏移连续的段合并为一个大段（RAID-0 同款优化）。合并后段数上界收敛为 `2N + ⌈len/(N·S)⌉·N → N + len/(N·S)`，对大块顺序 IO 显著减少 IO 次数与元数据开销；
3. 每段携带介质类型（由 server_idx 查拓扑 O(1)），路由至对应后端。

**示例**：N=4，S=1MB，len=100MB 的大块 Put → 切分后约 4×(100/4) 段合并为 **~100 段、每段 ~1MB、均匀落在 4 台服务器**（顺序模式合并后为 4 组连续段，每组 25MB，由后端按通道 MTU 再切），4 路并行打满通道。

#### 3.4.2 红黑树分配器（RbtreeAllocator）

每个 shard 维护**两棵红黑树 + 一棵已分配树**（`std::map`/`std::set` 即红黑树）：

```
free_by_size_  : set<Key(size, addr)>      // 尺寸升序 + 地址 tiebreak → best-fit 查找
free_by_addr_  : map<addr, FreeNode>       // 地址有序 → 释放时 O(log) 找前驱/后继做合并
allocated_     : map<addr, AllocNode{id, len, ts, hint}>
```

- **Alloc(size, align)**：
  1. `align = max(align, S)`（默认条带对齐，保证交织均匀性与 IO 对齐）；
  2. best-fit：在 `free_by_size_` 上做 `lower_bound(Key(size, 0))`，取首个 ≥ size 的空闲块（同尺寸取最低地址，抑制碎片）；
  3. 若块剩余 ≥ 最小粒度（1MB），分裂：前段分配、剩余段插入两棵空闲树；
  4. 插入 `allocated_`，返回 pool_va。
  复杂度 O(log M)。
- **Free(addr)**：`allocated_` 查找校验 → 删除 → 在 `free_by_addr_` 中查前驱/后继，物理相邻则合并（最多两次合并）→ 合并结果插入两棵空闲树。复杂度 O(log M)。
- **故障排除（降级）**：服务器 i 故障时，将 `[i·S 起的所有归属条带区间]` 从空闲树中剔除——实现为：对跨故障区间的空闲块做**分裂剔除**，故障区间记入 `excluded_ranges_`（独立的 `std::map`），best-fit 命中在 excluded 区间内的候选块跳过。恢复时反向回插。
- **shard 定位**：池 VA 均分为 K 个 shard（默认 64），`shard_id = (pool_va - base) / shard_span`；Alloc 无 hint 时以**各 shard 空闲量的加权轮询**选择目标 shard（避免多线程聚集单 shard）。
- **大块旁路**：size ≥ shard_span 的分配直接走全局预留的 large region（避免跨 shard 拼接）。

#### 3.4.3 并发控制设计

| 共享资源 | 机制 | 说明 |
|---|---|---|
| shard 分配器 | 每 shard `std::shared_mutex`：alloc/free 独占，统计/查询共享 | 锁持有时间为 O(log M) 树操作，微秒级 |
| in-flight IO 表 | 无锁哈希 + 生命周期由聚合上下文引用计数管理 | 下发路径零全局锁 |
| 每服务器 IO 队列 | 每通道独立信号量槽（窗口深度可配，默认 DDR=64、NAND=128） | 背压：窗口满时下发线程在通道信号量上等待，而非排队堆积 |
| 统计计数器 | per-thread 缓冲 + 周期 flush | 无原子热点 |
| 服务器健康表 | `atomic<ServerState>` + seqlock 读 | 探活线程写，IO 路径读 |

#### 3.4.4 NAND 文件与 offset 管理

- 服务端初始化：`open(O_RDWR|O_CREAT|O_DIRECT)` → `ftruncate(X GB)`（稀疏）或 `posix_fallocate`（预分配，首写延迟更平稳）；记录 fd 为该服务器 NAND 空间的唯一后端对象；
- **offset 语义**：客户端不下发文件路径，只下发 `(server_id, offset, len)`；server_offset 由 1.3 公式直接得出，与文件内偏移**一一对应、零翻译**；
- IO 指令经 NDS 下发：`NdsPut{endpoint, fd_ref, offset, sgl, cb}` / `NdsGet{...}`；
- 对齐约束：offset/len 与条带对齐由 IoSplitter 保证（段边界即条带边界，天然 1MB 对齐；段内再按 4K 由服务端/NDS 切分）。

#### 3.4.5 完成聚合与失败语义（CompletionAggregator）

- 一次用户 IO = 1 个 `PoolIoReq`（聚合上下文）+ k 个条带段事件；原子递减计数，最后一个完成者负责触发用户回调（避免唤醒风暴）；
- **失败语义**：任一段最终失败（重试策略：DDR 2 次 / NAND 3 次，指数退避）→ 整个 IO 置 FAILED，记录首错段与错误码，未完成段发 cancel（best-effort）；
- **超时语义**：用户级 timeout 覆盖聚合上下文；超时后 IO 置 TIMEOUT，段取消同上；不产生悬挂回调（上下文由 req 句柄持有引用）。

#### 3.4.6 演进开关：按介质分组交织（Tiered Interleave，P1）

- 配置项 `interleave_domain: "uniform" | "by_media"`：
  - `uniform`（默认，本方案主体）：全部 N 服务器单域轮转；
  - `by_media`：DDR 服务器、NAND 服务器各成独立交织域，池 VA 相应划分两段；Alloc 增加 `hint.media_pref` 参数。收益：消除 F1 尾延迟拖累，实现冷热分层；代价：单域交织通道数减少。
- 该开关只影响 InterleaveMapper 的域划分函数与 RbtreeAllocator 的区间初始化，后端与聚合层零改动——体现模块化的可扩展性设计。

---

## 4. 接口文档

### 4.1 配置文件格式（JSON）

```json
{
  "pool": {
    "name": "kv_cache_pool",
    "stripe_size_mb": 1,
    "pool_base": "0x100000000000",
    "shard_count": 64,
    "io": {
      "ddr_window_depth": 64,
      "nand_window_depth": 128,
      "timeout_ms": 30000,
      "retry": { "ddr": 2, "nand": 3, "backoff_ms": 5 }
    },
    "interleave_domain": "uniform",
    "strict_init": false
  },
  "servers": [
    { "id": 0, "endpoint": "192.168.1.10:20011", "type": "DDR",  "capacity_gb": 64 },
    { "id": 1, "endpoint": "192.168.1.11:20012", "type": "DDR",  "capacity_gb": 64 },
    { "id": 2, "endpoint": "192.168.1.12:20013", "type": "NAND", "capacity_gb": 1024,
      "file": "/data/hixl_pool/nand_s2.bin", "preallocate": true },
    { "id": 3, "endpoint": "192.168.1.13:20014", "type": "NAND", "capacity_gb": 1024,
      "file": "/data/hixl_pool/nand_s3.bin", "preallocate": false }
  ]
}
```

字段约束：`capacity_gb × 1024` 必须为 `stripe_size_mb` 整数倍；`id` 唯一且建议与交织轮转位一致（客户端按数组序交织，`id` 仅作标识）；`type ∈ {DDR, NAND}`；NAND 必须提供 `file`。

### 4.2 接口定义与参数说明

头文件：`include/hixl/mempool/mempool_manager.h`（新增，不动 hixl.h）；类型与错误码追加至 `hixl_types.h`（尾部追加原则）。

```cpp
namespace hixl::mempool {

constexpr const char OPTION_MEM_POOL_CONFIG[] = "MemPoolConfig";  // 选项键（追加）

enum class PoolMediaType : uint8_t { DDR = 0, NAND = 1 };
enum class PoolIoOp : uint8_t { PUT = 0, GET = 1 };   // PUT: local→pool; GET: pool→local

struct PoolAllocDesc {
  size_t size;                    // [in] 申请字节数，向上对齐到 1MB
  size_t alignment = 0;           // [in] 对齐（0=默认条带对齐；强制 >= 1MB）
  uint32_t media_pref = 0xFFFFFFFFU; // [in] 介质偏好位图（bit0=DDR bit1=NAND，
                                     //      全 1=无偏好；仅 by_media 域生效） 预留
  uint8_t reserved[120] = {};
};

struct PoolHandle {
  uint64_t id = 0;                // 分配 ID（单调递增，诊断用）
  uintptr_t pool_va = 0;          // 池内起始地址（连续逻辑地址）
  size_t len = 0;                 // 对齐后长度
  uint8_t reserved[112] = {};
};

struct PoolIoDesc {
  PoolIoOp op;                    // [in] PUT / GET
  uintptr_t local_addr;           // [in] 本地缓冲区地址（须已按 hixl 规则可被引擎访问）
  uintptr_t pool_va;              // [in] 池内目标地址（须在已分配句柄范围内）
  size_t len;                     // [in] 字节数
  int32_t timeout_in_millis = 30000; // [in] 聚合超时
  uint8_t reserved[112] = {};
};

struct PoolServerStat {
  uint32_t server_id;
  PoolMediaType media;
  uint64_t bytes_tx;              // 累计下发
  uint64_t bytes_rx;
  uint32_t io_err_cnt;
  uint32_t io_timeout_cnt;
  double p99_latency_us;
  uint8_t health;                 // 0=HEALTHY 1=DEGRADED 2=FAULTED
  uint8_t wear_level;             // NAND 专用（0-100，DDR 恒 0）
  uint8_t reserved[106] = {};
};

struct PoolStats {
  uint64_t total_bytes;           // N×X GB
  uint64_t used_bytes;
  uint64_t free_bytes;
  double frag_ratio;              // 碎片率 = 1 - max_free_block/free_bytes
  uint32_t server_cnt;
  PoolServerStat servers[64];
  uint8_t reserved[64] = {};
};

class MemPoolManager {
 public:
  MemPoolManager();
  ~MemPoolManager();

  /// 初始化：读配置 → 建链/建会话 → 构建池。StrictInit=true 时任一服务器失败则整体失败。
  Status Initialize(const AscendString &config_file,
                    const std::map<AscendString, AscendString> &options = {});

  /// 资源清理（自动取消未完成 IO、释放全部元数据；服务器侧数据不保证清除）
  void Finalize();

  /// 从池中分配 size 字节（对齐到 1MB），成功返回 handle
  Status Alloc(const PoolAllocDesc &desc, PoolHandle &handle);

  /// 释放分配（O(log M)，含空闲块合并）
  Status Free(const PoolHandle &handle);

  /// 查询句柄信息（越界/悬垂校验用）
  Status Query(const PoolHandle &handle, PoolHandle &out) const;

  /// 异步 IO：local_addr ↔ pool_va，len 字节；条带切分 + N 通道并行下发
  Status IoAsync(const PoolIoDesc &io, TransferReq &req);

  /// 同步 IO：IoAsync + 阻塞至聚合完成/超时
  Status IoSync(const PoolIoDesc &io);

  /// 查询异步 IO 状态（复用 TransferStatus 语义）
  Status GetIoStatus(const TransferReq &req, TransferStatus &status);

  /// 释放 IO 请求句柄（终态后调用；未终态调用返回 PARAM_INVALID）
  Status FreeIoReq(TransferReq req);

  /// 池统计（含每服务器健康/带宽/wear）
  Status GetStats(PoolStats &stats) const;

  /// 能力查询：FEATURE_MEM_POOL / FEATURE_MEM_POOL_NAND 等
  static Status GetCapability(FeatureType feature_type, int32_t &value);
};

}  // namespace hixl::mempool
```

参数语义补充：
- `Alloc` 的 `size=0` → `PARAM_INVALID`；对齐后 `size` 可大于单服务器容量（交织保证分布）；
- `pool_va` 可为某次分配内部的任意偏移（支持部分读写，如 KV 单 token 更新），IoSplitter 按条带正确切分；
- `IoAsync` 返回后 `req` 即可查询；同一 `local_addr` 的并发 IO 由调用方保证不重叠写（与 hixl Transfer 同约定）。

### 4.3 返回值与错误码定义

复用既有错误码：`SUCCESS / PARAM_INVALID / TIMEOUT / UNSUPPORTED / FAILED / RESOURCE_EXHAUSTED`（`hixl_types.h` 既有值），按下表语义映射；新增错误码**必须向 hixl 错误码委员会登记段位**（下表为建议值，遵循现有 1039xx/5039xx 段式）：

| 错误码 | 建议值 | 语义 |
|---|---|---|
| POOL_NOT_INITIALIZED | 103906 | 池未初始化即调用 Alloc/Io |
| POOL_ADDR_INVALID | 103907 | pool_va 不在任何已分配句柄范围内 |
| POOL_HANDLE_INVALID | 103908 | 句柄不存在 / 已释放 / 非本池句柄 |
| POOL_MEDIA_FAULTED | 103909 | IO 目标条带归属服务器处于 FAULTED（降级模式） |
| RESOURCE_EXHAUSTED（复用） | 203900 | 无满足大小的连续空闲区（含碎片信息） |
| IO_PARTIAL_FAILED | 503901 | 多条带 IO 部分段失败（首错码与段号经 GetStats/日志可查） |
| SERVER_UNREACHABLE | 503902 | 建链/NDS 会话失败（StrictInit 模式下 Initialize 直接失败） |
| CONFIG_INVALID | 503903 | 配置文件解析失败/约束违反（容量非 1MB 对齐、类型非法等） |

### 4.4 调用示例

```cpp
#include "hixl/mempool/mempool_manager.h"

using namespace hixl;  // Status/TransferStatus 等

int main() {
  mempool::MemPoolManager pool;

  // 1. 初始化：读取服务器拓扑（2×DDR(64GB) + 2×NAND(1TB)），总池 ~2.2TB 连续地址
  Status st = pool.Initialize("mempool_cfg.json");
  if (st != SUCCESS) return -1;

  // 2. 分配 4GB（对齐后 4GB，均匀交织在 4 台服务器 → 每台 ~1GB）
  mempool::PoolAllocDesc desc;
  desc.size = 4ULL * 1024 * 1024 * 1024;
  mempool::PoolHandle h;
  st = pool.Alloc(desc, h);
  if (st != SUCCESS) return -1;   // RESOURCE_EXHAUSTED 时可查 PoolStats.frag_ratio 诊断

  // 3. 写入（本地 device/host 缓冲 → 池）：N 通道并行
  void *local_buf = ...;          // 已按引擎要求可访问的本地内存
  mempool::PoolIoDesc put_io;
  put_io.op = mempool::PoolIoOp::PUT;
  put_io.local_addr = reinterpret_cast<uintptr_t>(local_buf);
  put_io.pool_va = h.pool_va;
  put_io.len = h.len;
  st = pool.IoSync(put_io);       // 内部:条带切分→DDR 段走 URMA、NAND 段走 NDS→并行→聚合

  // 4. 部分读取（读回第 1GB，支持分配内部偏移）
  mempool::PoolIoDesc get_io;
  get_io.op = mempool::PoolIoOp::GET;
  get_io.local_addr = reinterpret_cast<uintptr_t>(local_buf);
  get_io.pool_va = h.pool_va + 1ULL * 1024 * 1024 * 1024;
  get_io.len = 1ULL * 1024 * 1024 * 1024;
  st = pool.IoSync(get_io);

  // 5. 统计与释放
  mempool::PoolStats stats;
  pool.GetStats(stats);           // 每服务器带宽/时延/wear/健康
  pool.Free(h);
  pool.Finalize();
  return 0;
}
```

异步用法：`IoAsync(io, req)` → 计算/其他工作 → `GetIoStatus(req, status)` 轮询或注册回调（P1）→ `FreeIoReq(req)`。

### 4.5 性能指标要求

| 指标 | 目标值 | 测量条件 |
|---|---|---|
| Alloc/Free 时延 | p50 ≤ 5 μs，p99 ≤ 50 μs | 池内 100 万存活分配，单线程 |
| 并发 Alloc 吞吐 | ≥ 1M ops/s，64 线程下相对单线程劣化 < 30% | shard=64，1MB 粒度分配 |
| 纯 DDR 池聚合写带宽 | ≥ 85% × Σ(单通道带宽) | ≥8 台 DDR，块 ≥256MB，窗口满 |
| 纯 NAND 池聚合写带宽 | ≥ 70% × Σ(单盘介质带宽) | ≥8 台 NAND，条带对齐大 IO |
| 混合池聚合带宽 | ≥ 80% × Σ B_i（见 2.3.1 模型） | 介质配比 ≥1:1 |
| 大块 IO 元数据开销 | ≤ 10 μs / 100MB（切分+翻译+下发构包） | — |
| NAND 写放大 | ≤ 1.1 | 条带对齐 IO |
| 元数据内存占用 | ≤ 池大小 × 0.2% | 100 万分配 |
| 服务器故障检测 | ≤ 5 s（心跳）/ ≤ IO 超时（数据面） | — |
| 降级模式 alloc 可用性 | 健康区段立即可分配，无整池不可用 | 单服务器 FAULTED |

---

## 5. 质量保障设计

### 5.1 高效性
- 分配 O(log M) + 段合并算法 + 下发零全局锁（见 3.4）；性能指标见 4.5，纳入 `hixl_test`（独立 `build_ut` 目录构建，遵循既有 UT 约束）。

### 5.2 可靠性
- IO 失败语义明确（首错保留、段取消、无悬挂回调）；有限重试（DDR 2/NAND 3，指数退避）；
- 服务器故障 → 池降级而非整体失效（FAULTED 区段排除算法见 3.4.2）；恢复自动回插；
- 崩溃一致性：P0 客户端权威 + 池可整体重置（适配可再生数据）；P1 checkpoint + WAL。

### 5.3 并发安全
- shard 独立锁、IO 路径无锁化、通道信号量背压（见 3.4.3）；多线程 Alloc/Free/Io 全接口线程安全（与 hixl 线程模型一致）。

### 5.4 可扩展性
- **介质扩展**：MediaBackend 为抽象基类，新增介质（如 SCM/对象存储）只需实现后端接口并在配置中登记 type，编排层/分配器零改动；
- **拓扑扩展**：服务器热增删（P2）：扩容 = 新服务器追加进交织轮转（仅新分配区段生效，避免在位重分布）；
- **域切换**：uniform ↔ by_media 分组交织开关（3.4.6）；
- **通道升级**：DDR 后端从 host Transfer 演进为 AIV 直驱（channel 指针机制，见 AivEngine 设计），接口不变。

---

## 6. 实施建议与里程碑

| 阶段 | 内容 | 出口标准 |
|---|---|---|
| P0 | MemPoolConfig + InterleaveMapper + RbtreeAllocator + DdrBackend + 聚合层；纯 DDR 池 | 纯 DDR 池全流程 UT 通过；带宽 ≥85% 理论值 |
| P1 | NandBackend（NDS）+ 混合池 + 降级模式 + PoolStats | 混合池指标达标；故障注入测试通过 |
| P2 | 分组交织（by_media）+ 异步回调 + 服务器热扩容 + AIV 直驱通道接入 | 分层池基准达标；与 llm_datadist cache_mgr 集成验证 |

前置依赖（详细设计阶段冻结）：NDS 异步 IO API 契约；NAND 服务器文件预分配/O_DIRECT 行为确认；新错误码段位登记。

---

## 附录：与竞品（nixl）的差异化定位

| 维度 | nixl | 本方案（MemPool Manager） |
|---|---|---|
| 多级存储 | nixl_mem_t 五段抽象（DRAM/VRAM/BLK/OBJ/FILE），应用按段分别注册与传输 | **统一池 + 交织**：DDR/NAND 融入单一连续地址空间，介质差异下沉到条带路由，应用零感知 |
| 内存管理 | Agent 注册制（应用自带内存），无池内分配器 | **池内 alloc/free**（红黑树 best-fit），应用只管申请 |
| 带宽聚合 | 单请求单后端，多后端需应用编排 | **条带级多通道并行**，单次大 IO 自动打满 N 通道 |
| 池化先例 | 无（mooncake 插件为外挂传输引擎） | 与 FabricMem 池化思想一脉相承，扩展到异构介质与文件 offset 语义 |

> 一句话定位：**nixl 把存储介质暴露给应用去组合；MemPool 把介质组合好，以"一块大的、快的、连续的内存"暴露给应用。**
