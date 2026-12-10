# HIXL AIV 直驱 Device API 设计规范

> 版本：v1.1（契约冻结稿；v1.1 增补：原子/写归约契约、协议后端支持矩阵（3.7）、channel 句柄导出机制修正）
> 头文件：`device_api/include/hixl/aiv/hixl_dev_common.h` + `hixl_dev_api.h`（SIMD）+ `hixl_dev_simt.h`（SIMT）
> 上游文档：《HIXL_AIV直驱Engine_架构设计文档》第 5.2 节（本规范为其完整展开）
> 对齐基线：asc-comm `hcomm.h` / `hcomm_simt.h`（提交语义）、nixl `nixl_device.cuh`（极简单边集合）
> 目标硬件：Ascend 950（A5，`__NPU_ARCH__ == 3510`）

---

## 1. 概述与设计原则

本规范定义 HIXL AIV 直驱 Engine 面向设备侧（AIV kernel）的完整 API 契约，在基础单边读写（hixlDevPut/Get/Commit/Drain/GetPtr）之上扩展：

| 能力组 | 接口 | 对标 |
|---|---|---|
| 基础单边读写 | hixlDevPut / hixlDevGet | nixlPut / hcomm WriteNbi·ReadNbi |
| **批量操作** | hixlDevPutList / hixlDevGetList（地址列表） | hcomm MakeBatchHandle + BatchHandle 版 WriteNbi/ReadNbi + BatchCommit |
| **稀疏访存** | hixlDevGather / hixlDevScatter（基址 + 偏移量） | 由批量原语派生的 gather/scatter 特化 |
| **提交机制** | HIXL_DEV_FLAG_DEFER + hixlDevCommit + hixlDevDrain | hcomm commit 模板参 + Commit + Drain（完全兼容） |
| **扩展功能** | hixlDevPutImm（立即数）、hixlDevSignalPut / hixlDevSignalWait（信号） | hcomm WriteValueNbi / WriteWithNotifyNbi |
| **原子操作** | hixlDevAtomicFAA / hixlDevAtomicCAS | hcomm AtomicFAA / AtomicCAS |
| **写归约** | hixlDevWriteReduce（仅 SIMD） | hcomm WriteReduceNbi |
| **控制与状态** | hixlDevQueryOutstanding / QueryChannelInfo / QueryError、hixlDevLock / Unlock | nixlGpuGetXferStatus / hcomm Lock·Unlock |
| 远端映射 | hixlDevGetPtr | nixlGetPtr / hcomm RemoteBufferAddr |

设计原则：
1. **极简单边语义**：只提供点对点单边读写及其派生能力，不含集合通信接口；
2. **asc-comm 提交语义完全兼容**：DEFER/Commit/Drain 与 hcomm 逐条对应（见第 6 章映射表），上层从 hcomm 迁移零概念成本；
3. **双执行空间分离**：SIMD（`__aicore__`）与 SIMT（`__simt_callee__`）各自独立头文件，函数体不共享；
4. **零链接依赖**：仅头文件契约，kernel include 即用；实现体由 primitives/aiv 内联交付（架构文档 4.2 路径）；
5. **地址自描述**：远端一律 `uint64_t` 全局地址（token/rkey 由 primitives 按协议后端解析）；本端数据地址一律为 GM 地址（GM_ADDR 语义，UB 数据须先落 GM 再发图，见 3.4）；
6. **协议后端可插拔**：同一 Device API 契约承载 URMA（scalar/SIMT 双模式）、UBMem（SIMT 直写地址 / MTE DataCopy 双模式）、RoCE NDA（直驱直访）三类协议后端，接口签名不随后端变化，不支持的组合返回 `HIXL_DEV_NOT_SUPPORT`（支持矩阵见 3.7）。

---

## 2. 头文件组织与执行空间

```
include/hixl/aiv/
├── hixl_dev_common.h   # 类型/错误码/flags/常量（双空间共享，无执行空间限定）
├── hixl_dev_api.h      # SIMD 路径：__aicore__ inline，namespace hixl::aiv
└── hixl_dev_simt.h     # SIMT 路径：__simt_callee__ inline，namespace hixl::aiv::simt
```

| 维度 | SIMD（hixl_dev_api.h） | SIMT（hixl_dev_simt.h） |
|---|---|---|
| 执行空间标记 | `__aicore__ inline` | `__simt_callee__ inline` |
| doorbell 方式 | `st_dev` 标量寄存器写 PI | 128B DWQE 窗口整拷 + fence + cache line 失效 |
| 显式 Commit | 有（hixlDevCommit） | **无**（DEFER 由后续立即提交的 doorbell PI 带出） |
| Lock/Unlock | 有（跨 AI Core 互斥） | 无（单 lane 私有模型） |
| WriteReduce | 有（仅 SIMD） | 无（对齐 hcomm_simt.h） |
| 调用者模型 | 多核可共享（须 Lock/Unlock 或按核分片） | 每接口单 lane 调用、句柄 lane 私有 |
| 本端指针形态 | `uint64_t`（GM_ADDR 语义，与 hcomm.h `GM_ADDR` 宏一致） | `__gm__` 限定（与 hcomm_simt.h 一致） |

硬性约束（两个空间一致）：
- 同一通道**禁止** SIMD 与 SIMT 混驱（游标存放位置不同，asc-comm 既有约束）；
- 设备侧统一 `.h`（`.cuh` 为 CUDA 惯例，仅 nixl GPU 侧适用）。

---

## 3. 通用约定

### 3.1 通道句柄

```cpp
using HixlDevChannel = uint64_t;  // ChannelEntity 的 HBM slab device 指针
```

- 由 host 侧建链后**内部导出（不设独立公共 Host API）**：AivEngine 建链后解析 ChannelEntity 在 HBM 上的 device 指针（channel 指针形式），随算子 scalar 参数（kernel args）下发——**机制与 AICPU 数据面完全一致**（架构文档 4.1/5.1）；
- kernel 只读消费（快照语义）；host 侧通道重建后旧句柄失效，后续调用返回 `HIXL_DEV_NOT_READY`。

### 3.2 flags

| 标志 | 值 | 语义 |
|---|---|---|
| HIXL_DEV_FLAG_NONE | 0 | 立即提交：WQE 落 SQ 后立即敲 doorbell |
| HIXL_DEV_FLAG_DEFER | 1<<0 | 延迟攒批：仅组装入队、不敲 doorbell |

其余位保留；同步、排序等语义不设标志位（URMA 强序 odr=5 天然保序）。

### 3.3 地址指定形式

| 形式 | 接口 | 地址参数 |
|---|---|---|
| 直连地址 | Put / Get / SignalPut / PutImm / AtomicFAA / AtomicCAS / WriteReduce | 远端 `uint64_t` + 本端 GM 地址（PutImm 无本端地址——值内联 WQE；AtomicFAA/CAS 的 fetch 为本端 GM 旧值回写地址） |
| **地址列表** | PutList / GetList | `HixlDevXferDesc` 数组（remote/local/len 三元组，驻留本端 GM） |
| **基址 + 偏移量** | Gather / Scatter | 远端 `base` + 本端 `offsets[]`（字节偏移，uint64_t 元素，驻留本端 GM） |

### 3.4 本地数据驻留约束（GM 地址语义）

- **本地数据地址一律为 GM 地址**：SIMD 路径以 `uint64_t` 传入（GM_ADDR 语义，与 asc-comm `hcomm.h` 的 `GM_ADDR dst/src` 一致）；SIMT 路径以 `__gm__` 限定指针传入（与 `hcomm_simt.h` 一致）；
- 硬件依据：WQE SGE 携带**本地 GM va**（asc-comm `HcommUrmaSgeCtx { len, tokenId, va }`），UDMA 直接按 SGE va 搬移——**UB 数据须先落 GM** 再发图；
- 列表类入参（descList / offsets）同样驻留本端 GM，以 `__gm__` 限定指针传入（两个执行空间一致）；UB 暂存仅作为 primitives 内部 WQE 组装优化，不暴露到 API；
- Ascend C 中 `__ubuf__` / `__gm__` 是不同地址空间类型，普通 `void*` 无法同时指向两者——故本 API 不使用未限定指针。

### 3.5 流控与重试

- 发图接口（Put/Get/PutList/GetList/Gather/Scatter/PutImm/SignalPut）在 SQ 余量不足时，**内部先轮询 CQE 释放空间再重试**（对齐 asc-comm）；
- 超过重试上限返回 `HIXL_DEV_BUSY`：此时**不修改 SQ head、整批未发布**，调用方稍后重试即可，通道状态未破坏；
- DEFER 发图会为后续发布动作预留 doorbell 空间（SIMT 下 DEFER 占 1 基本块、立即提交 DWQE 占 2 基本块）。

### 3.6 正确性要点（来自 asc-comm 陷阱清单）

1. 全部任务 `cqe=0` 时 `hixlDevDrain` 立即返回**不能证明**硬件完成——须保证最后一条任务 `cqe=1` 再 Drain；
2. DEFER 任务必须由同通道后续非 DEFER 提交或 `hixlDevCommit` 带出；一批"全 DEFER"悬空不提交是编程错误；
3. 批量"延迟 + 最后提交"场景只让最后一次产生 CQE（中间任务 CQE 压制由 primitives 内部完成，对调用方透明）；
4. SIMT：一批任务（含 DEFER）必须由**同一 lane** 全部发出（doorbell PI 无法区分跨 lane 基本块归属）。

### 3.7 协议后端与支持矩阵

Device API 契约由三类协议后端承载，接口签名不随后端变化；后端由 host 侧建链时的通道协议决定，kernel 侧无感（同一份 kernel 代码可经不同后端通道复用）：

| 后端 | 协议/模式 | 网络域 | 寻址与保护 | doorbell | 说明 |
|---|---|---|---|---|---|
| URMA | scalar（SIMD，`__aicore__`，`st_dev` 写 PI）与 SIMT（`__simt_callee__`，DWQE 窗口）双模式 | scale-up（UB 互联） | token（tokenId/tokenValue）+ rmtEid | `st_dev` / DWQE | 本规范主线，全接口支持 |
| UBMem | SIMT 直写地址（标量 load/store）与 MTE DataCopy 双模式 | 节点内 IPC | 远端内存映射表（`hixlDevGetPtr` 解析） | 无（直访零 WQE 零 doorbell） | 经 GetPtr 取映射地址后直访/搬移；同步以 SignalWait 直访轮询为主路径 |
| RoCE NDA | AIV 直驱 RoCE 直访（NDA = Native Direct Access，与 asc-comm `hcomm_aiv_roce` / `COMM_PROTOCOL_ROCE` 同源路径） | scale-out（RoCE 承载） | rkey/va | SW + HW 双 doorbell | 仅 Put/Get/Commit/Drain/Query 类，其余返回 NOT_SUPPORT |

接口 × 后端支持矩阵（✅ 支持 / ❌ 返回 `HIXL_DEV_NOT_SUPPORT`）：

| 接口组 | URMA（scalar/SIMT） | UBMem（直写/DataCopy） | RoCE NDA |
|---|---|---|---|
| Put / Get / Commit / Drain | ✅ | ✅（以映射地址直访/DataCopy 承载） | ✅ |
| PutList / GetList / Gather / Scatter | ✅ | ❌（以逐条直访/DataCopy 组合替代） | ❌（RoCE 直驱仅单条 WRITE/READ，对齐 `hcomm_aiv_roce`） |
| PutImm（立即数） | ✅ | ❌（直写等效） | ❌（对齐 `hcomm_aiv_roce` 无 inline） |
| SignalPut / SignalWait | ✅ | ✅（SignalWait 直访轮询为主） | ❌（对齐 `hcomm_aiv_roce` 无 notify） |
| AtomicFAA / AtomicCAS | ✅ | ❌（直访原子由 UBMem 内存语义承载） | ❌ |
| WriteReduce（仅 SIMD） | ✅ | ❌ | ❌ |
| QueryOutstanding / ChannelInfo / Error | ✅ | ✅ | ✅ |
| Lock / Unlock（仅 SIMD） | ✅ | ❌（直访无 WQ 竞争） | ❌ |
| GetPtr | P0 返回 `nullptr`（NOT_SUPPORT 语义），映射表交付后生效 | ✅（主接口） | ❌ |

---

## 4. 错误码定义

所有 `hixlDev*` 接口返回 `uint32_t`，取值 `HixlDevStatus`（独立于 host 侧 hixlStatus）：

| 错误码 | 值 | 含义 | 调用方处置 |
|---|---|---|---|
| HIXL_DEV_OK | 0 | 成功 | — |
| HIXL_DEV_INVAL | 1 | 参数非法（cnt=0、len 超限、reserved≠0、flags 含未知位） | 修参，编程错误 |
| HIXL_DEV_ALIGN | 2 | 对齐违规（PutImm len∉{1,2,4,8}、flag 地址非 8B 对齐） | 修参 |
| HIXL_DEV_BUSY | 3 | SQ 满且重试超限（整批未发布） | 稍后重试（流控，非错误） |
| HIXL_DEV_TIMEOUT | 4 | 等待超限（SignalWait 自旋超上限） | 检查对端进度/放大 retryLimit |
| HIXL_DEV_NOT_READY | 5 | 通道未初始化/未建链/句柄失效 | 重新建链取句柄 |
| HIXL_DEV_NOT_SUPPORT | 6 | 代际/后端/执行空间不支持（如 RoCE NDA 后端的 PutImm/Signal/原子/归约、P0 的 GetPtr，见 3.7 支持矩阵） | 走 fallback 路径或换用协议内等效组合 |
| HIXL_DEV_REMOTE_FAULT | 7 | CQE 上报远端访问错误（token 失效、远端 VA 越界） | 经 QueryError 定位，通常需重新注册内存 |
| HIXL_DEV_FATAL | 8 | 本端通道状态不可恢复（硬件错误、游标不一致） | 重建通道 |

---

## 5. 接口详解

### 5.1 基础单边读写

| 接口 | SIMD 签名 | SIMT 签名 | 语义 |
|---|---|---|---|
| hixlDevPut | `(ch, uint64_t dst, uint64_t src, uint32_t len, flags=0)`（src 为 GM 地址，GM_ADDR 语义） | `(ch, uint64_t dst, __gm__ const void* src, uint32_t len, flags=0)` | 单边写；查远端 MR 表取 token；非 DEFER 立即敲 doorbell |
| hixlDevGet | `(ch, uint64_t dst, uint64_t src, uint32_t len, flags=0)`（dst 为 GM 地址） | 同名（`__gm__ void* dst`） | 单边读 |

参数约束：`len ≤ UINT32_MAX`（SGE 32 位 len 域，对齐 `HcommUrmaSgeCtx.len`）；`[dst, dst+len)` 须被同一远端注册区间覆盖（每次调用校验，失败 `HIXL_DEV_REMOTE_FAULT` 由 CQE 上报）。

### 5.2 批量操作（地址列表）

```cpp
struct HixlDevXferDesc {
    uint64_t remote;   // 远端地址
    uint64_t local;    // 本端 GM 地址（GM_ADDR 语义）
    uint32_t len;      // 字节，≤ UINT32_MAX
    uint32_t reserved; // 须为 0
};

uint32_t hixlDevPutList(HixlDevChannel ch, __gm__ const HixlDevXferDesc* descList, uint32_t cnt, uint64_t flags = 0);
uint32_t hixlDevGetList(HixlDevChannel ch, __gm__ const HixlDevXferDesc* descList, uint32_t cnt, uint64_t flags = 0);
```

- `1 ≤ cnt ≤ HixlDevChannelInfo::maxBatchCnt`；descList 驻留本端 GM（`__gm__` 传入，两个执行空间一致）；
- **批量原子性**：整批 WQE 全部落 SQ 后才敲**一次** doorbell——要么整批发布、要么整批不发布（对齐 hcomm BatchCommit）；
- 列表内各描述符**可分属不同远端注册区间**（逐条查 token）；同一区间的离散访问建议改用 Gather/Scatter（一次 token 解析，更省查表开销）；
- 与 DEFER 组合：`flags = HIXL_DEV_FLAG_DEFER` 时整批并入攒批窗口，由 Commit/后续提交带出。

### 5.3 稀疏访存（基址 + 偏移量）

```cpp
// gather：远端离散 → 本端连续
uint32_t hixlDevGather(HixlDevChannel ch, uint64_t dst, uint64_t base,
                       __gm__ const uint64_t* offsets, uint32_t offsetCnt, uint32_t elemLen, uint64_t flags = 0);
// scatter：本端连续 → 远端离散
uint32_t hixlDevScatter(HixlDevChannel ch, uint64_t src, uint64_t base,
                        __gm__ const uint64_t* offsets, uint32_t offsetCnt, uint32_t elemLen, uint64_t flags = 0);
```

| 参数 | 约束 | 说明 |
|---|---|---|
| dst / src | 本端 GM 地址（GM_ADDR 语义） | 连续数据缓冲，总长 offsetCnt*elemLen 字节 |
| base | 远端注册内存内 | 基址，一次调用仅解析一次 token |
| offsets[] | 驻留本端 GM（`__gm__`），元素为 uint64_t 字节偏移 | 相对 base 的偏移，无序、可重复 |
| offsetCnt | `1 ≤ cnt ≤ maxBatchCnt` | 条目数 |
| elemLen | `1 ≤ elemLen ≤ UINT32_MAX`（字节） | 单条目等长；第 i 条访问 `base + offsets[i]`，长 elemLen |

- **访问窗口约束**：全部 `base + offsets[i] + elemLen` 必须落在与 `base` 相同的远端注册区间内（这是"一次 token 解析"换取的约束）；跨区间的稀疏访问改用 `hixlDevGetList/PutList`；
- 数据布局：gather 第 i 条写入本端 `dst + i*elemLen`；scatter 第 i 条取自本端 `src + i*elemLen`；
- 生成 `offsetCnt` 条 WQE（远端地址 = base+offset，64 位拆 L/H 入 SQE，对齐 `HcommUrmaSqeCtx.rmtAddrLOrTokenId/H`），整批一次 doorbell（原子性同 5.2）；
- 典型场景：KV Cache 按块索引离散搬运（`offsets[i] = blockIdx[i] * blockSize`）。

### 5.4 提交与完成（asc-comm 兼容）

| 接口 | 签名 | 语义 |
|---|---|---|
| hixlDevCommit | `(ch)`（**仅 SIMD**） | 一次 doorbell 带出全部 DEFER 积攒 WQE；不产生额外 WQE；无 DEFER 时幂等返回 OK |
| hixlDevDrain | `(ch)` | 阻塞排空：循环消费 CQE 直至通道内已提交任务全部完成（对齐 hcomm `Drain(ChannelHandle)`）；CQE 错误时返回 REMOTE_FAULT/FATAL |

SIMT 路径**不设 Commit**：DEFER 任务由本 lane 后续立即提交任务的 doorbell PI 一并带出——一批全 DEFER 任务必须以同 lane 至少一条立即提交收尾（对齐 hcomm_simt.h note）。

### 5.5 立即数

```cpp
uint32_t hixlDevPutImm(HixlDevChannel ch, uint64_t dst, uint64_t value, uint32_t len, uint64_t flags = 0);
```

- `len ∈ {1, 2, 4, 8}`（≤ `HIXL_DEV_IMM_MAX_LEN`），否则 `HIXL_DEV_ALIGN`；
- 值内联于 WQE 本体（URMA inline），零本端 DataCopy、单 WQE 提交；
- 典型场景：同步值、计数器、心跳。

### 5.6 信号

```cpp
uint32_t hixlDevSignalPut(HixlDevChannel ch, uint64_t remoteFlag, uint64_t signalVal, uint64_t flags = 0);
uint32_t hixlDevSignalWait(__gm__ volatile uint64_t* flag, uint64_t expected, uint32_t retryLimit = HIXL_DEV_WAIT_UNLIMITED);
```

- **SignalPut**：将 signalVal 强序单边写到对端 8B 对齐的约定 flag 地址（形态化自 hcomm `WriteWithNotifyNbi` 的 notify 语义；hixl 不写对端 notify 队列）。`remoteFlag` 须经远端 token 寻址，故须落在该通道建链时映射的**远端注册内存区间内**（令牌非法时 CQE 上报 `HIXL_DEV_REMOTE_FAULT`）。URMA 强序（odr=5）保证本通道先前已发布写**先于信号到达**（release 语义）；
- **SignalWait**：本端自旋轮询 `*flag == expected`；`retryLimit = HIXL_DEV_WAIT_UNLIMITED(0)` 表示无限等待，超限返回 `HIXL_DEV_TIMEOUT`（acquire 侧消费顺序由调用方保证）；
- `flag` 可为本地 GM 地址，也可为 `hixlDevGetPtr` 解析的远端映射窗口内地址（UBMem 直访轮询，零 API 开销路径）；
- 初值/信号值协议由上层约定（如初值 0、信号值递增 seq）。

### 5.7 控制与状态查询

| 接口 | 签名 | 语义 |
|---|---|---|
| hixlDevQueryOutstanding | `(ch, __gm__ uint32_t* outstanding)` | 非阻塞查询在飞 WQE 数（sqHead−cqTail），对齐 nixlGpuGetXferStatus，用于流水化 post→query→drain |
| hixlDevQueryChannelInfo | `(ch, __gm__ HixlDevChannelInfo* info)` | 只读快照：sqDepth/cqDepth/remoteBufCnt/maxBatchCnt/maxInlineLen |
| hixlDevQueryError | `(ch, __gm__ HixlDevErrorInfo* err)` | 最近一次 CQE 错误详情（status/substatus/wqeIdx）；无未读错误时 err 置零 |
| hixlDevLock / Unlock | `(ch)`（**仅 SIMD**） | 跨 AI Core 通道互斥（对齐 hcomm Lock/Unlock）；多核共享通道且未按核分片时，所有通道状态更新必须持锁 |

查询类输出指针一律 `__gm__` 限定（结果驻留本端 GM，调用方预置缓冲）——SIMT 空间无 UB 栈，纯指针无法落地；两个空间统一遵守 3.4 节"不使用未限定指针"约定。

### 5.8 远端内存映射

```cpp
__gm__ uint64_t* hixlDevGetPtr(HixlDevChannel ch, uint32_t remoteIdx);
```

- 解析**远端内存映射表**第 remoteIdx 项的 GM 指针——只要求是建链时映射的远端注册内存，**不要求对称窗口**；
- 越界 / P0 不支持 / 句柄失效返回 `nullptr`；
- **UBMem 后端主接口**：返回映射窗口 GM 指针后支持两种访问模式——SIMT 直写地址（标量 load/store，零 WQE 零 doorbell）与 MTE DataCopy（大块搬移，asc-comm `ubmem_data_copy` 实码先例，MTE 同步由调用方自管）；并可与 SignalWait 组合做直访轮询同步（零 API 开销路径）。

### 5.9 原子操作（URMA 后端）

```cpp
uint32_t hixlDevAtomicFAA(HixlDevChannel ch, uint64_t dst, uint64_t fetch,
                          uint64_t addVal, uint32_t len, uint64_t flags = 0);
uint32_t hixlDevAtomicCAS(HixlDevChannel ch, uint64_t dst, uint64_t fetch,
                          uint64_t compareVal, uint64_t swapVal, uint32_t len, uint64_t flags = 0);
```

| 参数 | 约束 | 说明 |
|---|---|---|
| dst | 远端注册内存内 | 原子操作目的地址 |
| fetch | 本端 GM 地址（GM_ADDR 语义） | 旧值回写地址 |
| addVal / compareVal / swapVal | 按 len 低字节有效，小端存放 | 以值代指针（对齐 hcomm 模板 T 语义） |
| len | `4 / 8`（≤ `HIXL_DEV_ATOMIC_MAX_LEN`；对应 int32/uint32/int64/uint64） | 违规返回 `HIXL_DEV_ALIGN` |
| flags | 仅支持 `HIXL_DEV_FLAG_DEFER` | |

- **AtomicFAA**：对远端 dst 原子加 addVal，旧值写回本端 fetch（对齐 hcomm AtomicFAA；URMA 后端 FAA 双基本块 WQE）；
- **AtomicCAS**：远端 dst 值等于 compareVal 时写入 swapVal，旧值写回本端 fetch（对齐 hcomm AtomicCAS）；
- 原子性由 URMA 引擎保证；**仅 URMA 后端支持**，其余后端返回 `HIXL_DEV_NOT_SUPPORT`（见 3.7）。

### 5.10 写归约（URMA 后端，仅 SIMD）

```cpp
uint32_t hixlDevWriteReduce(HixlDevChannel ch, uint64_t dst, uint64_t src,
                            uint32_t len, HixlDevReduceOp op, HixlDevReduceType type, uint64_t flags = 0);
```

| 参数 | 约束 | 说明 |
|---|---|---|
| dst | 远端注册内存内 | 归约目的地址 |
| src | 本端 GM 地址（GM_ADDR 语义） | 源数据 |
| len | 须为 type 对应元素大小的整数倍 | 违规返回 `HIXL_DEV_INVAL` |
| op | `HixlDevReduceOp`：SUM / MAX / MIN | 对齐 hcomm WriteReduceNbi 的 reduceOp |
| type | `HixlDevReduceType`：INT8/INT16/INT32/UINT32/FP16/FP32/BF16 | 对齐 hcomm WriteReduceNbi 模板 T 的取值域 |
| flags | 仅支持 `HIXL_DEV_FLAG_DEFER` | |

- 语义：本端 src 数据单边写到远端 dst 并按 op 就地归约（URMA 编码为 WRITE + UDF_FLAG + reduceDataType/Opcode）；
- **仅 URMA 后端支持**（RoCE NDA / UBMem 返回 `HIXL_DEV_NOT_SUPPORT`）；**SIMT 路径不提供本接口**（对齐 hcomm_simt.h）。

---

## 6. asc-comm 兼容映射表

| hixl Device API | asc-comm hcomm 对应 | 兼容性说明 |
|---|---|---|
| `HIXL_DEV_FLAG_DEFER` | 模板参 `commit = false` | 语义一致：入队不提交，停 SQ 直至后续提交 doorbell PI 覆盖带出 |
| `hixlDevCommit(ch)` | `Commit(channel)` | 一次 doorbell 带出全部 DEFER WQE、不产生额外 WQE；hcomm 为模板参 `pipe`，hixl 收敛为无参 |
| `hixlDevPutList/GetList` | `MakeBatchHandle` + `WriteNbi/ReadNbi(batchHandle,...)` + `BatchCommit` | 批句柄以描述符列表隐式承载；UB 整批组装 + 单次 doorbell 发布为 primitives 内部优化；**批量原子性语义一致** |
| `hixlDevGather/Scatter` | —（无直接对应） | PutList/GetList 的 base+offset 特化，一次 token 解析 |
| `hixlDevPutImm` | `WriteValueNbi`（URMA_INLINE_CFG） | 值内联 WQE；hixl 以 `(value, len∈{1,2,4,8})` 替代模板参 T |
| `hixlDevAtomicFAA / AtomicCAS` | `AtomicFAA / AtomicCAS` | 语义一致；hixl 以 `(value, len∈{4,8})` 替代模板参 T；仅 URMA 后端 |
| `hixlDevWriteReduce` | `WriteReduceNbi` | 语义一致；hixl 以 `(op, type)` 枚举替代模板参 T/reduceOp；仅 URMA、仅 SIMD |
| `hixlDevSignalPut` | `WriteWithNotifyNbi` | hixl 不写对端 notify 队列/notify 记录，仅强序写约定 flag 地址 |
| `hixlDevSignalWait` | —（用户侧轮询） | 本端自旋，配合 GetPtr 可零 API 开销 |
| `hixlDevDrain(ch)` | `Drain(channel)` | 阻塞排空语义一致；hcomm 批句柄版 `Drain(batchHandle)` 由 `Drain(ch)` 统一承载 |
| `hixlDevQueryOutstanding` | `nixlGpuGetXferStatus`（nixl） | 非阻塞完成查询 |
| `hixlDevLock/Unlock` | `Lock/Unlock` | 跨 AI Core 通道互斥；仅 SIMD |
| `hixlDevGetPtr` | `RemoteBufferAddr` | hixl 只要求远端注册内存、**不要求对称窗口** |
| SIMT 无 Commit / Lock | `hcomm_simt.h` 无 Commit / Lock | 一致：DEFER 由后续提交带出；单 lane 私有模型 |
| SQ 满内部重试 + 超限报错 | hcomm_simt.h note（poll CQE 释放 SQ 后重试，超限 -1 不改 SQ head） | 语义一致，hixl 返回 `HIXL_DEV_BUSY` |

---

## 7. 使用示例

### 7.1 基础单边写 + 排空（SIMD）

```cpp
#include "hixl/aiv/hixl_dev_api.h"

using namespace hixl::aiv;

__aicore__ inline void PushKVBlock(HixlDevChannel ch, uint64_t remoteKvAddr,
                                   uint64_t localKv, uint32_t bytes)
{
    uint32_t st = hixlDevPut(ch, remoteKvAddr, localKv, bytes);   // 立即提交；localKv 为本端 GM 地址
    if (st != HIXL_DEV_OK) { /* INVAL/ALIGN: 修参; BUSY: 重试 */ }
    hixlDevDrain(ch);                                             // 阻塞排空
}
```

### 7.2 稀疏访存：按块索引离散拉取 KV Cache（gather）

```cpp
// 远端 KV Cache 池基址 remoteKvBase（建链时映射的注册内存），
// 本端 blocks[] 记录目标块号，块大小 blockSize。
__aicore__ inline void PullKvBlocks(HixlDevChannel ch, uint64_t remoteKvBase,
                                    __gm__ const uint32_t* blockIdx, uint32_t cnt,
                                    uint32_t blockSize, uint64_t localBuf)
{
    // offsets[i] = blockIdx[i] * blockSize（offsets 驻留本端 GM，先在 GM 内构造）
    // hixlDevGather(ch, localBuf, remoteKvBase, offsets, cnt, blockSize);
    // → 一次 token 解析、cnt 条 WQE、一次 doorbell
    hixlDevDrain(ch);
}
```

对称地，结果按槽位离散写回用 `hixlDevScatter`。

### 7.3 批量 + 攒批提交（DEFER + Commit）

```cpp
__aicore__ inline void BatchPublish(HixlDevChannel ch, __gm__ HixlDevXferDesc* descs, uint32_t n)
{
    // 填充 descs[i] = { remote_i, local_i, len_i, 0 }（descs 驻留本端 GM）
    uint32_t st = hixlDevPutList(ch, descs, n, HIXL_DEV_FLAG_DEFER); // 整批入队、不敲 doorbell
    if (st == HIXL_DEV_BUSY) { /* 整批未发布，稍后重试 */ }

    // ... 期间继续计算/继续 DEFER 发图 ...

    hixlDevCommit(ch);   // 一次 doorbell 带出全部积攒 WQE（N 条 WQE 一次发布）
    hixlDevDrain(ch);
}
```

### 7.4 立即数 + 信号完成同步

```cpp
// 约定：对端 flagAddr 初值 0，信号值为递增 seq。
__aicore__ inline void WriteThenSignal(HixlDevChannel ch, uint64_t remoteData,
                                       uint64_t localData, uint32_t bytes,
                                       uint64_t remoteFlag, uint64_t seq,
                                       __gm__ volatile uint64_t* localFlag)
{
    hixlDevPut(ch, remoteData, localData, bytes);      // 数据（立即提交；localData 为本端 GM 地址）
    hixlDevSignalPut(ch, remoteFlag, seq);             // 信号（强序：数据先于信号到达）

    // 对端视角：SignalWait(localFlag, seq) 命中后即可安全消费 remoteData
    if (hixlDevSignalWait(localFlag, seq, 1000000) == HIXL_DEV_TIMEOUT) {
        // 对端超时未回信号：检查对端进度或放大重试
    }
}
```

### 7.5 流水化提交（post → query → drain）

```cpp
__aicore__ inline void PipelinedTransfer(HixlDevChannel ch, __gm__ HixlDevXferDesc* descs, uint32_t n,
                                         __gm__ uint32_t* outstandingBuf)
{
    hixlDevPutList(ch, descs, n);                      // 批 1 立即发布

    hixlDevQueryOutstanding(ch, outstandingBuf);       // 非阻塞：可先做本地计算
    while (*outstandingBuf > 0) { hixlDevQueryOutstanding(ch, outstandingBuf); }

    hixlDevDrain(ch);                                  // 或直接阻塞排空
}
```

### 7.6 SIMT 单 lane 批量（无 Commit）

```cpp
#include "hixl/aiv/hixl_dev_simt.h"

using namespace hixl::aiv::simt;

__simt_callee__ inline void SimtBatch(HixlDevChannel ch, __gm__ HixlDevXferDesc* descs,
                                      uint32_t n, uint32_t laneId)
{
    if (laneId == 0) {                                 // 通道由单 lane 驱动
        hixlDevPutList(ch, descs, n);                  // 整批一条 DWQE 发布（立即提交）
        hixlDevDrain(ch);                              // 同 lane 排空
    }
    // 注意：一批 DEFER 任务必须由同一 lane 全部发出并以立即提交收尾；
    // 本路径无 hixlDevCommit。
}
```

### 7.7 多核共享通道（Lock/Unlock，仅 SIMD）

```cpp
__aicore__ inline void SharedChannelPost(HixlDevChannel ch, uint64_t dst, uint64_t src, uint32_t len)
{
    hixlDevLock(ch);                       // 跨核互斥（或改为按核分片避免锁竞争）
    hixlDevPut(ch, dst, src, len);         // src 为本端 GM 地址
    hixlDevUnlock(ch);                     // 由持锁核冲刷并释放
}
```

---

## 8. 与架构设计文档的一致性说明

本规范为《HIXL_AIV直驱Engine_架构设计文档》5.2 节 Device API 的完整展开，两处演进需回写知悉：

1. 架构文档 5.2 "明确不提供"表中的 **MakeBatchHandle / BatchCommit**：批量能力以 `hixlDevPutList/GetList`（描述符列表 + 内建整批原子发布）形态回归，不再暴露批句柄概念；
2. **WriteWithNotify**：以 `hixlDevSignalPut`（强序写约定 flag 地址）+ `hixlDevSignalWait` 形态回归，仍不引入对端 notify 队列概念；
3. **v1.1 增补（2026-09-11）**：补齐 `hixlDevAtomicFAA/AtomicCAS` 与 `hixlDevWriteReduce`（对 asc-comm hcomm 的功能覆盖收敛为全集，仅 Fence 除外——由 URMA 强序 odr=5 承载）；新增协议后端支持矩阵（3.7），明确 URMA（scalar/SIMT 双模式）、UBMem（SIMT 直写地址 / MTE DataCopy 双模式）、RoCE NDA 三后端的接口支持域；通道句柄导出机制修正为"随算子 scalar 参数下发、与 AICPU 一致、不设独立接口"。

交付状态：本目录头文件为**契约冻结稿**（完整签名 + 契约注释，可作 code review 基线；v1.1 含原子/归约契约）；`__aicore__ inline / __simt_callee__ inline` 函数体随 primitives/aiv（架构文档 11 章里程碑 P2）交付，届时按 asc-comm `hcomm.h → hcomm_impl.h` 的 `HIXL_INCLUDE_INTERNAL_HEADERS` 保护宏模式内联实现。
