# HCOMM RoCE QP 创建流程 vs HIXL 原生 verbs QP 创建流程 对比分析

> 分析对象：
> - **hcomm**：`D:\commlib\hcomm`，当前 HEAD `3fa06876e`
> - **hixl**：`D:\commlib\hixl`，当前 HEAD `f6cc790b`
>
> 分析范围：A5（Ascend 950PR/950DT）Host RoCE（`roce:host`）路径；重点对比 **QP 创建完整调用链、每一步接口/出入参/代码位置，以及 QP 分流（hash/负载均衡）相关属性如何分配**。
>
> 说明：本文中的“代号路径:行号”均指向上述两个仓库的实际源码；行号对应当前 HEAD。

---

## 0. 结论先行

### 0.1 两条 QP 创建路径的本质区别

| 维度 | hcomm RoCE（Host CPU 路径） | HIXL 原生 Host RoCE（`roce_config.hixl_backend=true`） |
|---|---|---|
| 入口通道 | `HostCpuRoceChannel`（HCOMM CPU 引擎） | `HostRoceChannel`（HIXL CS） |
| QP 创建抽象层 | `HostRdmaConnection` → **HCCP RA**（`Ra*`）→ **RA Peer**（`RaPeer*`）→ **RS**（`Rs*`）→ 封装的 `libibverbs` | `NativeVerbs` → 直接 `dlopen("libibverbs.so.1")` 后调用 `ibv_*` |
| 底层创建 QP 的 API | 最终 `RsIbvCreateQp` → `ibv_create_qp` | 直接 `api_->create_qp` → `ibv_create_qp` |
| CQ / CompChannel | 每 QP 两个 CompChannel + 两个 CQ（`RaCqCreate` 内部 `RsIbvCreateCq`） | 每 QP 一个 CQ（`ibv_create_cq`），send/recv 共用，无 comp channel |
| 状态迁移 | `RsDrvQpInfoRelated` 做 `RESET→INIT`；`RaTypicalQpModify` 内部做 `INIT→RTR→RTS` | `InitializeQp` 做 `RESET→INIT`；`Connect` 内部 `ToRtr` + 单独 `RTS` |
| PSN | `RsDrvGetRandomNum` 读 `/dev/urandom`，取低 24 bit | `GenerateRandomPsn` 读 `/dev/urandom`，取低 24 bit |
| HRN plane / lbValue | 通过 `RocePortBindingConfig` + `lbMax_` 计算 `lbValue`，在 `RsTypicalQpModify` 完成后调用 `RaSetQpLbValue` → `roce_set_qp_lb_value` | 在 `HostRoceChannel::DoConnect` 由原子计数 `next_plane` 计算 `plane`；握手协商到对端；`Connect` 在 RTS 后调用 `roce_set_qp_lb_value`，并可选 `roce_get_qp_lb_value` 回读校验 |
| QP 数量策略 | 单通道可建多个 QP：`lbMax_ > 0 && queueNum == 1` 时按 `lbMax_` 建；否则按 `queueNum` 建 | 单通道一个 QP；多通道由 HIXL 多 worker / 多 channel 实现 |
| Hyper RoCE feature | `RaGetQpAttr` 取本地 feature；`RsTypicalQpModifyExtend` 中 `RsIbvNegoQpHyroceFeature` 协商 + `RsIbvModifyQpExtend` 下发 | 创建后 `ibv_query_qp_supported_hyroce_feature`；三阶段握手中 `ibv_nego_qp_hyroce_feature`；`Connect` 前 `ibv_modify_qp_extend` 下发 |
| 其他分流属性 | `udpSport`（L4 源端口，网络 hash 分流）、`lagPort`（bond 网络端口） | 不使用 `udpSport` / `lagPort`；无 `/etc/hcomm.cfg` 端口绑定配置 |

### 0.2 关于“QP 分 hash 的属性”的结论

**两个仓库里都没有“按 QP号计算 hash”的代码。** 所谓“QP 分 hash/分流”，实际由以下属性承担：

1. **`lbValue`（总线侧 plane / 负载均衡值）**：由 `roce_set_qp_lb_value(qp, lbValue)` 设置；对应 HRN 网卡的 `roce_get_qp_num` 返回的 `lbMax` 个 plane/总线端口。
   - hcomm：`lbValue = busPorts_.empty() ? (qpIndex % lbMax_) : busPorts_[qpIndex % busPorts_.size()]`（`qpIndex` 为通道内 QP 编号）；有 `/etc/hcomm.cfg` 的 `qp_bus_port_index_<phyId>` 配置时可指定具体端口。
   - HIXL：`plane = next_plane->fetch_add(1) % plane_count`（每 NIC+port 持久化原子计数器轮询），由 client 选定并通过握手同步给 server。
2. **`udpSport`（RoCE L4 源端口）**：真正参与网络侧 ECMP hash 的字段。hcomm 通过 `HcommChannelDesc.roceAttr.srcPortList` 让第 i 个 QP 使用 `srcPortList[i % queueNum]` 作为 UDP 源端口（`exchangeAllMems=true` 时置 0，不生效）；HIXL 不设置（`udpSport` 保持默认/0）。
3. **`lagPort`（bond 模式网络端口）**：hcomm 按 `netPorts_[i % netPorts_.size()] + 1` 分配（`/etc/hcomm.cfg` 的 `qp_net_port_index_<phyId>`）；通过 `ibv_modify_qp_extend(IBV_QP_ATTR_EXTEND_LAG_PORT)` 在 RTR 或 RTS 阶段绑定。HIXL 不使用。
4. 其余如 `tc/sl/retryCnt/retryTime/sqDepth/scqDepth` 是 QoS/可靠性/深度属性，不用于分流。

> 详细推导与代码片段见第 5 节。

---

## 1. 总览调用栈

### 1.1 hcomm 侧（Host CPU RoCE）

```mermaid
flowchart TD
    A["用户/上层: HcommChannelCreate / HcclChannelAcquire"] --> B["Channel::CreateChannel<br/>COMM_ENGINE_CPU + COMM_PROTOCOL_ROCE"]
    B --> C["HostCpuRoceChannel<br/>Init(): ParseInputParam / BuildConnection / BuildNotify / BuildBuffer"]
    C --> D["HostCpuRoceChannel::BuildConnection<br/>计算 loopTimes, ConfigureQp(i)"]
    D --> E["HostRdmaConnection::Init<br/>确定 qpMode (A5=OPBASE_QP_MODE)"]
    E --> F["Channel::GetStatus -> CreateQp()"]
    F --> G["HostRdmaConnection::CreateQp"]
    G --> G1["RaCreateCompChannel x2<br/>→ RaPeerCreateCompChannel → RsCreateCompChannel → RsIbvCreateCompChannel"]
    G --> G2["HrtRaCreateQpWithCq<br/>→ HrtRaCreateCq (RaCqCreate) + HrtRaNormalQpCreate (RaNormalQpCreate)"]
    G --> G3["RaSetQpAttrQos / Timeout / RetryCnt<br/>→ RaPeer → RsSetQpAttr* (仅写 qpCb 缓存)"]
    G2 --> H["HPCC RA<br/>RaCqCreate / RaNormalQpCreate"]
    H --> I["RA Peer<br/>RaPeerCqCreate / RaPeerNormalQpCreate"]
    I --> J["RS 服务层<br/>RsCqCreate / RsNormalQpCreate"]
    J --> K["RsDrvCreateCqWithChannel<br/>RsIbvCreateCq (ibv_create_cq)"]
    J --> L["RsDrvNormalQpCreate<br/>RsIbvCreateQp (ibv_create_qp)"]
    L --> M["RsDrvQpInfoRelated<br/>RsDrvQpQueryInfo: ibv_modify_qp -> INIT<br/>随机 PSN + 动态 GID"]
    F --> N["ExchangeData (socket 交换 QPN/PSN/GID/feature)"]
    N --> O["HostCpuRoceChannel::ModifyQp"]
    O --> P["HostRdmaConnection::ModifyQp<br/>RaGetQpAttr(local) x2"]
    P --> Q["RaTypicalQpModify<br/>→ RaPeerTypicalQpModify → RsTypicalQpModify"]
    Q --> Q1["RsTypicalQpModifyExtend<br/>Hyroce feature 协商 + UDP src port (extend)"]
    Q --> Q2["RsTypicalQpStateModifytoRtr<br/>ibv_modify_qp -> RTR"]
    Q --> Q3["RsTypicalQpModifyLagPort<br/>(按 directFlag 在 RTR/RTS 绑定)"]
    Q --> Q4["RsTypicalQpStateModifytoRts<br/>ibv_modify_qp -> RTS"]
    Q --> Q5["RsTypicalQpModifyUdpSport<br/>ibv_modify_qp_extend UDP_SRC_PORT"]
    P --> R["RaSetQpLbValue(lbValue)<br/>→ RaPeerSetQpLbValue → RsSetQpLbValue → RsRoceSetQpLbValue → roce_set_qp_lb_value"]
    F --> S["SyncAfterModifyQp + IbvPostRecv x16"]
```

**关键源码位置**：
- 通道与连接：`D:\commlib\hcomm\src\base_comm\resources\endpoint_pairs\channels\host\host_cpu_roce_channel.cc:210-347`、`:1060-1150`
- 单 QP 创建/改配：`D:\commlib\hcomm\src\base_comm\resources\endpoint_pairs\channels\host\host_rdma_connection.cc:74-143`、`:213-292`
- ORION 适配：`D:\commlib\hcomm\src\legacy\ascend950\unified_platform\external_system\orion_adapter_hccp.cc:2759-2857`、`:2887-2926`
- HCCP RA 客户端：`D:\commlib\hcomm\src\base_comm\resources\hccp\rdma_agent\client\ra_host.c:1923-2006`、`:2087-2110`、`:2175-2202`、`:2380-2413`
- RA Peer：`D:\commlib\hcomm\src\base_comm\resources\hccp\rdma_agent\peer\ra_peer.c:503-545`、`:1535-1571`、`:663-695`、`:1503-1635`
- RS 服务：`D:\commlib\hcomm\src\base_comm\resources\hccp\rdma_service\rs_rdma.c:1843-1904`、`:2560-2616`、`:2939-2993`、`:3299-3349`、`:3375-3400`
- 动态符号加载：`D:\commlib\hcomm\src\base_comm\resources\hccp\rdma_service\dl_ibverbs_function.c:55-189`、`:446-604`、`:970-979`、`:1168-1197`

### 1.2 HIXL 侧（原生 Host RoCE）

```mermaid
flowchart TD
    A["HixlCSClient::Create / Connect<br/>roce_config.hixl_backend=true"] --> B["Endpoint::Create<br/>IsHostRoce && RoceHixlBackend -> HostRoceEndpoint"]
    B --> C["HostRoceEndpoint::EndpointCreate<br/>NativeVerbs::Open(ip)"]
    C --> D["NativeVerbs::Open<br/>dlopen libibverbs.so.1 + dlsym 必要 ibv_*"]
    D --> E["遍历 ibv_get_device_list -> CreateDevice(nic, ip)"]
    E --> E1["ibv_open_device -> ibv_query_device"]
    E1 --> E2["FindGid: 遍历 port/GID；RoCEv2 校验"]
    E2 --> E3["LoadOptional: LoadPlanes (dlopen libhrn5 -> roce_get_qp_num)<br/>LoadExtend (dlopen libibv_extend.so)"]
    E3 --> E4["ibv_alloc_pd + next_plane 计数器初始化"]
    A --> F["HixlCSClient::Connect -> Channel::Connect"]
    F --> F1["CtrlMsg: SendCreateChannelRequest"]
    F1 --> G["HostRoceChannel::DoConnect"]
    G --> G1["Configure(desc) -> tc/sl/retry/depth"]
    G --> G2["NativeVerbs::CreateQp"]
    G2 --> H["ibv_create_cq (depth, send/recv 共用)"]
    G2 --> I["ibv_create_qp (IBV_QPT_RC)"]
    G2 --> J["InitializeQp: GenerateRandomPsn -> ibv_modify_qp INIT<br/>若 extend 可用: ibv_query_qp_supported_hyroce_feature"]
    G --> K["仅 client: plane = next_plane++ % plane_count"]
    K --> L["握手 Prepare/Negotiate/Ready<br/>(qpn,psn,mtu,read_depth,plane_count,plane,gid,feature)"]
    L --> M["SetPeer: 校验 plane_count 一致并采用 peer.plane"]
    L --> N["Negotiate: 双方 feature 均存在时 ibv_nego_qp_hyroce_feature"]
    L --> O["Ready -> ConnectPeer"]
    O --> P["NativeVerbs::Connect"]
    P --> P1["ApplyQpFeature: ibv_modify_qp_extend"]
    P1 --> P2["ToRtr: query_port/RefreshGid<br/>ibv_modify_qp -> RTR"]
    P2 --> P3["ibv_modify_qp -> RTS"]
    P3 --> P4["roce_set_qp_lb_value(qp, plane)<br/>若符号存在: roce_get_qp_lb_value 回读校验"]
```

**关键源码位置**：
- verbs 实现：`D:\commlib\hixl\src\hixl\cs\host_roce\host_roce_verbs.cc:343-1012`
- 通道与端点：`D:\commlib\hixl\src\hixl\cs\host_roce\host_roce_channel.cc:263-301`、`:566-623`；`host_roce_endpoint.cc:134-158`
- 动态符号加载：`D:\commlib\hixl\src\hixl\cs\host_roce\host_roce_verbs_loader.cc:55-157`
- 握手编解码：`D:\commlib\hixl\src\hixl\cs\host_roce\host_roce_handshake.cc:103-153`

---

## 2. HCOMM RoCE QP 创建完整流程

> 以 A5 Host RoCE（`roce:host`、CPU 引擎）为主线；对应 HIXL 在 `roce_config.hixl_backend=false` 时走的正是这一路径。设备侧 AICPU RoCE（`AicpuTsRoceHostLocChannel`）在 2.7 节补充差异。

### 2.1 前置：Endpoint 初始化与 RDMA 设备能力

**入口**：上层通过 `HcommEndpointCreate` 或 `HcclChannelAcquire` 创建/初始化 `CpuRoceEndpoint`。

**关键流程**（`D:\commlib\hcomm\src\base_comm\resources\endpoints\cpu_roce_endpoint.cc:186-283`）：

1. `CpuRoceEndpoint::Init()` 校验 `locType == ENDPOINT_LOC_TYPE_HOST` 和 `DevType 950/960`；
2. 将 `commAddr` 转为 `IpAddress`；
3. `EndpointCtxMgr::Acquire(ctxKey{devPhyId, COMM_PROTOCOL_ROCE, locType, ipAddr}, ...)` 拿到 `ctxHandle_`（底层由 `RdmaHandleManager` 通过 `RaRdevInit` 等初始化 RDMA 设备）；
4. 调用 `GetCapabilities()` 获取 `maxMsgSize` 和 `lbMax`；
5. 用 `useAllocMemBase = (caps.lbMax > 0)` 创建 `RoceRegedMemMgr`（D2N=UB 场景的内存注册行为），并构造 `ServerSocketContext`。

**`CpuRoceEndpoint::GetCapabilities` 代码**（`cpu_roce_endpoint.cc:243-283`）：

```cpp
HcclResult CpuRoceEndpoint::GetCapabilities(Capabilities& caps)
{
    if (!isCapabilitiesAvailable_) {
        struct RdevAttr rdevAttr {};
        int ret = RaRdevGetAttr(ctxHandle_, &rdevAttr);
        // ...
        capabilities_.maxMsgSize = rdevAttr.maxMsgSize;

        capabilities_.lbMax = 0;
        ret = RaGetLbMax(ctxHandle_, &(capabilities_.lbMax));
        // ...
        isCapabilitiesAvailable_ = true;
    }
    caps = capabilities_;
    return HCCL_SUCCESS;
}
```

**接口与出入参**：

| 接口 | 签名 | 入参 | 出参/返回 | 说明 |
|---|---|---|---|---|
| `RaRdevGetAttr` | `int RaRdevGetAttr(void *rdevHandle, struct RdevAttr *attr)` | `rdevHandle`：Endpoint 上下文句柄 | `attr->status/maxMsgSize/maxQpWr/maxCqe/extCap`；0 成功，非 0 失败 | `maxMsgSize` 来自 verbs `ibv_query_device.max_msg_sz`（RoCE 下 `maxReadSize/maxWriteSize/maxMsgSize` 为 union 共用）；`extCap` 含 `HCCP_EXT_CAP_DEV_NDR/NDA/...` |
| `RaGetLbMax` | `int RaGetLbMax(void *rdevHandle, int *lbMax)` | `rdevHandle` | `lbMax`：HRN 网卡负载均衡/plane 数；0 成功，非 0 失败 | 调用链：`RaGetLbMax` → `RaPeerGetLbMax` → `RsGetLbMax` → `RsRoceGetQpNum(rdevCb->ibCtx, lbMax)` → `libhrn5` 的 `roce_get_qp_num` |

`RaGetLbMax` 调用链（`D:\commlib\hcomm\src\base_comm\resources\hccp\rdma_agent\peer\ra_peer.c:1377-1389` + `rdma_service\rs_rdma.c:2842-2851`）：

```c
// ra_peer.c
int RaPeerGetLbMax(struct RaRdmaHandle *rdmaHandle, int *lbMax)
{
    unsigned int phyId = rdmaHandle->rdevInfo.phyId;
    int ret = RsGetLbMax(phyId, rdmaHandle->rdevIndex, lbMax);
    // ...
}

// rs_rdma.c
RS_ATTRI_VISI_DEF int RsGetLbMax(unsigned int phyId, unsigned int rdevIndex, int *lbMax)
{
    struct RsRdevCb *rdevCb = NULL;
    int ret = RsQueryRdevCb(phyId, rdevIndex, &rdevCb);
    CHK_PRT_RETURN(ret != 0, ..., ret);
    return RsRoceGetQpNum(rdevCb->ibCtx, lbMax);
}
```

`RsRoceGetQpNum` 符号缺失时的语义（`dl_ibverbs_function.c:1188-1197`）：

```c
int RsRoceGetQpNum(struct ibv_context *context, int *qpNum)
{
    CHK_PRT_RETURN(qpNum == NULL, hccp_err("param error, qpNum is NULL"), -EINVAL);
    if (gHrnOps.rsRoceGetQpNum == NULL) {
        *qpNum = 0;
        return 0;
    }
    return gHrnOps.rsRoceGetQpNum(context, qpNum);
}
```

即：**普通网卡/无 hrn 库时 `lbMax = 0`，不进入多 plane 逻辑**。

---

### 2.2 Channel 初始化：确定 QP 数量与分流属性

**入口**：`Channel::Init()`（模板方法）依次调用 `HostCpuRoceChannel` 覆写点：
`ParseInputParam()` → `StartListen()` → `BuildSocket()` → `BuildConnection()` → `BuildNotify()` → `BuildBuffer()`。
其中与 QP 创建相关的是 `ParseInputParam()` 与 `BuildConnection()`。

#### 2.2.1 `HostCpuRoceChannel::ParseInputParam()`（`host_cpu_roce_channel.cc:210-265`）

```cpp
HcclResult HostCpuRoceChannel::ParseInputParam()
{
    CHK_RET(Channel::ParseInputParam());

    if (channelDesc_.exchangeAllMems) { // true for HIXL, false for HCCL
        // HIXL: 从 endpoint 收集全部已注册内存
        ...
    } else {
        // HCCL: 从 channelDesc_.memHandles 收集内存
        ...
        CHK_RET(GetConfigMgr().GetRocePortBindingConfig().Get(local_.devicePhyId, netPorts_, busPorts_));
    }

    auto* localCpuRoceEpPtr = dynamic_cast<CpuRoceEndpoint*>(local_.epPtr);
    ...
    CpuRoceEndpoint::Capabilities caps{};
    CHK_RET(localCpuRoceEpPtr->GetCapabilities(caps));
    maxMsgSize_ = caps.maxMsgSize;
    lbMax_ = caps.lbMax;
    ...
    return HCCL_SUCCESS;
}
```

注意：
- `exchangeAllMems == true`（HIXL 单边场景）时**不读取** `/etc/hcomm.cfg` 的 `netPorts_/busPorts_`（二者保持空）；
- `lbMax_` 来自 `CpuRoceEndpoint::GetCapabilities`。

#### 2.2.2 端口绑定配置读取（`/etc/hcomm.cfg`）

`D:\commlib\hcomm\src\base_comm\config_mgr\roce_port_binding_config.cc:39-104`：

```cpp
static HcclResult ReadPortList(RaInfo& info, HccnCfgKey key, uint32_t maxPort, std::vector<uint16_t>& ports)
{
    unsigned int valueLen = HCCN_CFG_BUFFER_LEN;
    std::string value(valueLen, '\0');
    const int ret = RaGetHccnCfg(&info, key, value.data(), &valueLen);
    // value 形如 "0,1,2"，解析为 uint16_t 列表
    // 规则：最多 32 项；每个值必须 [0, maxPort]；越界返回 HCCL_E_PARA
}

HcclResult RocePortBindingConfig::Get(uint32_t devPhyId, std::vector<uint16_t>& netPorts,
                                      std::vector<uint16_t>& busPorts)
{
    // key: HCCN_CFG_QP_NET_PORT_INDEX  -> "qp_net_port_index_<phyId>"
    // key: HCCN_CFG_QP_BUS_PORT_INDEX  -> "qp_bus_port_index_<phyId>"
    CHK_RET(ReadPortList(info, HCCN_CFG_QP_NET_PORT_INDEX, UINT16_MAX - 1U, parsed.netPorts));
    CHK_RET(ReadPortList(info, HCCN_CFG_QP_BUS_PORT_INDEX, UINT16_MAX, parsed.busPorts));
    ...
}
```

#### 2.2.3 `HostCpuRoceChannel::BuildConnection()` 与 `ConfigureQp()`（`host_cpu_roce_channel.cc:299-347`）

```cpp
HcclResult HostCpuRoceChannel::BuildConnection()
{
    CHK_RET(Channel::BuildConnection());
    u32 loopTimes = 0;
    if (lbMax_ > 0 && channelDesc_.roceAttr.queueNum == 1) { // 1825场景且默认qp数量
        loopTimes = lbMax_;
    } else {
        loopTimes = channelDesc_.roceAttr.queueNum;
    }
    CHK_RET(CheckRoceBusPorts(busPorts_, loopTimes, lbMax_));
    HostRdmaConnection::RoceAttr roceAttr = BuildRoceAttrFromDesc();
    for (u32 i = 0; i < loopTimes; i++) {
        std::unique_ptr<HostRdmaConnection> conn;
        EXCEPTION_CATCH(
            conn = std::make_unique<HostRdmaConnection>(local_.socket, local_.rdmaHandle), return HCCL_E_INTERNAL);
        CHK_PTR_NULL(conn);
        CHK_RET(conn->Init());
        conn->SetRoceAttr(roceAttr);
        ConfigureQp(*conn, i);
        connections_.emplace_back(std::move(conn));
    }
    connNum_ = connections_.size();
    wqeNums_.resize(connNum_, 0);
    HCCL_INFO("[%s::%s] Success, Qp count = %u", channelClassName_, __func__, connNum_);
    return HCCL_SUCCESS;
}

void HostCpuRoceChannel::ConfigureQp(HostRdmaConnection& conn, u32 qpIndex) const
{
    const auto& roceAttr = conn.GetRoceAttr();
    s32 lbValue = -1;
    if (lbMax_ > 0) {
        const u32 port = busPorts_.empty() ? qpIndex % lbMax_ : busPorts_[qpIndex % busPorts_.size()];
        lbValue = static_cast<s32>(port);
        conn.SetLbValue(lbValue);
    }
    const auto* srcPortList = channelDesc_.roceAttr.srcPortList;
    const u32 udpSport = (!channelDesc_.exchangeAllMems && srcPortList != nullptr) ?
                             static_cast<u32>(srcPortList[qpIndex % roceAttr.queueNum]) : 0;
    conn.SetUdpSport(udpSport);
    const uint16_t lagPort = netPorts_.empty() ? 0 : netPorts_[qpIndex % netPorts_.size()] + 1;
    conn.SetLagPort(lagPort);
    HCCL_INFO(
        "[%s::%s] QpInfo[%u]: lbValue[%d], serviceLevel[%u], trafficClass[%u], retryCnt[%u], retryInterval[%u], "
        "udpSport[%u], sqDepth[%u], scqDepth[%u], lagPort[%u].",
        channelClassName_, __func__, qpIndex, lbValue, roceAttr.sl, roceAttr.tc, roceAttr.retryCnt,
        roceAttr.retryInterval, udpSport, roceAttr.sqDepth, roceAttr.scqDepth, static_cast<u32>(lagPort));
}
```

**`BuildRoceAttrFromDesc()`**（`host_cpu_roce_channel.cc:285-297`）把 `HcommChannelDesc.roceAttr` 的 `queueNum/sl/tc/retryCnt/retryInterval/sqDepth/scqDepth` 拷贝到 `HostRdmaConnection::RoceAttr`；`INVALID_UINT` 归一为 0，底层以 0 表示默认深度。

**`HostRdmaConnection::Init` / `SetRoceAttr`**（`host_rdma_connection.h:72-80` + `.cc:29-56`）：

```cpp
// host_rdma_connection.h
void SetRoceAttr(const RoceAttr& roceAttr)
{
    roceAttr_ = roceAttr;
    qpInfo_.serviceLevel = roceAttr.sl;
    qpInfo_.trafficClass = roceAttr.tc;
    qpInfo_.retryCnt = roceAttr.retryCnt;
    qpInfo_.retryInterval = roceAttr.retryInterval;
    qpInfo_.attr.maxWr = roceAttr.sqDepth;
}

// host_rdma_connection.cc
HcclResult HostRdmaConnection::Init()
{
    if (rdmaConnStatus_ != RdmaConnStatus::CLOSED) { return HCCL_SUCCESS; }
    int qpMode = 0;
    DevType devType;
    CHK_RET(hrtGetDeviceType(devType));
    if (hcomm::EqualToOrGreaterThan950().value_or(false)) {
        qpMode = Hccl::OPBASE_QP_MODE;           // A5
    } else if (devType == DevType::DEV_TYPE_910B) {
        qpMode = Hccl::QP_FLAG_RC;
    } else {
        return HCCL_E_NOT_SUPPORT;
    }
    qpInfo_.qpMode = qpMode;
    qpInfo_.rdmaHandle = rdmaHandle_;
    rdmaConnStatus_ = RdmaConnStatus::INIT;
    return HCCL_SUCCESS;
}
```

**本阶段接口与出入参总表**：

| 接口 | 签名/位置 | 入参 | 出参/返回 | 说明 |
|---|---|---|---|---|
| `RocePortBindingConfig::Get` | `HcclResult Get(uint32_t devPhyId, std::vector<uint16_t>& netPorts, std::vector<uint16_t>& busPorts)`（`roce_port_binding_config.cc:85-104`） | `devPhyId` | `netPorts`、`busPorts`；`HCCL_SUCCESS` 或 `HCCL_E_PARA` | 读取 `/etc/hcomm.cfg` 的 `qp_net_port_index_<id>` / `qp_bus_port_index_<id>` |
| `CheckRoceBusPorts` | `HcclResult CheckRoceBusPorts(const std::vector<uint16_t>& busPorts, uint32_t qpCount, uint32_t lbMax)`（`roce_port_binding_config.cc:19-37`） | 端口列表、QP 数、lbMax | `HCCL_SUCCESS` / `HCCL_E_PARA` | `lbMax==0` 时忽略 busPorts 并告警；`lbMax>0` 时检查前 `min(qpCount, busPorts.size())` 项均 `< lbMax` |
| `HostRdmaConnection::RoceAttr` | struct（`host_rdma_connection.h:45-53`） | — | `queueNum/retryCnt/retryInterval/tc/sl/sqDepth/scqDepth` | 通道级 RoCE 配置 |
| `HostRdmaConnection::SetLbValue/SetUdpSport/SetLagPort` | 内联 setter（`host_rdma_connection.h:69-71`） | `lbValue` / `udpSport` / `lagPort` | 无 | 写入 `qpInfo_.lbValue/udpSport/lagPort`；`lbValue` 默认 `-1`、`lagPort` 默认 `0`、`udpSport` 默认 `0` |

---

### 2.3 阶段一：HostRdmaConnection::CreateQp（CompChannel + CQ + QP）

**调用时机**：建链状态机 `HostCpuRoceChannel::GetStatus()`（`host_cpu_roce_channel.cc:392-460`）：
`INIT`（检查 socket）→ `SOCKET_OK`（`ExchangeCapability`）→ `CAP_EXCHANGED`（`CreateQp()`）→ `QP_CREATED`（`ExchangeData` 交换 QPN/PSN/GID/feature）→ `DATA_EXCHANGE`（`ModifyQp()`）→ `QP_MODIFIED`（`SyncAfterModifyQp` + `IbvPostRecv × 16`）→ `CONN_OK/READY`。

**`HostRdmaConnection::CreateQp()` 代码**（`host_rdma_connection.cc:74-143`，节选）：

```cpp
HcclResult HostRdmaConnection::CreateQp()
{
    if (socket_->GetStatus() != Hccl::SocketStatus::OK) {
        return HCCL_E_AGAIN;
    }

    // 1) 创建 send/recv 两个 completion channel
    s32 ret = RaCreateCompChannel(qpInfo_.rdmaHandle, &sendCompChannel_);
    // ...
    ret = RaCreateCompChannel(qpInfo_.rdmaHandle, &recvCompChannel_);
    // ...

    // 2) 创建 CQ + QP（A5 走非 hdc 模式：HrtRaCreateCq + HrtRaNormalQpCreate）
    Hccl::CqInfo cq(nullptr, nullptr, nullptr, roceAttr_.scqDepth, -1, -1);
    CHK_RET(Hccl::HrtRaCreateQpWithCq(
        qpInfo_.rdmaHandle, -1, -1, sendCompChannel_, recvCompChannel_, qpInfo_, cq, isHdcMode_));

    // 3) 把 QoS/超时/重传写入 qpInfo_（底层只写入 qpCb 缓存，ModifyQp 时才下发到硬件）
    struct QosAttr qosAttr = {};
    qosAttr.tc = qpInfo_.trafficClass;
    qosAttr.sl = qpInfo_.serviceLevel;
    ...
    ret = RaSetQpAttrQos(qpInfo_.qpHandle, &qosAttr);
    // ...
    ret = RaSetQpAttrTimeout(qpInfo_.qpHandle, &(qpInfo_.retryInterval));
    // ...
    ret = RaSetQpAttrRetryCnt(qpInfo_.qpHandle, &(qpInfo_.retryCnt));
    // ...
    rdmaConnStatus_ = RdmaConnStatus::QP_CREATED;
    return HCCL_SUCCESS;
}
```

**阶段一调用链（Mermaid 时序）**：

```mermaid
sequenceDiagram
    participant HR as HostRdmaConnection
    participant ORA as HrtRa* (orion_adapter_hccp)
    participant RA as HCCP RA (ra_host.c)
    participant PEER as RA Peer (ra_peer.c)
    participant RS as RS (rs_rdma.c)
    participant IBV as libibverbs (dl_ibverbs_function.c)

    HR->>RA: RaCreateCompChannel(rdmaHandle, &sendCompChannel/&recvCompChannel)
    RA->>PEER: raCreateCompChannel(rdmaHandle, compChannel)
    PEER->>RS: RsCreateCompChannel(phyId, rdevIndex, compChannel)
    RS->>IBV: RsIbvCreateCompChannel(rdevCb->ibCtx) → ibv_create_comp_channel
    RS-->>HR: 两个 ibv_comp_channel*

    HR->>ORA: HrtRaCreateQpWithCq(rdmaHandle, -1, -1, sendCh, recvCh, qpInfo, cq, isHdcMode=false)
    ORA->>ORA: cq.depth 缺省 MAX_CQ_DEPTH；构造 QpConfig(maxWr, sge, -1, -1)
    ORA->>RA: HrtRaCreateCq → RaCqCreate(rdmaHandle, &attr)
    RA->>PEER: raCqCreate → RaPeerCqCreate
    PEER->>RS: RsCqCreate(phyId, rdevIndex, attr)
    RS->>RS: RsDrvCreateCqWithChannel(cqContext, attr)
    RS->>IBV: RsIbvCreateCq ×2 (send/recv, 带 comp channel) → ibv_create_cq
    RS-->>ORA: cq.context/sendCq/recvCq 回填到 qpInfo

    ORA->>ORA: HrtRaNormalQpCreate(rdmaHandle, qpInfo)
    ORA->>RA: RaNormalQpCreate(rdmaHandle, &ibv_qp_init_attr, &qpHandle, &qp)
    RA->>PEER: RaPeerNormalQpCreate
    PEER->>RS: RsNormalQpCreate(phyId, rdevIndex, qpInitAttr, &qpResp, &qp)
    RS->>RS: RsBuildUpQpcb(cqContext, qpInitAttr, &qpCb)
    RS->>RS: RsDrvNormalQpCreate(qpCb, qpInitAttr)
    RS->>IBV: RsIbvCreateQp(pd, qpInitAttr) → ibv_create_qp(IBV_QPT_RC)
    RS->>IBV: RsIbvQueryQp(qp, &qpAttr, IBV_QP_CAP, qpInitAttr)
    RS->>RS: RsDrvQpInfoRelated → RsDrvQpQueryInfo
    RS->>IBV: RsIbvModifyQp(qp, attr{IBV_QPS_INIT,...}) → ibv_modify_qp
    RS->>IBV: RsIbvQueryGid → ibv_query_gid
    RS->>RS: /dev/urandom 取 24bit PSN；记录 qpn/gidIdx/gid
    RS-->>HR: qpHandle、qpInfo.qp/qpHandle/qpn/psn/gidIdx/gid

    HR->>RA: RaSetQpAttrQos/Timeout/RetryCnt(qpHandle, ...)
    RA->>PEER: RaPeerSetQpAttr*
    PEER->>RS: RsSetQpAttr*(phyId, rdevIndex, qpn, ...)
    RS-->>HR: 仅更新 qpCb->qosAttr / timeout / retryCnt 缓存
```

**逐接口/出入参**：

| 序号 | 接口 | 签名与位置 | 入参 | 出参/返回 | 说明 |
|---|---|---|---|---|---|
| 1 | `HostRdmaConnection::CreateQp` | `HcclResult CreateQp()`（`host_rdma_connection.cc:74-143`） | 无（使用成员 `socket_/rdmaHandle_/qpInfo_/roceAttr_`） | 成功返回 `HCCL_SUCCESS` 并写 `qpInfo_.qpHandle/qp/sendCq/recvCq/context` 等；失败 `HCCL_E_NETWORK` 等 | 先建 comp channel，再建 CQ+QP，最后写 QoS/timeout/retry 缓存 |
| 2 | `RaCreateCompChannel` | `int RaCreateCompChannel(const void *rdmaHandle, void **compChannel)`（`hccp.h:350`，实现 `ra_host.c:2087-2110`） | `rdmaHandle`：RDMA 设备句柄 | `*compChannel`：`struct ibv_comp_channel *`；0 成功，非 0 失败 | 两路 comp channel 分别给 send/recv CQ |
| 3 | `HrtRaCreateQpWithCq` | `HcclResult HrtRaCreateQpWithCq(RdmaHandle rdmaHandle, s32 sqEvent, s32 rqEvent, void* sendChannel, void* recvChannel, QpInfo& info, CqInfo& cq, bool isHdcMode)`（`orion_adapter_hccp.cc:2759-2806`） | `rdmaHandle`；`sqEvent/rqEvent=-1`；`sendChannel/recvChannel`；`qpInfo_`（`maxWr/srqContext/...`）；`cq`（`depth=scqDepth`）；`isHdcMode=false` | 0/`HCCL_SUCCESS` 或错误码；回填 `info.context/sendCq/recvCq/qpHandle/qp`；失败时销毁已建 CQ | `cq.depth==0` 时取 `MAX_CQ_DEPTH`；非 HDC 走 `HrtRaCreateCq` + `HrtRaNormalQpCreate` |
| 4 | `RaCqCreate` | `int RaCqCreate(void *rdevHandle, struct CqAttr *attr)`（`hccp.h:372`，`ra_host.c:1923-1945`） | `rdevHandle`；`attr`：`qpContext/ibSendCq/ibRecvCq/sendCqDepth/recvCqDepth/sendCqEventId/recvCqEventId/sendChannel/recvChannel/srqContext` | 回填 `*ibSendCq/*ibRecvCq/*qpContext`；0 成功 | 校验 `rdevHandle/rdmaOps/attr` 非空后转发 `raCqCreate` |
| 5 | `RaPeerCqCreate` | `int RaPeerCqCreate(struct RaRdmaHandle *rdmaHandle, struct CqAttr *attr)`（`ra_peer.c:1503-1517`） | 同上 | 返回 `RsCqCreate` 结果 | 加 `gRaPeerMutex[phyId]` 后调 `RsSetCtx` + `RsCqCreate` |
| 6 | `RsCqCreate` | `int RsCqCreate(unsigned int phyId, unsigned int rdevIndex, struct CqAttr *attr)`（`rs_rdma.c:2939-2993`） | `phyId/rdevIndex/attr` | 写 `*attr->qpContext`；0 成功 | 有 comp channel 输入时走 `RsDrvCreateCqWithChannel`（`rs_drv_rdma.c:1268-1292`）创建 SQ/RQ 两个 CQ；若无 channel 则 `RsCreateCqEvent` |
| 7 | `RsIbvCreateCq` | `struct ibv_cq *RsIbvCreateCq(struct ibv_context *context, int cqe, void *cqContext, struct ibv_comp_channel *channel, int compVector)`（`dl_ibverbs_function.c:947-957`） | `context`、`cqe`、`cqContext=NULL`、`channel`、`compVector` | `ibv_cq*`，NULL 表示失败 | 通过 `dlsym` 的 `ibv_create_cq` 调用 |
| 8 | `HrtRaNormalQpCreate` | `HcclResult HrtRaNormalQpCreate(RdmaHandle rdmaHandle, QpInfo& qp)`（`orion_adapter_hccp.cc:2887-2926`） | `rdmaHandle`、`qp`（`context/sendCq/recvCq/srq/attr.maxWr/attr.maxSendSge/attr.maxRecvSge`） | 0/`HCCL_SUCCESS`；回填 `qp.qpHandle/qp.qp` | 构造 `ibv_qp_init_attr`：`qp_type=IBV_QPT_RC`、`max_inline_data=MAX_INLINE_DATA`、`max_send_wr=qp.attr.maxWr`、`max_recv_wr=(srq?0:maxWr)` 等；调用 `RaNormalQpCreate` |
| 9 | `RaNormalQpCreate` | `int RaNormalQpCreate(void *rdevHandle, struct ibv_qp_init_attr *qpInitAttr, void **qpHandle, void **qp)`（`hccp.h:396`，`ra_host.c:1973-2006`） | `rdevHandle`、`qpInitAttr` | `*qpHandle`（`RaQpHandle*`）、`*qp`（`ibv_qp*`）；0/错误码 | 转发 `raNormalQpCreate` |
| 10 | `RaPeerNormalQpCreate` | `int RaPeerNormalQpCreate(struct RaRdmaHandle *rdmaHandle, struct ibv_qp_init_attr *qpInitAttr, void **qpHandle, void **qp)`（`ra_peer.c:1535-1571`） | 同上 | 同上；回填 `qpPeer->phyId/qpn/psn/gidIdx/rdmaHandle/rdmaOps` | 加锁后调 `RsNormalQpCreate`，分配 `RaQpHandle` |
| 11 | `RsNormalQpCreate` | `int RsNormalQpCreate(unsigned int phyId, unsigned int rdevIndex, struct ibv_qp_init_attr *qpInitAttr, struct RsQpResp *qpResp, void **qp)`（`rs_rdma.c:3299-3349`） | `phyId/rdevIndex/qpInitAttr`（`qp_context` 必须为 `RsCqContext*`） | `*qp`、`qpResp->qpn/gidIdx/psn/gid`；0 / `-EINVAL` / `-ENOMEM` | 校验 `rdevCb == cqContext->rdevCb`；`RsBuildUpQpcb` 分配 `RsQpCb` 并填 `txDepth/rxDepth/ibPd/ibSendCq/ibRecvCq/channel/eqNum`；`RsDrvNormalQpCreate`；把 `qpCb` 加入 `rdevCb->qpList` 并 `qpCnt++` |
| 12 | `RsDrvNormalQpCreate` | `int RsDrvNormalQpCreate(struct RsQpCb *qpCb, struct ibv_qp_init_attr *qpInitAttr)`（`rs_drv_rdma.c:1336-1372`） | `qpCb`、verb 初始化属性 | 0 / `-ENOMEM` / `-EOPENSRC` | `RsIbvCreateQp(qpCb->ibPd, qpInitAttr)` → `ibv_create_qp`；随后 `RsIbvQueryQp(qp, &qpAttr, IBV_QP_CAP, qpInitAttr)`；`RsDrvQpInfoRelated`；失败 `RsIbvDestroyQp` |
| 13 | `RsIbvCreateQp` | `struct ibv_qp *RsIbvCreateQp(struct ibv_pd *pd, struct ibv_qp_init_attr *qpInitAttr)`（`dl_ibverbs_function.c:970-979`） | `pd`、`qpInitAttr` | `ibv_qp*` / NULL | 调 `dlsym` 的 `ibv_create_qp` |
| 14 | `RsDrvQpInfoRelated` | `int RsDrvQpInfoRelated(struct RsQpCb *qpCb, struct RsRdevCb *rdevCb, struct ibv_port_attr *attr, struct ibv_qp_attr *qpAttr)`（`rs_drv_rdma.c:838-871`） | `qpCb/rdevCb/attr/qpAttr` | 0 / `-EOPENSRC` / `-ESAFEFUNC` | 调 `RsDrvQpQueryInfo`；`/dev/urandom` 取 `randNum`，`psn = randNum & 0xffffff`；记录 `qpn=ibQp->qp_num`、`lid=attr->lid`；`rsCb->notifyType!=NO_USE` 时填 `notifyMr(addr/len/rkey)`；拷贝 `gid` |
| 15 | `RsDrvQpQueryInfo` | `STATIC int RsDrvQpQueryInfo(struct RsQpCb *qpCb, struct RsRdevCb *rdevCb, struct ibv_port_attr *attr, struct ibv_qp_attr *qpAttr, union ibv_gid *gidTmp)`（`rs_drv_rdma.c:790-814`） | `qpCb/rdevCb/attr` | 0 / 错误码；写 `qpCb->qpInfoLo.gidIdx` 与 `gidTmp` | `qpAttr->qp_state=IBV_QPS_INIT`、`pkey_index=0`、`port_num=rdevCb->ibPort`、`qp_access_flags=DEFAULT_ACCESS_FLAG`；`RsIbvModifyQp(..., IBV_QP_STATE|IBV_QP_PKEY_INDEX|IBV_QP_PORT|IBV_QP_ACCESS_FLAGS)`；`RsDrvGetGidIndex`；`RsIbvQueryGid` |
| 16 | `RaSetQpAttrQos` | `int RaSetQpAttrQos(void *qpHandle, struct QosAttr *attr)`（`hccp.h:969`，`ra_host.c:2030-2047`） | `qpHandle`、`attr->tc/sl` | 0 / 非 0 | 经 `RaPeerSetQpAttrQos` → `RsSetQpAttrQos`（`rs.c:2019-2033`）只更新 `qpCb->qosAttr.tc/sl` |
| 17 | `RaSetQpAttrTimeout` | `int RaSetQpAttrTimeout(void *qpHandle, unsigned int *timeout)`（`hccp.h:980`，`ra_host.c:2049-2066`） | `qpHandle`、`timeout`（指数值） | 0 / 非 0 | `RsSetQpAttrTimeout`（`rs.c:2035-2049`）只写 `qpCb->timeout` |
| 18 | `RaSetQpAttrRetryCnt` | `int RaSetQpAttrRetryCnt(void *qpHandle, unsigned int *retryCnt)`（`hccp.h:991`，`ra_host.c:2068-2085`） | `qpHandle`、`retryCnt` | 0 / 非 0 | `RsSetQpAttrRetryCnt`（`rs.c:2051-2065`）只写 `qpCb->retryCnt` |

> 注意：`RaGetLbMax` 走的是 `RaPeerGetLbMax`（`ra_peer.c:1377`）；`RaCreateCompChannel/RaCqCreate/RaNormalQpCreate` 走的是 `RdmaHandle->rdmaOps`（Host 侧为 `gRaPeerRdmaOps`，`ra_host.c:137-193`），不是 HDC 路径。

---

### 2.4 阶段二：QP 属性交换（socket）

`HostCpuRoceChannel::ExchangeData()`（`host_cpu_roce_channel.cc:1078-1104`）通过 `exchangeTransfer_.StepExchange(local_.socket, packFn, unpackFn)` 交换：
- 本端 `notifyNum` 和 `localDpuNotifyIds_`；
- 本端注册的 RMA buffer 列表；
- 每个 `HostRdmaConnection` 的 QP 属性 DTO（`ExchangeRdmaConnDto`）。

`HostRdmaConnection::GetExchangeDto`（`host_rdma_connection.cc:175-198`）：

```cpp
HcclResult HostRdmaConnection::GetExchangeDto(std::unique_ptr<Hccl::Serializable>& locQpAttrserial)
{
    if (rdmaConnStatus_ != RdmaConnStatus::QP_CREATED && rdmaConnStatus_ != RdmaConnStatus::QP_MODIFIED) {
        return HCCL_E_AGAIN;
    }

    struct QpAttr localQpAttr {};
    s32 ret = RaGetQpAttr(qpInfo_.qpHandle, &localQpAttr);
    if (ret != 0) { return HCCL_E_ROCE_CONNECT; }

    std::unique_ptr<ExchangeRdmaConnDto> dto = nullptr;
    EXCEPTION_CATCH(
        dto = std::make_unique<ExchangeRdmaConnDto>(localQpAttr.qpn, localQpAttr.psn, localQpAttr.gidIdx),
        return HCCL_E_PTR);
    CHK_SAFETY_FUNC_RET(memcpy_s(dto->gid_, HCCP_GID_RAW_LEN, localQpAttr.gid, HCCP_GID_RAW_LEN));
    CHK_SAFETY_FUNC_RET(
        memcpy_s(dto->feature_, HYPER_FEATURE_LEN, &localQpAttr.feature, HYPER_FEATURE_LEN)); // feature 扩展
    locQpAttrserial = std::unique_ptr<Hccl::Serializable>(std::move(dto));
    return HCCL_SUCCESS;
}
```

`RaGetQpAttr` 在 RA 层直接从 handle 缓存取值（不查硬件）（`ra_host.c:2175-2202`）：

```cpp
HCCP_ATTRI_VISI_DEF int RaGetQpAttr(void *qpHandle, struct QpAttr *attr)
{
    struct RaQpHandle *raQpHandle = (struct RaQpHandle *)qpHandle;
    ...
    attr->qpn = raQpHandle->qpn;
    attr->udpSport = raQpHandle->typicalQpAttr.udpSport;
    attr->pathMtu = raQpHandle->typicalQpAttr.pathMtu;
    attr->vendorPrivInfo = raQpHandle->typicalQpAttr.vendorPrivInfo;
    attr->psn = raQpHandle->psn;
    attr->gidIdx = raQpHandle->gidIdx;
    (void)memcpy_s(attr->gid, HCCP_GID_RAW_LEN, raQpHandle->rdmaHandle->gid, HCCP_GID_RAW_LEN);
    if (raQpHandle->rdmaOps != NULL && raQpHandle->rdmaOps->raGetQpHyperFeature != NULL) {
        ret = raQpHandle->rdmaOps->raGetQpHyperFeature(raQpHandle, &attr->feature);
        // warn only
    }
    return 0;
}
```

对端数据由 `ParseRmtExchangeDto`（`host_rdma_connection.cc:200-211`）解析到 `rmtQpAttr_`（`qpn/psn/gid_idx/gid/feature`）。

---

### 2.5 阶段三：QP 状态迁移（INIT→RTR→RTS）与 lbValue 设置

**入口**：`HostCpuRoceChannel::ModifyQp()`（`host_cpu_roce_channel.cc:1106-1128`）对每个 `connections_[i]`：
1. `conn->ParseRmtExchangeDto(rmtConnDtos_[i])`；
2. `conn->SetRoceAttr(BuildRoceAttrFromDesc())`；
3. `conn->ModifyQp()`。

**`HostRdmaConnection::ModifyQp()` 代码**（`host_rdma_connection.cc:213-292`，节选）：

```cpp
HcclResult HostRdmaConnection::ModifyQp()
{
    if (rdmaConnStatus_ == RdmaConnStatus::QP_MODIFIED) { return HCCL_SUCCESS; }
    if (rdmaConnStatus_ != RdmaConnStatus::QP_CREATED) { return HCCL_E_AGAIN; }
    if (!rmtQpAttr_.IsValid()) { return HCCL_E_INTERNAL; }

    struct QpAttr localQpAttr {};
    s32 ret = RaGetQpAttr(qpInfo_.qpHandle, &localQpAttr);
    if (ret != 0) { return HCCL_E_ROCE_CONNECT; }

    struct TypicalQp localQp {};
    struct TypicalQp rmtQp {};
    localQp.sl = roceAttr_.sl;
    localQp.tc = roceAttr_.tc;
    localQp.retryCnt = roceAttr_.retryCnt;
    localQp.retryTime = roceAttr_.retryInterval;
    localQp.qpn = localQpAttr.qpn;
    localQp.psn = localQpAttr.psn;
    localQp.gidIdx = localQpAttr.gidIdx;
    localQp.udpSport = qpInfo_.udpSport;
    localQp.lagPort = qpInfo_.lagPort;
    CHK_SAFETY_FUNC_RET(memcpy_s(localQp.gid, HCCP_GID_RAW_LEN, localQpAttr.gid, HCCP_GID_RAW_LEN));
    rmtQp.sl = qpInfo_.serviceLevel;
    rmtQp.tc = qpInfo_.trafficClass;
    rmtQp.retryCnt = qpInfo_.retryCnt;
    rmtQp.retryTime = qpInfo_.retryInterval;
    rmtQp.qpn = rmtQpAttr_.qpn;
    rmtQp.psn = rmtQpAttr_.psn;
    rmtQp.gidIdx = rmtQpAttr_.gid_idx;
    CHK_SAFETY_FUNC_RET(memcpy_s(rmtQp.gid, HCCP_GID_RAW_LEN, rmtQpAttr_.gid, HCCP_GID_RAW_LEN));
    CHK_SAFETY_FUNC_RET(memcpy_s(&rmtQp.feature, HYPER_FEATURE_LEN, rmtQpAttr_.feature, HYPER_FEATURE_LEN));

    ret = RaTypicalQpModify(qpInfo_.qpHandle, &localQp, &rmtQp);
    if (ret != 0) {
        HCCL_ERROR("[HostRdmaConnection::%s] modify qp failed, ret(%d)", __func__, ret);
        return HCCL_E_ROCE_CONNECT;
    }

    // 调整 set lbValue 到 RTS 状态后
    if (qpInfo_.lbValue >= 0) {
        ret = RaSetQpLbValue(qpInfo_.qpHandle, qpInfo_.lbValue);
        CHK_PRT_RET(ret != 0, ..., HCCL_E_NETWORK);
    }
    rdmaConnStatus_ = RdmaConnStatus::QP_MODIFIED;
    return HCCL_SUCCESS;
}
```

**`RsTypicalQpModify` 内部**（`rs_rdma.c:2560-2616`）：

```c
RS_ATTRI_VISI_DEF int RsTypicalQpModify(unsigned int phyId, unsigned int rdevIndex, struct TypicalQp localQpInfo,
    struct TypicalQp remoteQpInfo, struct TypicalQpAttr *qpAttr)
{
    ...
    CHK_PRT_RETURN(RsQpn2qpcb(phyId, rdevIndex, localQpInfo.qpn, &qpCb), ..., -EACCES);

    CHK_PRT_RETURN(qpCb->state == RS_QP_STATUS_CONNECTED,
        hccp_info_rma("local_qpn:%u remote_qpn:%u already been connected, no need to modify again", ...), 0);

    // see ib_modify_qp_is_ok for status modify, only support modify qp from INIT to RTR
    ret = RsIbvQueryQp(qpCb->ibQp, &attr, IBV_QP_STATE, &initAttr);
    CHK_PRT_RETURN(ret != 0 || attr.qp_state != IBV_QPS_INIT, ..., -EOPENSRC);

    RsTypicalQpModifyExtend(qpCb, &localQpInfo, &remoteQpInfo);

    ret = RsTypicalQpStateModifytoRtr(qpCb, &localQpInfo, &remoteQpInfo);
    CHK_PRT_RETURN(ret != 0, ..., ret);

    ret = RsTypicalQpModifyLagPort(qpCb, localQpInfo.lagPort, true);
    CHK_PRT_RETURN(ret, ..., ret);

    ret = RsTypicalQpStateModifytoRts(qpCb, &localQpInfo);
    CHK_PRT_RETURN(ret != 0, ..., ret);

    ret = RsTypicalQpModifyLagPort(qpCb, localQpInfo.lagPort, false);
    CHK_PRT_RETURN(ret, ..., ret);

    RsTypicalQpModifyUdpSport(qpCb, localQpInfo.udpSport);

    ret = RsTypicalQueryQpAttr(qpCb, qpAttr);
    CHK_PRT_RETURN(ret != 0, ..., ret);

    RsTypicalQpModifyInfoRelated(qpCb, &localQpInfo, &remoteQpInfo);
    return 0;
}
```

其中各子步骤（按执行顺序）：

1. **Hyper RoCE feature 协商 + udpSport extend**：`RsTypicalQpModifyExtend`（`rs_rdma.c:2481-2525`）
   - 仅当 `qpCb->rdevCb->ibCtxEx != NULL` 时执行；
   - 要求 `localQpInfo->tc/sl == qpCb->qosAttr.tc/sl`（否则 warn 并直接返回，不下发 feature）；
   - 将 `remoteQpInfo->feature` `memcpy` 到 `ibv_hyroce_feature input`，调用 `RsIbvNegoQpHyroceFeature(qpCb->rdevCb->ibCtxEx, qpCb->ibQp, &input, &output, &needMoreNego)`；
   - `attr.qp = qpCb->ibQp`、`attr.feature = output`、`attr.udp_src_port = localQpInfo->udpSport`，调用 `RsIbvModifyQpExtend(ctxEx, &attr, IBV_QP_ATTR_EXTEND_UDP_SRC_PORT | IBV_QP_ATTR_EXTEND_HYROCE_FEATURE)`；
   - 成功后更新 `qpCb->udpSport`。
2. **RTR**：`RsTypicalQpStateModifytoRtr`（`rs_rdma.c:2341-2392`）
   - `attr.qp_state = IBV_QPS_RTR`；
   - `attr.dest_qp_num = remoteQpInfo->qpn`、`attr.rq_psn = remoteQpInfo->psn`、`attr.min_rnr_timer = RS_QP_ATTR_MIN_RNR_TIMER`；
   - `attr.ah_attr.is_global=0`、`ah_attr.sl=localQpInfo->sl`、`ah_attr.port_num=qpCb->rdevCb->ibPort`、`src_path_bits=0`；
   - `attr.path_mtu = RsDrvSetMtu(qpCb)`（`RsIbvQueryPort` 查 `active_mtu`，< `IBV_MTU_1024` 返回 `-EPERM`）；
   - `attr.max_dest_rd_atomic = RS_MAX_RD_ATOMIC_NUM(_PEER_ONLINE)`；
   - `attr.ah_attr.grh.traffic_class = localQpInfo->tc`；
   - `RsDrvGetGidIndex` 动态刷新 `qpInfoLo.gidIdx`；若远端 GID `interface_id` 非 0，置 `is_global=1`、`grh.hop_limit=1`、`grh.dgid=remoteGid`、`grh.sgid_index=localQpInfo->gidIdx`；
   - `RsIbvModifyQp(qp, &attr, IBV_QP_STATE|IBV_QP_AV|IBV_QP_PATH_MTU|IBV_QP_DEST_QPN|IBV_QP_RQ_PSN|IBV_QP_MAX_DEST_RD_ATOMIC|IBV_QP_MIN_RNR_TIMER)`。
3. **lagPort（RTR 分支）**：`RsTypicalQpModifyLagPort(qpCb, localQpInfo->lagPort, true)`（`rs_rdma.c:2459-2479`）
   - 仅当 `ibCtxEx != NULL && lagPort != 0`；
   - `bindAtRtr = (rdevCb->directFlag == DIRECT_FLAG_UB)`；`isStateRtr != bindAtRtr` 时跳过（UB 直连模式在 RTR 绑定，其他在 RTS 绑定）；
   - `attr.qp = ibQp`、`attr.lag_port = lagPort`，`RsIbvModifyQpExtend(..., IBV_QP_ATTR_EXTEND_LAG_PORT)`。
4. **RTS**：`RsTypicalQpStateModifytoRts`（`rs_rdma.c:2394-2419`）
   - `attr.qp_state = IBV_QPS_RTS`、`attr.timeout = localQpInfo->retryTime`、`attr.retry_cnt = localQpInfo->retryCnt`、`attr.rnr_retry = RS_QP_ATTR_RNR_RETRY`、`attr.sq_psn = localQpInfo->psn`、`attr.max_rd_atomic = RS_MAX_RD_ATOMIC_NUM(_PEER_ONLINE)`；
   - `RsIbvModifyQp(qp, &attr, IBV_QP_STATE|IBV_QP_TIMEOUT|IBV_QP_RETRY_CNT|IBV_QP_RNR_RETRY|IBV_QP_SQ_PSN|IBV_QP_MAX_QP_RD_ATOMIC)`。
5. **lagPort（RTS 分支）**：同 3，`isStateRtr=false`，非 UB 直连模式时绑定。
6. **udpSport 兜底设置**：`RsTypicalQpModifyUdpSport`（`rs_rdma.c:2437-2457`）
   - 仅当 `ibCtxEx != NULL && udpSport != 0`；
   - `attr.udp_src_port = udpSport`，`RsIbvModifyQpExtend(..., IBV_QP_ATTR_EXTEND_UDP_SRC_PORT)`；失败仅 warn。
7. **回读 pathMtu 等**：`RsTypicalQueryQpAttr`（`rs_rdma.c:2527-2558`）
   - `RsIbvQueryQp(qp, &ibvQpAttr, IBV_QP_PATH_MTU, &initAttr)`；
   - `qpAttr->udpSport = qpCb->udpSport`、`qpAttr->pathMtu = ibvQpAttr.path_mtu`；`ibQpEx` 存在时取 `vendorPrivInfo`。
8. **状态与缓存更新**：`RsTypicalQpModifyInfoRelated`（`rs_rdma.c:2421-2435`）
   - `qpCb->state = RS_QP_STATUS_CONNECTED`；同步 `qosAttr/retryCnt/timeout` 及远端 `qpn/psn/gidIdx/gid`。

**回到 RA 层设置 lbValue**：

```c
// ra_host.c:150-163
HCCP_ATTRI_VISI_DEF int RaSetQpLbValue(void *qpHandle, int lbValue)
{
    struct RaQpHandle *raQpHandle = (struct RaQpHandle *)qpHandle;
    if (qpHandle == NULL) { return ConverReturnCode(RDMA_OP, -EINVAL); }
    if (raQpHandle->rdmaOps == NULL || raQpHandle->rdmaOps->raSetQpLbValue == NULL) { ... }
    ret = raQpHandle->rdmaOps->raSetQpLbValue(raQpHandle, lbValue);
    return ConverReturnCode(RDMA_OP, ret);
}
```

```c
// ra_peer.c:679-695
int RaPeerSetQpLbValue(struct RaQpHandle *qpHandle, int lbValue)
{
    int ret = 0;
    PEER_PTHREAD_MUTEX_LOCK(&gRaPeerMutex[qpHandle->phyId]);
    RsSetCtx(qpHandle->phyId);
    ret = RsSetQpLbValue(qpHandle->phyId, qpHandle->rdevIndex, qpHandle->qpn, lbValue);
    PEER_PTHREAD_MUTEX_UNLOCK(&gRaPeerMutex[qpHandle->phyId]);
    if (ret != 0) {
        if (ret == -ENOTSUPP) {
            hccp_run_warn("[set][lbValue]RsSetQpLbValue unsuccessful ret:%d", ret);
        } else {
            hccp_err("[set][lbValue]RsSetQpLbValue failed ret:%d, phyId:%u", ret, qpHandle->phyId);
        }
    }
    return ret;
}
```

```c
// rs_rdma.c:2685-2694
RS_ATTRI_VISI_DEF int RsSetQpLbValue(unsigned int phyId, unsigned int rdevIndex, unsigned int qpn, int lbValue)
{
    struct RsQpCb *qpCb = NULL;
    int ret = 0;
    ret = RsQpn2qpcb(phyId, rdevIndex, qpn, &qpCb);
    CHK_PRT_RETURN(ret != 0, hccp_err("RsQpn2qpcb failed ret:%d", ret), ret);
    return RsRoceSetQpLbValue(qpCb->ibQp, lbValue);
}
```

```c
// dl_ibverbs_function.c:1168-1175
int RsRoceSetQpLbValue(struct ibv_qp *qp, int lbValue)
{
    if (gHrnOps.rsRoceSetQpLbValue == NULL) {
        hccp_run_warn("rsRoceSetQpLbValue is null");
        return -ENOTSUPP;
    }
    return gHrnOps.rsRoceSetQpLbValue(qp, lbValue);   // libhrn5: roce_set_qp_lb_value
}
```

**阶段三接口表**：

| 接口 | 签名与位置 | 入参 | 出参/返回 | 关键行为 |
|---|---|---|---|---|
| `RaTypicalQpModify` | `int RaTypicalQpModify(void *qpHandle, struct TypicalQp *localQpInfo, struct TypicalQp *remoteQpInfo)`（`hccp.h:326`，`ra_host.c:2380-2413`） | `qpHandle`；`localQpInfo`（qpn/psn/gidIdx/gid/tc/sl/retryCnt/retryTime/udpSport/lagPort/feature）；`remoteQpInfo`（对端相同结构） | 0 / 非 0 | 转发 `raTypicalQpModify`；`RsTypicalQpModify` 完成 INIT→RTR→RTS 与 feature/udpSport/lagPort 下发 |
| `RaSetQpLbValue` | `int RaSetQpLbValue(void *qpHandle, int lbValue)`（`hccp.h:276`，`ra_host.c:150-163`） | `qpHandle`；`lbValue`（`>=0` 才调用） | 0 / 非 0；无符号时 `RsRoceSetQpLbValue` 返回 `-ENOTSUPP`，RA Peer 仅 warn 不失败 | 最终 `roce_set_qp_lb_value(ibv_qp*, int)` |
| `RaGetQpLbValue` | `int RaGetQpLbValue(void *qpHandle, int *lbValue)`（`hccp.h:287`，`ra_rdma.c:165-179`） | `qpHandle` | `*lbValue`；符号不存在时 `RsRoceGetQpLbValue` 把 `*lbValue=0` 并返回 0 | hcomm Host 路径未使用；HIXL 用它做回读校验 |
| `RsTypicalQpModify` | `int RsTypicalQpModify(unsigned int phyId, unsigned int rdevIndex, struct TypicalQp localQpInfo, struct TypicalQp remoteQpInfo, struct TypicalQpAttr *qpAttr)`（`rs.h:104`，`rs_rdma.c:2560-2616`） | 见上 | 0 / 负错误码；写 `qpAttr` | 顺序：检查 INIT → ModifyExtend → RTR → LagPort(RTR) → RTS → LagPort(RTS) → UdpSport → QueryQpAttr → ModifyInfoRelated |
| `RsTypicalQpModifyExtend` | `STATIC void ...(struct RsQpCb*, struct TypicalQp*, struct TypicalQp*)`（`rs_rdma.c:2481-2525`） | `qpCb/localQpInfo/remoteQpInfo` | 无（warn-only） | 仅 `ibCtxEx != NULL`；`RsIbvNegoQpHyroceFeature` + `RsIbvModifyQpExtend(UDP_SRC_PORT|HYROCE_FEATURE)` |
| `RsTypicalQpModifyLagPort` | `STATIC int ...(struct RsQpCb *qpCb, uint32_t lagPort, bool isStateRtr)`（`rs_rdma.c:2459-2479`） | `qpCb`、`lagPort`、`isStateRtr` | 0 / 非 0 | 仅 `ibCtxEx != NULL && lagPort != 0`；`directFlag==DIRECT_FLAG_UB` 时 RTR 绑定，否则 RTS 绑定；`IBV_QP_ATTR_EXTEND_LAG_PORT` |
| `RsTypicalQpModifyUdpSport` | `STATIC void ...(struct RsQpCb *qpCb, uint32_t udpSport)`（`rs_rdma.c:2437-2457`） | `qpCb`、`udpSport` | 无（warn-only） | 仅 `ibCtxEx != NULL && udpSport != 0`；`IBV_QP_ATTR_EXTEND_UDP_SRC_PORT` |
| `RsIbvModifyQp` | `int RsIbvModifyQp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int attrMask)`（`dl_ibverbs_function.c:837-846`） | `qp/attr/attrMask` | 0 / 非 0 | `dlsym` 的 `ibv_modify_qp` |

---

### 2.6 阶段四：同步与就绪

`HostCpuRoceChannel::GetStatus` 在 `QP_MODIFIED` 分支（`host_cpu_roce_channel.cc:439-455`）：

```cpp
case RdmaStatus::QP_MODIFIED: {
    HcclResult syncRet = SyncAfterModifyQp();
    if (syncRet == HCCL_E_AGAIN) {
        break;
    }
    CHK_RET(syncRet);
    // Prepare Rqes
    if (!isHybridMode_) {
        for (uint32_t i = 0; i < SEND_RQE_COUNT; ++i) {
            CHK_RET(IbvPostRecv());
        }
    }
    [[fallthrough]];
}
```

`SyncAfterModifyQp()`（`host_cpu_roce_channel.cc:1130-1150`）通过 socket 发送 1 字节 flag 并等待对端 flag，保证两端都在 QP 进入 RTS 后再开始数据面；随后 `IbvPostRecv()` 为每个 QP 下发 16 个 128B 的 RQE（`SEND_RQE_COUNT=16`，`MEM_BLOCK_SIZE=128`），最后状态置为 `ChannelStatus::READY`。

**销毁路径**（对应创建的反向）：
`HostRdmaConnection::DestroyQp()` → `HrtRaDestroyQpWithCq(qpInfo_, isHdcMode_)`：
- HDC 模式：`HrtRaQpDestroy`（`RaQpDestroy`）；
- 非 HDC（Host CPU RoCE）：`HrtRaNormalQpDestroy`（`RaNormalQpDestroy` → `RaPeerNormalQpDestroy` → `RsNormalQpDestroy` → `RsDrvQpDestroy` → `RsIbvDestroyQp` → `ibv_destroy_qp`） + `HrtRaDestroyCq`（`RaCqDestroy` → `RsCqDestroy` → `RsDrvDestroyCqEvent` → `RsIbvDestroyCq` × 2）；
- 最后 `RaDestroyCompChannel` 释放两个 comp channel（`RsDestroyCompChannel` → `RsIbvDestroyCompChannel`）。

### 2.7 设备侧/AICPU RoCE 路径差异（`AicpuTsRoceHostLocChannel`）

源码位置：
- `D:\commlib\hcomm\src\base_comm\resources\endpoint_pairs\channels\aicpu\roce_host_loc\aicpu_ts_roce_host_loc_channel.cc:49-141`
- `D:\commlib\hcomm\src\base_comm\resources\endpoint_pairs\channels\aicpu\roce_host_loc\roce_host_loc_connection.cc:174-261`、`:327-386`

与 Host CPU 路径相同的部分：
- `ParseInputParam` 在 `!exchangeAllMems` 时同样读 `RocePortBindingConfig` 获取 `netPorts_/busPorts_`；
- `ConfigureQp` 同样计算 `lbValue`、`udpSport`、`lagPort`；
- `ModifyQp` 同样调用 `RaGetQpAttr` → `RaTypicalQpModify` →（`lbValue >= 0` 时）`RaSetQpLbValue`。

差异点：

| 项 | Host CPU RoCE（`HostCpuRoceChannel`） | AICPU/Device RoCE（`AicpuTsRoceHostLocChannel`） |
|---|---|---|
| QP 创建 API | `HrtRaCreateQpWithCq` → CQ + `RaNormalQpCreate`（标准 verbs QP） | `HrtRaNdaCqCreate` + `HrtRaNdaQpCreate`（NDA 直驱 QP，返回 SQ/CQ 队列缓冲区/软硬 doorbell 地址） |
| QP 数量 | `lbMax_ > 0 && queueNum == 1` 时按 `lbMax_` 建；否则 `queueNum` | `loopTimes = (queueNum == 0xFFFFFFFF || queueNum == 0) ? 1 : queueNum`，不会因 lbMax 自动扩张 |
| lbValue 规则 | `lbMax_ > 0` 时始终设置：`busPorts_.empty() ? qpIndex % lbMax_ : busPorts_[qpIndex % busPorts_.size()]` | 仅 `lbMax > 0 && !busPorts_.empty()` 时设置：`busPorts_[qpIndex % busPorts_.size()]`；否则保持 `-1` 不设置 |
| CQ 属性 | 通过 `RaCqCreate` 的 `CqAttr` 传 comp channel、event id | 支持 `channelDesc_.roceAttr.cqAttrFlags`（仅 `QBUF_DMA_MODE_DEFAULT` 支持；`INDEP_UB` 直接报错） |
| QoS 默认值 | `HostRdmaConnection::Configure` 已有缺省值（由上层传入）；`BuildConnection` 不单独填默认 | `ConfigureQp` 显式填默认：`sl=0xFF→4`、`tc=0xFF→132`、`retryCnt=0xFFFFFFFF→7`、`retryInterval=0xFFFFFFFF→20` |
| 直驱模式 | 无 | `GetDmaMode()`：`DIRECT_FLAG_PCIE → QBUF_DMA_MODE_DEFAULT`；`DIRECT_FLAG_UB → QBUF_DMA_MODE_INDEP_UB` |

AICPU 路径 `ConfigureQp` 代码（`aicpu_ts_roce_host_loc_channel.cc:118-141`）：

```cpp
void AicpuTsRoceHostLocChannel::ConfigureQp(RoceHostLocConnection& conn, u32 qpIndex, u32 lbMax) const
{
    const auto& attr = channelDesc_.roceAttr;
    const u32 queueNum = attr.queueNum;
    Hccl::QpInfo& qpInfo = conn.GetQpInfo();
    qpInfo.serviceLevel = attr.sl == 0xFF ? SL_TEMP : attr.sl;
    qpInfo.trafficClass = attr.tc == 0xFF ? TC_TEMP : attr.tc;
    qpInfo.retryCnt = attr.retryCnt == 0xFFFFFFFF ? RETRY_CNT_TEMP : attr.retryCnt;
    qpInfo.retryInterval = attr.retryInterval == 0xFFFFFFFF ? RETRY_TIME_TEMP : attr.retryInterval;

    if (lbMax > 0 && !busPorts_.empty()) {
        conn.SetLbValue(busPorts_[qpIndex % busPorts_.size()]);
    }
    const bool useSrcPortList
        = !channelDesc_.exchangeAllMems && attr.srcPortList != nullptr && queueNum > 0 && queueNum != 0xFFFFFFFF;
    qpInfo.udpSport = useSrcPortList ? attr.srcPortList[qpIndex % queueNum] : 0;
    const uint16_t lagPort = netPorts_.empty() ? 0 : netPorts_[qpIndex % netPorts_.size()] + 1;
    conn.SetLagPort(lagPort);
    ...
}
```

**NDA/NDR 能力来源**（`hccp_common.h:311-332`、`rdma_handle_manager.cc:310-324`、`rs_rdma.c:1379-1388`）：

```c
enum {
    HCCP_EXT_CAP_DEV_NDR = 1U << 0,               /* 网卡设备支持NDR */
    HCCP_EXT_CAP_DEV_NDA = 1U << 1,               /* 网卡设备支持NDA */
    HCCP_EXT_CAP_DEV_NDR_INLINE_REDUCE = 1U << 2, /* 网卡设备支持NDR INLINE REDUCE */
    HCCP_EXT_CAP_DEV_NDA_INLINE_REDUCE = 1U << 3, /* 网卡设备支持NDA INLINE REDUCE */
};
struct RdevAttr {
    enum PortStatus status;
    union { uint32_t maxReadSize; uint32_t maxWriteSize; uint32_t maxMsgSize; };
    uint32_t maxQpWr;
    uint32_t maxCqe;
    uint32_t extCap; /* 网卡扩展能力，取值见 HCCP_EXT_CAP_DEV_* */
};
```

`RsRdevGetAttr` 会把驱动上报的 `extDevCap` 写入 `attr->extCap`；`RsNdaUnsupportedOnUbx350L` 命中时清除 NDA 位。上层 `HostCpuRoceChannel` 的标准 verbs 路径与 `AicpuTsRoceHostLocChannel` 的 NDA 路径选择取决于 channel 类型（引擎/端点位置）与网卡能力，`HrtRaNdaQpCreate` 在 `rs_nda.c` 中会先检查 `extDevCap` 的 NDA 位。

---

## 3. HIXL 原生 verbs RoCE QP 创建完整流程

> 生效条件：`roce_config.hixl_backend=true`（两端一致）且端点为 `roce:host`；否则 `Endpoint::Create` 返回 `HcommEndpoint`，走 hcomm 路径。
> 入口源码：`D:\commlib\hixl\src\hixl\cs\endpoint.cc:60-90`（`IsHostRoce(endpoint) && global_config.RoceHixlBackend()`）。

### 3.1 前置：Endpoint 打开与 HRN 能力探测

**入口**：`HixlCSClient::Create` → `CreateLocalEndpoint`（`hixl_cs_client.cc:242-259`）→ `Endpoint::Create` → `HostRoceEndpoint` → `Endpoint::Initialize` → `HostRoceEndpoint::EndpointCreate`（`host_roce_endpoint.cc:134-158`）：

```cpp
HcclResult HostRoceEndpoint::EndpointCreate(EndpointHandle &handle) {
  const auto &ep = GetEndpoint();
  if (!IsHostRoce(ep) || (ep.commAddr.type != COMM_ADDR_TYPE_IP_V4 && ep.commAddr.type != COMM_ADDR_TYPE_IP_V6)) {
    return HCCL_E_PARA;
  }
  std::string ip;
  auto ret = NumericEndpointIp(ep.commAddr, ip);
  if (ret != SUCCESS) { return HostRoceResult(ret); }
  auto verbs = GetHostRoceVerbs();
  std::shared_ptr<HostRoceDevice> device;
  ret = verbs->Open(ip, device);
  if (ret != SUCCESS) { return HostRoceResult(ret); }
  {
    std::lock_guard<std::mutex> lock(memory_mutex_);
    verbs_ = std::move(verbs);
    device_ = std::move(device);
  }
  handle = static_cast<Endpoint *>(this);
  return HCCL_SUCCESS;
}
```

**`NativeVerbs::Open` 与 `CreateDevice`**（`host_roce_verbs.cc:380-472`）：

```cpp
Status NativeVerbs::Open(const std::string &ip, std::shared_ptr<HostRoceDevice> &out) {
  ibv_gid address{};
  const bool valid = inet_pton(AF_INET, ip.c_str(), address.raw) == 1 ||
                     inet_pton(AF_INET6, ip.c_str(), address.raw) == 1;
  HIXL_CHK_BOOL_RET_STATUS(valid, PARAM_INVALID, ...);
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = devices_.find(ip);
  if (it != devices_.end()) {
    out = it->second.lock();
    if (out != nullptr) { return SUCCESS; }
  }
  if (api_ == nullptr) {
    auto api = std::make_shared<HostRoceVerbsLibrary>();
    HIXL_CHK_STATUS_RET(api->Initialize());       // dlopen libibverbs.so.1 + dlsym 必需 API
    api_ = std::move(api);
  }
  int count = 0;
  auto **nics = api_->devices(&count);            // ibv_get_device_list
  ScopeGuard cleanup([this, nics] { api_->free_devices(nics); });
  for (int i = 0; i < count; ++i) {
    std::shared_ptr<Device> d;
    const Status ret = CreateDevice(nics[i], ip, d);
    if (ret == NOT_CONNECTED) { continue; }
    HIXL_CHK_STATUS_RET(ret);
    devices_[ip] = d;
    out = std::move(d);
    return SUCCESS;
  }
  return NOT_CONNECTED;
}
```

`CreateDevice`（`host_roce_verbs.cc:380-434`）关键步骤：

```cpp
Status NativeVerbs::CreateDevice(ibv_device *nic, const std::string &ip, std::shared_ptr<Device> &out) {
  const char *nic_name = SafeDeviceName(api_->name(nic));  // ibv_get_device_name
  auto d = std::make_shared<Device>();
  d->api = api_;
  d->context = api_->open(nic);                            // ibv_open_device
  if (d->context == nullptr) { return NOT_CONNECTED; }

  ibv_device_attr attr{};
  const int query_ret = api_->query_device(d->context, &attr);  // ibv_query_device
  if (query_ret != 0) { return NOT_CONNECTED; }

  const auto gid_status = FindGid(*d, nic_name, ip, attr);  // 遍历 port / GID，要求 RoCE v2
  if (gid_status != SUCCESS) { return gid_status; }

  const auto key = std::string(nic_name) + ":" + std::to_string(d->port);
  auto &counter = plane_counters_[key];
  if (counter == nullptr) { counter = std::make_shared<std::atomic<uint64_t>>(0); }
  d->next_plane = counter;                                 // 每 NIC+port 持久化 plane 轮询计数器

  const int read_depth = std::min({kMaxReadDepth, attr.max_qp_rd_atom, attr.max_qp_init_rd_atom});
  HIXL_CHK_BOOL_RET_STATUS(d->max_message_size > 0 && attr.max_qp_wr > 0 && attr.max_cqe > 0 && read_depth > 0, ...);
  d->max_wr = static_cast<uint32_t>(attr.max_qp_wr);
  d->max_cqe = static_cast<uint32_t>(attr.max_cqe);
  d->local.read_depth = static_cast<uint32_t>(read_depth);
  d->resolve_device_memory = true;

  HIXL_CHK_STATUS_RET(LoadOptional(*d, attr));             // HRN plane 探测 + libibv_extend
  d->pd = api_->alloc_pd(d->context);                      // ibv_alloc_pd
  ...
  out = std::move(d);
  return SUCCESS;
}
```

**GID 匹配**（`host_roce_verbs.cc:249-303`）：
- 遍历 `port=1..attr.phys_port_cnt`，`ibv_query_port` 要求 `IBV_PORT_ACTIVE` 且 `IBV_LINK_LAYER_ETHERNET`；
- 遍历 `gid_index`：`ibv_query_gid`；
- `MatchGid(ip, gid)`：IPv6 直接 `memcmp` 16 字节；IPv4 在 GID 的第 10/11 字节填 `0xff`、第 12 字节起放 IPv4 地址做映射匹配；
- `IsRoceV2Gid(nic, port, index)`：读取 `/sys/class/infiniband/<nic>/ports/<port>/gid_attrs/types/<index>`，要求内容为 `"RoCE v2"`；
- 命中后写入 `d.port / d.gid_index / d.local.gid / d.local.mtu = attr.active_mtu / d.max_message_size = attr.max_msg_sz`。

**`LoadOptional` 与 `LoadPlanes`**（`host_roce_verbs.cc:343-379` + `host_roce_verbs_loader.cc:77-157`）：

```cpp
Status NativeVerbs::LoadOptional(Device &device, const ibv_device_attr &attr) {
  HIXL_CHK_STATUS_RET(LoadPlanes(device, attr));
  api_->LoadExtend();
  if (api_->extend != nullptr) {
    device.extended = api_->open_extend(device.context);
    ...
  }
  return SUCCESS;
}

Status NativeVerbs::LoadPlanes(Device &device, const ibv_device_attr &attr) {
  api_->LoadHrn();
  if (!HostRoceVerbsLibrary::IsHrnVendor(attr)) { return SUCCESS; }
  const bool hrn_required = HostRoceVerbsLibrary::RequiresHrnPlanes(attr);
  HIXL_CHK_BOOL_RET_STATUS(!hrn_required || api_->plane_count != nullptr, UNSUPPORTED,
                           "[HostRoce] HRN NIC requires roce_get_qp_num");
  if (api_->plane_count == nullptr) { return SUCCESS; }
  int count = 0;
  const auto ret = api_->plane_count(device.context, &count);   // roce_get_qp_num
  if (!hrn_required && (ret == EOPNOTSUPP || ret == -EOPNOTSUPP)) { return SUCCESS; }
  HIXL_CHK_STATUS_RET(VerbsError(ret, "roce_get_qp_num"));
  HIXL_CHK_BOOL_RET_STATUS(count >= 0 && count <= kMaxPlaneCount, UNSUPPORTED, ...);
  HIXL_CHK_BOOL_RET_STATUS(count == 0 || api_->set_plane != nullptr, UNSUPPORTED, ...);
  device.local.plane_count = static_cast<uint32_t>(count);
  return SUCCESS;
}
```

```cpp
// host_roce_verbs_loader.cc:77-91
void HostRoceVerbsLibrary::LoadHrn() {
  if (hrn_loaded) { return; }
  hrn_loaded = true;
  hrn = dlopen("libhrn5-rdmav34.so", RTLD_NOW | RTLD_LOCAL);
  if (hrn == nullptr) { hrn = dlopen("libhrn5.so.1", RTLD_NOW | RTLD_LOCAL); }
  if (hrn != nullptr) {
    plane_count = reinterpret_cast<decltype(plane_count)>(dlsym(hrn, "roce_get_qp_num"));
    set_plane = reinterpret_cast<decltype(set_plane)>(dlsym(hrn, "roce_set_qp_lb_value"));
    get_plane = reinterpret_cast<decltype(get_plane)>(dlsym(hrn, "roce_get_qp_lb_value"));
  }
}

// host_roce_verbs_loader.cc:148-157
bool HostRoceVerbsLibrary::IsHrnVendor(const ibv_device_attr &attr) {
  return attr.vendor_id == 0x19e5U || attr.vendor_id == 0xcc08U;
}
bool HostRoceVerbsLibrary::RequiresHrnPlanes(const ibv_device_attr &attr) {
  return (attr.vendor_id == 0x19e5U && attr.vendor_part_id >= 0x230U && attr.vendor_part_id <= 0x232U) ||
         (attr.vendor_id == 0xcc08U && (attr.vendor_part_id == 0x8200U || attr.vendor_part_id == 0x8201U));
}
```

`LoadExtend`（`host_roce_verbs_loader.cc:93-146`）：
`dlopen("libibv_extend.so", RTLD_NOW | RTLD_LOCAL)`，检查 `ibv_extend_get_version` 要求 `major == 4 && minor >= 3`；解析 `ibv_open_extend / ibv_close_extend / ibv_query_qp_supported_hyroce_feature / ibv_nego_qp_hyroce_feature / ibv_modify_qp_extend`。任一缺失则关闭扩展库并保持 `extend = nullptr`（后续跳过 feature 流程）。

**3.1 接口与出入参**：

| 接口 | 签名/位置 | 入参 | 出参/返回 | 说明 |
|---|---|---|---|---|
| `NativeVerbs::Open` | `Status Open(const std::string &ip, std::shared_ptr<HostRoceDevice> &out) override`（`host_roce_verbs.h:122`，实现 `host_roce_verbs.cc:435-472`） | `ip`：数字 IPv4/IPv6 字符串 | `out`：`HostRoceDevice`；`SUCCESS` / `PARAM_INVALID` / `NOT_CONNECTED` / `UNSUPPORTED` 等 | 按 IP 匹配 NIC 的 RoCEv2 GID；按 IP 缓存 `Device` |
| `HostRoceVerbsLibrary::Initialize` | `Status Initialize()`（`host_roce_verbs_loader.cc:55-75`） | 无 | 绑定 `libibverbs.so.1` 必需符号；`SUCCESS` / `UNSUPPORTED` | 必需符号：`ibv_get_device_list/free_device_list/get_device_name/open_device/close_device/query_device/query_port/query_gid/alloc_pd/dealloc_pd/reg_mr/dereg_mr/create_cq/destroy_cq/create_qp/destroy_qp/modify_qp` |
| `NativeVerbs::CreateDevice` | `Status CreateDevice(ibv_device *nic, const std::string &ip, std::shared_ptr<Device> &out)`（`host_roce_verbs.cc:380-434`） | `nic`、`ip` | `out`：`Device`（含 `context/pd/port/gid_index/local`） | `ibv_open_device` → `ibv_query_device` → `FindGid` → `_alloc_pd` |
| `NativeVerbs::LoadPlanes` | `Status LoadPlanes(Device &device, const ibv_device_attr &attr)`（`host_roce_verbs.cc:343-368`） | `device`、`attr` | `device.local.plane_count`；`SUCCESS` / `UNSUPPORTED` | `LoadHrn()` 后调 `roce_get_qp_num`；对上表 HRN Part ID 强制要求符号存在 |
| `HostRoceVerbsLibrary::LoadHrn` | `void LoadHrn()`（`host_roce_verbs_loader.cc:77-91`） | 无 | 填充 `hrn/plane_count/set_plane/get_plane` | `dlopen("libhrn5-rdmav34.so")` → 回退 `"libhrn5.so.1"` |
| `HostRoceVerbsLibrary::LoadExtend` | `void LoadExtend()`（`host_roce_verbs_loader.cc:93-146`） | 无 | 填充 `extend` 与 5 个函数指针 | 版本 < 4.3 或符号不全时置空 |
| `NativeVerbs::FindGid` / `FindPortGid` | `Status FindGid(Device&, const char*, const std::string&, const ibv_device_attr&)` / `FindPortGid(...)`（`host_roce_verbs.cc:249-303`） | NIC 名、目标 IP、port attr | 写 `d.port/d.gid_index/d.local.gid/d.local.mtu/d.max_message_size`；`SUCCESS` / `NOT_CONNECTED` | 要求 `IBV_PORT_ACTIVE` + `IBV_LINK_LAYER_ETHERNET`，且 sysfs GID type 为 `RoCE v2` |

---

### 3.2 Channel 建链：CreateQp、InitializeQp 与三段握手

**入口**：`HixlCSClient::Connect(timeout_ms)`（`hixl_cs_client.cc:409-444`）→ `Channel::Connect(channel_desc, timeout_ms, connection)`（`channel.cc:34-99`）：
1. 发送 `CreateChannelReq`（`ConnMsgHandler::SendCreateChannelRequest`）；
2. 本地 `DoConnect(channel_desc, timeout_ms)`；
3. 接收 `CreateChannelResp`；
4. 循环 `StepClientHandshake` / 对端 `StepServerHandshake`（服务端见 `hixl_cs_server.cc:598-692`、`:694-760`）；
5. `done` 且 `last_server_done` 后返回成功（最多 16 步）。

**`HostRoceChannel::DoConnect`**（`host_roce_channel.cc:263-301`）：

```cpp
Status HostRoceChannel::DoConnect(const ChannelDesc &desc, uint32_t timeout_ms) {
  (void)timeout_ms;
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  std::lock_guard<std::mutex> lock(mutex_);
  HIXL_CHK_BOOL_RET_STATUS(endpoint_ != nullptr && IsHostRoce(desc.remote_endpoint), PARAM_INVALID, ...);
  HIXL_CHK_STATUS_RET(teardown_failure_, ...);
  HIXL_CHK_BOOL_RET_STATUS(!closing_ && device_ == nullptr, ALREADY_CONNECTED, ...);
  auto verbs = endpoint_->Verbs();
  auto device = endpoint_->Device();
  HIXL_CHECK_NOTNULL(verbs);
  HIXL_CHECK_NOTNULL(device);
  HostRoceConfig next_config{};
  HIXL_CHK_STATUS_RET(Configure(desc, next_config));
  config_ = next_config;
  verbs_ = std::move(verbs);
  device_ = std::move(device);
  const auto created = verbs_->CreateQp(device_, config_, qp_);
  if (created != SUCCESS || qp_ == nullptr || qp_->capacity == 0U) {
    (void)StopQp();
    device_.reset();
    verbs_.reset();
    return created != SUCCESS ? created : FAILED;
  }
  device_->flush_cache.OnChannelConnected();
  outstanding_.Reset(qp_->capacity);
  if (desc.channel_type == ChannelType::kClient && qp_->local.plane_count != 0U) {
    qp_->local.plane = static_cast<uint32_t>(device_->next_plane->fetch_add(1) % qp_->local.plane_count);
  }
  const auto &local = qp_->local;
  ...
  channel_handle_ = reinterpret_cast<uint64_t>(this);
  return SUCCESS;
}
```

**`Configure`**（`host_roce_channel.cc:445-475`）：
- `tc/sl`：来自 `desc.tc/desc.sl`；若 `desc.qos != kQosUnset`，通过 `ApplyHostRoceQos(desc.qos, tc, sl)` 从 QoS 映射覆盖；
- `retry_count = desc.retry_cnt`，`timeout = desc.retry_interval`；校验 `sl <= 7`、`retry_count <= 7`、`timeout <= 31`；
- `queue_depth`：默认 `kDefaultHostRoceQueueDepth = 1024`；`ChannelType::kServer` 时用 `kMinTransportQueueDepth`；client 且 `configurable_transfer_supported` 时按 `CalculateTransportQueueDepth(desc.max_transfer_count_per_batch)` 计算。

**`NativeVerbs::CreateQp`**（`host_roce_verbs.cc:564-602`）：

```cpp
Status NativeVerbs::CreateQp(const std::shared_ptr<HostRoceDevice> &device, const HostRoceConfig &config,
                             std::unique_ptr<HostRoceQp> &out) {
  HIXL_CHECK_NOTNULL(device);
  auto q = std::make_unique<Qp>();
  q->device = std::static_pointer_cast<Device>(device);
  const uint32_t depth = std::min({config.queue_depth, device->max_wr, device->max_cqe});
  HIXL_CHK_BOOL_RET_STATUS(depth > 0, PARAM_INVALID, "[HostRoce] Invalid QP queue depth=%u", depth);
  errno = 0;
  q->cq = api_->create_cq(q->device->context, static_cast<int>(depth), nullptr, nullptr, 0);
  const int cq_errno = errno;
  HIXL_CHK_BOOL_RET_STATUS(q->cq != nullptr, FAILED, "[HostRoce] ibv_create_cq failed, depth=%u, errno=%d", depth,
                           cq_errno);
  ibv_qp_init_attr init{};
  init.send_cq = q->cq;
  init.recv_cq = q->cq;
  init.qp_type = IBV_QPT_RC;
  init.cap.max_send_wr = depth;
  init.cap.max_send_sge = 1;
  init.cap.max_recv_wr = 1;
  init.cap.max_recv_sge = 1;
  errno = 0;
  q->qp = api_->create_qp(q->device->pd, &init);
  const int qp_errno = errno;
  auto &qp = *q;
  out = std::move(q);
  HIXL_CHK_BOOL_RET_STATUS(qp.qp != nullptr, FAILED, "[HostRoce] ibv_create_qp failed, depth=%u, errno=%d", depth,
                           qp_errno);
  qp.capacity = std::min(depth, init.cap.max_send_wr);
  qp.local = device->local;
  qp.local.qpn = qp.qp->qp_num;
  HIXL_EVENT("[HostRoce] Created QP, nic=%s, port=%u, qpn=%u, capacity=%u ...", ...);
  return InitializeQp(qp, config);
}
```

关键属性：
- 单个 CQ（`send_cq = recv_cq = q->cq`），`ibv_create_cq(context, depth, nullptr, nullptr, 0)`（无 comp channel、无 comp vector）；
- `qp_type = IBV_QPT_RC`；
- `max_send_wr = max_send_sge = 1`，`max_recv_wr = max_recv_sge = 1`；
- `capacity = min(depth, init.cap.max_send_wr)`（硬件可能 clamp）；
- `qp.local = device->local` 继承 `gid/mtu/read_depth/plane_count`，并写入 `qpn = qp->qp_num`。

**`NativeVerbs::InitializeQp`**（`host_roce_verbs.cc:603-635`）：

```cpp
Status NativeVerbs::InitializeQp(Qp &qp, const HostRoceConfig &config) const {
  HIXL_CHK_STATUS_RET(GenerateRandomPsn(qp.local.psn));
  ibv_qp_attr attr{};
  attr.qp_state = IBV_QPS_INIT;
  attr.port_num = qp.device->port;
  attr.pkey_index = 0;
  attr.qp_access_flags =
      IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_ATOMIC;
  HIXL_CHK_STATUS_RET(
      VerbsError(api_->modify_qp(qp.qp, &attr, IBV_QP_STATE | IBV_QP_PORT | IBV_QP_PKEY_INDEX | IBV_QP_ACCESS_FLAGS),
                 "ibv_modify_qp INIT"));
  qp.state = IBV_QPS_INIT;
  if (qp.device->extended != nullptr) {
    HostRoceHyperFeature feature{};
    const int feat_ret = api_->query_feature(qp.device->extended, qp.qp, config.sl, config.tc, &feature);
    if (feat_ret == EOPNOTSUPP || feat_ret == -EOPNOTSUPP) {
      HIXL_LOGI("[HostRoce] Extend feature query unsupported by driver, qpn=%u, ret=%d", qp.local.qpn, feat_ret);
    } else {
      HIXL_CHK_STATUS_RET(VerbsError(feat_ret, "ibv_query_qp_supported_hyroce_feature"));
      ...
      qp.local.feature = feature;
      qp.local.has_feature = true;
      HIXL_LOGI("[HostRoce] Extend feature queried, qpn=%u, tc=%u, sl=%u, type=%u, version=%u, sack=%u", ...);
    }
  } else {
    HIXL_LOGI("[HostRoce] Extend feature query skipped, qpn=%u, reason=no_extend_context", qp.local.qpn);
  }
  return SUCCESS;
}
```

`GenerateRandomPsn`（`host_roce_verbs.cc:174-187`）：读 `/dev/urandom` 4 字节，`psn = raw & 0xffffff`。

**握手流程**（`host_roce_channel.cc:303-443` + `host_roce_handshake.cc:103-153`）：

- 报文固定 128 字节（`kHandshakeWireBytes = 128`），字段：`magic=0x48524345("HRCE")`、`version=1`、`step`、`index`、`peer{qpn, psn, mtu, read_depth, plane_count, plane, gid[16], feature[64], has_feature, more}`。
- **客户端**状态机 `HostRoceChannel::StepClientHandshake`：
  1. `kInit`：发 `Prepare`（`index=channel_index`、`peer=LocalPeer()`）→ `kClientPrepareSent`；
  2. `kClientPrepareSent` → `StepClientPrepareSentLocked`：收对端 `Prepare` 响应，`SetPeer(rx.peer)`，记录 `client_server_feature_ = rx.peer`，回 `Negotiate`（携带本端 `LocalPeer()`）→ `kClientNegotiating`；
  3. `kClientNegotiating` → `StepClientNegotiatingLocked`：收对端 `Negotiate`，`Negotiate(client_server_feature_)` 做 feature 协商，若 `!(local.more || rx.peer.more)` 则校验 `local.has_feature == rx.peer.has_feature`，调 `ConnectPeer()`，回 `Ready` → `kClientReadySent`；否则 `negotiate_round_++`（最多 4 轮），回传更新后的 `Negotiate`；
  4. `kClientReadySent` → `StepClientReadySentLocked`：收 `Ready` 响应后 `MarkReady()`，`done=true`。
- **服务端** `HostRoceChannel::StepServerHandshake`：收 `Prepare` 时 `SetPeer(req.peer)`、回 `Prepare` 响应；收 `Negotiate` 时 `Negotiate(req.peer)`（最多 4 轮）并回传；收 `Ready` 时校验 `MatchesPeer(req.peer)`，调 `ConnectPeer()` 和 `MarkReady()`，回 `Ready` 响应。

**`SetPeer`（plane 协商的关键）**（`host_roce_channel.cc:566-594`）：

```cpp
Status HostRoceChannel::SetPeer(const HostRocePeer &peer) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto local = qp_ != nullptr ? qp_->local : HostRocePeer{};
  const bool gid_nonzero = std::any_of(peer.gid.begin(), peer.gid.end(), [](uint8_t x) { return x != 0U; });
  HIXL_CHK_BOOL_RET_STATUS(qp_ != nullptr && !peer_set_ && !connected_ && peer.qpn != 0U && peer.psn <= kMaxQpPsn &&
                               peer.mtu >= kMinPeerMtu && peer.read_depth > 0U && peer.read_depth <= kMaxQpReadDepth &&
                               gid_nonzero && peer.plane_count == local.plane_count,
                           PARAM_INVALID, ...);
  if (peer.plane_count != 0U) {
    HIXL_CHK_BOOL_RET_STATUS(
        peer.plane < peer.plane_count && (qp_->local.plane == kHostRoceNoPlane || qp_->local.plane == peer.plane),
        PARAM_INVALID, ...);
    qp_->local.plane = peer.plane;       // 服务端直接采用客户端 plane；客户端再次确认一致
  } else {
    HIXL_CHK_BOOL_RET_STATUS(peer.plane == kHostRoceNoPlane, PARAM_INVALID, ...);
  }
  peer_ = peer;
  peer_set_ = true;
  return SUCCESS;
}
```

要点：
- 两端 `plane_count` 必须相等；
- 有 plane 时 `peer.plane < peer.plane_count`，且若本地已选 plane（client 在 `DoConnect` 已选定）必须等于 `peer.plane`（服务端 `qp_->local.plane == kHostRoceNoPlane`，直接采用 peer plane）；
- 无 plane（`plane_count == 0`）时 `peer.plane == kHostRoceNoPlane (UINT32_MAX)`。

### 3.3 阶段：Negotiate、Connect（ApplyQpFeature → RTR → RTS → set_plane）

**Mermaid 时序**：

```mermaid
sequenceDiagram
    participant CL as HixlCSClient / HostRoceChannel(client)
    participant SR as HostRoceChannel(server)
    participant NV as NativeVerbs
    participant IBV as libibverbs (dlopen/dlsym)
    participant HRN as libhrn5 (roce_*)

    CL->>NV: CreateQp(device, config, qp)
    NV->>IBV: ibv_create_cq(context, depth, NULL, NULL, 0)
    NV->>IBV: ibv_create_qp(pd, {IBV_QPT_RC, cap{send_wr=depth, send_sge=1, recv_wr=1, recv_sge=1}})
    NV->>IBV: ibv_modify_qp(qp, {IBV_QPS_INIT, port_num, pkey_index=0, access_flags}, mask)
    opt device->extended != NULL
        NV->>IBV: ibv_query_qp_supported_hyroce_feature(extend, qp, sl, tc, &feature)
    end
    NV-->>CL: qp (local.qpn/psn/mtu/read_depth/plane_count/plane/gid/feature)

    Note over CL: client 选 plane:<br/>plane = next_plane++.fetch_add(1) % plane_count

    CL->>SR: Prepare {qpn,psn,mtu,read_depth,plane_count,plane,gid,feature}
    SR-->>CL: Prepare response (server peer 信息)
    CL->>CL: SetPeer(server peer) — 采用/校验 plane
    CL->>SR: Negotiate {本端 peer}
    SR->>SR: SetPeer? (Prepare 阶段已 SetPeer) / Negotiate(req.peer)

    alt 两端都有 feature
        CL->>IBV: ibv_nego_qp_hyroce_feature(extend, qp, input=peer.feature, &output, &more)
        SR->>IBV: ibv_nego_qp_hyroce_feature(...)
        Note over CL,SR: 最多 4 轮 Negotiate 直到双方 more=false
    else 任一方无 feature
        CL->>CL: 回退：双方 has_feature=false, feature 清零
    end

    CL->>SR: Ready
    SR->>SR: MatchesPeer(Ready.peer) -> ConnectPeer()
    SR->>NV: Connect(qp, peer, config)
    NV->>IBV: (has_feature) ibv_modify_qp_extend(extend, &ext, kExtendedQpFeatureMask = 1<<1)
    NV->>IBV: ibv_query_port(context, port, &port_attr) + ibv_query_gid(RefreshGid)
    NV->>IBV: ibv_modify_qp(qp, {IBV_QPS_RTR, dest_qp, rq_psn, path_mtu, max_dest_rd_atomic, min_rnr_timer, ah_attr}, mask)
    NV->>IBV: ibv_modify_qp(qp, {IBV_QPS_RTS, sq_psn, timeout, retry_cnt, rnr_retry, max_rd_atomic}, mask)
    opt plane_count != 0
        NV->>HRN: roce_set_qp_lb_value(qp, plane)
        opt get_plane 符号存在
            NV->>HRN: roce_get_qp_lb_value(qp, &plane_readback)
            Note over NV: 不一致 -> FAILED
        end
    end
    SR-->>CL: Ready response
    CL->>NV: ConnectPeer() -> Connect(qp, peer, config)（同上）
    CL->>CL: MarkReady() -> READY
```

**`Negotiate` 代码**（`host_roce_channel.cc:596-609` + `host_roce_verbs.cc:636-668`）：

```cpp
// HostRoceChannel::Negotiate
Status HostRoceChannel::Negotiate(const HostRocePeer &peer) {
  std::lock_guard<std::mutex> lock(mutex_);
  HIXL_CHK_BOOL_RET_STATUS(qp_ != nullptr && peer_set_ && !connected_ && peer.qpn == peer_.qpn &&
                               peer.psn == peer_.psn && peer.gid == peer_.gid && peer.mtu == peer_.mtu &&
                               peer.read_depth == peer_.read_depth && peer.plane_count == peer_.plane_count &&
                               peer.plane == qp_->local.plane,
                           PARAM_INVALID, "[HostRoce] Feature negotiation peer mismatch");
  HostRocePeer local;
  HIXL_CHK_STATUS_RET(verbs_->Negotiate(*qp_, peer, local));
  qp_->local = local;
  peer_ = peer;
  negotiated_ = true;
  return SUCCESS;
}
```

```cpp
// NativeVerbs::Negotiate（host_roce_verbs.cc:636-668）
Status NativeVerbs::Negotiate(HostRoceQp &qp, const HostRocePeer &peer, HostRocePeer &local) {
  auto &q = static_cast<Qp &>(qp);
  local = q.local;
  if (!local.has_feature || !peer.has_feature) {
    HIXL_LOGI("[HostRoce] Extend feature negotiation skipped, qpn=%u, local_has_feature=%d, peer_has_feature=%d", ...);
    local.has_feature = false;
    local.feature.fill(0);
    local.more = false;
    q.local = local;
    return SUCCESS;
  }
  HostRoceHyperFeature input{};
  HostRoceHyperFeature output{};
  uint32_t more = 0;
  const errno_t in_rc = memcpy_s(&input, sizeof(input), peer.feature.data(), peer.feature.size());
  HIXL_CHK_BOOL_RET_STATUS(in_rc == EOK, FAILED, ...);
  HIXL_CHK_STATUS_RET(
      VerbsError(api_->negotiate(q.device->extended, q.qp, &input, &output, &more), "ibv_nego_qp_hyroce_feature"));
  const errno_t out_rc = memcpy_s(local.feature.data(), local.feature.size(), &output, sizeof(output));
  HIXL_CHK_BOOL_RET_STATUS(out_rc == EOK, FAILED, ...);
  local.more = more != 0;
  q.local = local;
  HIXL_LOGI("[HostRoce] Extend feature negotiated, qpn=%u, input_type=%u, ... output_type=%u, ... need_more=%u", ...);
  return SUCCESS;
}
```

**`ApplyQpFeature` / `ToRtr` / `Connect`**（`host_roce_verbs.cc:687-772`）：

```cpp
Status NativeVerbs::ApplyQpFeature(const Qp &qp) const {
  if (qp.local.has_feature) {
    HostRoceExtendedQpAttr ext{};
    ext.qp = qp.qp;
    const errno_t rc = memcpy_s(&ext.feature, sizeof(ext.feature), qp.local.feature.data(), qp.local.feature.size());
    HIXL_CHK_BOOL_RET_STATUS(rc == EOK, FAILED, ...);
    const int ret = api_->modify_extend(qp.device->extended, &ext, kExtendedQpFeatureMask);
    HIXL_CHK_STATUS_RET(VerbsError(ret, "ibv_modify_qp_extend feature"));
    HIXL_LOGI("[HostRoce] Extend feature applied, qpn=%u, mask=0x%x, type=%u, version=%u, sack=%u", ...);
  } else {
    HIXL_LOGI("[HostRoce] Extend feature apply skipped, qpn=%u, reason=no_negotiated_feature", qp.local.qpn);
  }
  return SUCCESS;
}

Status NativeVerbs::ToRtr(const Qp &qp, const HostRocePeer &peer, const HostRoceConfig &config, uint32_t &path_mtu,
                          uint8_t &sgid_index) const {
  ibv_qp_attr attr{};
  attr.qp_state = IBV_QPS_RTR;
  attr.dest_qp_num = peer.qpn;
  attr.rq_psn = peer.psn;
  ibv_port_attr port{};
  HIXL_CHK_STATUS_RET(VerbsError(
      api_->query_port(qp.device->context, qp.device->port, reinterpret_cast<_compat_ibv_port_attr *>(&port)),
      "ibv_query_port RTR"));
  path_mtu = std::min<uint32_t>(qp.local.mtu, peer.mtu);
  HIXL_CHK_BOOL_RET_STATUS(port.active_mtu >= IBV_MTU_1024 && path_mtu >= static_cast<uint32_t>(IBV_MTU_1024) &&
                               static_cast<uint32_t>(port.active_mtu) >= path_mtu,
                           UNSUPPORTED, ...);
  attr.path_mtu = static_cast<ibv_mtu>(path_mtu);
  attr.max_dest_rd_atomic = static_cast<uint8_t>(std::min(qp.local.read_depth, peer.read_depth));
  attr.min_rnr_timer = kMinRnrTimer;
  attr.ah_attr.is_global = 1;
  attr.ah_attr.port_num = qp.device->port;
  attr.ah_attr.sl = static_cast<uint8_t>(config.sl);
  HIXL_CHK_STATUS_RET(RefreshGid(qp, port, attr.ah_attr.grh.sgid_index));
  sgid_index = attr.ah_attr.grh.sgid_index;
  attr.ah_attr.grh.hop_limit = kDefaultGrhHopLimit;   // 64
  attr.ah_attr.grh.traffic_class = static_cast<uint8_t>(config.tc);
  std::copy(peer.gid.begin(), peer.gid.end(), attr.ah_attr.grh.dgid.raw);
  return VerbsError(api_->modify_qp(qp.qp, &attr,
                                    IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
                                        IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER),
                    "ibv_modify_qp RTR");
}

Status NativeVerbs::Connect(HostRoceQp &qp, const HostRocePeer &peer, const HostRoceConfig &config) {
  auto &q = static_cast<Qp &>(qp);
  HIXL_CHK_STATUS_RET(ApplyQpFeature(q));
  uint32_t path_mtu = 0U;
  uint8_t sgid_index = 0U;
  HIXL_CHK_STATUS_RET(ToRtr(q, peer, config, path_mtu, sgid_index));
  q.state = IBV_QPS_RTR;
  ibv_qp_attr attr{};
  attr.qp_state = IBV_QPS_RTS;
  attr.sq_psn = q.local.psn;
  attr.timeout = static_cast<uint8_t>(config.timeout);
  attr.retry_cnt = static_cast<uint8_t>(config.retry_count);
  attr.rnr_retry = kMaxRnrRetry;                    // 7
  attr.max_rd_atomic = static_cast<uint8_t>(std::min(q.local.read_depth, peer.read_depth));
  HIXL_CHK_STATUS_RET(VerbsError(api_->modify_qp(q.qp, &attr,
                                                 IBV_QP_STATE | IBV_QP_SQ_PSN | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
                                                     IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC),
                                 "ibv_modify_qp RTS"));
  q.state = IBV_QPS_RTS;
  if (q.local.plane_count != 0) {
    HIXL_CHK_BOOL_RET_STATUS(q.local.plane < q.local.plane_count && api_->set_plane != nullptr, PARAM_INVALID,
                             "[HostRoce] Invalid HRN plane=%u, plane_count=%u", q.local.plane, q.local.plane_count);
    HIXL_CHK_STATUS_RET(VerbsError(api_->set_plane(q.qp, static_cast<int>(q.local.plane)), "roce_set_qp_lb_value"));
    if (api_->get_plane != nullptr) {
      int plane = -1;
      HIXL_CHK_STATUS_RET(VerbsError(api_->get_plane(q.qp, &plane), "roce_get_qp_lb_value"));
      HIXL_CHK_BOOL_RET_STATUS(plane == static_cast<int>(q.local.plane), FAILED,
                               "[HostRoce] Plane readback mismatch, requested=%u, actual=%d", q.local.plane, plane);
    }
  }
  HIXL_EVENT(
      "[HostRoce] QP ready (RTS), qpn=%u, dest_qpn=%u, capacity=%u, path_mtu=%u, sgid_index=%u, max_rd_atomic=%u, "
      "tc=%u, sl=%u, retry_cnt=%u, timeout=%u, rnr_retry=%u, plane=%u/%u, extend_feature=%d",
      ...);
  return SUCCESS;
}
```

**`RefreshGid`**（`host_roce_verbs.cc:669-686`）：在 RTR 前重新遍历 GID 表，按本地缓存的 `qp.local.gid` 匹配，且要求 `IsRoceV2Gid(nic, port, i)` 为真；找不到返回 `NOT_CONNECTED`（避免建链期间 GID index 发生变化）。

**3.2/3.3 接口表（HIXL 侧）**：

| 接口 | 签名/位置 | 入参 | 出参/返回 | 说明 |
|---|---|---|---|---|
| `HostRoceChannel::DoConnect` | `Status DoConnect(const ChannelDesc &desc, uint32_t timeout_ms) override`（`host_roce_channel.h:56`，实现 `host_roce_channel.cc:263-301`） | `desc`：`remote_endpoint/tc/sl/retry_cnt/retry_interval/channel_type/channel_index/qos/max_transfer_count_per_batch/configurable_transfer_supported/remote_endpoint_handle`；`timeout_ms` 未使用 | `SUCCESS` / `PARAM_INVALID` / `ALREADY_CONNECTED` / `FAILED`；成功写 `qp_`、`device_`、`verbs_`、`channel_handle_` | `Configure` → `CreateQp` → client 选择 plane → `flush_cache.OnChannelConnected` → `outstanding_.Reset(capacity)` |
| `HostRoceChannel::Configure` | `Status Configure(const ChannelDesc &desc, HostRoceConfig &config) const`（`host_roce_channel.cc:445-475`） | `desc` | `config{tc, sl, retry_count, timeout, queue_depth}`；`SUCCESS` / `PARAM_INVALID` | `qos != kQosUnset` 时 `ApplyHostRoceQos` 覆盖 tc/sl；校验 `sl<=7/retry<=7/timeout<=31`；queue_depth 默认 1024，server 用 `kMinTransportQueueDepth`，client 可配时按批大小计算 |
| `HostRoceChannel::SetPeer` | `Status SetPeer(const HostRocePeer &peer)`（`host_roce_channel.cc:566-594`） | `peer`：`qpn/psn/mtu/read_depth/plane_count/plane/gid/feature/has_feature/more` | `SUCCESS` / `PARAM_INVALID` | 校验 peer 字段；`plane_count` 两端一致；有 plane 时采用 `peer.plane` |
| `HostRoceChannel::ConnectPeer` | `Status ConnectPeer()`（`host_roce_channel.cc:611-623`） | 无 | 成功置 `connected_=true`；失败 `Fail(ret)` | 调 `verbs_->Connect(*qp_, peer_, config_)` |
| `NativeVerbs::CreateQp` | `Status CreateQp(device, config, out)`（`host_roce_verbs.cc:564-602`） | `device`：`HostRoceDevice`；`config`：`tc/sl/retry_count/timeout/queue_depth` | `out`：`unique_ptr<HostRoceQp>` | `ibv_create_cq` + `ibv_create_qp` + `InitializeQp` |
| `NativeVerbs::InitializeQp` | `Status InitializeQp(Qp &qp, const HostRoceConfig &config) const`（`host_roce_verbs.cc:603-635`） | `qp`、`config` | `SUCCESS` / 错误码；更新 `qp.local.psn/feature/has_feature`、`qp.state` | 随机 PSN → `ibv_modify_qp` INIT → 可选 `ibv_query_qp_supported_hyroce_feature(sl, tc)` |
| `NativeVerbs::Negotiate` | `Status Negotiate(HostRoceQp &qp, const HostRocePeer &peer, HostRocePeer &local) override`（`host_roce_verbs.cc:636-668`） | `qp`、`peer`、`local` | 更新 `qp.local.feature/has_feature/more` | 双方都有 feature 才调 `ibv_nego_qp_hyroce_feature`；否则都关闭 feature |
| `NativeVerbs::ApplyQpFeature` | `Status ApplyQpFeature(const Qp &qp) const`（`host_roce_verbs.cc:718-734`） | `qp` | `SUCCESS` / 错误码 | 有 feature 时 `ibv_modify_qp_extend(ext, kExtendedQpFeatureMask=0x2)` |
| `NativeVerbs::ToRtr` | `Status ToRtr(const Qp &qp, const HostRocePeer &peer, const HostRoceConfig &config, uint32_t &path_mtu, uint8_t &sgid_index) const`（`host_roce_verbs.cc:687-717`） | `qp/peer/config` | `path_mtu`、`sgid_index`；`SUCCESS` / `UNSUPPORTED` / 错误码 | `ibv_query_port` + `RefreshGid` + `ibv_modify_qp` RTR |
| `NativeVerbs::Connect` | `Status Connect(HostRoceQp &qp, const HostRocePeer &peer, const HostRoceConfig &config) override`（`host_roce_verbs.h:130`，实现 `host_roce_verbs.cc:735-772`） | 同上 | `SUCCESS` / 错误码；更新 `qp.state=RTS` | ApplyQpFeature → ToRtr → RTS → set_plane（若 `plane_count != 0`）+ 可选 get_plane 回读校验 |
| `HostRoceChannel::StepClientHandshake` | `Status StepClientHandshake(const ChannelDesc &desc, const vector<uint8_t> &in_payload, vector<uint8_t> &out_payload, bool &done) override`（`host_roce_channel.cc:363-392`） | `desc`、`in_payload` | `out_payload`、`done` | 状态机：Prepare/Negotiate/Ready |
| `HostRoceChannel::StepServerHandshake` | `Status StepServerHandshake(const vector<uint8_t> &in_payload, vector<uint8_t> &out_payload, bool &done) override`（`host_roce_channel.cc:394-443`） | `in_payload` | `out_payload`、`done` | 收到 Ready 时 `ConnectPeer()` + `MarkReady()` |

**HIXL QP 关键常量**（`host_roce_verbs.cc:43-59`、`host_roce_verbs.h:28-55`）：
- `kMaxPlaneCount = 256`；`plane` 用 `UINT32_MAX` 表示 `kHostRoceNoPlane`；
- `kPsnMask = 0xffffff`；`kMinRnrTimer = 12`；`kDefaultGrhHopLimit = 64`；`kMaxRnrRetry = 7`；
- 默认 `tc=132`、`sl=4`、`retry_count=7`、`timeout=20`、`queue_depth=1024`；
- `kExtendedQpFeatureMask = 1 << 1`。

---

## 4. 逐步对照：hcomm ↔ HIXL

下表将两条路径按阶段一一对应；每行“接口/源码”可直接回查前文章节中的代码片段与出入参。

| # | 阶段 | hcomm（Host CPU RoCE） | HIXL（原生 Host RoCE） | 关键差异 |
|---|---|---|---|---|
| 0 | 选路/创建端点对象 | `Channel::CreateChannel(COMM_ENGINE_CPU, COMM_PROTOCOL_ROCE)` → `HostCpuRoceChannel`（`channel.cc:461-487` 附近；`host/` 模块） | `Endpoint::Create`：`IsHostRoce && RoceHixlBackend()` → `HostRoceEndpoint`（`endpoint.cc:60-68`）；`HostRoceEndpoint::EndpointCreate`（`host_roce_endpoint.cc:134-158`） | hcomm 由通道类型选 `HostCpuRoceChannel`；HIXL 由 `roce_config.hixl_backend` 决定端点/通道实现 |
| 1 | 打开 RDMA 设备 / 上下文 | `CpuRoceEndpoint::Init` → `EndpointCtxMgr::Acquire` → `RdmaHandleManager` / `RaRdevInit` 等；`GetCapabilities` 调 `RaRdevGetAttr`、`RaGetLbMax`（`cpu_roce_endpoint.cc:186-283`） | `NativeVerbs::Open(ip)` → `dlopen("libibverbs.so.1")` + `dlsym`；`CreateDevice`：`ibv_open_device` / `ibv_query_device` / `FindGid`（`host_roce_verbs.cc:380-472`） | hcomm 通过 HCCP RA/Peer/RS 多层封装并维护 `RdmaHandle`；HIXL 直接 verbs |
| 2 | GID / Port 选择 | `RsRdevInit` 初始化时按 IP 查 GID、Port、MTU（`rs_rdma.c` rdev init）；`qpCb->rdevCb->ibPort/ibCtx`；`RsDrvGetGidIndex` 动态刷新 GID index（`rs_drv_rdma.c:805-812`、`rs_rdma.c:2368-2373`） | `FindGid`/`FindPortGid`：要求 `IBV_PORT_ACTIVE`、`IBV_LINK_LAYER_ETHERNET`、GID 与 IP 匹配、sysfs 类型为 `RoCE v2`（`host_roce_verbs.cc:249-303`） | HIXL 校验更显式地检查 sysfs `RoCE v2`；hcomm 由 RS/RA 底层初始化/查询完成 |
| 3 | HRN plane 能力探测 | `RaGetLbMax(ctxHandle_)` → `RaPeerGetLbMax` → `RsGetLbMax` → `RsRoceGetQpNum` → `roce_get_qp_num`（`cpu_roce_endpoint.cc:268-277`、`ra_peer.c:1377-1389`、`rs_rdma.c:2842-2851`） | `LoadPlanes`：`LoadHrn()`（`libhrn5-rdmav34.so` → `libhrn5.so.1`）+ `api_->plane_count(device.context, &count)` → `roce_get_qp_num`（`host_roce_verbs.cc:343-368`、`host_roce_verbs_loader.cc:77-91`） | hcomm 符号缺失时 `RsRoceGetQpNum` 返回 `*qpNum=0`、成功；HIXL 对特定 HRN Part ID 强制要求符号存在，否则 `UNSUPPORTED` |
| 4 | Extend 能力加载 | `RsIbvExtendApiInit`：`dlopen` 扩展库；`RsIbvNegoQpHyroceFeature` / `RsIbvModifyQpExtend` / `RsIbvQueryQpHyperFeature`（`dl_ibv_extend_function.c`） | `LoadExtend`：`dlopen("libibv_extend.so")`，校验版本 ≥ 4.3，解析 5 个符号（`host_roce_verbs_loader.cc:93-146`） | 两者都要求 `libibv_extend`；HIXL 显式检查 `ibv_extend_get_version` 主/次版本 |
| 5 | 通道级参数确定 | `ParseInputParam`：`GetCapabilities`、`lbMax_`；`BuildRoceAttrFromDesc`：`queueNum/sl/tc/retryCnt/retryInterval/sqDepth/scqDepth`；`ConfigureQp` 计算每个 QP 的 `lbValue/udpSport/lagPort`（`host_cpu_roce_channel.cc:210-347`） | `HostRoceChannel::Configure`：`tc/sl/retry_count/timeout/queue_depth`；`DoConnect` 中 client 计算 `plane`（`host_roce_channel.cc:445-475`、`:289-291`） | hcomm 支持 `queueNum`（可多 QP）+ `srcPortList` + 端口绑定配置；HIXL 单通道单 QP，无这些配置 |
| 6 | QP 数量决策 | `BuildConnection`：`lbMax_ > 0 && queueNum == 1 ? lbMax_ : queueNum`（`host_cpu_roce_channel.cc:299-308`） | 固定 1 个 QP/通道（多通道由多个 CS client/channel 提供） | `lbMax > 0` 且默认 `queueNum=1` 时 hcomm 自动建 `lbMax` 个 QP，各用不同 `lbValue` |
| 7 | CompChannel / CQ 创建 | `RaCreateCompChannel` ×2 → `RsIbvCreateCompChannel`（`ibv_create_comp_channel`）；`HrtRaCreateCq` → `RaCqCreate` → `RsCqCreate` → `RsDrvCreateCqWithChannel` → `RsIbvCreateCq` ×2（`ibv_create_cq`）（`host_rdma_connection.cc:82-98`、`:103-106`；`orion_adapter_hccp.cc:2759-2864`；`rs_drv_rdma.c:1268-1292`） | `NativeVerbs::CreateQp`：`ibv_create_cq(context, depth, nullptr, nullptr, 0)` 单 CQ（`host_roce_verbs.cc:572-575`） | hcomm 每 QP 2 个 comp channel + 2 个 CQ；HIXL 每 QP 1 个 CQ（send/recv 共用），无 comp channel |
| 8 | QP 创建 API | `HrtRaCreateQpWithCq` → `HrtRaNormalQpCreate` → `RaNormalQpCreate` → `RaPeerNormalQpCreate` → `RsNormalQpCreate` → `RsDrvNormalQpCreate` → `RsIbvCreateQp` → **`ibv_create_qp`**（`orion_adapter_hccp.cc:2887-2926`；`ra_host.c:1973-2006`；`ra_peer.c:1535-1571`；`rs_rdma.c:3299-3349`；`rs_drv_rdma.c:1336-1372`） | `NativeVerbs::CreateQp` → `api_->create_qp(pd, &init)` → **`ibv_create_qp`**（`host_roce_verbs.cc:584-590`） | hcomm 的 `RsNormalQpCreate` 在 HCCP 侧维护 `RsQpCb` 并绑定 `RsCqContext`；HIXL 自己维护 `Qp`/CQ 生命周期 |
| 9 | QP 创建属性 | `ibv_qp_init_attr`（`orion_adapter_hccp.cc:2891-2903`）：`qp_context=cqContext`、`send_cq/recv_cq` 各一个、`qp_type=IBV_QPT_RC`、`max_inline_data=MAX_INLINE_DATA`、`max_send_wr=qp.attr.maxWr`、`max_send_sge/max_recv_sge=MAX_*`、`max_recv_wr=(srq?0:maxWr)`；`RsDrvNormalQpCreateInit` 覆盖 `max_inline_data=QP_DEFAULT_MAX_CAP_INLINE_DATA`、`max_send_wr=txDepth` 等（`rs_drv_rdma.c:944-961`） | `ibv_qp_init_attr`（`host_roce_verbs.cc:576-584`）：`send_cq=recv_cq=cq`、`qp_type=IBV_QPT_RC`、`max_send_wr=depth`、`max_send_sge=1`、`max_recv_wr=1`、`max_recv_sge=1` | HIXL 的 `depth = min(config.queue_depth=1024, device->max_wr, device->max_cqe)`；hcomm 默认 `maxWr` 来自 `MAX_WR_NUM`（当 `sqDepth=0` 时），`max_send_sge/max_recv_sge` 来自 `MAX_SEND_SGE_NUM/MAX_RECV_SGE_NUM` |
| 10 | QP 初始化（INIT） | `RsNormalQpCreate` → `RsDrvNormalQpCreate` → `RsDrvQpInfoRelated` → `RsDrvQpQueryInfo`：`ibv_modify_qp(IBV_QPS_INIT)`，`pkey_index=0`、`port_num=rdevCb->ibPort`、`qp_access_flags=DEFAULT_ACCESS_FLAG`（`rs_drv_rdma.c:790-814`） | `InitializeQp`：`ibv_modify_qp(IBV_QPS_INIT)`，`port_num=device->port`、`pkey_index=0`、`qp_access_flags=LOCAL_WRITE|REMOTE_READ|REMOTE_WRITE|REMOTE_ATOMIC`（`host_roce_verbs.cc:603-614`） | 两边都是 `RESET→INIT`；HIXL 把 `access_flags` 写为 4 个 `IBV_ACCESS_*` 的或；hcomm 的 `DEFAULT_ACCESS_FLAG` 定义在 `rs_drv_rdma`/`hccp_common` 中 |
| 11 | PSN 生成 | `RsDrvGetRandomNum`：`open("/dev/urandom")` + `read(4 bytes)`；`psn = randNum & 0xffffff`（`rs_drv_rdma.c:816-871`） | `GenerateRandomPsn`：`open("/dev/urandom")` + `read(4 bytes)`；`raw & 0xffffff`（`host_roce_verbs.cc:147-187`） | 算法一致；HIXL 处理了 `EINTR`、`n==0` 等错误并带错误日志 |
| 12 | 本地 GID / GID index | `RsDrvQpQueryInfo`：`RsDrvGetGidIndex(rdevCb, attr, &qpCb->qpInfoLo.gidIdx)` + `RsIbvQueryGid(...)`；`RaGetQpAttr` 返回 `gidIdx` 和 `rdmaHandle->gid` | `CreateDevice` 的 `FindGid` 缓存 `gid_index/local.gid`；`ToRtr` 前 `RefreshGid` 重新查询并匹配 `local.gid` + RoCEv2（`host_roce_verbs.cc:669-686`） | hcomm 在 RTR 时再次 `RsDrvGetGidIndex` 动态刷新；HIXL 在 RTR 前 `RefreshGid` 刷新 index |
| 13 | Hyper RoCE feature 查询/交换/协商 | 创建后无单独 query 接口？`RsDrvQpInfoRelated` 中 `qpCb->qpInfoLo` 记录基础信息；`RaGetQpAttr` 通过 `raGetQpHyperFeature` 取本地 feature；交换阶段由 `ExchangeRdmaConnDto.feature_` 传给对端；`RsTypicalQpModifyExtend` 调 `RsIbvNegoQpHyroceFeature`（`ra_host.c:2193-2199`、`rs_rdma.c:2481-2525`） | `InitializeQp` 中 `ibv_query_qp_supported_hyroce_feature(extend, qp, sl, tc, &feature)`；握手中 `Negotiate` 调 `ibv_nego_qp_hyroce_feature`；`Connect` 前 `ApplyQpFeature` 调 `ibv_modify_qp_extend`（`host_roce_verbs.cc:603-668`、`:718-734`） | hcomm 的 feature 交换走 `QpAttr.feature`/`ExchangeRdmaConnDto`；HIXL 走 128 字节握手里的 `feature[64]` 字段；两者都只在 `extend` 可用时进行 |
| 14 | 对端 QP 属性交换 | `HostRdmaConnection::GetExchangeDto` → `RaGetQpAttr` → `ExchangeRdmaConnDto(qpn, psn, gidIdx, gid, feature)`；`HostCpuRoceChannel::ExchangeData` 通过 socket 交换（`host_rdma_connection.cc:175-211`、`host_cpu_roce_channel.cc:1078-1104`） | 128 字节握手字段（`Prepare/Negotiate/Ready`）交换 `qpn/psn/mtu/read_depth/plane_count/plane/gid/feature`（`host_roce_handshake.cc:103-153`） | hcomm 还交换 notify/buffer 列表/QoS 等；HIXL 明确交换 `plane_count/plane/read_depth/mtu` 并在 `SetPeer` 校验 |
| 15 | 状态迁移 RTR | `RaTypicalQpModify` → `RsTypicalQpModify` → `RsTypicalQpStateModifytoRtr`：`ibv_modify_qp(IBV_QPS_RTR)`，字段 `dest_qp_num/rq_psn/min_rnr_timer/ah_attr{is_global,sl,port_num}/path_mtu/max_dest_rd_atomic/grh{tc,dgid,sgid_index,hop_limit}`（`rs_rdma.c:2341-2392`） | `ToRtr`：`ibv_modify_qp(IBV_QPS_RTR)`，字段 `dest_qp_num=peer.qpn/rq_psn=peer.psn/path_mtu=min(local.mtu,peer.mtu)/max_dest_rd_atomic=min(read_depth)/min_rnr_timer=12/ah_attr{is_global=1,port_num,sl,grh{sgid_index,hop_limit=64,traffic_class=tc,dgid=peer.gid}}`（`host_roce_verbs.cc:687-717`） | hcomm 的 `hop_limit=1`、`min_rnr_timer = RS_QP_ATTR_MIN_RNR_TIMER`、`path_mtu = 端口 active_mtu` 且要求 ≥ 1024；HIXL `hop_limit=64`、`path_mtu=min(两端 MTU)` 且要求 `active_mtu >= path_mtu >= 1024`、`min_rnr_timer=12` |
| 16 | 状态迁移 RTS | `RsTypicalQpStateModifytoRts`：`ibv_modify_qp(IBV_QPS_RTS)`，`timeout=retryTime`、`retry_cnt=retryCnt`、`rnr_retry=RS_QP_ATTR_RNR_RETRY`、`sq_psn=local.psn`、`max_rd_atomic=RS_MAX_RD_ATOMIC_NUM(_PEER_ONLINE)`（`rs_rdma.c:2394-2419`） | `Connect` 内：`ibv_modify_qp(IBV_QPS_RTS)`，`sq_psn=local.psn`、`timeout`、`retry_cnt`、`rnr_retry=7`、`max_rd_atomic=min(read_depth)`（`host_roce_verbs.cc:742-752`） | HIXL `max_rd_atomic` 取两端 `read_depth` 较小值，`rnr_retry` 固定 7；hcomm 由 `NETWORK_PEER_ONLINE` 决定常量 |
| 17 | 扩展属性（feature/udpSport/lagPort） | `RsTypicalQpModifyExtend`（feature + udpSport）、`RsTypicalQpModifyLagPort`（RTR/RTS 按 `directFlag==UB` 选择）、`RsTypicalQpModifyUdpSport`（RTS 后）（`rs_rdma.c:2437-2525`） | `ApplyQpFeature`：仅 `ibv_modify_qp_extend(..., kExtendedQpFeatureMask=1<<1)`；不设置 `udp_source_port/lag_port/lb_mode/mpath/ar/sack`（`host_roce_verbs.cc:718-734`） | hcomm 在标准 RTR/RTS 之间穿插 `ibv_modify_qp_extend`；HIXL 只在 RTR 前下发 feature |
| 18 | **lbValue / plane 设置** | `HostRdmaConnection::ModifyQp` 在 `RaTypicalQpModify` 返回成功后：`if (qpInfo_.lbValue >= 0) RaSetQpLbValue(qpHandle, lbValue)`（`host_rdma_connection.cc:276-289`）→ `RaPeerSetQpLbValue` → `RsSetQpLbValue` → `RsRoceSetQpLbValue` → `roce_set_qp_lb_value`；不调用 `roce_get_qp_lb_value` | `NativeVerbs::Connect` 在 RTS 后：`if (plane_count != 0) { api_->set_plane(qp, plane) → roce_set_qp_lb_value; if (get_plane) 回读校验 }`（`host_roce_verbs.cc:754-763`） | hcomm 按 `qpIndex` 由 `busPorts_/lbMax_` 计算 `lbValue`，每个 QP 循环分配；HIXL 由 client 的 `next_plane` 原子计数器给每个 channel 分一个 plane，server 采用 peer plane；HIXL 多一步回读校验，且符号缺失时 `RsRoceSetQpLbValue` 返回 `-ENOTSUPP` 仅 warn |
| 19 | 收尾/QP READY | `HostCpuRoceChannel::GetStatus` 的 `QP_MODIFIED`：`SyncAfterModifyQp()`（socket 1 字节同步）+ `IbvPostRecv() × SEND_RQE_COUNT(16)`（`host_cpu_roce_channel.cc:439-455`、`:1130-1150`） | `HostRoceChannel::MarkReady()`：`ready_ = true`（`host_roce_channel.cc:632-638`）；`DoConnect` 后数据面 `PostBatch` 直接 `ibv_post_send`，无额外 RQE 预投（RC RDMA 读写不需要 recv WR） | hcomm 双向 SEND/RECV/notify 语义需要预投 RQE；HIXL 单边 RDMA WRITE/READ + completion flag RDMA READ |
| 20 | 销毁 | `DestroyQp` → `HrtRaDestroyQpWithCq` → `HrtRaNormalQpDestroy` + `HrtRaDestroyCq` + `RaDestroyCompChannel`（`host_rdma_connection.cc:145-173`） | `HostRoceChannel::StopQp` → `NativeVerbs::Stop` → `StopNativeQp`：可选 `ibv_modify_qp(ERR)`，`ibv_destroy_qp`，`ibv_destroy_cq`（`host_roce_verbs.cc:188-204`、`:940-942`） | hcomm 由 HCCP 统一管理 QP/CQ/comp channel；HIXL 自己管理失败时 quarantine 逻辑（`StopQp` 中保留 QP/PD/MR） |

---

## 5. 重点：QP 分流（“hash”）属性是怎么分配的

### 5.1 先澄清“hash”指什么

- **HIXL / hcomm 源码中都没有按 `qpn`、`qp_num` 或自定义 hash 函数计算分流值的代码**（已全仓检索 `qp_hash` / `hash.*qp` / `lb_value` 等）。
- 实际分层：
  1. **网卡/交换机网络侧 hash**：RoCE 报文按 5 元组（含 **UDP 源端口 `udpSport`**）做 ECMP/哈希选路。软件侧能控制的是给每个 QP 分配不同的 `udpSport`（hcomm 的 `srcPortList` / NSLB-DP 的 `l4SPortId`）。
  2. **网卡内部/总线侧 plane 负载均衡**：HRN 网卡有 `lbMax = roce_get_qp_num()` 个 plane（也称 bus port/总线侧端口），软件用 `roce_set_qp_lb_value(qp, lbValue)` 把 QP 固定到某个 plane；不设置时由驱动默认策略处理。
  3. **bond 网络口绑定**：`lagPort` 指定 QP 绑定到 bond 的哪个成员口（`ibv_modify_qp_extend(IBV_QP_ATTR_EXTEND_LAG_PORT)`），由 `/etc/hcomm.cfg` 的 `qp_net_port_index_<phyId>` 控制。

### 5.2 hcomm 侧属性分配规则（Host CPU RoCE）

#### 5.2.1 属性总表

| 属性 | 作用 | 配置来源 | 计算公式（第 i 个 QP） | 下发接口/时机 |
|---|---|---|---|---|
| `queueNum` | 每通道 QP 数（默认 1；范围 [1,32]，建议 [1,8]；`0xFFFFFFFF` 视为 1） | `HcommChannelDesc.roceAttr.queueNum` | — | `HostCpuRoceChannel::BuildConnection` 决定 `loopTimes` |
| `lbMax_` | HRN plane 数 | `CpuRoceEndpoint::GetCapabilities` → `RaGetLbMax` → `RsRoceGetQpNum` → `roce_get_qp_num` | — | 用于 `loopTimes` 和默认 `lbValue` |
| `lbValue` | bus 侧/plane 选择 | `lbMax_` + `/etc/hcomm.cfg` 的 `qp_bus_port_index_<phyId>`（`busPorts_`） | `lbMax_ > 0` 时：`busPorts_.empty() ? (i % lbMax_) : busPorts_[i % busPorts_.size()]`；否则不设置（`-1`） | `HostRdmaConnection::ModifyQp` 在 `RaTypicalQpModify`（RTS 完成）后调 `RaSetQpLbValue` → `RsRoceSetQpLbValue` → `roce_set_qp_lb_value(qp, lbValue)` |
| `udpSport` | RoCE L4 源端口，用于网络 hash 分流 | `HcommChannelDesc.roceAttr.srcPortList`（由 `RoceChannelDescConfigurator` 填充：优先 `HostMultiQpConfig`，其次 `HCCL_RDMA_QP_PORT_CONFIG_PATH/MultiQpSrcPort.cfg`） | 仅 `!exchangeAllMems && srcPortList != nullptr` 时：`srcPortList[i % queueNum]`；否则 `0` | `RsTypicalQpModifyExtend`（`IBV_QP_ATTR_EXTEND_UDP_SRC_PORT` 随 feature 一起）与 `RsTypicalQpModifyUdpSport`（RTS 后，`udpSport != 0`）→ `ibv_modify_qp_extend` |
| `lagPort` | bond 模式下 QP 绑定的网络端口 | `/etc/hcomm.cfg` 的 `qp_net_port_index_<phyId>`（`netPorts_`） | `netPorts_.empty() ? 0 : netPorts_[i % netPorts_.size()] + 1` | `RsTypicalQpModifyLagPort`：`directFlag == DIRECT_FLAG_UB` 时在 RTR 后绑定，否则在 RTS 后绑定；`ibv_modify_qp_extend(IBV_QP_ATTR_EXTEND_LAG_PORT)` |
| `queueNum`/`srcPortList` 生效条件 | `exchangeAllMems` | HIXL 通过 HCOMM 通道时 `exchangeAllMems = true`；HCCL 为 false | `exchangeAllMems=true` 时：`srcPortList` 不生效（`udpSport=0`）；且 `ParseInputParam` 不读取 `netPorts_/busPorts_`（但 `lbMax_ > 0` 仍会按 `i % lbMax_` 分配 `lbValue`） | 见 `HostCpuRoceChannel::ParseInputParam` 与 `ConfigureQp` |

#### 5.2.2 配置读取细节

`D:\commlib\hcomm\src\base_comm\config_mgr\roce_port_binding_config.cc:39-104`：

```cpp
static HcclResult ReadPortList(RaInfo& info, HccnCfgKey key, uint32_t maxPort, std::vector<uint16_t>& ports)
{
    unsigned int valueLen = HCCN_CFG_BUFFER_LEN;
    std::string value(valueLen, '\0');
    const int ret = RaGetHccnCfg(&info, key, value.data(), &valueLen);
    // 1. 解析逗号分隔的整数列表；最多 PORT_COUNT_MAX = 32 项
    // 2. range 校验：port < 0 || port > maxPort || ports.size() == 32 -> 报错
    //    其中 netPort 的 maxPort = UINT16_MAX - 1，busPort 的 maxPort = UINT16_MAX
}

HcclResult RocePortBindingConfig::Get(uint32_t devPhyId, std::vector<uint16_t>& netPorts,
                                      std::vector<uint16_t>& busPorts)
{
    // HCCN_CFG_QP_NET_PORT_INDEX -> "qp_net_port_index_<phyId>"
    // HCCN_CFG_QP_BUS_PORT_INDEX -> "qp_bus_port_index_<phyId>"
    // 首次读取后按 devPhyId 缓存
    CHK_RET(ReadPortList(info, HCCN_CFG_QP_NET_PORT_INDEX, UINT16_MAX - 1U, parsed.netPorts));
    CHK_RET(ReadPortList(info, HCCN_CFG_QP_BUS_PORT_INDEX, UINT16_MAX, parsed.busPorts));
    ...
}
```

`CheckRoceBusPorts`（`roce_port_binding_config.cc:19-37`）：

```cpp
HcclResult CheckRoceBusPorts(const std::vector<uint16_t>& busPorts, uint32_t qpCount, uint32_t lbMax)
{
    if (lbMax == 0) {
        if (!busPorts.empty()) {
            HCCL_RUN_WARNING("[%s] configured bus ports ignored because lbMax is 0.", __func__);
        }
        return HCCL_SUCCESS;
    }
    const size_t portCount = std::min<size_t>(qpCount, busPorts.size());
    for (uint32_t i = 0; i < portCount; ++i) {
        if (busPorts[i] >= lbMax) {
            HCCL_ERROR("[%s] busPorts[%u]=%u must be less than lbMax[%u].", __func__, i, ...);
            return HCCL_E_PARA;
        }
    }
    return HCCL_SUCCESS;
}
```

#### 5.2.3 `srcPortList` 从哪里来

`D:\commlib\hcomm\src\coll_communicator_mgr\resource_mgr\local\my_rank\roce_channel_desc_configurator.cc:22-119`：

```cpp
void RoceChannelDescConfigurator::FillPortsFromHostMultiQpConfig(std::vector<uint16_t>& ports)
{
    // 1. 优先：hrtGetDevice + hrtGetDevicePhyIdByIndex 取 phyId
    // 2. CollCommMgr::GetInstance().GetConfigMgr().GetHostMultiQpConfig().GetUdpPorts(phyId)
    const auto* configuredPorts = hostMultiQpConfig.GetUdpPorts(devicePhyId);
    if (configuredPorts != nullptr) { ports = *configuredPorts; return; }
}

HcclResult RoceChannelDescConfigurator::FillPortsFromMultiQpSrcPortConfig(
    const HcclChannelDesc& hcclDesc, std::vector<uint16_t>& ports)
{
    // 2. 其次：环境变量 HCCL_RDMA_QP_PORT_CONFIG_PATH 指向的 MultiQpSrcPort.cfg
    const auto& qpSrcPortConfig = Hccl::EnvConfig::GetInstance().GetRdmaConfig().GetMultiQpSrcPortConfig();
    if (!qpSrcPortConfig.IsAvailable()) { return HCCL_SUCCESS; }
    Hccl::IpAddress localIp, remoteIp;
    CommAddrToIpAddress(hcclDesc.localEndpoint.commAddr, localIp);
    CommAddrToIpAddress(hcclDesc.remoteEndpoint.commAddr, remoteIp);
    ports = Hccl::GetMultiQpSrcPortsByIpPair(qpSrcPortConfig, localIp, remoteIp);
    return HCCL_SUCCESS;
}

HcclResult RoceChannelDescConfigurator::FillRoceSrcPortList(
    const HcclChannelDesc& hcclDesc, uint32_t channelIndex, HcommChannelDesc& hcommDesc)
{
    hcommDesc.roceAttr.srcPortList = nullptr;
    if (hcclDesc.localEndpoint.loc.locType != ENDPOINT_LOC_TYPE_HOST
        || hcommDesc.remoteEndpoint.protocol != COMM_PROTOCOL_ROCE || hcommDesc.exchangeAllMems) {
        // HIXL: exchangeAllMems == true -> 直接跳过，srcPortList 保持 nullptr
        return HCCL_SUCCESS;
    }
    ...
    const uint32_t queueNum = hcommDesc.roceAttr.queueNum;
    if (ports.size() != static_cast<std::size_t>(queueNum)) {
        HCCL_RUN_WARNING("[%s] UDP source port count[%zu] does not match queueNum[%u], ports will be truncated or reused cyclically", ...);
    }
    auto& srcPortBuffer = srcPortBuffers_[channelIndex];
    srcPortBuffer.resize(queueNum);
    for (uint32_t index = 0; index < queueNum; ++index) {
        srcPortBuffer[index] = ports[index % ports.size()];
    }
    hcommDesc.roceAttr.srcPortList = srcPortBuffer.data();
    return HCCL_SUCCESS;
}
```

要点：
- 只有 `localEndpoint.locType == HOST`、`remoteEndpoint.protocol == ROCE`、**`exchangeAllMems == false`** 才配置 `srcPortList`；
- HIXL 的 `roce:host` 走 hcomm 时，`Hixl` 侧会设置 `exchangeAllMems = true`（`D:\commlib\hixl\src\hixl\cs\hcomm_channel.cc:209`），因此 `srcPortList` 为 `nullptr`，`udpSport=0`（**HIXL 通过 hcomm 建链时也不会按 L4 源端口做网络 hash 分流**）；
- 若配置的端口数 ≠ `queueNum`，会告警并循环复用/截断；源码 `srcPortList` 缓冲区归 `RoceChannelDescConfigurator` 所有，生命周期覆盖 channel 创建期。

#### 5.2.4 `ibv_extend` 里的全部“分流相关”属性

`D:\commlib\hcomm\src\base_comm\resources\hccp\external_depends\ibv_extend\ibv_extend.h:351-423`：

```c
enum ibv_lb_mode {
    IBV_LB_MODE_DEFAULT = 0, /* 网卡默认负载均衡模式 */
    IBV_LB_MODE_MPATH,       /* Multi-Path多路径 */
    IBV_LB_MODE_AR           /* Adaptive-Routing自适应 */
};

enum ibv_qp_attr_extend_mask {
    IBV_QP_ATTR_EXTEND_UDP_SRC_PORT = 1 << 0,   /* 源UDP端口号 */
    IBV_QP_ATTR_EXTEND_HYROCE_FEATURE = 1 << 1, /* 高阶RoCE的特性 */
    IBV_QP_ATTR_EXTEND_LB_MODE = 1 << 2,        /* 负载均衡模式 */
    IBV_QP_ATTR_EXTEND_MPATH_CONFIG = 1 << 3,   /* Multi-Path多路径模式配置 */
    IBV_QP_ATTR_EXTEND_AR_CONFIG = 1 << 4,      /* Adaptive-Routing多路径模式配置 */
    IBV_QP_ATTR_EXTEND_SACK_CONFIG = 1 << 5,    /* Selective Ack选择性重传参数配置 */
    IBV_QP_ATTR_EXTEND_LAG_PORT = 1 << 6,       /* 用于bond模式下QP绑定的网络端口 */
    IBV_QP_ATTR_EXTEND_MAX = 1 << 7
};

struct ibv_qp_attr_extend {
    struct ibv_qp *qp;
    uint32_t udp_src_port;
    struct ibv_hyroce_feature feature;
    uint32_t lb_mode;                  /* enum ibv_lb_mode */
    struct ibv_mpath_config mpath;     /* flowlet_pkg_num/path_num/interval/path_rr_enable */
    struct ibv_ar_config ar;           /* port_rr_enable */
    struct ibv_sack_config sack;       /* srp_range/oor_range */
    uint32_t resv[47];
    uint32_t lag_port;
};
```

**当前代码实际使用情况**（两仓检索确认）：

| `ibv_extend` 扩展属性 | hcomm 是否使用 | HIXL 是否使用 | 说明 |
|---|---|---|---|
| `IBV_QP_ATTR_EXTEND_UDP_SRC_PORT` | 是：`RsTypicalQpModifyExtend`、`RsTypicalQpModifyUdpSport`；另 `RsDrvExpQpCreateWithAttrs` 创建时设置 `ibv_exp_qp_init_attr.udp_sport` | 否（结构体预留 `udp_source_port` 字段但未赋值） | `HostRoceChannel::Configure` 无 `srcPortList` |
| `IBV_QP_ATTR_EXTEND_HYROCE_FEATURE` | 是：`RsTypicalQpModifyExtend` | 是：`ApplyQpFeature`（mask=`kExtendedQpFeatureMask=1<<1`） | 两者都与 `ibv_nego_qp_hyroce_feature` 配合 |
| `IBV_QP_ATTR_EXTEND_LAG_PORT` | 是：`RsTypicalQpModifyLagPort`（`lagPort != 0`） | 否（结构体预留 `lag_port` 字段但未赋值） | HIXL 无 `qp_net_port_index` 配置 |
| `IBV_QP_ATTR_EXTEND_LB_MODE` | 否 | 否（`lb_mode` 字段预留） | 仅 ABI 定义；目前 plane 选择走 `roce_set_qp_lb_value` |
| `IBV_QP_ATTR_EXTEND_MPATH_CONFIG` | 否 | 否（`mpath` 字段预留） | 仅 ABI 定义 |
| `IBV_QP_ATTR_EXTEND_AR_CONFIG` | 否 | 否（`ar` 字段预留） | 仅 ABI 定义 |
| `IBV_QP_ATTR_EXTEND_SACK_CONFIG` | 否 | 否（`sack` 字段预留） | 仅 ABI 定义 |

> 若后续需要开启 Multi-Path / Adaptive Routing 的逐 QP 配置，才会用到 `lb_mode/mpath/ar/sack` 字段；当前两边都未启用。

#### 5.2.5 旧平台 NSLB-DP 的 `l4SPortId`（补充说明）

hcomm 的 `legacy/ascend910` 目录还保留 NSLB-DP（Network Scale Load Balance - Data Plane）实现，它也是通过 **UDP 源端口** 做网络分流：
- `hcclNslbDp::GetNslbDpl4SPortId(step, podNum, algType, &l4SPortId)`（`src\legacy\ascend910\framework\nslbdp\hccl_nslbdp.cc:670-686`）按位拼接 `l4SPortId`：

  ```text
  [15:14] 固定 11 | [13:11] 超节点区间 | [10:8] 步长区间 | [7:4] 步长 | [3:0] 算法
  ```

- `DevNslbMulQpInfoCache::GetSpecialSourcePortsByIpPair` 返回 `sourcePorts = { static_cast<Port>(hcclNslbDp::GetInstance().Getl4SPortId()) }`（`multi_qpInfo_manager.cc:315-318`）；
- 该路径仅用于 Ascend910 平台的 NSLB-DP 场景，与 A5 Host RoCE 的 `srcPortList` 机制不是同一套代码；但设计目标相同——用不同 `udpSport` 让网络 hash 到不同路径。

### 5.3 HIXL 侧：`plane` 分配与 `lb_value`

HIXL 不使用 `udpSport` / `lagPort`，其唯一的分流属性是 **`plane`**（即 `roce_set_qp_lb_value` 的 `lb_value`）：

1. **能力探测**：`NativeVerbs::LoadPlanes` 调 `roce_get_qp_num(context, &count)` → `device.local.plane_count = count`；
2. **per-NIC+port 计数器**：`CreateDevice` 中 `plane_counters_[nic:port]` 是 `std::shared_ptr<std::atomic<uint64_t>>`，赋给 `d->next_plane`（`host_roce_verbs.cc:406-411`、`host_roce_verbs.h:81-82`）；
3. **client 选 plane**（`host_roce_channel.cc:289-291`）：

   ```cpp
   if (desc.channel_type == ChannelType::kClient && qp_->local.plane_count != 0U) {
     qp_->local.plane = static_cast<uint32_t>(device_->next_plane->fetch_add(1) % qp_->local.plane_count);
   }
   ```

4. **握手同步**：`HostRocePeer.plane` 写入 128 字节握手的 `plane` 字段（`host_roce_handshake.cc:114-115`）；服务端 `SetPeer` 校验 `peer.plane_count == local.plane_count` 并采用 `peer.plane`；
5. **下发**：`NativeVerbs::Connect` 在 QP 进入 RTS 后：

   ```cpp
   if (q.local.plane_count != 0) {
     HIXL_CHK_BOOL_RET_STATUS(q.local.plane < q.local.plane_count && api_->set_plane != nullptr, PARAM_INVALID, ...);
     HIXL_CHK_STATUS_RET(VerbsError(api_->set_plane(q.qp, static_cast<int>(q.local.plane)), "roce_set_qp_lb_value"));
     if (api_->get_plane != nullptr) {
       int plane = -1;
       HIXL_CHK_STATUS_RET(VerbsError(api_->get_plane(q.qp, &plane), "roce_get_qp_lb_value"));
       HIXL_CHK_BOOL_RET_STATUS(plane == static_cast<int>(q.local.plane), FAILED,
                                "[HostRoce] Plane readback mismatch, requested=%u, actual=%d", q.local.plane, plane);
     }
   }
   ```

6. **flush QP 对显式排除**：`NativeVerbs::ConnectFlushPair` 把 flush 用的 tx/rx QP 的 `plane_count = 0`、`plane = kHostRoceNoPlane`（`host_roce_verbs.cc:854-878`），因此这些内部 QP 不调用 `roce_set_qp_lb_value`；
7. **回读校验**：HIXL 在 `get_plane` 符号存在时调用 `roce_get_qp_lb_value` 并要求返回值等于请求 plane，否则 `FAILED`。hcomm 的 Host 路径不调用 `roce_get_qp_lb_value`。

### 5.4 两边“QP 分配/分流”规则对比

| 对比项 | hcomm Host CPU RoCE | hcomm AICPU RoCE | HIXL 原生 Host RoCE |
|---|---|---|---|
| 触发分配的粒度 | 通道内 QP 索引 `i` | 通道内 QP 索引 `i` | 通道/客户端的 `NextPlane` 原子计数（每 NIC+port 持久化） |
| QP 数 | `lbMax_>0 && queueNum==1 ? lbMax_ : queueNum` | `queueNum`（默认 1） | 每 channel 1 个 QP；多个 channel 由多 worker/多 QP 实现 |
| `lbValue` 公式 | `lbMax_>0` 时 `busPorts_.empty() ? i%lbMax_ : busPorts_[i%busPorts_.size()]` | 仅 `lbMax>0 && !busPorts_.empty()` 时 `busPorts_[i%busPorts_.size()]` | `next_plane.fetch_add(1) % plane_count` |
| `lbValue` 设置时机 | `RaTypicalQpModify` 之后（QP 已 RTS） | 同左 | `NativeVerbs::Connect` RTS 之后 |
| `lbValue` 失败行为 | `RsRoceSetQpLbValue` 无符号返回 `-ENOTSUPP`，RA Peer warn 不失败；其他错误 `HCCL_E_NETWORK` | `RaSetQpLbValue` 失败返回 `HCCL_E_ROCE_CONNECT` | `VerbsError` 失败直接返回错误；可选回读不一致直接 `FAILED` |
| 是否回读校验 | 否 | 否 | 可选：`roce_get_qp_lb_value`，符号存在时必须一致 |
| `udpSport`（L4 源端口） | `!exchangeAllMems && srcPortList != NULL ? srcPortList[i%queueNum] : 0` | 同左 | 不设置（无此概念） |
| `lagPort`（bond 网络口） | `netPorts_.empty()?0:netPorts_[i%netPorts_.size()]+1` | 同左 | 不设置 |
| `/etc/hcomm.cfg` 端口绑定 | 使用（`qp_net_port_index` / `qp_bus_port_index`） | 使用 | 不使用 |
| `exchangeAllMems` 的影响 | HIXL 走 hcomm 时 `true` → `srcPortList/netPorts/busPorts` 均不读取；但 `lbMax_>0` 仍按 `i%lbMax_` 分配 `lbValue` | 同左（HIXL 通过 hcomm AICPU 通道时） | 无此字段；`plane` 始终按 `plane_count` 轮询 |

---

```mermaid
flowchart LR
    subgraph HC["hcomm Host CPU RoCE"]
        QN["queueNum（C 适配层将 0xFFFFFFFF 归一为 1）"] --> LT["loopTimes"]
        LB["lbMax = roce_get_qp_num()"] --> LT
        LB --> LBV["lbValue(i) = busPorts 非空 ? busPorts[i % size] : i % lbMax"]
        BUS["/etc/hcomm.cfg: qp_bus_port_index_&lt;phyId&gt;"] --> LBV
        SRC["srcPortList（HostMultiQpConfig 或 MultiQpSrcPort.cfg）"] --> UDP["udpSport(i) = srcPortList[i % queueNum]（exchangeAllMems=true 时为 0）"]
        NET["/etc/hcomm.cfg: qp_net_port_index_&lt;phyId&gt;"] --> LAG["lagPort(i) = netPorts[i % size] + 1"]
    end
    subgraph HX["HIXL 原生 Host RoCE"]
        PC["plane_count = roce_get_qp_num()"] --> PL["plane = next_plane.fetch_add(1) % plane_count（仅 client 选）"]
        PL --> HS["握手 plane 字段 → SetPeer 采用/校验 → server 同 plane"]
    end
    LBV --> SET["roce_set_qp_lb_value(qp, value)"]
    PL --> SET
    UDP --> EXT["ibv_modify_qp_extend(UDP_SRC_PORT)"]
    LAG --> EXT2["ibv_modify_qp_extend(LAG_PORT)"]
```

### 5.5 排查/验证要点

- **HIXL 日志**（`host_roce_channel.cc` / `host_roce_verbs.cc`）：
  - `[HostRoce] Created QP, nic=..., port=..., qpn=..., capacity=...`
  - `[HostRoce] Prepared local QP, role=..., qpn=..., psn=..., plane_count=..., plane=...`
  - `[HostRoce] QP ready (RTS), qpn=..., dest_qpn=..., path_mtu=..., sgid_index=..., plane=%u/%u, extend_feature=...`
  - 若 `plane_count != 0` 且回读失败：`[HostRoce] Plane readback mismatch, requested=..., actual=...`
- **hcomm 日志**：
  - `[HostCpuRoceChannel::ConfigureQp] QpInfo[%u]: lbValue[%d], serviceLevel[%u], trafficClass[%u], retryCnt[%u], retryInterval[%u], udpSport[%u], sqDepth[%u], scqDepth[%u], lagPort[%u].`
  - `[rs_rdma]` / `[set][lbValue]` 相关 HCCP 日志；`roce_set_qp_lb_value` 符号缺失时会出现 `rsRoceSetQpLbValue is null`（返回 `-ENOTSUPP`）或 `HccpDlopen[libhrn5-rdmav34.so or libhrn5.so.1] doesn't exist!`
- **环境检查**：
  - `/etc/hcomm.cfg` 中 `qp_bus_port_index_<phyId>`、`qp_net_port_index_<phyId>`；
  - 环境变量 `HCCL_RDMA_QP_PORT_CONFIG_PATH` 及 `MultiQpSrcPort.cfg`；
  - `roce_get_qp_num` 返回值（`lbMax`）是否 > 0；`npu-smi` 型号/Part ID 是否命中 HIXL `RequiresHrnPlanes` 枚举。

---

## 6. 差异与风险点总结

1. **分层与可控性**
   - hcomm 通过 HCCP RA/Peer/RS 封装了 CQ/comp channel/QP/属性/状态迁移，并额外提供端口绑定（`/etc/hcomm.cfg`）和 `srcPortList`（L4 源端口）配置，功能面更全；
   - HIXL `NativeVerbs` 直接管理 verbs 资源，代码路径短，但只实现了 feature + plane 两类扩展属性，未使用 `udpSport/lagPort/lb_mode/mpath/ar/sack`。

2. **plane（`lb_value`）策略差异**
   - hcomm Host：`lbMax_ > 0 && queueNum == 1` 时自动创建 `lbMax_` 个 QP，`lbValue = busPorts 非空 ? busPorts[i % size] : i % lbMax_`；若 `busPorts` 数量小于 `loopTimes` 会按模复用（配置 1 个 port 时所有 QP 会落到同一 port，需要配置足够端口或留空以走 `i % lbMax_`）；
   - hcomm AICPU：不会按 `lbMax` 扩 QP 数，且只有 `busPorts` 非空才设置 `lbValue`；
   - HIXL：每 channel 一个 QP，按 NIC+port 持久化原子计数器轮询 `plane_count`，天然覆盖所有 plane；server 端复用 client plane，且会 `roce_get_qp_lb_value` 回读校验（符号存在时）。

3. **网络侧 hash 分流（`udpSport`）**
   - hcomm 只有 `exchangeAllMems == false` 且配置了 `srcPortList` 时才会改变 `udpSport`；
   - HIXL 走原生 verbs 时完全不设置 `udpSport`；走 hcomm（`hixl_backend=false`）时 `exchangeAllMems=true`，`srcPortList` 也不生效；
   - 因此如果网络交换机按 L4 源端口做 ECMP，而业务流仅变化 QP 号/`lb_value`，仍可能集中到同一条路径；需要网络分流时应显式配置 `udpSport`（hcomm HCCL 路径）或依赖网卡基于 QP/plane 的硬件调度。

4. **库加载差异**
   - hcomm：`libibverbs.so` → `libibverbs.so.1`（`RTLD_NOW`）；`libhrn5-rdmav34.so` → `libhrn5.so.1`（`RTLD_NOW | RTLD_NODELETE`）；`libhns-rdmav17.so` 等用于自定义扩展接口；
   - HIXL：只 `dlopen("libibverbs.so.1", RTLD_NOW | RTLD_LOCAL)`；hrn 库 `libhrn5-rdmav34.so` → `libhrn5.so.1`（`RTLD_NOW | RTLD_LOCAL`）；
   - hcomm 对 `roce_get_qp_num/roce_get_qp_lb_value` 符号缺失采用“返回 0 成功”的降级语义；HIXL 对特定 HRN Part ID 强制 `roce_get_qp_num` 存在，否则 `UNSUPPORTED`。

5. **QP 创建默认属性差异**
   - hcomm Host：`ibv_qp_init_attr.max_send_sge/max_recv_sge = MAX_SEND_SGE_NUM/MAX_RECV_SGE_NUM`，`max_inline_data = QP_DEFAULT_MAX_CAP_INLINE_DATA`，`max_send_wr/max_recv_wr = maxWr`（缺省 `MAX_WR_NUM`），CQ 深度缺省 `MAX_CQ_DEPTH`；
   - HIXL：`max_send_sge=1/max_recv_sge=1/max_recv_wr=1`，`max_inline_data` 未设置（默认 0），`depth = min(queue_depth, max_wr, max_cqe)`，CQ 深度与 QP depth 相同；
   - 对依赖 inline 小包或较大 SGE 的流量，两者行为可能不同，压测/功能验证时要分别核对。

6. **待确认项（代码未给出结论）**
   - `NativeVerbs::Connect` 中 `kExtendedQpFeatureMask = 1 << 1` 与 `IBV_QP_ATTR_EXTEND_HYROCE_FEATURE` 对应关系一致，但 HIXL 未定义/未使用 `IBV_QP_ATTR_EXTEND_UDP_SRC_PORT`；若 HIXL 需要设置 `udpSport`，需扩展 `HostRoceExtendedQpAttr` 的赋值与 mask；
   - `AicpuTsRoceHostLocChannel` 的 `HrtRaNdaQpCreate` 内部队列/属性细节在 `rs_nda.c`，与标准 verbs QP 不完全等价（NDA 直驱队列缓冲区），如需精确对账需继续展开 `rs_nda.c`；
   - `RsTypicalQpModifyExtend` 内部 `needMoreNego` 的后续处理：hcomm 当前仅作为输出参数传递，未在 `RsTypicalQpModify` 中循环多次协商（与 HIXL 握手最多 4 轮不同），需要结合驱动行为确认是否会影响多轮 feature 协商。

---

## 7. 附录：关键源码索引

### 7.1 hcomm

| 文件 | 关键函数/行号 | 用途 |
|---|---|---|
| `D:\commlib\hcomm\src\base_comm\resources\endpoints\cpu_roce_endpoint.cc` | `Init` 186-241；`GetCapabilities` 243-283 | Endpoint 初始化、`RaRdevGetAttr`/`RaGetLbMax` |
| `D:\commlib\hcomm\src\base_comm\resources\endpoint_pairs\channels\host\host_cpu_roce_channel.cc` | `ParseInputParam` 210-265；`BuildRoceAttrFromDesc` 285-297；`BuildConnection` 299-324；`ConfigureQp` 326-347；`GetStatus` 392-460；`CreateQp` 1061-1075；`ExchangeData` 1078-1104；`ModifyQp` 1106-1128；`SyncAfterModifyQp` 1130-1150；`GetQpInfos` 1308-1315 | Host RoCE 通道状态机、QP 数量和分流属性计算 |
| `D:\commlib\hcomm\src\base_comm\resources\endpoint_pairs\channels\host\host_rdma_connection.cc` | `Init` 29-56；`CreateQp` 74-143；`DestroyQp` 145-173；`GetExchangeDto` 175-198；`ParseRmtExchangeDto` 200-211；`ModifyQp` 213-292 | 单 QP 创建/改配/销毁 |
| `D:\commlib\hcomm\src\base_comm\resources\endpoint_pairs\channels\aicpu\roce_host_loc\aicpu_ts_roce_host_loc_channel.cc` | `BuildConnection` 90-116；`ConfigureQp` 118-141 | AICPU RoCE 通道差异 |
| `D:\commlib\hcomm\src\base_comm\resources\endpoint_pairs\channels\aicpu\roce_host_loc\roce_host_loc_connection.cc` | `CreateQp` 174-261；`ModifyQp` 327-386 | AICPU RoCE QP 创建/改配（NDA） |
| `D:\commlib\hcomm\src\base_comm\config_mgr\roce_port_binding_config.cc` | `CheckRoceBusPorts` 19-37；`Get` 85-104 | `/etc/hcomm.cfg` 端口绑定配置 |
| `D:\commlib\hcomm\src\coll_communicator_mgr\resource_mgr\local\my_rank\roce_channel_desc_configurator.cc` | `ResolveRoceSrcPorts` 71-80；`FillRoceSrcPortList` 82-119 | `srcPortList` 生成与下发 |
| `D:\commlib\hcomm\src\base_comm\resources\hccp\inc\network\hccp.h` | `RaSetQpLbValue` 276；`RaTypicalQpModify` 326；`RaCreateCompChannel` 350；`RaCqCreate` 372；`RaNormalQpCreate` 396；`RaSetQpAttrQos` 969；`RaSetQpAttrTimeout` 980；`RaSetQpAttrRetryCnt` 991；`RaGetQpAttr` 1024 | HCCP RA 对外接口声明 |
| `D:\commlib\hcomm\src\base_comm\resources\hccp\inc\network\hccp_common.h` | `RdevAttr` 322-332；`CqAttr` 521-532；`QpExtAttrs` 612-632；`TypicalQp` 649-666；`QpAttr` 668-677 | HCCP 数据结构与 NDR/NDA 能力位 |
| `D:\commlib\hcomm\src\base_comm\resources\hccp\rdma_agent\client\ra_host.c` | 操作表 137-193；`RaCqCreate` 1923-1945；`RaNormalQpCreate` 1973-2006；`RaSetQpAttr*` 2030-2085；`RaCreateCompChannel` 2087-2110；`RaGetQpAttr` 2175-2202；`RaTypicalQpModify` 2380-2413 | RA 客户端入口 |
| `D:\commlib\hcomm\src\base_comm\resources\hccp\rdma_agent\client\ra_rdma.c` | `RaGetLbMax` 118-132；`RaSetQpLbValue` 150-163；`RaGetQpLbValue` 165-179 | RA LB 接口 |
| `D:\commlib\hcomm\src\base_comm\resources\hccp\rdma_agent\peer\ra_peer.c` | `RaPeerQpCreate` 503-545；`RaPeerTypicalQpModify` 663-677；`RaPeerSetQpLbValue` 679-695；`RaPeerGetLbMax` 1377-1389；`RaPeerCqCreate` 1503-1517；`RaPeerNormalQpCreate` 1535-1571；`RaPeerCreateCompChannel` 1624-1635 | RA Peer 转发 |
| `D:\commlib\hcomm\src\base_comm\resources\hccp\rdma_service\rs_rdma.c` | `RsQpCreate` 1843-1904；`RsTypicalQpStateModifytoRtr` 2341-2392；`RsTypicalQpStateModifytoRts` 2394-2419；`RsTypicalQpModifyUdpSport` 2437-2457；`RsTypicalQpModifyLagPort` 2459-2479；`RsTypicalQpModifyExtend` 2481-2525；`RsTypicalQpModify` 2560-2616；`RsSetQpLbValue` 2685-2694；`RsGetQpLbValue` 2696-2705；`RsGetLbMax` 2842-2851；`RsCqCreate` 2939-2993；`RsNormalQpCreate` 3299-3349；`RsCreateCompChannel` 3375-3400 | RS 服务层实现 |
| `D:\commlib\hcomm\src\base_comm\resources\hccp\rdma_service\rs_drv_rdma.c` | `RsDrvCreateCqWithChannel` 1268-1292；`RsDrvNormalQpCreate` 1336-1372；`RsDrvQpQueryInfo` 790-814；`RsDrvQpInfoRelated` 838-871；`RsDrvQpStateModifytoInit/Rtr/Rts` 429-532 | verbs 封装与 INIT/PSN/GID |
| `D:\commlib\hcomm\src\base_comm\resources\hccp\rdma_service\dl_ibverbs_function.c` | `RsOpenIbverbsSo` 220-246；`RsOpenHrnSo` 504-529；`RsHrnIbvApiInit` 491-502；`RsIbvCreateQp` 970-979；`RsIbvModifyQp` 837-846；`RsRoceSetQpLbValue` 1168-1175；`RsRoceGetQpLbValue` 1177-1186；`RsRoceGetQpNum` 1188-1197 | 动态库与符号封装 |
| `D:\commlib\hcomm\src\legacy\ascend950\unified_platform\external_system\orion_adapter_hccp.cc` | `HrtRaCreateQpWithCq` 2759-2806；`HrtRaCreateCq` 2829-2864；`HrtRaNormalQpCreate` 2887-2926 | ORION 适配 |
| `D:\commlib\hcomm\src\legacy\ascend950\unified_platform\external_system\orion_adapter_hccp.h` | `QpInfoDef` 156-214；`CqInfoDef` 216-255 | QP/CQ 结构 |
| `D:\commlib\hcomm\src\base_comm\resources\hccp\external_depends\ibv_extend\ibv_extend.h` | 351-423 | extend 属性与掩码定义 |

### 7.2 HIXL

| 文件 | 关键函数/行号 | 用途 |
|---|---|---|
| `D:\commlib\hixl\src\hixl\cs\endpoint.cc` | `Endpoint::Create` 60-90 | `roce_config.hixl_backend` 选路 |
| `D:\commlib\hixl\src\hixl\cs\host_roce\host_roce_endpoint.cc` | `EndpointCreate` 134-158；`Register` 198-232；`ResolveDeviceMemory` 169-197 | Endpoint 创建与 MR 注册（D2N 额外 UB segment） |
| `D:\commlib\hixl\src\hixl\cs\host_roce\host_roce_verbs_loader.cc` | `Initialize` 55-75；`LoadHrn` 77-91；`LoadExtend` 93-146；`IsHrnVendor`/`RequiresHrnPlanes` 148-157 | libibverbs/libhrn5/libibv_extend 加载 |
| `D:\commlib\hixl\src\hixl\cs\host_roce\host_roce_verbs.cc` | `FindPortGid` 249-285；`FindGid` 286-303；`LoadPlanes` 343-368；`LoadOptional` 369-379；`CreateDevice` 380-434；`Open` 435-472；`CreateQp` 564-602；`InitializeQp` 603-635；`Negotiate` 636-668；`RefreshGid` 669-686；`ToRtr` 687-717；`ApplyQpFeature` 718-734；`Connect` 735-772；`ConnectFlushPair` 854-878；`StopNativeQp` 188-204 | NativeVerbs 全部 QP 生命周期 |
| `D:\commlib\hixl\src\hixl\cs\host_roce\host_roce_verbs.h` | `HostRocePeer` 37-48；`HostRoceConfig` 49-55；`HostRoceDevice` 69-86；`HostRoceQp` 87-96；`HostRoceVerbs` 113-142 | 数据结构与虚接口 |
| `D:\commlib\hixl\src\hixl\cs\host_roce\host_roce_channel.cc` | `DoConnect` 263-301；`StepClientHandshake` 363-392；`StepServerHandshake` 394-443；`Configure` 445-475；`SetPeer` 566-594；`Negotiate` 596-609；`ConnectPeer` 611-623；`MarkReady` 632-638；`StopQp` 640-683；`PostFlush`/`PollFlush` 899-939 | 通道建链、plane 选择与握手 |
| `D:\commlib\hixl\src\hixl\cs\host_roce\host_roce_handshake.cc` | `EncodeHostRoceHandshake` 103-120；`DecodeHostRoceHandshake` 122-153 | 128 字节握手协议（含 plane 字段） |
| `D:\commlib\hixl\src\hixl\cs\channel.cc` | `Channel::Connect` 34-99 | CS 建链控制流程 |

### 7.3 关键常量/枚举速查

- hcomm `HcommChannelDesc.roceAttr`：`queueNum` [1,32]（文档建议 [1,8]，`0xFFFFFFFF`/0 归一为 1）；`retryCnt` [0,7] 默认 7；`retryInterval` [5,24] 默认 20；`tc` 默认 132；`sl` [0,7] 默认 4；`srcPortList` 长度需等于 `queueNum`，`exchangeAllMems=true` 时无效。
- hcomm `HCCP_EXT_CAP_DEV_NDR/NDA/NDR_INLINE_REDUCE/NDA_INLINE_REDUCE` = bit0~bit3（`hccp_common.h:311-316`）。
- HIXL `HostRoceConfig` 默认：`tc=132`、`sl=4`、`retry_count=7`、`timeout=20`、`queue_depth=1024`（`host_roce_verbs.h:31-35`、`:49-55`）。
- HIXL `HostRocePeer`：`plane_count` 与 `plane` 随握手交换；无 plane 用 `kHostRoceNoPlane = UINT32_MAX`；`kMaxPlaneCount=256`。

## 8. HIXL 原生路径 4 QP 分配示例与 `H2N_UB_LB` 拆分示例

> 本章补充“同一对 IP、同一 `nic:port` 上创建 4 个 QP 时，`lbValue/plane` 与 `lagPort` 如何分配”，以及新增 `ibv_qp_attr_extend_H2N_UB_LB` 属性后，将 H2N ctrl FE（限 400Gbps）与 data FE（800Gbps 全速）拆分的示例。
> 注：`ibv_qp_attr_externd_H2N_UB_LB` 为需求中的属性名，当前两个仓库均无该定义；下文按驱动新增 `ibv_qp_attr_extend` 属性（掩码如 `IBV_QP_ATTR_EXTEND_H2N_UB_LB`）描述，实际字段名/编码以驱动 ABI 为准。

### 8.1 当前（无 `H2N_UB_LB`）4 个 QP 的分配

前提：
- `roce_config.hixl_backend=true`，原生 Host RoCE 路径；
- 同一对 IP、同一个 HRN NIC 的同一个 port；
- `roce_get_qp_num` 返回 `plane_count = 4`；
- 4 个 channel 按顺序创建 QP0、QP1、QP2、QP3（HIXL 每 channel 1 个 QP）；
- 当前没有 ctrl/data 流角色区分，4 个 QP 都按普通流处理。

分配结果：

| QP / Channel | 角色（当前无区分） | `plane_count` | `plane` / `lbValue` | 下发接口 | `lagPort` | 其他 |
|---|---|---|---|---|---|---|
| QP0 | 普通业务流 | 4 | 0 | `roce_set_qp_lb_value(qp0, 0)` | 未配置（驱动默认） | 无 `H2N_UB_LB` |
| QP1 | 普通业务流 | 4 | 1 | `roce_set_qp_lb_value(qp1, 1)` | 未配置 | 无 `H2N_UB_LB` |
| QP2 | 普通业务流 | 4 | 2 | `roce_set_qp_lb_value(qp2, 2)` | 未配置 | 无 `H2N_UB_LB` |
| QP3 | 普通业务流 | 4 | 3 | `roce_set_qp_lb_value(qp3, 3)` | 未配置 | 无 `H2N_UB_LB` |

每个 QP 的创建顺序：

```text
CreateQp(INIT)
  -> 握手交换 qpn/psn/plane_count/plane/...
  -> ToRtr(RTR)
  -> RTS
  -> roce_set_qp_lb_value(qp, plane)
  -> [可选] roce_get_qp_lb_value 回读
```

不同 `plane_count` 下 QP0~QP3 的 `lbValue`：

| `plane_count` | QP0~QP3 的 `lbValue` | 说明 |
|---|---|---|
| 4 | `0, 1, 2, 3` | 4 个 QP 各占一个 plane |
| 8 | `0, 1, 2, 3` | 只用了前 4 个 plane，后续新 channel 才会用到 4~7 |
| 2 | `0, 1, 0, 1` | 模 2 回绕 |
| 0 | 不调用 `roce_set_qp_lb_value`；`plane = kHostRoceNoPlane(UINT32_MAX)` | 无 HRN plane 能力，不做 lbValue 设置 |

说明：
- **HIXL 原生路径不分配 `lagPort`**：`HostRoceConfig` 无 `lagPort/netPorts` 字段，`NativeVerbs` 不调用 `ibv_modify_qp_extend(IBV_QP_ATTR_EXTEND_LAG_PORT)`，所以 4 个 QP 的 `lagPort` 均为未配置/驱动默认值。
- **也不设置 `udpSport`**：不调用 `IBV_QP_ATTR_EXTEND_UDP_SRC_PORT`。
- **server 侧对应 QP** 不使用 server 自己的 `next_plane`，而是采用 client 握手传来的 `plane`，因此两端 QP0~QP3 的 `plane` 一一对应为 `0,1,2,3`。
- `next_plane` 是每 `nic:port` 持久化的原子计数器，被同一 NIC 上所有 channel 共享；因此 4 个 QP 的顺序与 channel 创建顺序/并发时序相关，顺序创建时即 `0,1,2,3`。

### 8.2 加入 `H2N_UB_LB` 后：H2N ctrl FE / data FE 拆分示例

假设驱动新增 `ibv_qp_attr_extend_H2N_UB_LB` 属性，可按 QP 设置 H2N UB 的限速/LB 策略，例如：
- ctrl FE：`h2n_ub_lb = 400`（表示限速 400Gbps，单位/编码以驱动 ABI 为准）
- data FE：`h2n_ub_lb = 800` 或 **不设置新属性**，保持默认全速 800Gbps

按第 2 节方案，每个 channel 通过显式 flow role 分类，不靠 IP、`channel_index` 或内存类型推断。

假设 4 个 channel 分别是：1 个 H2N ctrl FE、2 个 H2N data FE、1 个 D2N 业务流：

| QP / Channel | 角色 / flow role | `plane` / `lbValue` | `lagPort` | 新增 `H2N_UB_LB` 属性 | 最终速率行为 |
|---|---|---|---|---|---|
| QP0 | H2N ctrl FE | 0 | 未配置（驱动默认） | **调用 `ibv_modify_qp_extend(..., mask=H2N_UB_LB)`，值=400** | 限制 400Gbps |
| QP1 | H2N data FE | 1 | 未配置 | 推荐不调用，保持原属性；或按驱动要求显式设 800/FULL | 800Gbps 全速，原策略不变 |
| QP2 | H2N data FE | 2 | 未配置 | 推荐不调用，保持原属性；或按驱动要求显式设 800/FULL | 800Gbps 全速，原策略不变 |
| QP3 | D2N 业务流 | 3 | 未配置 | **不调用** | 原 QP 属性和限速策略不变 |

如果 4 个 QP 全部是 H2N（1 个 ctrl + 3 个 data），则 QP1~QP3 全部按 H2N data FE 处理；plane 仍然是 `0,1,2,3`。

每个 QP 的配置顺序：

```text
// QP0: H2N ctrl FE
CreateQp(INIT)
  -> 握手交换 qpn/psn/plane_count/plane/...
  -> ToRtr(RTR)
  -> RTS
  -> ApplyH2nControlAttr(qp, config)       // 仅 ctrl FE 调用
       ibv_modify_qp_extend(ext, mask=H2N_UB_LB, value=400)
  -> roce_set_qp_lb_value(qp, plane=0)     // 原有 plane 设置不变
  -> [可选] roce_get_qp_lb_value 回读

// QP1/QP2: H2N data FE；QP3: D2N
CreateQp(INIT)
  -> 握手
  -> ToRtr(RTR)
  -> RTS
  -> 不进入 H2N_UB_LB 分支（config.h2n_control_qp=false）
  -> roce_set_qp_lb_value(qp, plane=1/2/3)
  -> [可选] roce_get_qp_lb_value 回读
```

`lbValue` / `lagPort` 是否变化：
- **`lbValue` 分配规则不变**：仍按 `next_plane.fetch_add(1) % plane_count` 分配，`plane_count=4` 时 4 个 QP 仍为 `0,1,2,3`；`H2N_UB_LB` 不改变 `roce_set_qp_lb_value` 取值，也不改变 `next_plane` 计数；
- **`lagPort` 仍不由 HIXL 分配**：HIXL 原生路径没有 `IBV_QP_ATTR_EXTEND_LAG_PORT` 调用；`H2N_UB_LB` 是独立属性，不要和 `lagPort` 混淆；4 个 QP 的 `lagPort` 仍为驱动默认值。

如果还希望 ctrl FE 与 data FE 使用不同 plane：
- 当前 `next_plane` 是全局轮询，不区分 ctrl/data；
- 若要 ctrl FE 固定 plane 0、data FE 使用 plane 1~3，需要额外增加 role-aware 的 plane 分配策略（例如 ctrl FE 使用 `[0]`、data FE 使用 `[1,2,3]` 分别轮询）；
- 这属于额外的 plane 隔离需求，不是 `H2N_UB_LB` 属性本身自动带来的；仅加 `H2N_UB_LB` 时，plane 仍按 `0,1,2,3` 轮询。

### 8.3 本章结论

1. **当前 4 个 QP**：
   - `lbValue/plane` 按 `next_plane % plane_count` 轮询，`plane_count=4` 时就是 `0,1,2,3`；
   - `lagPort` 在 HIXL 原生路径完全不设置；
   - 没有 ctrl/data 区分，所有 QP 使用同一套属性。

2. **加入 `H2N_UB_LB` 后**：
   - 通过 channel 级 flow role 区分 H2N ctrl FE、H2N data FE、D2N；
   - 只有 ctrl FE 的 QP 在 RTS 后调用 `ibv_modify_qp_extend(mask=H2N_UB_LB, value=400)`；
   - H2N data FE 和 D2N QP 不进入该分支，原有 QP 属性和 800Gbps 全速策略不变；
   - `lbValue/plane` 和 `lagPort` 的分配规则保持原样：plane 仍是 `0,1,2,3`，lagPort 仍不配置。

---

## 9. `H2N_UB_LB` 属性修改时机与动态切换方案（含代价）

> 本节补充：`H2N_UB_LB` 加入后应在哪个阶段设置，以及“能否在传输任务中清空 QP 后再修改”的三个可落地建议方案与代价。

### 9.1 结论先行

1. **不建议在 `InitializeQp` 中修改**：默认应在 `NativeVerbs::Connect()` 的 **RTS 之后**调用 `ibv_modify_qp_extend(mask=H2N_UB_LB)`，与现有 `roce_set_qp_lb_value` 的时机一致；除非驱动明确要求并允许在 INIT 阶段设置，才前移到 `InitializeQp` 中 `ibv_modify_qp(INIT)` 之后。
2. **不能在传输任务进行中直接修改同一个 QP 的属性**：`H2N_UB_LB` 是 per-QP 属性，会影响该 QP 上所有后续流量；在途 WR/异步任务存在时修改会导致行为不可控、驱动可能拒绝、两端属性不一致。
3. **HIXL 当前没有“清空 QP 后原地复用”的语义**：`StopQp()` / `StopNativeQp()` 会设置 `IBV_QPS_ERR` 并 `ibv_destroy_qp` / `ibv_destroy_cq`，`DisconnectLocked()` 会清空 outstanding/pending/异步任务并重置 channel 状态；重新建链需要重新 `DoConnect()`，生成新 QPN/PSN 并重新握手。
4. 对于“ctrl FE 400Gbps、data FE 800Gbps”这类并存需求，最稳妥的是**拆成独立 channel/QP，创建时一次性设置属性**，不做运行中动态修改。

### 9.2 方案 A：拆分为独立 QP/channel（推荐）

**思路**：H2N ctrl FE、H2N data FE、D2N 各自使用独立 channel/QP，复用同一对 IP，通过不同 `channel_index` / 连接区分；每个 QP 在创建并进入 RTS 后一次性设置自己的属性。

```text
Channel A (ctrl FE)  -> QP_A -> RTS -> ibv_modify_qp_extend(H2N_UB_LB=400)
Channel B (data FE)  -> QP_B -> RTS -> 不调用（或按驱动设 800/FULL）
Channel C (D2N)      -> QP_C -> RTS -> 不调用
```

**实现要点**：
- 在 `ChannelDesc` 增加 flow role / `h2n_control_qp` / `h2n_ub_lb`；
- client 通过 `GlobalResourceConfig` JSON 或显式接口为管控 client 设置 role/value；
- server 通过版本化 `CreateChannelReq` 获取 role/value，并填入服务端 `ChannelDesc`；
- `HostRoceChannel::Configure()` 透传到 `HostRoceConfig`；
- `NativeVerbs::Connect()` 在 RTS 后仅对 `h2n_control_qp=true` 的 QP 调用 `ibv_modify_qp_extend`；
- `ConnectFlushPair()` 强制清零管控字段，避免内部 flush QP 被限速。

**优点**：
- 管控流与业务流属性完全隔离，互不影响；
- 无运行中修改，无中断，不需要两端动态同步协议；
- 与现有 HIXL 单通道单 QP、握手和 `plane` 轮询机制兼容。

**代价**：
- 多占一个 channel/QP 及其 CQ、MR、握手连接资源；
- 调用方需把管控流与业务流拆成独立 client/channel（同一 engine 实例的全局配置共享时，需独立 client/engine 或扩展按 flow 配置能力）；
- 服务端需支持版本化的 flow role 透传和校验；老版本服务端只能拒绝管控 channel，普通流不受影响；
- 需要额外维护 ctrl/data 两条流的任务路由逻辑。

### 9.3 方案 B：销毁旧 QP 并重新建链

**思路**：需要切换某个 channel 的 `H2N_UB_LB` 时，不在旧 QP 上修改，而是停止该 channel、销毁 QP，再用新配置重新建链。

```text
1. 停止向该 channel 提交新任务（阻止新 SubmitTransfer）
2. 等待 outstanding WR / pending / flag_tasks / async_handles 全部完成或主动 Fail/Cancel
3. Disconnect / StopQp：销毁旧 QP/CQ
4. 用新的 HostRoceConfig（新的 H2N_UB_LB 值）重新 DoConnect
   -> ibv_create_qp -> INIT -> 握手 -> RTR -> RTS -> ApplyH2nControlAttr
```

**优点**：
- 不依赖驱动支持 RTS 动态修改，兼容性最好；
- 新 QP 状态干净，属性一定按新配置生效；
- 与现有 HIXL 生命周期（Disconnect/Connect）一致。

**代价**：
- QPN/PSN 变化，需要重新握手，业务有短时中断；
- 切换期间不能传输，不适合频繁动态切换；
- 需要上层处理重连、失败重试和任务重发；
- 若 `StopQp()` 失败进入 quarantine，旧 QP/PD/MR 会保留到进程退出，资源不能立即回收；
- 同样需要两端配置一致：client 改了值后，server 也必须用新值重新建链，否则两端属性不一致。

### 9.4 方案 C：RTS 空闲态动态修改（需驱动明确支持）

**思路**：如果驱动文档明确允许在 `IBV_QPS_RTS` 且 QP 完全空闲时调用 `ibv_modify_qp_extend(H2N_UB_LB)`，可以在不销毁 QP 的情况下修改属性。

**前提条件**：
1. 驱动支持在 RTS 空闲态调用 `ibv_modify_qp_extend(H2N_UB_LB)`，且不要求 QP 退回 INIT/RTR；
2. 驱动允许只修改该属性且保留 `plane/lb_value/feature/qos` 等其他属性；
3. 两端能同步修改（client/server 都在同一 quiesce 点更新），且更新失败可回滚或销毁重建。

**HIXL 需要新增的 quiesce 流程**：
```text
1. 加 channel 锁，设置 quiescing 标志，拒绝新 SubmitTransfer
2. DrainReady() 清空 outstanding_，确认 pending_ 为空
3. 等待 async_handles_/flag_tasks_ 全部进入终态
4. 确认没有未回收 CQE
5. 调用 ibv_modify_qp_extend(mask=H2N_UB_LB, value=newValue)
6. 通过控制面通知对端同步更新，或两端约定同时切换
7. 解除 quiescing，恢复任务提交
```

**优点**：
- 不销毁 QP，不改变 QPN/PSN，无重新握手；
- 切换延迟相对较小（但仍需等待在途任务清空）。

**代价与风险**：
- 强依赖驱动能力；驱动不支持时无法使用；
- HIXL 当前没有该动态修改 API、没有 quiesce 状态机、没有两端同步协议，需要新增较多代码和状态校验；
- 仍不能做到“同一个 QP 上 ctrl 任务 400Gbps、data 任务 800Gbps 并存”，只能整 QP 切换限速策略；
- 修改失败可能影响 QP 可用性，需要回滚或退化为销毁重建；
- 在途任务清空期间业务会短暂停顿，仍需上层协调；
- 与 `roce_set_qp_lb_value`、feature 等扩展属性的调用顺序需要和驱动确认，避免互相覆盖。

### 9.5 三个方案对比

| 维度 | 方案 A：独立 QP/channel（推荐） | 方案 B：销毁重建 | 方案 C：RTS 空闲态动态改 |
|---|---|---|---|
| 是否支持 ctrl/data 并存不同限速 | **支持** | 支持（需两个 channel/QP） | 不支持（只能整 QP 切换） |
| 运行中是否中断业务 | 无 | 有，需重新握手 | 有短暂 quiesce |
| 是否依赖驱动特殊能力 | 仅依赖 `H2N_UB_LB` 创建时可用 | 仅依赖 `H2N_UB_LB` 创建时可用 | **额外依赖 RTS 空闲态动态修改** |
| HIXL 改造量 | 中（flow role + 协议透传 + Connect 分支） | 低-中（复用现有 Disconnect/Connect） | 高（quiesce + 动态更新 API + 两端同步） |
| 两端一致性 | 创建时各自按 role 配置 | 需两端同时用新配置重建 | 需新增两端同步协议 |
| 资源占用 | 多 QP/CQ/连接 | 同现有 | 同现有 |
| 推荐场景 | ctrl/data 长期并存 | 配置切换不频繁、可接受短暂中断 | 驱动明确支持且必须不换 QPN 的场景 |

### 9.6 推荐落地顺序

1. **优先实施方案 A**：把 H2N ctrl FE 与 data FE 拆成独立 channel/QP，创建时设置 `H2N_UB_LB`，彻底避免运行中修改；
2. 如业务后续提出“同一 channel 动态切换限速”，再评估方案 B（销毁重建）作为通用兜底；
3. 只有驱动明确承诺 RTS 空闲态动态修改能力，且业务对 QPN 不变/低时延切换有强需求时，才实施方案 C，并补齐 quiesce、两端同步和失败回滚。

---

> 文档结束。

