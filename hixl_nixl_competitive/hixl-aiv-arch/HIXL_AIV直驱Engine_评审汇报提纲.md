# HIXL AIV 直驱 Engine 架构设计 —— 评审汇报提纲

> 评审对象：《HIXL_AIV直驱Engine_架构设计文档》v1.1 + 《HIXL_Device_API_设计规范》v1.1 + Device API 三个头文件契约（契约冻结稿）
> 建议时长：60 分钟（汇报 40 分钟 + 讨论 20 分钟）
> 汇报人：＿＿＿＿　评审日期：＿＿＿＿

---

## 0. 开场（2 分钟）

- 一句话定位：**新建第四个 Engine（AivEngine）**，控制面复用 hixl 既有 CS 组件，数据面由 AIV 算子在 kernel 内直驱 WQE，实现通算融合与零 host 介入。
- 本次评审目标：① 确认架构分层与模块划分；② 冻结 Device API 契约（20 接口）；③ 确认里程碑节奏与风险应对；④ 对开放问题形成决议。

## 1. 背景与动机（3 分钟，对应文档 §1）

- hixl 现状三条数据面路径（AICPU 驱动 / host CPU 驱动 / FabricMem）及其在 LLM 训推场景（KV Cache 搬移、PD 分离）下的瓶颈：ACL launch 开销、host 介入、链路长。
- 核心机会：通信嵌入计算算子内联执行，微秒级提交延迟。
- 四大目标（§1.2）：AIV 直驱 URMA 能力、Device API 技术准备、**三协议后端**（URMA scalar/SIMT 双模式 + UBMem 双模式 + RoCE NDA）、符合 hixl engine 规范。
- 明确非目标：不改 hixl.h 17 个 API、不做集合通信、CCU 仅预留。

## 2. 总体架构与设计原则（5 分钟，对应文档 §2）

- 总体架构图（§2.1）：Host 管理面 / hcomm 资源层 / Device 侧 AIV Kernel / NPU 硬件四域。
- **六条设计原则（重点强调前两条新增决策）**：
  1. 管理面在 host，数据面零 host 介入；
  2. 控制面复用，语义不变；
  3. **channel 指针直通，不设独立获取接口**（v1.1 修正）：channel 指针（ChannelEntity 的 HBM device 地址）随算子 scalar 参数下发，机制与 AICPU 数据面完全一致；
  4. 极简单边语义；
  5. 后端可插拔（URMA/UBMem/RoCE NDA/CCU 四并行实现）；
  6. 网络分层：scale-up（URMA/UBMem）与 scale-out（RoCE NDA）路径相互独立。
- Engine 选择：EnableAivDirect 置于判定链第 0 位，与 FabricMem 互斥校验（§2.3）。
- 与既有三引擎的关系对照（§2.4）。

## 3. 核心模块与编译构建（5 分钟，对应文档 §3）

- 模块清单与归属（§3.1/3.2）：AivEngine（14 纯虚接口）、AivChannelManager（含 channel 指针内部导出）、DirectBackend 抽象、primitives/aiv、Device API 双头。
- 能力声明（§3.2.4）：supportsRemote/Local/Notif/getSupportedMems。
- **ccec 混合编译三段式（§3.3）**：新增 `cmake/aiv` 子工程（ASC 语言模块，dav-3510），`aiv_primitives_check` 编译门禁纳入 CI——设备头不在 host 编译链覆盖范围内，必须以 ccec 编译防契约漂移。

## 4. 关键技术路径（8 分钟，对应文档 §4，本次评审重点之一）

| 路径 | 要点 | 状态 |
|---|---|---|
| §4.1 建链路径 | matcher 复用 + COMM_ENGINE_AIV 分支 + channel 指针内部导出 | 本设计主线 |
| §4.2 URMA 直驱 | MR 查表取 token → SQE/SGE 组装 → doorbell；DEFER + Commit 攒批 | P0–P3 实现 |
| §4.3 完成与同步 | Drain 排空 / flag 软同步 / URMA 强序 odr=5 保序；asc-comm 陷阱清单 | 契约已冻结 |
| §4.4 UBMem 直驱 | GetPtr 映射直访：SIMT 直写地址 / MTE DataCopy 双模式，节点内 IPC | 契约冻结，实现后置 |
| §4.5 RoCE NDA | AIV 直驱 RoCE 直访（scale-out），rkey/va 寻址 + SW/HW 双 doorbell，接口集受限 | P0–P3 实现 |
| §4.6 CCU | 仅接口预留 | 后续专项 |

## 5. 接口契约（8 分钟，对应文档 §5 + Device API 设计规范，本次评审重点之二）

- **Host API（§5.1）**：hixl.h 17 个 API 零改动、零新增——channel 指针经算子 scalar 参数下发（AICPU 同款通道），请评审确认此决策。
- **Device API（§5.2，20 接口）**：基础读写 2 + 批量 2 + 稀疏 2 + 提交/排空 2 + 立即数 1 + 信号 2 + 原子 2 + 写归约 1 + 查询 3 + 锁 2 + 远端映射 1；SIMD 20 签名 / SIMT 16 签名（无 Commit/Lock/Unlock/WriteReduce）。
- **协议后端支持矩阵（规范 §3.7）**：三后端 × 接口组支持域，不支持返回 `HIXL_DEV_NOT_SUPPORT`。
- 出入参可行性核查结论（§5.2.1）：全部 20 接口对照 asc-comm 实码核查通过，4 项问题已修复；遗留事项（last-error 存储槽 P1 与 hcomm 对齐）。
- 关键契约：地址自描述（远端 uint64_t / 本端 GM）、len ≤ UINT32_MAX、立即数 ≤ 8B、flags 仅 DEFER。

## 6. 全链路流程（5 分钟，对应文档 §6，本次评审重点之三）

- 6.5 四阶段总览：**① 初始化**（配置解析 + 代际校验）→ **② 建链与上下文管理**（ChannelEntity 实体化于 HBM slab，快照语义）→ **③ 任务下发**（channel 指针随 scalar 参数，AICPU 同机制）→ **④ device 侧执行**（后端差异收敛在 primitives）。
- 后端时序差异：URMA（§6.2）/ UBMem（§6.3）/ RoCE NDA（与 6.2 同构，rkey + 双 doorbell）。
- Fallback 数据面保底（§6.4）。

## 7. 性能目标 / 兼容性 / 安全（4 分钟，对应文档 §7–§10）

- 性能目标（§7）：URMA 提交 ~1–2us、直驱零 host 介入、N 条 WQE 一次 doorbell、通算融合。
- 兼容性（§8）：hixl.h/hixl_cs.h 零变更、四引擎共存、AICPU+AIV 通道并存、降级行为明确。
- 安全（§10）：MemStore 注册鉴权 + token 授权 + 远端地址校验 + 句柄快照失效策略。

## 8. 扩展性与里程碑（4 分钟，对应文档 §9/§11）

- 扩展性（§9）：后端扩展（UbMem/Ccu 不触碰判定/API/控制面）、插件化演进、存储介质扩展预留（**现阶段 device/host mem，fd/obj 接口能力已预留**）、MultiChannelHandle。
- 里程碑（§11）：P0 可行性（PoC + ccec 门禁）→ P1 执行体（API 全集 + primitives）→ P2 联调（端到端 + 错误注入）→ P3 性能与发布（GA）。

## 9. 技术对比与选型理由（4 分钟，对应文档 §13，本次评审重点之四）

| 对比对象 | 结论摘要 |
|---|---|
| asc-comm | 数据面契约与 hcomm **全集对齐**（含原子/写归约），同源原语、性能持平；管理面纳入 hixl（MemStore 鉴权 + EngineFactory + channel 指针下发）为其不具备的增强 |
| shmem（aclshmem） | PGAS 对称堆 + 集合同步超出单边传输定位，不采用其运行时；device 直驱思路相互印证 |
| nixl（UCX backend） | 借鉴能力分组/存储分段/四段式请求模型；不引入 UCX 中介层（原生 URMA/UBMem/RoCE 零中介，device 侧数据面完整度高于 nixl 辅助性 GPU 路径） |

## 10. 风险与开放问题（5 分钟，对应文档 §12，需评审形成决议）

- 七项风险及缓解（ChannelEntity 布局同步、SIMD/SIMT 双模式维护成本、slab 占用、批量越界、双路径完成语义、hcomm 契约稳定性、CCU 就绪）。
- **需评审决议的三个开放问题**：
  1. `EnableAivDirect` 是否需要细化到 per-connection 粒度？
  2. SIMT "一通道一 lane" 约束文档是否 P1 冻结？
  3. UBMem 完成同步是否复用 asc-comm Ain 的 Signal/WaitSignal？

## 11. 评审关注点清单（供评审专家）

| # | 关注点 | 涉及章节 |
|---|---|---|
| 1 | channel 指针随算子 scalar 参数下发（不设独立 Host API）是否成立 | §2.2/§4.1/§5.1 |
| 2 | Device API 20 接口契约冻结范围与三后端支持矩阵 | §5.2、规范 §3.7 |
| 3 | RoCE NDA 接口集裁剪（无 inline/notify/批量）是否可接受 | §4.5 |
| 4 | UBMem/存储介质扩展的预留方式是否满足后续演进 | §4.4/§9.5 |
| 5 | ccec 混合编译子工程与 CI 门禁方案 | §3.3 |
| 6 | P0–P3 里程碑节奏与验收标准 | §11 |

---

## 附：评审材料清单

| 材料 | 路径 |
|---|---|
| 架构设计文档 v1.1 | `hixl-aiv-arch/HIXL_AIV直驱Engine_架构设计文档.md` |
| Device API 设计规范 v1.1 | `hixl-aiv-arch/device_api/HIXL_Device_API_设计规范.md` |
| 头文件契约（冻结稿） | `hixl-aiv-arch/device_api/include/hixl/aiv/`（common / api / simt） |
| 4+1 视图归档（已同步 v1.1 表述） | `hixl-aiv-arch/HIXL_AIV_直驱engine_目标架构图_20260908_*.html/.json` |
| 对比基线仓 | `m:\commlib\asc-comm`、`m:\commlib\shmem`、`m:\commlib\nixl`、`m:\commlib\hixl` |
