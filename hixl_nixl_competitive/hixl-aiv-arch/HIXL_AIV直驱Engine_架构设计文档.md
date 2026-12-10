# HIXL AIV 直驱 URMA Engine 架构设计文档

> 版本：v1.1（草案，v1.1 增补：channel 指针机制修正、多协议后端（UBMem/RoCE NDA）、原子/写归约补齐、全链路流程总览、存储介质扩展预留、技术对比分析）
> 依据：`hixl-aiv-arch` 4+1 视图（逻辑/开发/进程/物理/场景）、`m:\commlib\hixl` 现网代码、`m:\commlib\asc-comm` AIV 直驱实现、`m:\commlib\nixl` backend 设计方案、`m:\commlib\shmem` 对称内存机制（技术对比输入）。
> 核心决策：**新建第四个 Engine（AivEngine）**，与 HixlEngine / CommEngine / FabricMemEngine 平级；控制面复用既有 CS 组件，数据面由 AIV 算子直驱 URMA；为 UBMem 与 CCU URMA 能力预留扩展空间。

---

## 目录

1. [引言](#1-引言)
2. [系统总体架构](#2-系统总体架构)
3. [核心模块划分](#3-核心模块划分)
4. [关键技术路径](#4-关键技术路径)
5. [接口定义规范](#5-接口定义规范)
6. [数据流转流程](#6-数据流转流程)
7. [性能指标要求](#7-性能指标要求)
8. [兼容性设计](#8-兼容性设计)
9. [扩展性考虑](#9-扩展性考虑)
10. [安全策略](#10-安全策略)
11. [实施步骤与里程碑计划](#11-实施步骤与里程碑计划)
12. [风险与开放问题](#12-风险与开放问题)
13. [技术对比分析](#13-技术对比分析)
- [附录A：与 4+1 视图的映射](#附录a与-41-视图的映射)
- [附录B：参考实现文件索引](#附录b参考实现文件索引)

---

## 1. 引言

### 1.1 背景与动机

hixl 当前的数据面存在三条路径：

| 路径 | 驱动者 | 特征 |
|---|---|---|
| AICPU 驱动 URMA | AICPU 算子（batch_get/put）经 slot stream 下发 | 占 AICPU，经 ACL launch，链路长 |
| CPU 驱动 URMA | host 线程 ReadNbi/WriteNbi | 占 host CPU，数据面有 host 介入 |
| FabricMem | 超节点共享内存服务 | 独立资源模型 |

对 A5/Atlas 950 上的 LLM 训推场景（KV Cache 搬移、PD 分离），**通信若能嵌入计算算子内联执行**（AIV Vector Core 在 kernel 内直接构造 URMA WQE 写 SQ、敲 doorbell），可消除 host 介入与 ACL launch 开销，实现微秒级提交延迟与通算融合。asc-comm 仓已在 `platform_v310`（`__NPU_ARCH__ == 3510`）实现该机制的完整内核侧原语，本设计将其引入 hixl 的 engine 体系。

### 1.2 目标

1. **实现 AIV 直驱 URMA 能力**：以 host 进程作为管理面（建链/内存注册/句柄导出），AIV 算子作为数据面（kernel 内直驱 WQE）。
2. **为 device kernel API 做好技术准备**：定义 `hixl_dev_api.h` 头文件契约，使后续任何用户算子可经标准设备 API 使用直驱能力。
3. **支持多协议直驱并预留 CCU 扩展**：Device API 契约统一承载三类协议后端——**URMA（scalar/SIMD 与 SIMT 双模式）、UBMem（SIMT 直写地址与 MTE DataCopy 双模式，节点内 IPC）、RoCE NDA（AIV 直驱 RoCE 直访，scale-out）**；CCU（计算通信单元 URMA）后续以并行后端接入，不改动既有架构。
4. **符合 hixl engine 设计规范**：AivEngine 实现 `Engine` 基类 14 个纯虚接口，经 `EngineFactory` 统一选择，与既有三引擎平级共存。

### 1.3 范围与非目标

**范围内**：AivEngine 的 engine 选择与判定、控制面组件复用方式、直驱后端抽象（URMA/UBMem/RoCE NDA）、Host/Device API 契约、数据面执行路径、全链路流程（初始化/上下文/任务下发/设备执行）、与 asc-comm/shmem/nixl 的技术对比、CCU 扩展点设计、里程碑计划。

**非目标**：
- 不改动 hixl.h 既有 17 个 API 的语义（亦不新增独立公共 API——channel 指针经算子参数下发，见 4.1/5.1）；
- 不实现集合通信（AllReduce 等，属 hcomm/HCCL 职责）；
- P0–P3 阶段 CCU 仅冻结接口与扩展点（URMA 主线先行，UBMem/RoCE NDA 按第 11 章里程碑接入）。

### 1.4 术语

| 术语 | 含义 |
|---|---|
| AIV | AI Vector Core，向量核，Ascend C 算子的执行载体之一 |
| URMA | Unified Remote Memory Access，统一远端内存访问引擎 |
| WQE/CQE | Work Queue Element / Completion Queue Element（64B WQEBB） |
| doorbell | 队列生产者索引发布寄存器（dbVa，MMIO 写） |
| ChannelEntity | 驻留 GM 的通道实体（256B），含远端 MR 表、SQ/CQ 上下文、游标 |
| slab | HBM 中承载 WQ/CQ/IPC 窗口的实体区 |
| jetty | URMA 的通信端点对象（含 token） |
| UBC_CTP | UB 经 CTP 互通的协议（`COMM_PROTOCOL_UBC_CTP`），底层即 URMA |
| token | 远端内存授权标识（tokenId + tokenValue），单边写寻址要素 |

---

## 2. 系统总体架构

### 2.1 总体架构图

```mermaid
flowchart TB
    subgraph HOST["Host 进程（管理面 · AivEngine）"]
        direction TB
        UAPI["用户代码<br/>训练/推理脚本"]
        HAPI["hixl Host API<br/>Init · RegMem · Connect（复用 · 零新增公共 API）"]
        FACT["EngineFactory<br/>判定链新增 EnableAivDirect"]
        AIVE["AivEngine（第四引擎）<br/>Engine 14 纯虚接口"]
        CS["CS 控制面组件（复用）<br/>EndpointGenerator/Matcher<br/>HixlCSServer/Client"]
        MS["HixlMemStore<br/>注册 · 鉴权 · VA 换算"]
        CHM["AivChannelManager<br/>COMM_ENGINE_AIV 通道管理"]
        EXP["channel 指针导出（内部路径）<br/>ChannelEntity HBM 地址<br/>随算子 scalar 参数下发"]
    end

    subgraph HCOMM["hcomm 资源层（已建/复用）"]
        CH["channels/aiv<br/>urma / ub_mem channel"]
        UP["unified_platform<br/>urma_direct · dev_ub_conn"]
        ENT["pkg_inc · ChannelEntity 定义"]
    end

    subgraph DEV["Device 侧 · AIV Kernel（新建）"]
        KERN["用户 AIV Kernel<br/>Ascend C 算子 · 通算融合"]
        DAPI["Device API<br/>hixl_dev_api.h / hixl_dev_simt.h"]
        PRIM["primitives/aiv<br/>WQE 组装 · CQE 处理"]
    end

    subgraph HW["NPU 硬件（scale-up URMA/UBMem 承载；scale-out RoCE NDA 承载，两分层路径独立）"]
        UDMA["UDMA 引擎<br/>SQ · CQ · doorbell"]
        SLAB["HBM slab<br/>WQ · CQ · 远端映射表"]
        NET["UB 网络（scale-up · URMA/UBMem 承载）<br/>RoCE 网络（scale-out · NDA 后端）"]
        PEER["对端 NPU<br/>token 寻址 · 远端映射"]
    end

    UAPI --> HAPI
    HAPI --> FACT --> AIVE
    AIVE --> CS
    CS --> MS
    AIVE --> CHM
    CHM --> CH
    CH --> UP
    CH --> ENT
    CHM --> EXP
    EXP -.句柄下发.-> KERN
    KERN --> DAPI
    DAPI --> PRIM
    PRIM -->|"写 WQE + 敲 doorbell"| UDMA
    PRIM -->|"CQE 轮询"| SLAB
    UDMA --> SLAB
    UDMA -->|"UB 报文 · 单边写 token+rmtEid"| NET
    NET --> PEER
    MS --> CHM
```

### 2.2 设计原则

1. **管理面在 host，数据面零 host 介入**：建链、注册、鉴权全部在 host 进程完成；数据传输期间 host 不出现在关键路径上。
2. **控制面复用，语义不变**：RegMem/Connect/matcher/ MemStore 全部复用既有 CS 组件，对用户而言建链体验与 HixlEngine 一致。
3. **channel 指针直通，不设独立获取接口**：`GetDeviceChannelHandle` 不作为独立 Host API——AivEngine 建链后解析 ChannelEntity 在 HBM 上的 device 指针（channel 指针形式），经算子 scalar 参数（kernel args）随 launch 下发，**机制与 AICPU 数据面完全一致**（hixl `HixlOneSideOpParam.channel` 同款通道，见 4.1/5.1）；kernel 只读消费，无额外翻译层。
4. **单边语义**：全部通信为单边 READ/WRITE（+可选完成通知），无集合通信、无排序保证（与 nixl 语义对齐）。
5. **后端可插拔**：直驱能力抽象为 DirectBackend 接口，URMA/UBMem/RoCE NDA/CCU 是四个并行实现，engine 层不感知差异。
6. **网络分层**：URMA / UBMem 直驱覆盖 **scale-up 域**（超节点内 UB 互联）；**scale-out** 跨节点由 RoCE NDA 后端承载（AIV 直驱 RoCE 直访，与 URMA 共享同一 Device API 契约，见 4.5）——两个网络分层的直驱路径相互独立，互不越层。

### 2.3 Engine 选择：AivEngine 在判定链中的位置

沿用 `EngineFactory::CreateEngine` 短路式判定链（先命中先得、进程级单选），新增第 0 位判定：

| 序 | 判定条件 | 选中 Engine | 依据 |
|---|---|---|---|
| **0（新增）** | `EnableAivDirect == true` | **AivEngine** | 配置开关（HIXL_AIV_DIRECT_ENABLE） |
| 1 | `EnableFabricMem == true` | FabricMemEngine | 配置开关 |
| 2 | `LocalCommRes.version == "1.3"` | HixlEngine (hixl_cs) | 配置（JSON 版本号） |
| 3 | `LocalCommRes` 非空但版本≠1.3 | CommEngine | 配置（老版本兜底） |
| 4 | `protocol_desc` 已配置 | HixlEngine | 配置 |
| 5 | `SocType == kV5`（A5） | HixlEngine | 硬件代际 |
| 6 | 都不命中 | CommEngine | 最终兜底 |

规则说明：
- **置于 FabricMem 之前**：AIV 直驱与超节点内存池化是互斥资源模型（显式声明的单选能力优先于可兜底能力）；
- **互斥校验**：`EnableAivDirect` 与 `EnableFabricMem` 同时为 true 时返回 `INVALID_PARAM` 并给出明确错误日志（fail-fast，不静默选择）；
- **配置解析**：`HixlOptions::ParseAivDirectOptions`（参照 `ParseFabricMemOptions` 模式），支持环境变量 `HIXL_AIV_DIRECT_ENABLE` 与 JSON 配置双入口；
- **代际保护**：初始化时校验 `SocType` 支持性（仅 A5/Atlas 950，`__NPU_ARCH__ == 3510`）与 CANN ≥ 7.0，不满足则 `Initialize` 返回 `NOT_SUPPORT`（保持 engine 创建成功、能力查询失败的既有模式，参照 channel 层 NOT_SUPPORT 返回约定）。

### 2.4 与既有三引擎的关系

| 维度 | HixlEngine | CommEngine | FabricMemEngine | **AivEngine（新）** |
|---|---|---|---|---|
| 资源模型 | UB/URMA 新栈 | ADXL 老栈 | 超节点共享内存 | **AIV 通道 + slab 实体** |
| 数据面执行者 | AICPU / host CPU | ADXL 内部 | FabricMemTransferService | **AIV kernel 直驱** |
| host 数据面介入 | launch / Nbi 调用 | ADXL 内部 | 服务调用 | **零** |
| 控制面 | 自有 CS | 委托 AdxlInnerEngine | FabricMemControl | **复用 CS 组件（委托）** |
| 典型场景 | 通用传输 | 兼容兜底 | 超节点 | **微批/低延迟、通算融合** |

AivEngine 的形态与 CommEngine 类似：**薄控制面包装 + 委托既有组件**——控制面委托 CS 层（EndpointGenerator/Matcher/HixlCSServer/Client/MemStore），数据面新增 AivChannelManager 与直驱后端。

---

## 3. 核心模块划分

### 3.1 模块清单与归属

```mermaid
flowchart LR
    subgraph HIXL["hixl 仓（复用 + 新增）"]
        A1["include/hixl<br/>hixl.h · types（复用）"]
        A2["src/hixl/engine<br/>aiv_engine.h/.cc（新增）"]
        A3["src/hixl/cs<br/>cs_client 句柄导出（扩展）"]
        A4["src/hixl/aiv<br/>aiv_channel_manager（新增）"]
        A5["include/hixl/aiv<br/>hixl_dev_api.h · hixl_dev_simt.h（新增）"]
        A6["src/ops<br/>batch 算子 · AICPU 参照（复用）"]
    end
    subgraph HCOMM["hcomm 仓 · 已建设施（复用）"]
        B1["channels/aiv<br/>urma / ub_mem channel"]
        B2["unified_platform<br/>urma_direct · dev_ub_conn"]
        B3["pkg_inc<br/>ChannelEntity 定义"]
        B4["framework/aiv<br/>aiv_ins · aiv_mc2"]
    end
    subgraph NEW["新建 · AIV kernel 执行体"]
        C1["primitives/aiv<br/>WQE 组装 · CQE 处理"]
    end
    A2 --> A4
    A4 --> B1
    B1 --> B2
    B1 --> B3
    A5 --> C1
    A6 -.模式参照.-> C1
    C1 --> B4
```

### 3.2 模块职责

#### 3.2.1 AivEngine（`src/hixl/engine/aiv_engine.h/.cc`，新增）

Engine 基类 14 个纯虚接口的实现与职责映射：

| Engine 接口 | AivEngine 实现 | 说明 |
|---|---|---|
| Initialize / Finalize | 解析 AivDirect 配置 → 校验代际/CANN → 初始化 AivChannelManager | 能力不支持时返回 NOT_SUPPORT |
| RegisterMem / DeregisterMem | 委托 CS 层 RegMemLocked 逻辑（含 UBOE/UBG 的 `aclrtHostRegister(MAPPED)` VA 换算） | 复用 HixlMemStore 登记 |
| Connect / Disconnect (+Async) | 委托 EndpointMatcher 建链，但 channel 引擎固定为 `COMM_ENGINE_AIV` | 见 4.1 |
| TransferSync / TransferAsync | **Fallback 路径**：委托 host 敲 DB（ReadNbi/WriteNbiOnThread）或 AICPU 算子 | 保底兼容，用户不写 kernel 也能用 |
| GetTransferStatus (+批量) | host flag / notify 轮询（复用） | Fallback 路径的完成语义 |
| SendNotify / GetNotifies | 委托 hcomm notify；直驱路径同步经单边写对端 flag 在 kernel 内完成 | |
| GetCapability | 声明能力集（见 3.2.4） | |

#### 3.2.2 AivChannelManager（`src/hixl/aiv/aiv_channel_manager.h/.cc`，新增）

- 按对端管理 AIV 通道生命周期：`COMM_ENGINE_AIV` channel 获取（对应 asc-comm 的 `HcclChannelAcquire(COMM_ENGINE_AIV)` 语义）；
- 维护 ChannelEntity slab 的分配/回收（WQ/CQ/IPC 窗口）；
- **channel 指针导出（内部路径，不设独立公共 API）**：Connect 完成后解析 ChannelEntity 在 HBM slab 上的 device 指针并登记；上层 launch 直驱算子时，该 channel 指针（uint64_t，HBM 地址）随算子 scalar 参数下发——**机制与 AICPU 数据面一致**（对齐 hixl `HixlOneSideOpParam.channel` 经 `aclrtKernelArgsAppend` 下发的既有通道）；
- 通道健康监控与 Abort（doorbell 超时、CQE 错误码上抛）。

#### 3.2.3 直驱后端抽象 DirectBackend（`src/hixl/aiv/direct_backend.h`，新增）

借鉴 nixl 能力分组驱动的 backend 契约（`supportsRemote/supportsLocal/supportsNotif/getSupportedMems` 模式）：

```cpp
// 逻辑示意（实际以 .h 为准）
enum class DirectBackendType : uint32_t { URMA = 0, UBMEM = 1, CCU = 2 };

class DirectBackend {
 public:
  virtual DirectBackendType Type() const = 0;
  virtual bool SupportsRemote() const = 0;   // 跨节点
  virtual bool SupportsLocal() const = 0;    // 节点内 IPC
  virtual bool SupportsNotif() const = 0;    // 完成通知
  // host 侧资源准备：内存注册到该后端、通道上下文入 slab
  virtual Status PrepareChannel(ChannelCtx &) = 0;
  virtual Status ReleaseChannel(ChannelCtx &) = 0;
  // 设备侧执行体选择（kernel 链接的 primitives 特化）
  virtual DeviceExecEntry *DeviceEntry() const = 0;
};
```

- **P0–P3 仅实现 UrmaBackend**；
- UbMemBackend / CcuBackend 为预留接口（见第 9 章），不提供空实现以外的任何代码。

#### 3.2.4 能力声明（Capability）

AivEngine `GetCapability` 返回（对齐 nixl 能力分组思想，同时供 endpoint matcher 参与路由决策）：

| 能力项 | 值 |
|---|---|
| supportsRemote | true（UBOE/UBG/UB CTP 跨节点单边读写） |
| supportsLocal | true（节点内 IPC 直访，UBMem 后端接入后生效，P0 为 false） |
| supportsNotif | true（单边写对端 flag 承载完成通知语义，无独立 notify API） |
| getSupportedMems | HBM（device 内存）+ host 锁页内存（经 host-register 映射） |
| supportsDirectDrive | **true（独有）**：句柄可导出给 kernel 直驱 |
| 发起层级 | THREAD / BLOCK / GRID（AIV 按 block 组织，对齐 nixl gpu_level_t 粒度模型） |

#### 3.2.5 primitives/aiv（新建，device 侧执行体）

- **WQE 组装**：SQE 48B 位域（opcode/flag/tokenEn/rmtJettyType/owner/远端四元组 tpId+tokenId+tokenValue+rmtEidL/H+64 位地址拆 L/H）+ SGE 16B（len + 本地 GM va）；WRITE_WITH_REDUCE 编码为 WRITE + UDF_FLAG + reduceDataType/Opcode；
- **CQE 处理**：owner 位翻转判有效（依赖 sqDepth/cqDepth 为 2 的幂）、status/substatus 错误码、CQ tail 回写 doorbell；
- **doorbell 敲击**：双模式——SIMD（`st_dev` 标量寄存器写 PI）与 SIMT（128B DWQE 窗口整拷 + `asc_threadfence` + cache line 失效）；
- **驱动模式互斥**：同一通道只能被 SIMD 或 SIMT 之一驱动（asc-comm 既有约束）；
- **并发控制**：多 AI Core 共享 WQ 时按核分片或 Lock/Unlock 保护；WQ head/tail 由 AIV 自维护。

#### 3.2.6 Device API（`include/hixl/aiv/hixl_dev_api.h` + `hixl_dev_simt.h`，新增）

仅头文件、零链接依赖（kernel 侧 include 即用），详见第 5 章。

**双执行空间分离**（对齐 asc-comm hcomm 的 `hcomm.h` / `hcomm_simt.h` 模式）：
- `hixl_dev_api.h`——SIMD（scalar 标量直驱）/AICORE 路径：`__aicore__ inline`，namespace `hixl::aiv`，暴露基础读写 / 批量 / 稀疏 / Commit / Drain / 立即数 / 信号 / 原子（AtomicFAA/AtomicCAS）/ 写归约（WriteReduce，SIMD 独有）/ 状态查询 / Lock·Unlock / GetPtr 全集；
- `hixl_dev_simt.h`——SIMT 路径：`__simt_callee__ inline`，namespace `hixl::aiv::simt`，同名单边原语全集，**不设 Commit / Lock·Unlock / WriteReduce**（DEFER 任务由后续立即提交任务的 doorbell PI 一并带出）。

协议承载：同一 Device API 契约由 URMA（scalar/SIMT 双模式）、UBMem（SIMT 直写地址 / MTE DataCopy 双模式，经 GetPtr）、RoCE NDA 三后端承载，接口签名不随后端变化，不支持组合返回 NOT_SUPPORT（支持矩阵见 Device API 设计规范 3.7）。

两个执行空间的函数体不能共享（`__simt_callee__` 不可调用 `__aicore__`，SIMT 无 LocalTensor / pipe 同步原语），故双头各自携带实现、经 `HIXL_INCLUDE_INTERNAL_HEADERS` 保护宏隔离内部头。目标硬件 Ascend 950（A5，`__NPU_ARCH__ == 3510`），设备侧统一 `.h`（`.cuh` 是 CUDA 惯例，仅 nixl GPU 侧适用），写法参照 `hcomm_simt_utils.h` / `hcomm_aiv_urma.h`。**SIMT 约束**（对齐 hcomm_simt.h）：每个接口由单 lane 调用，句柄为 lane 私有状态；同一通道不得被 SIMD 与 SIMT 双路径混驱（两者队列游标存放位置不同）。

### 3.3 编译构建与工具链（ccec 混合编译，新增）

#### 3.3.1 现状：hixl 编译链两段式，均不含 ccec

| 段 | 编译链 | 产物 |
|---|---|---|
| host 库 | 根 CMake + GCC（aarch64 交叉编译） | libhixl 等 host .so |
| AICPU 算子 | `cmake/device` 独立子工程（`init_cann_project(PRODUCT_SIDE "device")`），GCC 交叉编译 | `cann_hixl_kernel.so` + json（安装至 `opp/built-in/op_impl/aicpu/kernel`） |

AivEngine 引入 AiCore 设备代码（`primitives/aiv` inline 实现头 + 设备测试 kernel）后，现有两段链均无法编译 `__aicore__` / `__simt_callee__` 代码，**必须新增 ccec 编译段**。

#### 3.3.2 参考模式（asc-comm 已验证的 ASC 混合编译）

CANN 工具链提供 **ASC CMake 语言模块**，在同一工程内实现 host（CXX）/ device（ASC→ccec）混合编译。出处：asc-comm `examples/ain/basic_ring/CMakeLists.txt`：

```cmake
set(CMAKE_ASC_ARCHITECTURES "dav-3510" CACHE STRING "NPU architecture")
if(NOT CMAKE_ASC_ARCHITECTURES STREQUAL "dav-3510")
    message(FATAL_ERROR "only supports dav-3510, but got ${CMAKE_ASC_ARCHITECTURES}")
endif()
find_package(ASC REQUIRED)
project(ain_basic_ring_sample LANGUAGES ASC CXX)      # 混合语言工程
set_source_files_properties(basic_ring.asc PROPERTIES LANGUAGE ASC)
add_executable(basic_ring_demo basic_ring.asc)        # .asc 由 ccec 工具链编译
```

CANN 包路径解析优先级链（`CUSTOM_ASCEND_CANN_PACKAGE_PATH` → `ASCEND_CANN_PACKAGE_PATH` → `$ENV{ASCEND_HOME_PATH}` → `$ENV{ASCEND_OPP_PATH}` 推导 → `/usr/local/Ascend/cann`）参考 asc-comm 根 `CMakeLists.txt`；设备头随包分发模式（`asc/include/comm_api/aicore`）参考 hcomm 的发布方式。

#### 3.3.3 hixl 混合编译设计：三段式

新增第三段——`cmake/aiv` 独立子工程（沿用 hixl `cmake/device` 独立子工程先例，不与 host 工程合并）：

| 目标 | 编译链 | 产物 | 变更 |
|---|---|---|---|
| host 库 | CMake + GCC（现状） | host .so | 不变 |
| AICPU 算子 | `cmake/device` + GCC（现状） | AICPU .so | 不变 |
| **AiCore 设备子工程** | `cmake/aiv` + **ASC 语言模块（ccec，dav-3510）** | 设备测试/验门目标 | **新增** |

`cmake/aiv/CMakeLists.txt` 设计要点：

1. **代际校验**：`CMAKE_ASC_ARCHITECTURES = "dav-3510"`，非 3510 直接 `FATAL_ERROR`（对齐 asc-comm 写法）；
2. **混合语言**：`find_package(ASC REQUIRED)` + `project(... LANGUAGES ASC CXX)`——CXX 编 host launcher，ASC（ccec）编 `.asc` kernel；
3. **include 路径**：`${ASCEND_CANN_PACKAGE_PATH}/pkg_inc`、`include`、`${HIXL_DIR}/include/hixl/aiv`（Device API 双头）与 `${HIXL_DIR}/src/hixl/aiv/primitives`（inline 实现头）；
4. **目标清单**：
   - `aiv_primitives_check`（**编译门禁**）：wrapper `.asc` 编译单元强制实例化 primitives/aiv 全部 inline 实现与两个 Device API 头——设备头不在 host 编译链覆盖范围内，必须以 ccec 编译验证防契约漂移（对应风险表 #1）；
   - `hixl_aiv_ut`：设备侧单元测试 kernel（`.asc`）+ host launcher 混合目标，P1 交付；
   - `hixl_aiv_perftest`：性能测试 kernel（Immediate/Delayed/Batch 模式矩阵），P3 交付；
5. **产物与安装**：`include/hixl/aiv/*.h`（common/api/simt）与 `primitives/aiv/*.h` 随包分发至 CANN 包 `include/hixl`（对齐 hcomm 设备头随包发布模式）；测试/性能可执行进 devel 包；
6. **降级路径**：CANN < 7.0 或 ASC 模块探测失败时，子工程跳过（`EXCLUDE_FROM_ALL` + 构建警告），与 8.3 "构建剔除 AivEngine" 一致；host / AICPU 两段不受影响；
7. **CI 门禁**：P0 起 `aiv_primitives_check` 纳入流水线，覆盖 SIMD / SIMT 双头。

#### 3.3.4 编译边界约束

设备头（`__aicore__` / `__simt_callee__` 限定符）**严禁被 host 库或 AICPU 目标 include**（GCC 不识别设备限定符）；反之 host 头不得进入 ASC 编译单元。头文件自包含、零链接依赖的设计（3.2.6 / 第 5 章）与本编译边界互为前提——Device API 头只被 `.asc` 编译单元（用户算子、测试 kernel）消费。

---

## 4. 关键技术路径

### 4.1 建链路径（host 管理面）

```
EndpointGenerator（复用，协议仍按 localCommRes/route_data 生成 UB 系端点）
  → EndpointMatcher（复用，规则序不变：UB组 → HCCS → UBOE → UBG → RoCE）
  → HixlCSClient::Connect（复用：TCP 控制面 · MatchEndpoint/CreateChannel 消息）
  → Endpoint::CreateChannel 分叉：
     [AivEngine] engine = COMM_ENGINE_AIV（新增分支，替代 CPU/AICPU 二选一）
        → HcommProxy::ChannelCreate（hcomm channels/aiv → urma_direct）
        → ChannelEntity 实体写入 HBM slab（WQ/CQ 上下文 + 远端 MR 表 + 游标）
  → channel 指针导出（内部路径，不设独立公共 API）：
     ChannelEntity 的 HBM device 地址经 AivChannelManager 登记后，
     随算子 scalar 参数（kernel args）下发（机制对齐 AICPU，见 5.1）
```

要点：
1. **两端 EID 成对提供**的机制不变（`/proc/ascend_ub` pair_info + `urma_admin show`），本设计不引入新的发现机制；
2. `CreateChannelReq.src` 携带本端 EndpointDesc（含 EID）、`dst_ep_handle` 仍为对端进程内对象指针，语义不变；
3. **AIV 通道与既有通道隔离**：同一对 engine 间可同时存在 AICPU 通道（fallback 用）与 AIV 通道（直驱用），由 AivChannelManager 独立管理。

### 4.2 URMA 直驱路径（device 数据面）

```
kernel 调 hixlDevPut(ch, dst, src, len)
  → HcommFindBufferIdx：在 ChannelEntity 远端 MR 表查 [dst, dst+len) 覆盖的 buffer
     → 取 tokenId / tokenValue（普通接口每次校验远端地址合法性）
  → SQ 余量检查（outstanding + 10 >= sqDepth 时先消费 CQE 释放 SQ）
  → UB 暂存区组装 SQE（48B）+ SGE（16B）
  → Mutex<PIPE_S> 保护位域 RMW → Mutex<PIPE_MTE3> 保护 DataCopy：UB → GM SQ
     （环形队列末尾回绕拆两段拷贝；owner 位按 (curHead & sqDepth) 翻转）
  → 更新 channelEntity->sqHead
  → 默认（无 DEFER）：st_dev(sqHead, dbVa) 敲 doorbell 发布 PI，UDMA 即刻消费；
    DEFER 时由 hixlDevCommit 一次 doorbell 带出全部积攒 WQE
  → 完成回收：hixlDevDrain(ch)（阻塞排空至全部完成；SIMT 侧单 lane 调用）
     CQE owner 翻转判有效 → 校验 status → sqTail=cqe->entryIdx → CQ tail 写 doorbell
```

**攒批机制**（对齐 nixl defer flag，不新增批量公共 API）：
- `hixlDevPut(..., flags = HIXL_DEV_FLAG_DEFER)`：仅组装入队、不敲 doorbell；
- `hixlDevCommit(ch)`：一次 doorbell 带出全部积攒 WQE（N 条 WQE 一次 doorbell）；
- UB 暂存整批组装（参照 asc-comm BatchHandle 的 UB→GM 单次拷贝思路）为 primitives 内部优化，视 P2 perf 需求落地。

### 4.3 完成与同步机制

| 机制 | 用途 | 实现要点 |
|---|---|---|
| hixlDevDrain | 本端阻塞排空已提交任务（对齐 hcomm Drain） | 循环 CQE 至 cqHead 全兑现；重试上限保护 |
| 单边写 flag 同步 | 远端软同步 | 同步值经 hixlDevPut 写对端约定 flag 地址；对端 kernel 轮询 flag（UBMem 路径经 GetPtr 直访轮询） |
| 保序 | 顺序保证 | URMA 强序（odr=5）+ 单通道单 lane 驱动（asc-comm hcomm_simt_utils.h），无独立 fence API |
| host flag（仅 fallback） | TransferAsync 路径 | 复用既有 host_flag/dev_trans_flag 机制 |

**正确性要点**（来自 asc-comm 文档的既有陷阱清单）：
- 全部 `cqe=0` 时 Drain 立即返回不能证明硬件完成——须保证最后一条 `cqe=1` 再 Drain；
- 延迟提交（DEFER）任务由后续立即提交或 hixlDevCommit 的 doorbell PI 一并带出；
- 批量"延迟+最后提交"场景只让最后一次产生 CQE（中间 config.cqe=0）。

### 4.4 UBMem 直驱路径（节点内 IPC，双模式）

```
kernel 调 hixlDevGetPtr(remoteIdx)（远端内存映射表索引，不限对称窗口）
  → 返回映射窗口的 GM 指针
  → 模式 A（SIMT 直写地址）：标量 load/store 直接访问映射地址（零 WQE、零 doorbell，访存即通信）
      —— 适合小粒度状态/flag/同步值访问；
  → 模式 B（MTE DataCopy）：对映射窗口地址发起 MTE 搬移（UB 暂存 ↔ 映射地址）
      —— 适合大块数据搬移（asc-comm `ubmem_data_copy.asc` 实码先例，MTE 同步由调用方自管）；
  → 同步：对端写完成 flag，本端经映射窗口直访轮询（hixlDevSignalWait 直访轮询，零 API 开销）
```

映射对象为建链时交换的**远端注册内存映射表**（含节点内跨卡 IPC：NPU0 ↔ NPU1 经 UB 总线零拷贝；不要求对称窗口）。**前置条件**：内存经 MemStore 注册鉴权。契约已在 Device API 设计规范 3.7/5.8 冻结（GetPtr 为 UBMem 主接口）；实现按 UbMemBackend 专项接入（第 9/11 章）。

### 4.5 RoCE NDA 直驱路径（scale-out）

AIV 直驱 RoCE 的直访模式（NDA，Native Direct Access），与 asc-comm `hcomm_aiv_roce`（`COMM_PROTOCOL_ROCE`，Ascend 950/1825）同源：

| 维度 | 说明 |
|---|---|
| 操作集 | 仅 WRITE / READ（`HCOMM_ROCE_OP_TYPE`），承载为 hixlDevPut / hixlDevGet；Commit/Drain/Query 类可用 |
| 不支持（返回 `HIXL_DEV_NOT_SUPPORT`） | PutImm、SignalPut/SignalWait、原子、写归约、批量/稀疏列表（对齐 asc-comm RoCE 实码：无 inline、无 notify、无 batch/Lock） |
| 寻址/保护 | rkey/va（`memInfo.roce.rkey/lkey`），无 token/Jetty |
| WQE | RoceWqeEntry（CtrlSeg + TaskSeg[opType/dataLen/rkey/vaRemote] + DataSeg[vaLocal/leKey]） |
| doorbell | 双写：SW doorbell（`st_dev(sqHead) → dbSwVa`）+ HW doorbell（64 位 GetDbValue(qpn, mtuShift)） |
| 完成 | CQE owner/opcode 校验、error syndrome 上报，回写 CQ CI 与 SQ CI |

Device API 签名零改动（地址自描述，token/rkey 解析差异由 primitives 按后端内部处理）；kernel 代码经 RoceBackend 通道即可跨节点直驱，与 URMA 后端共享同一份 Device API 头。

### 4.6 CCU URMA 路径（预留）

CCU（计算通信单元）引擎枚举与 AICPU/AIV 并列。扩展点：
1. DirectBackend 增加 CcuBackend 实现（PrepareChannel 走 CCU 通道上下文）；
2. Device API 不变——CCU 后端的执行入口经 DeviceEntry() 注入，kernel 代码零改动；
3. 传输四段式（prep/post/check/release，见 5.4）在 engine 层不感知后端差异。

### 4.7 Device Kernel API 的技术准备

本设计的以下决定即为"后续引出 device kernel API"铺路：

1. **头文件即接口**：`hixl_dev_api.h` 独立于 host `.h`，kernel 侧仅头文件依赖、零链接——后续任何算子仓库（含第三方）接入只需 include + 传句柄；
2. **句柄不可变快照**：kernel 拿到的 ChannelEntity 是只读快照，host 侧通道重建时句柄失效策略明确（见 10.4）；
3. **错误码独立**：Dev* 返回 uint32_t 错误码（`HIXL_DEV_OK / HIXL_DEV_BUSY / HIXL_DEV_INVAL / ...`），不与 host hixlStatus 混用；
4. **命名空间隔离**：`hixlDev*` 前缀 + `hixl::aiv` 命名空间，为未来 `hixl::ccu` 等平行 API 留位；
5. **极简单边原语集**：与 nixl GPU 侧 `nixl_device.cuh`（nixlPut / nixlGetPtr / nixlGpuGetXferStatus）同构；完成接口对齐 hcomm 的 Drain 阻塞排空语义；SIMD/SIMT 双头分离（见 3.2.6）。

---

## 5. 接口定义规范

### 5.1 Host API（hixl.h，零新增）

**hixl.h 既有 17 个 API 零改动、零新增**。device 直驱的 URMA channel 获取**不设计为独立接口**，采用 channel 指针形式（ChannelEntity 在 HBM 上的 device 地址）提供，下发机制与 AICPU 数据面保持一致：

```text
AICPU 既有机制（复用形态）：
  Connect → client_channel_handle_（uint64）
    → 填入 HixlOneSideOpParam { thread, channel, list_num, op_desc_list_addr, ... }
    → aclrtKernelArgsAppend(param) + aclrtLaunchKernelWithConfig 下发
    → AICPU kernel 将 param->channel 透传 hcomm 库

AIV 直驱（同通道形态，句柄值语义为 channel 指针）：
  Connect（COMM_ENGINE_AIV 分支）
    → AivChannelManager 解析 ChannelEntity 的 HBM device 指针（内部登记，见 3.2.2）
    → 上层 launch 直驱算子：channel 指针（uint64_t）作为算子 scalar 参数随 kernel args 下发
    → AIV kernel 以 HixlDevChannel（uint64_t）只读消费
```

规范：
- hixl.h 既有 17 个 API **语义、签名、错误码均不变**，不新增公共 API（channel 指针导出为 AivEngine 内部路径，经 CS client 扩展实现，见 5.3）；
- channel 指针的获取、登记、失效跟随 AivChannelManager 的通道生命周期（快照语义，见 6.3）；
- CS 接口（hixl_cs.h）不新增——AIV 直驱仅面向 C++ 层用户。

### 5.2 Device API（`include/hixl/aiv/hixl_dev_api.h` + `hixl_dev_simt.h`，新增）

设计基线：对齐 nixl `nixl_device.cuh` 的极简单边集合（nixlPut / nixlGetPtr / nixlGpuGetXferStatus），完成语义对齐 asc-comm hcomm 的 Drain 阻塞排空——**只提供点对点单边读写所需的接口，不含任何集合通信接口**；归约、通知、原子等扩展语义一律经单边原语组合或上层算子实现。

**双执行空间**（对齐 hcomm.h / hcomm_simt.h 分离模式，见 3.2.6）：同一套原语在两个头中各暴露一份——`hixl_dev_api.h` 为 SIMD 路径（`__aicore__ inline`，namespace `hixl::aiv`），`hixl_dev_simt.h` 为 SIMT 路径（`__simt_callee__ inline`，namespace `hixl::aiv::simt`，签名以 `__gm__` 地址呈现、无 pipe 模板参数）。唯一签名差异：SIMT 不设 hixlDevCommit。

| API | SIMD 签名（`hixl_dev_api.h`，`HixlDevChannel = uint64_t`） | SIMT 签名（`hixl_dev_simt.h`） | 对应参考 | 语义 |
|---|---|---|---|---|
| hixlDevPut | `uint32_t hixlDevPut(HixlDevChannel ch, uint64_t dst, uint64_t src, uint32_t len, uint64_t flags = HIXL_DEV_FLAG_NONE)`（src 为 GM 地址，GM_ADDR 语义） | 同名同参（本端地址为 `__gm__ const void*`） | nixlPut / hcomm WriteNbi | 单边写；`HIXL_DEV_FLAG_DEFER` 延迟攒批（入队不敲 doorbell） |
| hixlDevGet | `uint32_t hixlDevGet(HixlDevChannel ch, uint64_t dst, uint64_t src, uint32_t len, uint64_t flags = HIXL_DEV_FLAG_NONE)`（dst 为 GM 地址，GM_ADDR 语义） | 同名同参（本端地址为 `__gm__ void*`） | hcomm ReadNbi | 单边读 |
| hixlDevCommit | `uint32_t hixlDevCommit(HixlDevChannel ch)` | —（不提供；DEFER 由后续立即提交的 doorbell PI 带出） | hcomm Commit | 显式发布：一次 doorbell 带出全部 DEFER 积攒 WQE，不产生额外 WQE |
| hixlDevDrain | `uint32_t hixlDevDrain(HixlDevChannel ch)` | 同名同参（单 lane 调用） | hcomm Drain / nixlGpuGetXferStatus | 阻塞排空：循环消费 CQE 直至通道内已提交任务全部完成（对齐 hcomm `Drain(ChannelHandle)`） |
| hixlDevGetPtr | `__gm__ uint64_t* hixlDevGetPtr(HixlDevChannel ch, uint32_t remoteIdx)` | 同名同参 | nixlGetPtr / hcomm RemoteBufferAddr（返回 `__gm__ uint8_t*`） | 解析**远端内存映射表**第 remoteIdx 项的 GM 指针——只要求是建链时映射的远端注册内存，**不要求对称窗口**（UBMem 直访主接口；URMA 后端 P0 返回 nullptr，NOT_SUPPORT 语义） |
| hixlDevAtomicFAA | `uint32_t hixlDevAtomicFAA(HixlDevChannel ch, uint64_t dst, uint64_t fetch, uint64_t addVal, uint32_t len, uint64_t flags = HIXL_DEV_FLAG_NONE)` | 同名同参（fetch 为 `__gm__ void*`） | hcomm AtomicFAA | 远端原子 Fetch-and-Add，旧值写回本端 fetch；`len ∈ {4,8}`；仅 URMA 后端 |
| hixlDevAtomicCAS | `uint32_t hixlDevAtomicCAS(HixlDevChannel ch, uint64_t dst, uint64_t fetch, uint64_t compareVal, uint64_t swapVal, uint32_t len, uint64_t flags = HIXL_DEV_FLAG_NONE)` | 同名同参（fetch 为 `__gm__ void*`） | hcomm AtomicCAS | 远端原子比较交换；`len ∈ {4,8}`；仅 URMA 后端 |
| hixlDevWriteReduce | `uint32_t hixlDevWriteReduce(HixlDevChannel ch, uint64_t dst, uint64_t src, uint32_t len, HixlDevReduceOp op, HixlDevReduceType type, uint64_t flags = HIXL_DEV_FLAG_NONE)` | —（不提供，对齐 hcomm_simt.h） | hcomm WriteReduceNbi | 单边写 + 远端就地归约（SUM/MAX/MIN × 7 种数据类型）；URMA 编码 WRITE + UDF；仅 URMA 后端、仅 SIMD |

**明确不提供**（及替代路径）：

| 裁剪项 | 性质 | 替代路径 |
|---|---|---|
| hixlDevWriteWithNotify / NotifyRecord / NotifyWait | 完成通知 / 软同步扩展 | 同步值经 hixlDevPut 写对端约定 flag 地址；UBMem 路径经 GetPtr 直访轮询（SignalPut/SignalWait 形态化，见扩展演进） |
| hixlDevFence | 栅栏语义 | URMA 强序（odr=5）+ 单通道单 lane 驱动（asc-comm `hcomm_simt_utils.h`）天然保序 |
| hixlDevMakeBatchHandle / BatchCommit | 批量扩展 API | 攒批由 DEFER flag + Commit 承载；UB 整批组装为 primitives 内部优化（见 4.2） |

> **扩展演进（2026-09-09，v1.1 增补 2026-09-11）**：批量与扩展能力的完整契约已在 `device_api/HIXL_Device_API_设计规范.md` 冻结——批量以 `hixlDevPutList/GetList`（描述符列表 + 整批原子发布，对齐 BatchCommit 语义）回归、稀疏访存以 `hixlDevGather/Scatter`（基址 + 偏移量，一次 token 解析）新增、立即数 `hixlDevPutImm`、信号 `hixlDevSignalPut/SignalWait`、**原子 `hixlDevAtomicFAA/AtomicCAS` 与写归约 `hixlDevWriteReduce`（v1.1 补齐，对 asc-comm hcomm 功能覆盖收敛为全集）**，以及状态查询接口（QueryOutstanding/ChannelInfo/Error、Lock/Unlock）一并提供；上表中批量与通知的"替代路径"分别由 PutList/GetList 与 SignalPut 形态化。头文件契约见 `device_api/include/hixl/aiv/`（hixl_dev_common.h / hixl_dev_api.h / hixl_dev_simt.h）。全部接口的出入参已对照 asc-comm 实码完成可行性核查（结论与修复记录见 5.2.1）。

规范：
- **命名**：`hixlDev*` 前缀；双头文件分离（`hixl_dev_api.h` SIMD / `hixl_dev_simt.h` SIMT，`__aicore__ inline` / `__simt_callee__ inline` 标记，参照 asc-comm `hcomm.h` / `hcomm_simt.h` 写法），内部实现头经 `HIXL_INCLUDE_INTERNAL_HEADERS` 保护宏隔离；
- **SIMT 约束**：每个接口由单 lane 调用、句柄为 lane 私有状态；同一通道不得被 SIMD 与 SIMT 混驱（对齐 hcomm_simt.h note）；
- **错误码**：uint32_t，独立于 host hixlStatus；`HIXL_DEV_BUSY` 表示 WQ 满，由 kernel 自旋重试（非错误）；
- **长度约束**：len ≤ UINT32_MAX（SGE 32 位，对齐 `HcommUrmaSgeCtx.len`）；立即数写载荷 ≤ 8B（`HIXL_DEV_IMM_MAX_LEN`，len ∈ {1,2,4,8}，远小于 SQE `inlineMsgLen` 10 位域上限）；
- **地址空间契约**：本地数据地址一律 GM（SIMD 以 `uint64_t` 传入即 GM_ADDR 语义，SIMT 以 `__gm__` 限定指针传入）；列表/偏移量入参与查询类输出指针一律 `__gm__` 限定——本 API 不使用未限定指针（详见 Device API 设计规范 3.4 / 5.7 节）；
- **flags 契约**：仅定义 `HIXL_DEV_FLAG_DEFER` 一个标志，其余位保留；同步、排序等语义不设标志位（URMA 强序 odr=5 天然保序）。

#### 5.2.1 出入参可行性核查结论（2026-09-09）

对 Device API 全部 20 个接口（基础读写 2 + 批量 2 + 稀疏 2 + 提交/排空 2 + 立即数 1 + 信号 2 + 原子 2 + 写归约 1 + 查询 3 + 锁 2 + 远端映射 1；SIMD 头 20 个签名，SIMT 头 16 个签名——无 Commit/Lock/Unlock/WriteReduce）逐项对照 asc-comm 实码核查，**结论：全部出入参可行，契约冻结稿可作为 code review 基线**。核查依据：

| 出入参要素 | asc-comm 硬件/代码依据 | 结论 |
|---|---|---|
| Put/Get 本端地址：SIMD `uint64_t`（GM_ADDR）/ SIMT `__gm__ void*` | hcomm.h `GM_ADDR dst/src` 宏；hcomm_simt.h `__gm__ void*` | ✅ 一致 |
| `len ≤ UINT32_MAX` | `HcommUrmaSgeCtx.len` 为 uint32_t | ✅ 成立（较 hcomm 通道版 uint64_t 收紧，安全） |
| 远端地址 64 位拆 L/H 入 SQE | `HcommUrmaSqeCtx.rmtAddrLOrTokenId / rmtAddrHOrTokenValue` | ✅ 一致 |
| 立即数 `len ∈ {1,2,4,8}` | SQE `inlineMsgLen` 10 位域（≤1023B），8B 充裕 | ✅ 成立 |
| DEFER / Commit / Drain / Lock / Unlock | hcomm `commit=false` 模板参、`Commit<pipe=PIPE_S>`、`Drain(ch)`、`Lock/Unlock` 均实存 | ✅ 语义对应成立 |
| SIMT 无 Commit / Lock | hcomm_simt.h 仅 WriteNbi/ReadNbi/WriteValueNbi/Drain | ✅ 一致 |
| GetPtr 返回 `__gm__ uint64_t*` | hcomm_simt.h `RemoteBufferAddr` 返回 `__gm__ uint8_t*`（先例） | ✅ 成立 |
| SignalWait `__gm__ volatile uint64_t*` | asc-comm ain_impl.h 有 volatile 防编译器折叠先例 | ✅ 成立 |

核查中发现并已修复的问题（修复落点：`device_api/` 三头文件 + 设计规范文档，本节签名表已同步）：

1. **查询类接口输出指针未限定地址空间**（可行性缺陷）：QueryOutstanding/QueryChannelInfo/QueryError 原为纯指针，违反"不使用未限定指针"约束，且 SIMT 空间无 UB 栈无法落地——已统一改为 `__gm__` 输出（结果驻留本端 GM，调用方预置缓冲）；
2. **文档内部矛盾**：设计规范第 2 章 SIMD 本端指针形态曾写 `const void*`（GM/UB 自适应），与 3.4 节 GM 地址语义约束冲突——已统一为 `uint64_t`（GM_ADDR 语义）；
3. **Signal 约束不完整**：SignalWait 签名补 `__gm__` 限定；SignalPut 的 `remoteFlag` 补充"须经远端 token 寻址、须落在建链时映射的远端注册内存区间内"约束；
4. **使用示例与冻结签名不匹配**（7 处）：`const void*`/无限定 `HixlDevXferDesc*`/无 `__gm__` flag 指针等旧类型已全部修正。

遗留事项（有归属，非缺陷）：`hixlDevQueryError` 依赖 ChannelEntity 的 last-error 存储槽（当前 256B 布局无此字段，P1 与 hcomm 仓对齐冻结，见风险表 #1）；`HixlDevXferDesc.reserved≠0` 与 flags 未知位校验属实现期契约，primitives 交付时单测覆盖。

### 5.3 CS 层扩展（hixl_cs_client，内部）

`HixlCSClient` 增加内部导出路径（不进 hixl_cs.h）：Connect 完成后按 AivEngine 请求将 ChannelEntity device 地址回传 AivChannelManager 登记。`CreateChannelReq` 等控制消息**零改动**（dst_ep_handle 仍为指针语义，EID 仍经 `src` EndpointDesc 携带）。

### 5.4 传输请求模型（借鉴 nixl 四段式，仅 fallback 路径）

直驱路径无 host 请求对象（kernel 内联）；但 fallback 的 TransferAsync 采用四段式语义对齐 nixl：
- **prep 一次**：创建请求句柄时校验+锁定资源（防 stale handle：远端重注册后旧句柄失效，post 拒绝）；
- **post 多次**：同一句柄可重复发起；活跃期间重复 post 返回 `ERR_REPOST_ACTIVE`；
- **check 轮询**：非阻塞查询；
- **release 非阻塞**：内部线程做阻塞取消，不卡调用方。

---

## 6. 数据流转流程

### 6.1 控制面准备（时序）

```mermaid
sequenceDiagram
    autonumber
    participant APP as 用户 Host 代码
    participant H as hixl(AivEngine)
    participant HC as hcomm 资源层
    participant K as AIV Kernel
    APP->>H: Initialize(enable_aiv_direct)
    H->>H: EngineFactory 选中 AivEngine → 代际/CANN 校验
    APP->>H: RegisterMem(URMA + IPC)
    H->>HC: MemStore 校验 · VA 换算（host-register 映射）
    HC-->>H: memId · token
    APP->>H: Connect(remote)
    H->>HC: matcher 建链 · WQ/CQ 入 slab（COMM_ENGINE_AIV）
    H->>H: channel 指针导出（内部路径：ChannelEntity HBM 地址登记）
    APP->>K: launch 直驱算子 · channel 指针随 scalar 参数下发（对齐 AICPU 机制）
```

### 6.2 URMA 跨节点直驱（时序）

```mermaid
sequenceDiagram
    autonumber
    participant K as AIV Kernel
    participant D as hixl_dev_api.h / hixl_dev_simt.h
    participant U as UDMA
    participant P as 对端 NPU
    K->>D: hixlDevPut(ch, dst, src, len)
    D->>D: 远端 MR 查表取 token · 组装 SQE+SGE（UB）
    D->>U: DataCopy WQE → GM SQ · st_dev 敲 doorbell
    U->>P: UB 报文 · 单边写（token + rmtEid）
    K->>D: hixlDevDrain(ch)（阻塞排空）
    D->>D: CQE owner 翻转判有效 · 更新游标 · CQ doorbell
```

### 6.3 UBMem 节点内直访

```mermaid
sequenceDiagram
    autonumber
    participant K as AIV Kernel
    participant D as Device API
    participant P as 对端 NPU（同节点）
    K->>D: hixlDevGetPtr(remoteIdx)（远端映射表索引）
    D-->>K: 映射窗口 GM 指针
    K->>P: 直接 load/store（零 WQE 零 doorbell）
    K->>P: 直访轮询对端完成 flag（GetPtr 指针）
```

### 6.4 Fallback 数据面

AivEngine 下用户未使用直驱时，`TransferAsync` 走既有路径（host 敲 DB 或 AICPU 算子），复用 TransferPool 与完成通知机制——保证 AivEngine 是"增强"而非"限制"。

### 6.5 全链路流程总览与关键节点

管控面建立的 channel 从建立到 kernel 消费的完整链路（四阶段）：

```mermaid
flowchart TB
    subgraph S1["① 初始化"]
        I1["Initialize → EngineFactory 选中 AivEngine<br/>代际/CANN 校验 → AivChannelManager 初始化"]
        I2["RegisterMem → MemStore 校验 / VA 换算<br/>颁发 memId · token"]
    end
    subgraph S2["② 建链与上下文管理"]
        C1["Connect → EndpointMatcher 建链<br/>（COMM_ENGINE_AIV 分支）"]
        C2["ChannelEntity 写入 HBM slab<br/>（WQ/CQ 上下文 + 远端 MR 表 + 游标）"]
        C3["channel 指针导出（内部登记）<br/>远端注册内存映射表随建链交换"]
    end
    subgraph S3["③ 任务下发（host → device）"]
        L1["上层 launch 直驱算子<br/>channel 指针作为 scalar 参数随 kernel args 下发"]
        L2["kernel 侧 HixlDevChannel（uint64_t）<br/>= ChannelEntity HBM 地址，只读快照"]
    end
    subgraph S4["④ device 侧执行"]
        E1["Device API → primitives<br/>查远端 MR 表（token/rkey）→ 组装 SQE+SGE → 写 SQ"]
        E2["doorbell 发布 → UDMA / RoCE 引擎消费"]
        E3["CQE 回收（Drain / QueryOutstanding）"]
    end
    I1 --> I2 --> C1 --> C2 --> C3 --> L1 --> L2 --> E1 --> E2 --> E3
```

关键节点说明：

| 节点 | 说明 | 依据 |
|---|---|---|
| 初始化 | AivEngine 仅做配置解析与代际校验，不建传输资源；介质注册经既有 RegMem 语义（现阶段 device/host mem，预留 fd/obj 扩展，见 9.5） | §2.3、§3.2.1 |
| 上下文管理 | 通道上下文全部实体化于 HBM slab 的 ChannelEntity：SQ/CQ 游标由 device 自维护，远端 MR 表由 host 建链写入；host 通道重建后句柄失效（快照语义） | §3.2.2、§10.2 |
| 任务下发 | channel 指针（uint64_t，HBM 地址）随算子 scalar 参数（kernel args）下发，**机制与 AICPU 数据面一致**（`HixlOneSideOpParam.channel` 同款下发通道）；不设独立获取接口 | §4.1、§5.1 |
| device 执行 | 后端差异全部收敛在 primitives：URMA 查 token（§4.2）、UBMem 经 GetPtr 映射直访（§4.4）、RoCE NDA 查 rkey + SW/HW 双 doorbell（§4.5）；Device API 签名三后端一致 | §4.2/4.4/4.5 |
| 完成与同步 | Drain（阻塞排空）/ QueryOutstanding（非阻塞轮询）/ SignalPut+SignalWait（软同步）三类形态覆盖 | §4.3 |

后端路径时序差异：URMA 跨节点直驱见 6.2；UBMem 节点内直访见 6.3；RoCE NDA 与 6.2 同构，差异仅在寻址要素（rkey/va 替代 token）与 doorbell 双写（SW + HW）。

---

## 7. 性能指标要求（目标值）

| 指标 | 目标值 | 说明 |
|---|---|---|
| URMA 单次提交延迟（hixlDevPut 发起至 doorbell） | ~1–2 us | kernel 内联路径，零 host 介入 |
| UBMem 直访延迟 | 接近本地 GM 访问延迟 | 预留能力，验收在 P3 后专项 |
| 直驱数据面 host 介入次数 | 0 | 建链后传输期间 host 不在关键路径 |
| 完成排空开销（Drain 单 CQE） | 软件开销 O(1)/CQE | 循环消费至通道排空 |
| 单通道深度 | sqDepth = 2^n（硬件规格上限内） | owner 翻转约束 |
| 批量提交收益 | N 条 WQE 一次 doorbell | DEFER flag + Commit 路径 |
| 通算融合收益 | 通信嵌入计算算子，无独立 launch | 场景级目标 |

> 注：本表为目标值（来自 4+1 视图场景视图），实测基线与校准在 P3 阶段以 `simt_urma_perftest` 同款方法论（Immediate/Delayed/Batch 模式矩阵）建立。

---

## 8. 兼容性设计

### 8.1 API 兼容

1. hixl.h 既有 17 个 API 语义、签名、错误码**零变更、零新增**——channel 指针经算子 scalar 参数下发（见 5.1），不新增公共 API；
2. hixl_cs.h（C 接口）**零变更**；
3. channel 层既有 `NOT_SUPPORT` 返回约定保持：不支持直驱的代际/协议，按既有错误语义上报。

### 8.2 引擎共存

1. AivEngine 与既有三引擎在 EngineFactory 判定链上互斥单选（进程级），但**库内四引擎代码共存**，按配置裁剪/加载；
2. AICPU 与 AIV 数据面路径并行：AivEngine 的 fallback 走既有 AICPU/host 路径，两套数据面共享同一控制面；
3. 同一对端可同时存在 AICPU 通道与 AIV 通道（AivChannelManager 独立管理），不互相干扰。

### 8.3 平台/环境兼容

| 项 | 要求 | 降级行为 |
|---|---|---|
| NPU 代际 | A5 / Atlas 950（`__NPU_ARCH__ == 3510`） | 旧代际 Initialize 返回 NOT_SUPPORT（可回退 HixlEngine） |
| CANN | ≥ 7.0 | 安装期探测，不满足则构建剔除 AivEngine |
| 编译 | CMake ≥ 3.16；host/AICPU 沿用既有 GCC 交叉编译链（不涉及 ccec）；**新增 ccec 混合编译子工程**（ASC 语言模块，`dav-3510`，见 3.3）编译设备 `.h` 与测试 kernel；kernel 侧仅头文件依赖 | ASC 模块不可用/无 ccec 时跳过设备子工程（构建剔除 AivEngine） |
| RoCE 无损网 | MTU / PFC 规范（跨节点 RoCE 承载时） | 不满足时网络层既有 QoS 约束生效 |

### 8.4 数据兼容

- RegMem/Connect 语义不变：MemStore 登记表、token/rmtEid 寻址、VA 换算逻辑全复用；
- localCommRes 格式不变（不引入 "1.4"），AIV 直驱由 HixlOptions 开关控制而非版本号（避免与既有 1.3 判定语义冲突）。

---

## 9. 扩展性考虑

### 9.1 直驱后端扩展（UBMem / CCU）

DirectBackend 三实现路线图：

| 后端 | 接入点 | 关键改动 | 时机 |
|---|---|---|---|
| UrmaBackend | P0–P3 实现 | — | 本文档范围 |
| UbMemBackend | 新增实现类 + devapi_ubmem 契约落地（GetPtr 远端映射直访） + ChannelEntity 远端映射表字段启用 | kernel 侧零改动（经 DeviceEntry 注入） | P3 后专项 |
| CcuBackend | 新增实现类 + CCU 通道上下文准备 | 同上 | 视 CCU 硬件/驱动就绪 |

**扩展不触碰**：EngineFactory 判定、Host API、Device API 签名、CS 控制面。

### 9.2 插件化演进（借鉴 nixl）

远期若引擎数量继续增长，可将 EngineFactory 的编译期分发演进为 nixl 式插件注册：
- `HIXL_REGISTER_ENGINE(AivEngine)` 静态注册宏（编译期内联，无 dlopen 开销，适合 hixl 平台内置库定位）；
- `api_version` 字段版本化，为未来动态化留余地；
- 能力分组（supportsRemote/Local/Notif/getSupportedMems）成为 engine 契约的一部分，matcher 可据能力集自动路由（AIV 直驱优先级高于 host 敲 DB）。

### 9.3 请求模型扩展

fallback 四段式（prep/post/check/release）与 nixl BackendGuide 语义对齐，后续可平滑引入：
- `estimateXferCost`：传输成本估计供调度器选择直驱 vs fallback；
- StrideDesc 压缩描述符：适配 KV Cache 分层访问模式（一描述符表达规则访问）；
- 注册世代失效（shared_ptr/weak_ptr）：防远端重注册后 stale handle。

### 9.4 多通道与共享 Jetty

预留 MultiChannelHandle 语义（对齐 asc-comm MakeMultiChannelHandle/GetHandleRef）：一条共享 SQ 承载多逻辑通道，kernel 侧按 channelIndex 解析远端 MR——用于大规模 rank 场景降低 slab 占用。

### 9.5 存储介质扩展（fd / obj 预留）

现阶段 MemStore 仅承载 **device mem（HBM）与 host mem（锁页内存）** 两类注册介质（对齐 3.2.4 `getSupportedMems`）；参照 nixl 分段存储模型（`nixl_mem_t = DRAM_SEG/VRAM_SEG/BLK_SEG/OBJ_SEG/FILE_SEG`）预留向 **fd（文件描述符，GDS 类直存）与 obj（对象存储）** 等介质扩展的接口能力：

| 扩展点 | 现状 | 预留方式 |
|---|---|---|
| 注册介质类型 | device mem / host mem | MemStore 登记表保留介质类型字段（枚举可扩展）；RegMem 入参结构预留介质描述扩展位，新增介质不改动既有语义 |
| 后端支持域 | getSupportedMems 返回 HBM + host 锁页 | 能力声明随 DirectBackend 实现声明其支持的介质集合（对齐 nixl `getSupportedMems` 模式），GdsBackend/ObjBackend 接入时按能力路由 |
| 通道上下文 | ChannelEntity 远端 MR 表（token 寻址） | MR 表条目地址形式自描述（uint64_t 全局地址）；fd/obj 介质的寻址要素（文件偏移/对象 key）由后端在 MR 表解析层扩展 |
| Device API | 不感知介质差异 | 地址自描述契约不变——kernel 侧接口签名零改动，介质差异全部由 host 侧注册/解析层吸收 |

约束：介质扩展属 host 侧 MemStore / backend 层演进，**不触碰 Device API 签名、EngineFactory 判定与 CS 控制面**（与 9.1 "扩展不触碰"原则一致）。

---

## 10. 安全策略

### 10.1 内存访问鉴权

1. **IPC 直访必须经 MemStore 注册鉴权**：任何 IPC 窗口在 kernel 可 GetPtr 前，必须完成 RegMem 登记 + 建链交换，未注册内存不可达（物理视图约束）；
2. **远端地址校验**：普通 Dev 接口每次 PostSend 在远端 MR 表线性校验 `[dst, dst+len)` 覆盖（asc-comm 既有行为）；批量接口的调用方保证约束写入 API 文档并做 debug 断言（NDEBUG 下关闭）；
3. **token 授权**：单边写携带 tokenId/tokenValue，由建链时控制面交换授权，kernel 无法伪造越权访问。

### 10.2 句柄安全

1. ChannelEntity 指针仅在**已认证的 Connect 关系**内导出（AivChannelManager 于建链完成后校验并登记导出）；
2. kernel 只读句柄快照：slab 实体中 host 可写字段与 kernel 可写字段（游标）分区，游标更新用原子/互斥保护；
3. 句柄失效策略：通道销毁/重建时旧句柄立即失效（slab 回收），使用旧句柄的 kernel 访问将得到 CQE 错误（可检测）。

### 10.3 并发隔离

1. WQ head/tail 由 AIV 自维护，host 不并发写；
2. 多 core 共享 WQ 按核分片或 Lock/Unlock（锁不可重入，失败路径强制释放）；
3. SIMD/SIMT 不得驱动同一通道（启动期由 DeviceEntry 选择确定，互斥静态断言）；
4. BatchHandle 使用期间独占通道。

### 10.4 审计与可观测

1. 控制面事件日志复用 HIXL_EVENT（engine 选择、建链、句柄导出）；
2. 数据面错误（CQE status/substatus、doorbell 超时）经 AivChannelManager 上抛 host 日志；
3. 遥测点预留（借鉴 nixl enableTelemetry）：提交延迟、队列深度、CQE 错误率。

---

## 11. 实施步骤与里程碑计划

### 总体节奏

**P0 可行性 → P1 执行体 → P2 联调 → P3 性能与发布**（与 4+1 开发视图迭代优先级一致；不绑定具体日期，按阶段验收推进）。

### P0：可行性验证

**目标**：证明 AIV 直驱 URMA 在 hixl 建链产物上可行。

| 项 | 内容 |
|---|---|
| 交付物 | ① AivEngine 骨架（14 接口，控制面委托 CS 组件）② EngineFactory 判定分支 + EnableAivDirect 配置解析 + 互斥校验 ③ PoC 算子：参照 `examples/simt_urma` 改造，用 hixl 建链产物驱动单条 WriteNbi/ReadNbi + Drain ④ WQE 格式/doorbell 敲击/CQE 回收验证记录 ⑤ **ccec 混合编译骨架**（`cmake/aiv` 子工程：ASC 语言模块探测 + `aiv_primitives_check` 编译门禁目标，见 3.3） |
| 验收标准 | hixl 建链（复用 matcher）后，PoC kernel 内完成一次跨节点单边写 + 完成确认，数据正确；host 侧零介入；ccec 编译门禁目标在 CI 通过 |
| 退出条件 | PoC 通过，或发现硬阻塞（WQE 格式不匹配/CQE 不可回收）并输出结论 |

### P1：执行体建设

**目标**：Device API 与 primitives 完整落地。

| 项 | 内容 |
|---|---|
| 交付物 | ① `include/hixl/aiv/hixl_dev_api.h` + `hixl_dev_simt.h` 全集（第 5.2 表全部 API，SIMD/SIMT 双份）② `primitives/aiv`（SIMD + SIMT 双模式：WQE 组装、CQE 处理、doorbell）③ AivChannelManager（通道管理 + slab 管理 + 句柄导出）④ channel 指针导出与随算子参数下发路径（内部，不新增公共 API） ⑤ DirectBackend 抽象 + UrmaBackend/RoceBackend（UbMem/Ccu 仅接口） |
| 验收标准 | 单元级：每个 Dev API 在示例算子中功能正确（含 DEFER/Commit 攒批、Drain 排空）；约束全满足（对齐/深度/幂次）；SIMD 与 SIMT 双路径各自通过 |
| 退出条件 | Dev API 全集功能测试通过 |

### P2：系统联调

**目标**：端到端可用的 AivEngine。

| 项 | 内容 |
|---|---|
| 交付物 | ① 控制面全链路（RegMem→Connect→句柄导出→算子下发）② Fallback 路径（TransferAsync host/AICPU）③ 多核并发（按核分片/Lock）④ 错误注入用例（CQE 错误、WQ 满 BUSY 自旋、句柄失效）⑤ 双通道并存（AICPU+AIV 同对端）验证 |
| 验收标准 | 端到端正确性（多 rank 数据校验）；错误路径全部可检测、可恢复或明确失败；与 HixlEngine 并行运行互不干扰（回归：既有引擎用例全绿） |
| 退出条件 | 系统级测试通过 + 既有功能零回归 |

### P3：性能与发布

**目标**：性能目标验证与正式发布。

| 项 | 内容 |
|---|---|
| 交付物 | ① 性能测试套件（Immediate/Delayed 模式矩阵，perftest 方法论）② 性能报告（对照第 7 章目标值）③ UBMem/CCU 扩展点冻结（接口签名 + ChannelEntity 布局锁定）④ API 文档（双头逐 API 说明，含约束清单与 SIMD/SIMT 差异）⑤ 打包/构建集成（见 3.3：ccec 混合编译子工程、设备头随包分发、安装脚本） |
| 验收标准 | 提交延迟达标（~1–2us 量级）；文档完备；构建产物随包分发 |
| 退出条件 | 性能报告评审通过，正式 GA |

### 里程碑依赖图

```mermaid
flowchart LR
    P0["P0 可行性<br/>AivEngine骨架+PoC"] --> P1["P1 执行体<br/>dev_api+primitives"]
    P1 --> P2["P2 联调<br/>端到端+并发+错误注入"]
    P2 --> P3["P3 性能与发布<br/>perf+文档+GA"]
    P3 -.-> UB["UBMem 专项（后续）"]
    P3 -.-> CC["CCU 专项（后续）"]
```

---

## 12. 风险与开放问题

| # | 风险/问题 | 影响 | 缓解 |
|---|---|---|---|
| 1 | ChannelEntity 布局若与 asc-comm 公共头演进不同步，kernel 侧结构漂移 | P1 高 | ChannelEntity 统一从 hcomm pkg_inc 单一来源引入，禁止本地复制；Device API `hixlDevQueryError` 依赖的 last-error 存储槽为扩展字段，P1 与 hcomm 仓对齐冻结（见 5.2.1） |
| 2 | SIMD 与 SIMT 双模式维护成本（门铃/队列状态/接口差异大） | P1–P2 中 | P0 先验证单模式（建议 SIMT，门槛低），SIMD 作为 P1 增量 |
| 3 | slab HBM 占用随 rank 数线性增长 | P3 中 | MultiChannelHandle 共享 Jetty（9.4）预留 |
| 4 | 批量接口不校验远端地址的越界风险 | P2 中 | debug 断言 + 文档强约束 + code review 门禁 |
| 5 | fallback 与直驱双路径的完成语义不一致（host flag vs CQE） | P2 中 | 语义对照表写入 API 文档；GetTransferStatus 只承诺 fallback 语义 |
| 6 | hcomm channels/aiv 与 unified_platform 的对外契约稳定性 | 全程 | P0 期间与 hcomm 仓对齐接口冻结清单 |
| 7 | CCU 硬件/驱动就绪时间不确定 | 后续 | 仅接口预留，不排实现承诺 |

**开放问题（需评审确认）**：
1. `EnableAivDirect` 是否需要细化到 per-connection 粒度（当前为进程级单选 + 通道级并存，是否够用）？
2. Dev API 是否需要在 P1 就冻结 SIMT 的"一通道一 lane"约束文档，还是允许 P2 调整？
3. UBMem 完成同步语义（对端 flag 直访轮询）是否复用 asc-comm Ain 的 Signal/WaitSignal，还是重新定义？

---

## 13. 技术对比分析

对比对象与定位：
- **asc-comm**（`m:\commlib\asc-comm`）：AIV 直驱内核侧原语的完整实现（hcomm/hcomm_simt/hcomm_aiv_roce），是本设计数据面契约的**功能与性能基线**；
- **shmem**（`m:\commlib\shmem`）：昇腾平台 OpenSHMEM 风格对称内存通信库（aclshmem），是**架构与接口层级的参照系**；
- **nixl**（`m:\commlib\nixl`）：host 主导的传输抽象层 + 可插拔 backend（含 UCX backend），是**工程模式（能力分组/存储分段/请求模型）的借鉴来源**。

结论先行：本设计在数据面契约上与 asc-comm 全集对齐（同源原语、零中介，功能覆盖收敛为全集）；在控制面与工程结构上复用 hixl 既有资产；借鉴 nixl 的能力分组、存储分段与四段式请求模型，但**不引入 UCX 中介层**；不采用 shmem 的 PGAS 运行时体系（其对称堆与集合同步语义超出单边传输定位）。

### 13.1 与 asc-comm 对比（功能与性能）

**功能对比**（本设计以 asc-comm hcomm 全集为覆盖目标）：

| 功能项 | asc-comm（hcomm） | 本设计（AivEngine + Device API） | 说明 |
|---|---|---|---|
| 单边写/读（WriteNbi/ReadNbi） | ✅ SIMD/SIMT 双空间 | ✅ hixlDevPut/Get 双空间 | 同源语义 |
| 批量传输（BatchHandle + BatchCommit） | ✅ | ✅ PutList/GetList（描述符列表，整批原子发布） | 语义对齐，形态简化 |
| 稀疏访存 | 逐条单边原语组合 | ✅ Gather/Scatter（基址+偏移列表，一次 token 解析） | 本设计形态化增强 |
| 立即数（WriteValueNbi inline） | ✅ | ✅ hixlDevPutImm（≤8B） | |
| 提交/排空（Commit/Drain） | ✅ | ✅（SIMT 无 Commit，对齐 hcomm_simt.h） | |
| 信号（WriteWithNotify → flag） | ✅ | ✅ SignalPut/SignalWait | hixl 以约定 flag 地址形态化 |
| 原子（AtomicFAA/AtomicCAS） | ✅ | ✅（len ∈ {4,8}） | |
| 写归约（WriteReduceNbi） | ✅ 仅 SIMD | ✅ hixlDevWriteReduce（仅 SIMD） | SUM/MAX/MIN × 7 类型 |
| 互斥（Lock/Unlock） | ✅ 仅 SIMD | ✅ 仅 SIMD | |
| 远端映射（RemoteBufferAddr） | ✅ SIMT | ✅ hixlDevGetPtr 双空间（UBMem 主接口） | |
| UBMem 数据搬移（ubmem_data_copy） | ✅ | ✅ UbMemBackend（SIMT 直写地址 / MTE DataCopy 双模式） | |
| RoCE AIV 直驱（hcomm_aiv_roce） | ✅（仅 WRITE/READ） | ✅ RoceBackend（NDA，接口集受限范围一致） | |
| Fence（栅栏） | —（URMA 强序 odr=5 天然保序） | 同（不设独立 Fence 接口） | |
| 通道获取 | `HcclChannelAcquire(COMM_ENGINE_AIV)` | 复用 hixl 建链 + channel 指针随算子 scalar 参数下发 | **管理面差异（见下）** |
| 内存注册/鉴权/VA 换算 | 无（用户自理） | MemStore 注册 + token 授权（复用 hixl） | 安全性增强 |
| 引擎选择/多引擎共存 | 无 | EngineFactory 四引擎判定 + fallback 数据面 | |
| 存储介质扩展 | 无 | device/host mem 现状 + fd/obj 预留（9.5） | |

**管理面关键差异**：asc-comm 的通道获取依赖 HCCL 通道体系（HcclChannelAcquire），内存合法性由用户保证；本设计将通道获取纳入 hixl 控制面——建链（EndpointMatcher）→ ChannelEntity 实体化（HBM slab）→ channel 指针内部导出 → 随算子 scalar 参数下发（与 AICPU 机制一致，不设独立 Host API），内存经 MemStore 注册鉴权、远端访问由 token 授权保护。

**性能对比**（数据面同源，理论持平）：

| 维度 | asc-comm | 本设计 | 结论 |
|---|---|---|---|
| 提交延迟 | kernel 内联组装 WQE + 敲 doorbell | 同一路径（primitives 同源语义，Device API 仅头文件契约、inline 展开，零翻译层） | 持平 |
| doorbell 批量化 | Commit 一次带出全部 DEFER WQE | 同（DEFER flag + Commit） | 持平 |
| host 数据面介入 | 建链后零介入 | 同（§2.2 原则 1） | 持平 |
| 批量发布 | UB→GM 单次拷贝思路 | 同（primitives 内部优化，见 4.2） | 持平 |

结论：本设计是 asc-comm 数据面路径的**契约化封装 + hixl 管理面纳入**，不引入性能回退；性能基线复用 `simt_urma_perftest` 方法论（Immediate/Delayed/Batch 模式矩阵，见第 7 章）。

### 13.2 与 shmem 对比（架构与接口）

shmem（aclshmem）事实基线：OpenSHMEM 风格对称内存通信库（`aclshmem_*` 原生 API + `shmem_*` 宏别名）；PE 编号 + 对称堆（`aclshmem_malloc`，HOST_SIDE/DEVICE_SIDE）；host/device 双侧数据面（device 侧 AICore kernel 内直驱，经 MTE/UDMA/SDMA/RDMA 引擎执行）；同步含 barrier/quiet/fence/team 与 P2P sync；原子全集（add/fetch_add/swap/compare_swap）；目标昇腾 910/950。

| 维度 | shmem（aclshmem） | 本设计 | 差异要点 |
|---|---|---|---|
| 编程模型 | PGAS 对称内存：对称堆 + PE 编号寻址 | 单边点对点传输引擎：远端地址自描述（uint64_t 全局地址 + token/rkey） | shmem 面向全局地址空间分区；本设计面向注册内存单边搬移 |
| 数据面执行 | host API 与 device kernel 双入口，引擎内部分派（MTE/UDMA/SDMA/RDMA） | AIV kernel 直驱为正路径；host/AICPU 仅 fallback（§6.4） | 本设计强制零 host 介入 |
| 接口风格 | 集合语义丰富（barrier/quiet/fence/team）+ 原子全集 + stream 变体 | 极简单边原语 + 信号/原子/归约，**无集合通信** | 集合同步属 HCCL 职责，不重复建设（§1.3 非目标） |
| 内存模型 | 对称堆 `aclshmem_malloc` + 用户缓冲注册 | 复用 hixl RegMem/MemStore（注册 + 鉴权 + VA 换算） | 与 hixl 既有资产一致 |
| 协议承载 | 内部按引擎静态选择，对用户不透明 | 可插拔三后端（URMA/UBMem/RoCE NDA），接口签名不随后端变化 | 后端扩展性（§3.2.3） |
| 与框架集成 | 独立运行时（aclshmem 初始化体系，自成一体） | hixl Engine 体系内第四引擎，控制面复用 CS 组件 | 控制面复用 |

**选型理由**：KV Cache 搬移 / PD 分离的核心负载是点对点单边大块搬移，无对称堆与 PGAS 寻址需求；引入 shmem 运行时意味着双运行时并存、控制面不可复用、集合同步能力闲置。shmem 的"device 直驱 + 引擎内部分派"思路与本设计同向（相互印证），其原子/同步语义可作为 Device API 后续演进的参照。

### 13.3 与 nixl（UCX backend）对比（协议支持与传输效率）

nixl UCX backend 事实基线：经 UCX 库中介（`nixlUcxContext/nixlUcxWorker/nixlUcxEp` 封装 `ucp_context_h/ucp_worker_h/ucp_ep_h`，rkey 交换）；backend 层四段式请求模型（`prepXfer/postXfer/checkXfer/releaseReqH`）；GPU 侧为**辅助性数据面**（`nixl_device.cuh`：nixlPut/nixlAtomicAdd/nixlGetPtr/nixlGpuGetXferStatus，需 host 先 prepMemView，无 device 侧读路径）；存储分段模型 `nixl_mem_t = DRAM_SEG/VRAM_SEG/BLK_SEG/OBJ_SEG/FILE_SEG`（UCX 后端仅支持 DRAM+VRAM）。

| 维度 | nixl UCX backend | 本设计 | 差异要点 |
|---|---|---|---|
| 协议承载 | UCX 库中介（worker/ep 抽象，跨厂商 fabric 通用） | 原生 URMA / UBMem / RoCE NDA WQE 直驱（零中介） | 本设计去除 UCX 软件栈开销 |
| 协议支持范围 | UCX 传输集（RC/UD 等，由 UCX 能力决定） | URMA（scalar/SIMT）、UBMem（直写/DataCopy）、RoCE NDA | 面向昇腾原生互联协议 |
| device 数据面完整度 | 辅助性（仅 put/原子加；无 device read；依赖 host 预备 mem view） | 完整（读写/批量/稀疏/立即数/信号/原子/归约全在 kernel 内自洽） | 本设计 device 侧闭环 |
| 发起层级 | THREAD/WARP/BLOCK/GRID 模板粒度 | THREAD/BLOCK/GRID（AIV 按 block 组织） | 粒度模型对齐 |
| 完成语义 | nixlGpuGetXferStatus 非阻塞查询 | QueryOutstanding（非阻塞）+ Drain（阻塞排空） | 本设计补充阻塞语义 |
| 请求模型 | 四段式 prep/post/check/release | 同构四段式（fallback 路径，§5.4） | 借鉴 |
| 存储类型 | DRAM/VRAM/BLK/OBJ/FILE 五段模型 | 现状 device/host mem，预留 fd/obj（§9.5） | 借鉴分段模型 |
| 协议/后端扩展 | 新增 backend 插件（api_version 版本化） | 新增 DirectBackend 实现（DeviceEntry 注入，kernel 零改动） | 同构 |

**传输效率定性对比**：

| 项 | nixl UCX backend | 本设计 |
|---|---|---|
| 软件栈路径 | kernel → ucp_device 接口（预备 mem view）→ UCX worker/ep → NIC | kernel → WQE 组装 → doorbell → UDMA / RoCE 引擎 |
| 中介层 | UCX worker/ep/rkey 管理 + progress 线程 | 无（通道实体化于 HBM slab，游标 device 自维护） |
| 每次传输 host 参与 | 首次 prepMemView；部分路径 host post | 零（建链后） |
| 协议适配开销 | UCX 抽象层统一封装（通用性代价） | 协议原生（token/rkey 由 primitives 按后端解析） |

**选型理由**：A5 上 URMA/UBMem/RoCE 为昇腾原生互联协议，AIV 直驱可消除 UCX 中介层的延迟与内存开销；nixl 的跨厂商通用性在本场景（昇腾 scale-up + scale-out 原生协议）不构成收益。nixl 的能力分组（supportsRemote/Local/Notif/getSupportedMems）、存储分段模型与四段式请求模型作为工程模式被本设计吸收（§3.2.3、§9.3、§9.5）。

### 13.4 选型结论

| 决策项 | 结论 |
|---|---|
| 数据面契约 | 对齐 asc-comm 全集（功能覆盖收敛，含原子/写归约），同源原语保性能 |
| 控制面 | 复用 hixl（RegMem/Connect/EngineFactory/MemStore），channel 指针随算子下发对齐 AICPU，不设独立 Host API |
| 工程模式 | 借鉴 nixl（能力分组/存储分段/四段式请求），不引入 UCX 中介 |
| 不采用 shmem 运行时 | PGAS 对称堆与集合同步超出单边传输定位；保留语义演进参照 |

---

## 附录A：与 4+1 视图的映射

| 4+1 视图元素 | 本文档落点 |
|---|---|
| 逻辑视图「Host 控制面（复用+新增）」 | §2.1 HOST 域、§4.1 |
| 逻辑视图「hcomm AIV 资源层」 | §3.1 HCOMM 域、§3.2.2 |
| 逻辑视图「Device 侧 AIV Kernel」 | §3.2.5–3.2.6、§4.2 |
| 逻辑视图 URMA 直驱 API 契约卡片 | §5.2 |
| 逻辑视图 UBMem 直访 API 契约卡片 | §4.4、§9.1 |
| 开发视图模块归属 | §3.1 |
| 开发视图优先级卡片（P0→P3） | §11 |
| 进程视图三线程域 | §6（控制面/AICPU 数据面/AIV 直驱数据面） |
| 进程视图并发卡片（WQ 分片/只读快照） | §10.3 |
| 物理视图硬件/拓扑/部署卡片 | §8.3、§10.1 |
| 场景视图 16 步消息序列 | §6.1–6.3 时序图 |
| 场景视图性能卡片 | §7 |

## 附录B：参考实现文件索引

| 内容 | 路径 |
|---|---|
| 4+1 视图（本设计输入） | `hixl_nixl_competitive/hixl-aiv-arch/*.json/.html` |
| SIMD URMA 直驱核心 | `asc-comm/src/aicore/hcomm/impl/platform_v310/hcomm_aiv_urma.h` / `_def.h` |
| SIMT URMA 直驱核心 | `asc-comm/src/aicore/hcomm/impl/platform_v310/hcomm_simt_urma.h` / `_def.h` |
| ChannelEntity/WQE/CQE 公共结构 | `asc-comm/src/aicore/hcomm/common/hcomm_inner_def.h`、`hcomm_simt_inner_def.h` |
| Device 对外 API | `asc-comm/include/aicore/hcomm/hcomm.h`、`hcomm_simt.h`；`include/aicore/ain/ain.h` |
| Host 侧通道/内存准备示例 | `asc-comm/examples/simt_urma/main.cpp`（HcclChannelAcquire(COMM_ENGINE_AIV)） |
| 性能测试方法论 | `asc-comm/examples/simt_urma_perftest/` |
| nixl backend 契约 | `nixl/src/api/cpp/backend/backend_engine.h`、`backend_plugin.h` |
| nixl Device API 形态 | `nixl/src/api/gpu/ucx/nixl_device.cuh` |
| nixl 后端开发规范 | `nixl/docs/BackendGuide.md` |
| hixl Engine 基类/工厂 | `hixl/src/hixl/engine/engine.h`、`engine_factory.cc` |
| hixl CS 控制面（复用） | `hixl/src/hixl/cs/hixl_cs_client.cc`、`hixl_mem_store.cc`、`endpoint.cc` |
| hixl 建链/匹配（复用） | `hixl/src/hixl/engine/endpoint_generator.cc`、`endpoint_matcher.cc` |
| **ccec 混合编译模式（3.3 参考）** | `asc-comm/examples/ain/basic_ring/CMakeLists.txt`（ASC 语言模块 + `LANGUAGES ASC CXX` + `dav-3510`）、`asc-comm/CMakeLists.txt`（CANN 包路径解析链）、`hixl/cmake/device/CMakeLists.txt`（既有 AICPU 独立子工程先例） |
| Device API 契约（本设计交付） | `hixl-aiv-arch/device_api/include/hixl/aiv/hixl_dev_common.h`、`hixl_dev_api.h`、`hixl_dev_simt.h`；配套规范 `hixl-aiv-arch/device_api/HIXL_Device_API_设计规范.md` |
