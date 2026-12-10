# AIV 直驱 URMA 与 UBMem：API 设计差异与 HIXL 支持度评估

> 生成日期：2026-09-08
> 分析对象：`m:\commlib\hixl`、`m:\commlib\hcomm`
> 背景目标：参考 nixl 的 device API 设计（`nixlPut`/`nixlAtomicAdd`/`nixlGetPtr`），为昇腾 HIXL 补充 AIV 直驱通信能力——AIV 直驱 URMA 与 AIV 直驱 UBMem。
> 关联文档：`07-nixl-API与后端通信能力分析.md`（nixl device API 走 UCX GDA 模式的结论）

---

## 1. 两条直驱路径的本质差异

### 1.1 AIV 直驱 URMA —— "组 WQE + 敲门"模式

通信动作**显式发生**：AIV kernel 内组装 64B `UdmaSqe` WQE → 直写 SQ 虚拟地址（`sqVA`）→ 敲 doorbell（`dbAddr`）→ 轮询 CQ 回收。物理承载为 UB 网络 / RoCE，是**跨节点 scale-out 主路径**。

对应 nixl 的 `nixlPut`/`nixlAtomicAdd`（UCX GDA 模式：GPU kernel 直接写 WQE + doorbell）。

hcomm 已为此准备好全套 device 侧上下文（`hcomm/src/legacy/ascend950/common/types/mc2_type.h` L227~250）：

```cpp
struct HcclAiRMAWQ {
    u32 jettyId;  u64 sqVA;  u32 wqeSize;  u32 sqDepth;
    u64 headAddr;  // AIV无依赖，自维护
    u64 tailAddr;
    u64 dbAddr;  u32 tp_id;  uint8_t rmtEid[16];
    uint32_t rmtObjId;       // 远端 tokenID
    uint32_t rmtTokenValue;  uint32_t localTokenId;
};
struct HcclAiRMACQ { u32 jfcId; u64 cqVA; u32 cqeSize; u32 cqDepth; u64 headAddr; u64 tailAddr; u64 dbAddr; };
```

### 1.2 AIV 直驱 UBMem —— "直接访存"模式

**没有** WQE、队列、doorbell。远端内存经 RTS IPC（`LocalIpcRmaBuffer.Grant(pid)` / `RemoteIpcRmaBuffer` IPC open）映射为**本地可直访地址**，AIV kernel 拿到地址窗口后直接 load/store。同步靠软件 flag/计数（MC2 现用 CCL buffer 内约定的 `AIV_TAG_ADDR_OFFSET` / `AIV_FLAG_ADDR_OFFSET` 区）。

对应 nixl 的 `nixlGetPtr`（cuda_ipc / shm 映射后 kernel 内纯显存读写）。

---

## 2. API 设计差异对比

| 维度 | AIV 直驱 URMA | AIV 直驱 UBMem |
|---|---|---|
| 编程模型 | 显式通信调用（put/get/atomic） | 隐式访存（拿到指针后纯读写） |
| device 侧句柄 | WQ/CQ 描述符（sqVA/dbAddr/token/EID/tpn） | 远端地址窗口（映射后的 VA 区间） |
| 每次 op 开销 | 组 64B WQE + 敲 DB + CQ 回收 | 零通信开销，普通 GM 访存 |
| 完成确认 | 硬件 CQE（cqe 位 + JFC 轮询） | 无，需软件 flag/tag 同步 |
| 远端同步通知 | 硬件 notify（`UdmaSqeNotify`：notifyTokenId/notifyAddr/notifyData） | channel 层 Notify 目前 NOT_SUPPORT，靠 flag 区约定 |
| 语义能力 | write/read/**reduce**（WQE 内嵌 reduce 算子）/CAS/FAA、>256MB 硬件切片保序（FIRST/MIDDLE/LAST/ONLY + Relax/Strong Order） | 纯读写，规约需 kernel 自己算 |
| 内存标识 | token（rmtObjId + rmtTokenValue）+ 远端地址，**不映射**远端内存 | IPC open 后**本地直访**，只需地址偏移 |
| 适用拓扑 | 跨节点（UB 网络 / RoCE） | 同节点跨卡 IPC（scale-up） |
| 建链复杂度 | 高：jetty（JFS/JFC）创建 + 双方 import（`RaUbCreateJettyAsync` 状态机） | 低：只交换 IPC 内存名（`ExchangeIpcBufferDto`） |
| 生命周期 | jetty/SQ/CQ 全套管理 | 轻，但 `Clean/Resume` 快恢当前为空实现 |

**与 nixl 的映射关系**：

| nixl device API | 昇腾对应 |
|---|---|
| `nixlPut` / `nixlAtomicAdd`（UCX GDA，kernel 写 WQE + DB） | AIV 直驱 URMA |
| `nixlGetPtr`（cuda_ipc/shm 映射后直接读写） | AIV 直驱 UBMem |

nixl 用**一个 device API 层**统一了这两类语义，这正是 HIXL 可以借鉴的形态。

---

## 3. 现状盘点

### 3.1 hcomm 侧 AIV 基础设施（比预期完整）

**已建成的资源层**：

| 能力 | 位置 | 状态 |
|---|---|---|
| AIV channel 层（URMA/UBMem） | `hcomm/src/base_comm/resources/endpoint_pairs/channels/aiv/`（`aiv_urma_channel`、`aiv_ub_mem_channel`、`aiv_urma_transport`、`aiv_ub_mem_transport`、`aiv_channel_helper`） | 已建，数据面方法全部 NOT_SUPPORT（有意设计） |
| ChannelEntity 下发 device slab | `aiv_channel_helper.cc` L88~100：AIV 场景 `ChannelHandle` 即 device 内存上的 `ChannelEntity` 指针，kernel 可直接解引用 | ✅ 已实现 |
| SqContext/CqContext | `aiv_urma_transport.cc` L124~173：`SqContext{ubJfs{sqVa, headAddr, tailAddr, dbVa, jfsID, wqeSize, sqDepth, tpID, remoteEID}}`，head/tail 为 hcomm 分配的 device 内存（AIV 自维护） | ✅ 已实现 |
| URMA 直驱 transport | `unified_platform/aiv/urma_direct_transport.cc` L57~95：`GetAiRMAWQ()` 从 `DevUbCtpConnection::SetWqInfo` 取 jettyId/dbAddr/sqVA/tpn/rmtEid + token | ✅ 已实现 |
| IPC 内存注册/授权/打开 | `reged_mems/ub_mem` + `LocalIpcRmaBuffer.Grant` / `RemoteIpcRmaBuffer` | ✅ 已实现 |
| notify 实体预留 | `pkg_inc/hcomm/hcomm_res_entity_defs.h`：`ChannelEntity` 中 `RegedNotifyEntity` 预留 IPC_RT/IPC_MEM/RMA_RT/RMA_MEM 四种类型 | ✅ 结构已预留 |
| MC2 融合算子路径 | `legacy/ascend950/framework/aiv/aiv_mc2_compont.cpp`：protocol=1 走 URMA（WQ/CQ 填入 CommContext），protocol=0 走 UBMem（IPC buffer 填入 windowsIn/Out） | ✅ 已实现（HCCL 内部用） |

**明确缺失的执行体**：

| 缺口 | 证据 |
|---|---|
| AIV 原语层空壳 | `hcomm/src/base_comm/primitives/aiv/aiv_primitives_c_adpt.h/.cc`：仅注释，无任何接口 |
| AIV channel 数据面 NOT_SUPPORT | `aiv_ub_mem_channel.cc` L75~109、`aiv_urma_channel.cc` L587~622：Write/Read/Notify/Fence 全部 `HCCL_E_NOT_SUPPORT` |
| ThreadAlloc 拒绝 AIV | `hcomm_c_adpt.cc` L813~815：`AIV/CCU not supported, supported engines: CPU/AICPU`（但 `HcommEngineCtxCreate` 已有 AIV ctx 分配分支） |
| data_plane_api 文档无 aiv 目录 | `hcomm/docs/zh/api_ref/comm_opdev/data_plane_api/` 仅有 `cpu-cpu_ts-aicpu_ts/` 和 `ccu/` |

### 3.2 HIXL 侧（host API 完整，device API 为零）

**公开 API 全貌**（`hixl/include/hixl/hixl.h`，共 17 个方法）：

| 类别 | API |
|---|---|
| 生命周期 | `Initialize` / `Finalize` |
| 内存 | `RegisterMem` / `DeregisterMem` |
| 建链 | `Connect` / `Disconnect` / `ConnectAsync` / `DisconnectAsync` / `GetAsyncConnectStatus` |
| 传输 | `TransferSync` / `TransferAsync` / `GetTransferStatus` |
| 通知 | `SendNotify` / `GetNotifies` |
| 能力 | `GetCapability` |

**关键搜索结论**：

- 全库 **零 `.cuh`**、**零 `__global__`/`__aicore__`**、无 `src/api` 目录
- `AIV` 唯一匹配是 `hcomm_res_defs.h` 拷贝来的 `COMM_ENGINE_AIV = 4` 枚举，hixl 自身从未使用
- **HIXL 当前没有任何 kernel 内可调用的 device 侧 API**

**当前传输下发链**（host 深度参与）：

```
Hixl::TransferAsync
 → UbClientHandler::TransferAsync（按 MemType 分流 UB_D2D/D2H/H2D/H2H）
  → HixlCSClient::BatchTransferAsync
     ├ BatchValidateMemoryAccess（host 侧地址校验）
     ├ ConvertHostAddr（host-register-mapped 协议时地址换算）
     └ BatchTransferDeviceAsync
        ├ AcquireSharedSlot（TransferPool：独立 ctx/stream/AICPU_TS 线程/notify）
        ├ desc[] H2D 拷贝
        ├ LaunchDeviceKernel → aclrtLaunchKernelWithConfig("HixlBatchPut/Get", slot->stream)
        │   └ AICPU 算子内：HcommProxy::BatchTransferOnThread → ChannelFence → notify/flag read
        └ host 轮询 host_flag 完成探测
```

`HixlOneSideOpParam`（`hixl/src/hixl/common/hixl_inner_types.h`）：

```cpp
struct HixlOneSideOpParam {
  ThreadHandle thread;            // AICPU_TS 通信线程
  ChannelHandle channel;          // 建链时绑定目标的 channel
  uint32_t list_num;              // desc 数（≤128/算子）
  uint32_t flag_size;
  uint64_t op_desc_list_addr;     // device 上 desc[] 的 VA
  uint64_t remote_flag_addr;      // server 侧 builtin flag VA
  uint64_t local_flag_addr;       // 本地 slot notify 的 device VA
  uint32_t notify_id;
  uint32_t use_notify_record;     // HCCS=1，否则 flag read
};
```

注意：OpParam **不含 EID/远端 endpoint 描述**——通信目标在 `ChannelCreate` 时已绑定进 channel，传输只需 device 可解引用的地址。这与 nixl 每次 op 带 rkey 的模型形成对比。

---

## 4. 现有 HIXL API 支持度评估：语义半支持，工程上缺三层

### 4.1 已具备（可直接复用）

1. **引擎参数化已就位**：`HcommProxy::ThreadAlloc(CommEngine, ...)`（`transfer_pool.cc` L490~497），hcomm 枚举已有 `COMM_ENGINE_AIV = 4`，且 950PR/DT 产品支持表（`hcomm/docs/zh/api_ref/comm_opdev/datatype_definition/CommEngine.md`）明确包含 AIV。
2. **控制面与执行者无关**：RegisterMem / MemExport / MemImport / MemStore 校验 / host-register-mapped 地址换算（`aclrtHostRegister(ACL_HOST_REGISTER_MAPPED)` → `register_dev_addr + offset`）全在 host 侧完成，产出物对 AIV 同样有效。
3. **hcomm AIV 资源层就绪**：`AivChannelHelper::PreAllocChannels` 产出 device 指针型 ChannelHandle；`SqContext/RegedBufferEntity(含 token)/RegedNotifyEntity` 已打包进 device slab 上的 ChannelEntity。
4. **单边地址语义不绑定执行引擎**：`HixlOneSideOpDesc{remote_buf, local_buf, len}` 纯地址语义，`HixlOneSideOpParam` 结构无需改动即可换执行引擎。
5. **完成通知已设备化**：`notify_addr/notify_id`、`HCOMM_TRANSFER_TYPE_NOTIFY_RECORD/WAIT`、远端 flag read 均可在 device 侧执行。

### 4.2 缺失（需新建）

1. **无 device API 层**（最核心缺口）：需要在 include 下新增 kernel 可调用头文件（类比 nixl 的 `nixlPut/nixlAtomicAdd/nixlGetPtr`），并定义 device 侧可读的句柄描述。
2. **传输下发耦合 host**：每次 TransferAsync 由 host 组 param、H2D 拷 desc、launch AICPU 算子；直驱要求 kernel 内发起、host 不参与，需把"channel 句柄 + 远端 flag + 合法区间表"下沉为 device 可读结构。
3. **校验逻辑在 host**：`BatchValidateMemoryAccess` / `ConvertHostAddr` 是 host 逻辑；AIV 直驱要么注册时把合法区间表搬 device，要么 device API 内就地校验。
4. **AIV kernel 侧执行体不存在**：
   - URMA：kernel 内 WQE 位域组装（参照 AICPU `UbConnLite::FillCommSqe/ProcessOneWqe`）、GM 直写 sqVA、**dbAddr 敲门**（AICPU 走 RTSQ `RT_91095_SQE_TYPE_UBDMA` DOORBELL SQE，AIV 需等价手段——直接 store dbAddr 或队列型 SQE，**最关键硬件依赖**，910 有 `DBMode{HW_DB, SW_DB}` 先例）、CQ 轮询/CI 回敲、cache 一致性保序 intrinsics
   - UBMem：同步原语标准化（flag 区约定固化为 notify 接口）、`ChannelFence` 内存屏障
5. **编译/加载体系不同**：现有 `HixlBatchPut/Get` 是 AICPU 二进制（`libcann_hixl_kernel.json` + `aclrtFuncHandle`）；AIV 属 Ascend C 编译体系，不能复用。

---

## 5. 落地路径建议（参考 nixl host/device API 二分法）

```
┌─────────────────────────────────────────────────────┐
│ 用户 Kernel（AIV, Ascend C）                          │
│  hixlDevWrite(wq, dst, src, len)   ← URMA 直驱原语    │
│  hixlDevWriteReduce / hixlDevPollCq / hixlDevFence   │
│  hixlDevGetPtr(window)             ← UBMem 窗口指针   │
│  hixlDevNotifyRecord / Wait        ← UBMem 软同步     │
├─────────────────────────────────────────────────────┤
│ Device API 层（新建，.cuh / include/hixl/aiv/）        │
├─────────────────────────────────────────────────────┤
│ Host 控制面（复用现有 API，语义不变）                   │
│  RegisterMem / Connect / GetCapability               │
│  + 新增导出 API：                                     │
│    GetDeviceChannelHandle  → WQ/CQ/token 实体         │
│    GetRemoteMemWindow      → IPC 映射窗口             │
├─────────────────────────────────────────────────────┤
│ hcomm AIV 资源层（已就绪）                             │
│  AivUrmaChannel/Transport、AivUbMemChannel/Transport  │
│  ChannelEntity → device slab（handle 即 device 指针）  │
├─────────────────────────────────────────────────────┤
│ kernel 执行体（新建，填 hcomm primitives/aiv/ 空壳）    │
│  URMA: WQE 组装 + GM 写 sqVA + dbAddr 敲门 + CQ 轮询   │
│  UBMem: 指针直访 + flag/notify 同步 + fence           │
└─────────────────────────────────────────────────────┘
```

分步：

1. **控制面复用**：`RegisterMem`/`Connect` 不动，内部增加 AIV channel 创建路径（`AivChannelHelper::PreAllocChannels` 已就绪），产出 device 指针型 ChannelHandle。
2. **新增 host 侧导出 API**：`GetDeviceChannelHandle` / `GetRemoteMemWindow`（类比 nixl descriptor + `nixlGetPtr`），把 WQ/CQ/token 或远端映射窗口交给用户 kernel。
3. **新增 device API 头文件**：URMA 侧 `hixlDevWrite/WriteReduce/PollCq/Fence`；UBMem 侧 `hixlDevGetPtr/NotifyRecord/NotifyWait/Fence`。
4. **kernel 执行体**：在 `hcomm/src/base_comm/primitives/aiv/`（现为空壳）实现；URMA 路径参照 `UbConnLite::FillCommSqe/ProcessOneWqe` 移植位域组装；**先确认 AIV 对 dbAddr 直接 store 的硬件可行性**（doorbell 是第一优先级验证项）。

---

## 6. 一句话结论

HIXL 的 host 侧体系（RegisterMem/host-register 映射、单边地址语义、参数化 CommEngine、device 化的 notify 完成机制）在**语义上**已为 AIV 直驱铺好了路，hcomm 的 AIV 资源层（ChannelEntity/SqContext/IPC buffer 下发）也已基本就绪；但**工程上**，kernel 内可调用入口（device API 层）、device 侧句柄导出 API、kernel 侧执行体这三层完全不存在，必须新建。其中 AIV 直驱 URMA 还差 doorbell 手段这一关键硬件依赖验证；AIV 直驱 UBMem 闭环基本成立，只差同步原语标准化。

## 附：关键文件索引

| 主题 | 路径 |
|---|---|
| AIV 原语空壳 | `hcomm/src/base_comm/primitives/aiv/aiv_primitives_c_adpt.h/.cc` |
| AIV 框架/MC2 | `hcomm/src/legacy/ascend950/framework/aiv/`（aiv_ins、aiv_mc2、aiv_ins_preprocessor） |
| AIV channel 层 | `hcomm/src/base_comm/resources/endpoint_pairs/channels/aiv/` |
| WQ/CQ/CommContext 结构 | `hcomm/src/legacy/ascend950/common/types/mc2_type.h`；`hcomm/pkg_inc/hcomm/hcomm_res_entity_defs.h` |
| AICPU 原语（参照） | `hcomm/src/base_comm/primitives/api_c_adpt/`（hcomm_c_adpt、aicpu_ts_primitives_c_adpt） |
| URMA endpoint/mem | `hcomm/src/base_comm/resources/endpoints/`（urma_endpoint、cpu_urma_endpoint、ub_mem_endpoint）；`reged_mems/`（urma_mem、ub_mem） |
| jetty/doorbell 来源 | `hcomm/src/legacy/ascend950/unified_platform/resource/connection/dev_ub_connection.cc`（SetJettyInfo/GetUniqueId/SetWqInfo） |
| AICPU lite 连接/SQE | `.../unified_platform/resource/connection/aicpu/`（ub_conn_lite、rma_conn_lite、udma_data_struct.h） |
| 写后敲门 SQE | `.../unified_platform/resource/stream/aicpu/sqe_build_a5.h`；`transport/aicpu/ub_transport_lite_impl.cc` |
| AIV 直驱 URMA transport | `hcomm/src/legacy/ascend950/unified_platform/aiv/urma_direct_transport.cc`；`framework/resource_manager/transport/mem_transport_manager.cc` |
| HIXL 公开 API | `hixl/include/hixl/hixl.h`、`hixl_types.h` |
| HIXL 传输下发 | `hixl/src/hixl/cs/hixl_cs_client.cc`（LaunchDeviceKernel L770~807） |
| HIXL AICPU 算子 | `hixl/src/ops/hixl_kernel/hixl_batch_transfer.cc` |
| 910 AIV 直驱参照 | `hcomm/src/legacy/ascend910/algorithm/base/alg_aiv_template/aiv_communication_base.h`；`ascend910/pub_inc/transport_pub.h`（DBMode） |
