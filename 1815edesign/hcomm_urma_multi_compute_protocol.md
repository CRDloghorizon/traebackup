# 从同构共链到插件化互通：hcomm URMA 多算力建链演进

> 对端只需具备 Linux OS、UB 驱动与 liburma（物理链路已通、路由可达），并实现同一份控制协议规范，即可与 hcomm 侧建立 URMA 连接。
> 控制面由"两端同源构建"变为"按协议插拔"；数据面与现有 AIV D2H 通路保持一致。
>
> 配套时序图：[hcomm_aiv_d2h_sequence.html](./hcomm_aiv_d2h_sequence.html)

---

## 1. 背景与范围

### 1.1 拓扑

| 角色 | 节点 | 软件形态 | 职责 |
|---|---|---|---|
| Client（主动端） | A5（CPU + NPU） | 完整 HCOMM | 决策、分配资源索引、发起全部指令 |
| 传输 | — | IPoURMA socket（UB 长连接） | 单控制通道，channelId + seq 复用 |
| Server（响应端） | 1815e / 通算服务器（CPU） | 精简 HCOMM Adaptor | 只按 TLV 建 / 导 / 销资源并回 ctx |

### 1.2 目标

1. 控制帧与交互流程规范化，线格式与状态机同实现解耦；
2. 任何实现同一规范的自研软件都可替代 Adaptor；
3. 对端不参与资源决策，也不感知 hcomm 内部结构。

### 1.3 非目标

- 不改变数据面语义（AIV kernel 仍走 `hixlDevPut / hixlDevGet`）；
- 不定义拓扑发现与路由建立（假设物理已打通）；
- 不定义多通道之上的业务调度（仅提供 channelId 复用能力）。

---

## 2. 现状挑战

### 2.1 耦合与兼容

| # | 挑战 | 说明 |
|---|---|---|
| C1 | CANN host 栈依赖被传递给对端 | 即使对端是无需 NPU 卡的通算服务器，部署 hcomm（含 host-only 插件）仍要求安装 CANN 软件包、链接 `acl_rt / unified_dlog / mmpa / c_sec` 等 host 库并 source 环境；HCOMM 随 CANN 发布，两端跑 hcomm 时事实上要求 CANN/hcomm 版本配套 |
| C2 | 两端对称自建，缺"单方驱动"模型 | 现网两端各自建 jetty/JFC 与 MR 后互发 DTO（`ExchangeUbConnDto` / `ExchangeUbBufferDto`），对端必须理解 hcomm 内部结构，无法做到"同规范实现可替代" |
| C3 | 无版本协商与能力位图 | 新增命令 / 字段无法优雅降级，只能整体不兼容 |

### 2.2 协议与语义

| # | 挑战 | 说明 |
|---|---|---|
| C4 | 缺资源索引与 ctx 不透明约定 | 无 `channelId + idx`，重连 / 重放无法回到同一资源，易泄漏或错配 |
| C5 | 异常语义不完整 | 无统一 errCode / failedSeq，越序、超时、非法参数只能靠日志推断，回收路径不明确 |
| C6 | AcceleratorState 强绑定 | HELLO 要求两端 `AcceleratorState` 相等，非 AIV 对端被结构性排除 |
| C7 | 控制面 / 数据面能力边界未划清 | device 侧 slab（Sq / Cq / Buffer / Notify）导出属于实现细节，哪些进协议未定义 |
| C8 | Host/Peer 路径只有同步 socket | 异步 socket 接口仅实现于 HDC（device 网卡）路径；Host 网卡 / 通算服务器路径的 ops 表只有同步 send/recv，控制面只能是"阻塞收发 + 线程级并发" |

### 2.3 工程与生态

| # | 挑战 | 说明 |
|---|---|---|
| C9 | 异构接入隐性门槛高 | AIV 与 AICPU 通道不可混用、JFC 仅支持 `JFC_MODE_NORMAL`、socket 需同步语义等约束缺少明文 |
| C10 | 可诊断性差 | Connect 失败、状态卡住、退出段错误混在一起，缺阶段埋点（P0–P4）与时延可视 |
| C11 | 无公开规范与一致性测试集 | 第三方无法自证兼容，生态难以复制 |
| C12 | 多租户 / 安全空白 | 单 socket 复用多 channel，缺隔离与鉴权，`TLV_QOS` 仍为 `0xFFFFFFFF` 未配置 |

---

## 3. 竞争力目标（候选，可按优先级裁剪）

### 3.1 技术竞争力

| # | 目标 | 量化口径 |
|---|---|---|
| T1 | 互通门槛 | 对端 = liburma + 协议实现，**不要求安装 CANN 运行包**；提供 SDK 后接入代码量 ≤ 百行 |
| T2 | 版本解耦 | 协议版本与 CANN 版本脱钩，支持 N-1 / N+1 双向互操作；不支持能力必须显式 NACK |
| T3 | 数据面无损 | 插件化建链后 D2H / D2D 带宽、时延相对原生同构建链劣化 ≤ 3% |
| T4 | 建链效率 | 握手 + 资源编排端到端 ≤ 50 ms（按实测校准）；单帧处理 ≤ 100 µs |
| T5 | 幂等与自愈 | 任意指令重放 100% 返回同一 ctx；socket 重连后一次重放恢复 READY；jetty / MR 计数严格守恒 |

### 3.2 生态竞争力

| # | 目标 | 量化口径 |
|---|---|---|
| E1 | 可替代性可证明 | ≥ 2 个独立实现通过同一 conformance suite |
| E2 | 对端多样性 | 一个版本内验证 ≥ 3 类对端（1815e Adaptor、通用 x86/ARM 服务器、第三方加速器） |
| E3 | 事实标准 | 线格式 + TLV 注册表对外发布（规范 + 参考实现 + 测试集） |

### 3.3 工程竞争力

| # | 目标 | 量化口径 |
|---|---|---|
| G1 | 可诊断 | 失败可定位到"阶段 + errCode + failedSeq"，P0–P4 时延可观测 |
| G2 | 可演进 | 新增 cmd / TLV 只追加编号，能力位图声明支持集，兼容用例 ≥ 30 条 |
| G3 | 安全与多租户 | channelId 级隔离 + EID 鉴权 + QoS 0–7 实际生效 |

---

## 4. 控制协议规范

### 4.1 设计原则

| # | 原则 | 说明 |
|---|---|---|
| P1 | 单一控制通道 | 所有指令走同一条 IPoURMA socket，靠 `channelId + seq` 复用 |
| P2 | 单方驱动 | 只有 Client 发请求；Server 只回 ACK / NACK，不主动发起指令 |
| P3 | 严格顺序 | `CREATE → REGISTER → IMPORT → FINISH`；越序回 `NACK(ERR_BAD_STATE)` |
| P4 | 资源索引化 | `jettyIdx / memIdx` 由 Client 分配，Server 只记录映射，保证幂等 |
| P5 | ctx 不透明 | ctx 结构对 Client 不透明，随 HELLO 版本演进，Server 内部自解释 |
| P6 | 幂等 | 同一 `(channelId, idx)` 重放返回同一 ctx，不重复建资源 |
| P7 | 前向兼容 | 未知 cmd 回 `NACK(ERR_UNSUPPORTED)`；未知 TLV type 跳过 |
| P8 | 版本只追加 | 新增 cmd / TLV 只追加编号，禁止复用已发布编号 |
| P9 | 状态只前进 | 状态机不回退；恢复通过重连 + 重放实现 |

### 4.2 状态机

```text
CONNECTED → HELLO_DONE → JETTY_READY → MEM_READY → IMPORTS_DONE → READY → CLOSED
```

| 迁移 | 触发 | 前置条件 |
|---|---|---|
| `CONNECTED → HELLO_DONE` | `HELLO / HELLO_ACK` 成功 | 协议版本协商通过 |
| `HELLO_DONE → JETTY_READY` | `CREATE_JETTY / ACK` | 索引未占用 |
| `JETTY_READY → MEM_READY` | `REGISTER_MEM / ACK` | MR 注册成功 |
| `MEM_READY → IMPORTS_DONE` | `IMPORT_JETTY / ACK` + `IMPORT_MEM / ACK` | 对端 ctx 合法 |
| `IMPORTS_DONE → READY` | `FINISH / ACK` | 作为 READY 屏障 |
| `READY → CLOSED` | `DESTROY_JETTY` → `UNREGISTER_MEM` | 逆序回收完成 |
| 任意 → `FAILED` | NACK / 超时 | 资源按逆序回滚 |

### 4.3 交互流程

| 阶段 | 方向 | 报文 | 说明 |
|---|---|---|---|
| P0 初始化 | C→S | `StartListen(EID)` / `Connect(EID, channelTag)` / `ACCEPT` | IPoURMA 建连，socket 常驻复用 |
| P1 能力协商 | C↔S | `HELLO_REQ` / `HELLO_ACK` | 协商 `protoVer` 与 feature 位图 |
| P2 TLV 编排 | C→S | `CREATE_JETTY` / `REGISTER_MEM` | Client 单方驱动，Server 建资源并回 ctx |
| P3 实体下发 | C→S | `IMPORT_JETTY` / `IMPORT_MEM` / `FINISH` | 导入对端 ctx，FINISH 作为 READY 屏障 |
| P4 拆除 | C→S | `DESTROY_JETTY` / `UNREGISTER_MEM` | 逆序回收 |

### 4.4 异常、幂等与断链恢复

1. 非法状态 / 参数 / 超时：Adaptor 回 `NACK {errCode, failedSeq}` 且**不改动已有资源**；Client 逆序下发 `DESTROY_JETTY / UNREGISTER_MEM` 回收。
2. 所有指令带 `channelId + 资源索引` 且幂等：重放同一指令返回同一 ctx。
3. socket 重连后按 `channelId` 从 ctx 表恢复；Server 侧 ctx 表在 CLOSED 前不释放，必要时重放 `IMPORT`。
4. 未知 TLV type 跳过并继续解析；未知 cmd 回 `ERR_UNSUPPORTED`，不中断连接。

---

## 5. Socket 交互帧格式

### 5.1 连接建立（IPoURMA socket）

```text
Client                                   Server
  | StartListen(EID)                        |
  |----------------- Connect(EID, tag) ---->|
  |<---------------------- ACCEPT ----------|
  |<---------------- CONN_OK（常驻复用） ---|
  |========== 后续全部控制帧走此 socket ====|
```

- 连接由 Client 主动发起，Server 只监听与接受；
- 一条 socket 承载多个 channel，靠 `TLV_CHANNEL_ID` 区分；
- 连接断开不销毁资源；重连后按 channelId 续期。

#### 5.1.1 断链与会话续期

**原则：socket 生命周期与 URMA 资源生命周期解耦。**

| 对象 | 存在位置 | 生命周期由谁决定 |
|---|---|---|
| socket（IPoURMA 长连接） | 网络传输层 | 网络状态、进程存活、保活超时 |
| jetty / JFC / MR | Server 侧 URMA 驱动 | `CREATE / REGISTER` 建，`DESTROY / UNREGISTER` 销 |

若按"socket 一断即销毁资源"处理，一次网络抖动会把链路故障放大为数据面资源全部失效，重连后必须全量重建，且断链瞬间两端资源状态可能不一致。

**channelId 是资源组的稳定身份，不是连接的身份。** Server 侧维护：

```text
channelId → { state, jettyCtx[], memCtx[], lastActiveTime }
```

重连流程：

1. Client 在新 socket 上重发 `HELLO`（`seq` 从新连接重新计数，`channelId` 不变）；
2. Server 以 `channelId` 查 ctx 表：
   - 命中 → 恢复到表中记录的状态（可能已为 `READY`），重复的 `CREATE / REGISTER` 按幂等规则返回既有 ctx，不重复建资源；
   - 未命中 → 视为新 channel，从 `CONNECTED` 重新走状态机；
3. "续期"即用稳定 channelId 把新控制面重新挂回原有资源，而非重建资源。

不同断链时机的续期动作：

| 断链时机 | Server 状态 | 重连后 Client 动作 |
|---|---|---|
| HELLO 之后、CREATE 之前 | `HELLO_DONE` | 继续发 `CREATE_JETTY` |
| IMPORT 批量中途 | `MEM_READY` / `IMPORTS_DONE` | 重放未确认的 `IMPORT`，已完成项返回同一 ctx |
| 已 READY（数据面运行中） | `READY` | 重发 `HELLO` + 探测即可，无需重建 |
| Client 进程重启、本地句柄丢失 | 仍为 `READY` | **不可续期**，须先 `DESTROY / UNREGISTER` 旧 channel 再重建 |

> 边界：续期前提是 Client 仍持有本地 ctx；本地句柄丢失即视为重建，而非续期。

**配套机制（缺一不可）：**

1. **租约 / 超时回收**：Server 为每个 channel 维护 lease（如 N 秒内无任何帧则回收），否则"断链不销毁"会退化为"断链必泄漏"；
2. **CLOSED 只由指令或超时触发**：socket close 事件不得直接触发 `DESTROY`，只能将 channel 标记为"控制面暂不可达"；
3. **重连窗口内暂停数据面**：续期完成前 Client 不得继续下发 D2H 任务，避免状态机未对齐时提交 WR；
4. **会话鉴权**：channelId 可预测存在冒充风险，HELLO 应携带 session token（或校验 EID 绑定），防止第三方"续期"他人 channel。

### 5.2 帧结构

```text
+----------------+-------------------------------+
| 32B 帧头       | payload（TLV 列表，4B 对齐）   |
+----------------+-------------------------------+
```

### 5.3 帧头布局（32B，大端）

| 偏移 | 字段 | 类型 | 说明 |
|---|---|---|---|
| 0 | `magic` | u32 | 固定 `0x48434D31`（"HCM1"） |
| 4 | `ver` | u16 | 协议版本，当前 `1` |
| 6 | `cmd` | u16 | 指令编号，见 §6.1 |
| 8 | `flags` | u16 | bit0=ACK，bit1=MORE，其余保留置 0 |
| 10 | `pad0` | u16 | 对齐填充，置 0，接收侧忽略 |
| 12 | `seq` | u32 | 请求序号，单通道内单调递增 |
| 16 | `status` | u16 | 应答状态，`0` 表示 OK |
| 18 | `pad1` | u16 | 对齐填充，置 0 |
| 20 | `payloadLen` | u32 | payload 字节数，不含 padding |
| 24 | `reserved` | u16 | 保留，置 0 |
| 26 | `pad2` | [6]u8 | 对齐填充，置 0 |

> 说明：原有时序图仅标注了各字段宽度（合计 22B）与"帧头 32B"，本规范按 4B 对齐补齐 padding，接收侧必须忽略 padding 内容。

### 5.4 TLV 编码

```text
+--------+--------+--------------------------+
| type   | length | value + padding（4B 对齐）|
| u16    | u16    | length 字节 + 0~3 字节    |
+--------+--------+--------------------------+
```

- `type`：见 §6.2 注册表；未知 type 整段跳过；
- `length`：value 实际长度，不含 padding；
- 同一帧内 TLV 顺序不做语义约束，重复 type 取首个；
- 帧内所有整数均大端。

### 5.5 编码示例（HELLO_REQ）

帧头（32B）：

```text
48 43 4D 31  00 01  00 01  00 00  00 00
00 00 00 01  00 00  00 00  00 00 00 20
00 00  00 00 00 00 00 00
```

- `magic=HCM1`，`ver=1`，`cmd=HELLO(0x0001)`，`flags=0`，`seq=1`，`status=0`，`payloadLen=32`

payload（32B，4 个 TLV）：

```text
00 01  00 02  00 01  00 00          # PROTO_VER = 1
00 03  00 04  00 00 00 0F          # FEATURE   = 0x0000000F
00 04  00 04  00 00 00 01          # CHANNEL_ID= 1
00 05  00 04  00 00 00 01          # ACCEL     = 1 (AIV)
```

应答帧使用同一 `cmd`，置 `flags.ACK=1` 并携带相同 `seq`。

---

## 6. 指令表

### 6.1 命令集

> 编号为建议值，冻结前可调整；`0x00xx` 段留给通用帧控制。

| cmd | 名称 | 方向 | 请求字段（TLV） | 应答 | 语义 |
|---|---|---|---|---|---|
| `0x0001` | `HELLO` | C→S | `PROTO_VER, IMPL_ID, FEATURE, ACCEL, PROTO` | `HELLO_ACK`（同构字段 + `STATUS`） | 版本与能力协商 |
| `0x0010` | `CREATE_JETTY` | C→S | `CHANNEL_ID, SQ_DEPTH, SCQ_DEPTH, QOS, EID` | `ACK + JETTY_CTX` | 远端建 jetty / JFC |
| `0x0011` | `REGISTER_MEM` | C→S | `CHANNEL_ID, MEM_CTX(idx/va/size/memType)` | `ACK + MEM_CTX(token)` | 远端注册 MR，回 token |
| `0x0012` | `IMPORT_JETTY` | C→S | `CHANNEL_ID, JETTY_CTX(client)` | `ACK + STATUS` | 导入 Client jetty ctx |
| `0x0013` | `IMPORT_MEM` | C→S | `CHANNEL_ID, MEM_CTX(client)` | `ACK + STATUS` | 导入 Client MR ctx |
| `0x0014` | `FINISH` | C→S | `CHANNEL_ID` | `ACK` | READY 屏障，两端置 READY |
| `0x0015` | `DESTROY_JETTY` | C→S | `CHANNEL_ID, JETTY_CTX(jfsId)` | `ACK` | 销毁远端 jetty 及其 JFC |
| `0x0016` | `UNREGISTER_MEM` | C→S | `CHANNEL_ID, MEM_CTX(idx)` | `ACK` | 注销远端 MR / token |
| `0x00FF` | `NACK` | S→C | `ERR(errCode, failedSeq, msg)` | — | 错误应答，资源不变更 |

字段细则：

| 指令 | 约束 |
|---|---|
| `HELLO` | `PROTO_VER` 不匹配回 `ERR_UNSUPPORTED`；`ACCEL` 不等不作为失败条件，仅记录能力差异 |
| `CREATE_JETTY` | `SQ_DEPTH / SCQ_DEPTH` 必须 2^n，范围 64–32K；`QOS=0xFFFFFFFF` 表示未配置 |
| `REGISTER_MEM` | `memIdx` 由 Client 分配且在该 channel 内唯一 |
| `IMPORT_*` | 必须先完成对应 `CREATE/REGISTER`，否则 `ERR_BAD_STATE` |
| `FINISH` | 必须在所有 IMPORT 成功后下发；重复下发幂等 |
| `DESTROY / UNREGISTER` | 逆序回收；对不存在资源返回成功（幂等） |

### 6.2 TLV 注册表

| type | 名称 | 编码 | 说明 |
|---|---|---|---|
| `0x0001` | `TLV_PROTO_VER` | u16 | 协议版本（当前 1） |
| `0x0002` | `TLV_IMPL_ID` | str | 实现标识（如 `hcomm-adaptor/1.0`） |
| `0x0003` | `TLV_FEATURE` | u32 | 能力位图（命令 / 特性） |
| `0x0004` | `TLV_CHANNEL_ID` | u32 | 会话 ID（多通道复用 socket） |
| `0x0005` | `TLV_ACCEL` | u32 | AcceleratorState（0=CPU，1=AIV，2=AICPU） |
| `0x0006` | `TLV_PROTO` | u32 | 传输协议（0=UB_CTP，1=UB_TP，2=UB_RTP） |
| `0x0007` | `TLV_SQ_DEPTH` | u32 | SQ 深度（2^n，64–32K） |
| `0x0008` | `TLV_SCQ_DEPTH` | u32 | CQ 深度 |
| `0x0009` | `TLV_QOS` | u32 | 0–7；`0xFFFFFFFF` 未配置 |
| `0x000A` | `TLV_EID` | bytes16 | 本端 EID |
| `0x000B` | `TLV_JETTY_CTX` | struct | 见下表 |
| `0x000C` | `TLV_MEM_CTX` | struct | 见下表 |
| `0x000D` | `TLV_RMT_CTX` | struct | 见下表 |
| `0x000E` | `TLV_STATUS` | u32 | 0 = OK |
| `0x000F` | `TLV_ERR` | struct | errCode + 可读串 + failedSeq |

结构体按字段顺序逐字段大端序列化（等价 packed，无隐式 padding），长度固定，便于跨语言实现：

```c
struct JettyCtx {   // 32B
    u32 jfsId;
    u64 sqVa;
    u64 cqVa;
    u64 dbVa;
    u32 depth;
};

struct MemCtx {     // 40B
    u32 idx;
    u32 memType;
    u64 va;
    u64 size;
    u32 tokenId;
    u32 key;
    u64 tokenValue;
};

struct RmtCtx {     // 40B
    u32 tpHandle;
    u32 psn;
    u64 qpKey;
    u8  eid[16];
    u64 addr;
};

struct ErrTlv {     // 8B + msgLen
    u16 errCode;
    u16 flags;
    u32 failedSeq;
    u8  msg[];      // 可读串，不保证以 0 结尾
};
```

### 6.3 错误码

| errCode | 名称 | 触发场景 |
|---|---|---|
| `0x0000` | `OK` | 成功 |
| `0x0001` | `ERR_UNSUPPORTED` | 未知 cmd / 版本或能力不支持 |
| `0x0002` | `ERR_BAD_STATE` | 越序、状态不允许 |
| `0x0003` | `ERR_INVALID_PARAM` | 参数越界（depth 非 2^n、length 越界等） |
| `0x0004` | `ERR_NO_RESOURCE` | 索引冲突、资源耗尽 |
| `0x0005` | `ERR_TIMEOUT` | 内部操作超时 |
| `0x0006` | `ERR_INTERNAL` | 驱动 / 系统调用失败 |

### 6.4 与现有 hcomm 实现的映射

| 新协议 | 现有实现 |
|---|---|
| `HELLO ↔ HELLO_ACK` | `HandshakeMsgPack`：`opAcceState + handshakeMsg`，`AcceleratorState` 必须相等 |
| `JETTY_CTX` | `ExchangeUbConnDto`：`tokenValue / qpKey / eid / tpHandle / psn` |
| `MEM_CTX` | `ExchangeUbBufferDto`：`addr / size / memType / tokenId / tokenValue / segVa` |
| `ACK FINISH` | 现有 128B `"Ub Comm Pipe ready!"`，改为显式 `CMD_FINISH / ACK` |
| 关键差异 | 现网两端各自建 jetty 后互发 DTO；新流程 Server 不自建，由 Client TLV 指挥 |

---

## 7. 异构对端接入要求

对端只依赖线格式与状态机，可以是 1815e Adaptor，也可以是自研软件。

**必须实现：**

1. TLV 编解码 + 32B 帧头解析；
2. `HELLO` 与版本 / 能力位图处理；
3. `CREATE / REGISTER / IMPORT / DESTROY / UNREGISTER / FINISH` 全套指令；
4. `channelId → ctx` 表与幂等语义；
5. 未知 cmd 回 `ERR_UNSUPPORTED`，未知 TLV type 跳过。

**明确不要求：**

- 不要求与 hcomm 同一份代码或同一 CANN 版本；
- 不要求安装 CANN 运行包（仅 liburma + 协议实现时除外，见 §8）；
- 不要求使用异步 socket；同步阻塞收发即可满足协议。

---

## 8. 部署与依赖说明

| 部署形态 | NPU 卡 / 固件 | CANN host 软件栈 | 说明 |
|---|---|---|---|
| A5 Client（NPU） | 需要 | 需要（完整 CANN） | 驱动 + 固件 + Toolkit |
| 通算服务器跑完整 hcomm（host 网卡） | 不需要 | **需要** | 仍需 `acl_rt / unified_dlog / mmpa` 等库并 source 环境，不走 device 包 |
| 通算服务器跑 hcomm nic_plugin | 不需要 | **需要** | 插件仍是 hcomm 进程内 `.so`，随 hcomm / CANN 包构建 |
| 自研精简 Adaptor（本规范） | 不需要 | **可以不需要** | 只需 Linux + UB 驱动 + liburma，实现 §4–§6 |

补充约束：

1. Host / Peer 路径的 HCCP socket 只有同步 send/recv，异步接口仅存在于 HDC（device 网卡）路径；因此 hcomm 侧控制面是"阻塞收发 + 线程级并发"。
2. 一条 socket 承载多 channel 时，hcomm 侧需要按 channel 绑定线程或使用短超时轮询，避免单 channel 阻塞影响其他 channel。
3. Server 只做资源执行，不做资源决策；索引与生命周期由 Client 负责。

---

## 9. 验证与验收

| # | 用例 | 期望 |
|---|---|---|
| V1 | HELLO 版本不匹配 | `NACK(ERR_UNSUPPORTED)`，连接保持 |
| V2 | 未知 TLV type | 跳过并继续解析，后续 TLV 正常生效 |
| V3 | 未知 cmd | `NACK(ERR_UNSUPPORTED)`，不中断连接 |
| V4 | 同一 `(channelId, idx)` 重放 | 返回同一 ctx，资源计数不变 |
| V5 | 越序（先 IMPORT 后 CREATE） | `NACK(ERR_BAD_STATE)`，无资源残留 |
| V6 | socket 断链重连 | 一次重放恢复 READY |
| V7 | 全流程建链后拆除 | jetty / MR 计数守恒，无泄漏 |
| V8 | 双实现互通 | hcomm-adaptor 与参考实现通过同一 suite |
| V9 | 建链时延 | P0–P4 各阶段时延可采集，总时长达标 |
| V10 | 数据面回归 | 插件化建链后 D2H 带宽 / 时延劣化 ≤ 3% |

---

## 10. 待定项

1. `magic` 取值与 `IMPL_ID` 命名规范是否对外冻结；
2. `FEATURE` 位图的首批定义（是否按 cmd 一位）；
3. 是否允许 `channelId` 跨 socket 迁移（当前约定：重连续期，不迁移）；
4. 是否需要 `KEEPALIVE` / 心跳指令（当前依赖 IPoURMA 连接保活）；
5. 多 outstanding 请求是否纳入 v1（当前默认单通道串行请求-应答）。

---

## 附录 A：标题候选

1. **从同构共链到插件化互通：hcomm URMA 多算力建链演进**（推荐）
2. 一套 TLV 线格式，接入任意 UB 对端：hcomm URMA 建链的插件化实践
3. 解耦 CANN：多算力 URMA 建链，从"两端同源构建"到"按协议插拔"
4. 插件化 URMA 建链：hcomm 与异构算力的控制面标准化
5. 对端只需 liburma：hcomm URMA 建链的异构互通设计
