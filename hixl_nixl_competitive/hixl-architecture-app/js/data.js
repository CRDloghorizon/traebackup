/**
 * ============================================================================
 * HIXL 软件架构图 —— 数据源文件
 * ============================================================================
 * 本文件是架构图唯一的“数据真相源”。所有节点、层级、连线、技术栈与说明
 * 均在此声明。app.js 只负责读取本数据并做渲染与交互，二者解耦，便于维护
 * 与扩展。
 *
 * 数据结构说明：
 *   LAYERS：以“自顶向下”顺序描述系统的逻辑分层（列），每个层级一条记录。
 *   NODES ：所有架构节点。
 *              top-level 节点：无 `parent` 字段（作为所在层的“组”）。
 *              子节点        ：带 `parent` 字段（挂在父组名下，可展开/折叠）。
 *              `expandable` 标记该节点是否有可展开的子节点。
 *   LINKS ：节点之间的连线，表示调用 / 数据流 / 控制关系。
 *              `direction`：'down'（自上而下）/ 'up'（自下而上）/ 'both'。
 *              `kind`     ：'data'（数据面）/ 'control'（控制面）/ 'type'（类型关系）。
 *
 * 注意：所有 `id` 必须全局唯一；LINKS 中 source/target 引用 NODES 的 id。
 * ============================================================================
 */

/** 系统逻辑分层（自顶向下），顺序决定图中列布局顺序 */
const LAYERS = [
  {
    id: "app",
    name: "应用层",
    short: "APP",
    desc: "LLM-DataDist 上层 KV-Cache 传输语义，非 hixl 核心必需，属可选上层。",
    color: "#7c6cf0"
  },
  {
    id: "api",
    name: "对外接口层",
    short: "API",
    desc: "面向用户的对外 API：C++ 单边接口、CS(C/S) C 接口与 Python 绑定。",
    color: "#3aa1ff"
  },
  {
    id: "engine",
    name: "引擎编排层",
    short: "ENG",
    desc: "数据面引擎与客户端管理器，负责建链、协议选择与后端分发。",
    color: "#22c5b9"
  },
  {
    id: "ctrl",
    name: "控制面层",
    short: "CTRL",
    desc: "控制面：初始化/全局配置、内存管理（注册/交换）、建链与 CS Server/Client 消息分发。",
    color: "#2fbf71"
  },
  {
    id: "data",
    name: "数据面层",
    short: "DATA",
    desc: "数据面：专注于传输 — 传输池（流/线程/notify 槽位）、设备批量传输内核加载与完成通知。",
    color: "#12b76a"
  },
  {
    id: "proxy",
    name: "驱动 / 资源代理层",
    short: "PROXY",
    desc: "封装底层驱动仓（libdcmi/libdrvdsmi_host/libra/HCOMM），完成设备发现、地址解析与批搬移。",
    color: "#f0a13c"
  },
  {
    id: "kernel",
    name: "设备算子层",
    short: "KERNEL",
    desc: "aicpu 设备算子，以 json 描述加载（load_kernel），主机/设备侧可分开发布。",
    color: "#ef5b8b"
  },
  {
    id: "hw",
    name: "底层仓 / 硬件",
    short: "HW",
    desc: "传输与互联底层：HCCL/RTS、DCMI/HCOMM，以及 NPU(RoCE/UB/HCCS/URMA) 硬件通道。",
    color: "#8b93a6"
  }
];

/**
 * 架构节点表。
 * top-level 节点（无 parent）作为所在层“组”；带 parent 的为组内子模块。
 * expandable=true 表示有可展开/折叠的子节点。
 */
const NODES = [
  /* ===================== 应用层 ===================== */
  {
    id: "ldd",
    layer: "app",
    name: "LLM-DataDist API",
    expandable: true,
    desc: "上层 KV 传输语义：Push/Pull、BuildCache/UpdateCache/GetKvCache、SwitchRole（PD 分离角色互换）等。",
    tech: ["llm_datadist.h", "SwitchRole", "Push/Pull"]
  },
  { id: "cachemgr", parent: "ldd", layer: "app", name: "cache_manager", desc: "KV 缓存管理与 comm_mem_manager、data_cache_engine、swap_impl。", tech: ["cache_mgr/"] },
  { id: "datatrans_impl", parent: "ldd", layer: "app", name: "data_transfer", desc: "d2d / d2h / h2d / layer_wise 传输 Job（D2D 走 Overlap 引擎）。", tech: ["data_transfer/", "Overlap"] },
  { id: "transfereng", parent: "ldd", layer: "app", name: "transfer_engine", desc: "后端选择：HcclTransferEngine / HixlTransferEngine。", tech: ["transfer_engine/"] },
  { id: "linkmgr", parent: "ldd", layer: "app", name: "link_mgr / FSM", desc: "comm_link_manager、hixl_entity、llm_link_manager 与收发状态机 fsm/。", tech: ["link_mgr/", "fsm/"] },

  /* ===================== 接口层 ===================== */
  {
    id: "hixlapi",
    layer: "api",
    name: "Hixl（C++ API）",
    expandable: true,
    desc: "单边通信核心 C++ 接口（class hixl::Hixl，源：hixl.h），按功能分类全量收录。",
    tech: ["hixl.h", "hixl_types.h", "C++11"]
  },
  /* ---- Hixl C++ API 分类 ---- */
  { id: "grp_hx_life", parent: "hixlapi", layer: "api", name: "生命周期", expandable: true, desc: "初始化/清理。", tech: ["hixl.h"] },
  { id: "fx_init", parent: "grp_hx_life", layer: "api", name: "Initialize", desc: "初始化 Hixl，调用其他接口前必须先调用。", tech: ["hixl.h"] },
  { id: "fx_final", parent: "grp_hx_life", layer: "api", name: "Finalize", desc: "资源清理释放。", tech: ["hixl.h"] },

  { id: "grp_hx_mem", parent: "hixlapi", layer: "api", name: "内存管理", expandable: true, desc: "单边内存注册/解注册。", tech: ["hixl.h"] },
  { id: "fx_reg", parent: "grp_hx_mem", layer: "api", name: "RegisterMem", desc: "注册内存，返回 mem_handle 供解注册/传输使用。", tech: ["MemDesc", "MemType", "MemHandle"] },
  { id: "fx_dereg", parent: "grp_hx_mem", layer: "api", name: "DeregisterMem", desc: "按 mem_handle 解注册内存。", tech: ["MemHandle"] },

  { id: "grp_hx_conn", parent: "hixlapi", layer: "api", name: "连接管理", expandable: true, desc: "同步/异步建链断链。", tech: ["hixl.h"] },
  { id: "fx_conn", parent: "grp_hx_conn", layer: "api", name: "Connect", desc: "与远端 Hixl 同步建链。", tech: ["hixl.h"] },
  { id: "fx_disconn", parent: "grp_hx_conn", layer: "api", name: "Disconnect", desc: "与远端 Hixl 断链。", tech: ["hixl.h"] },
  { id: "fx_connas", parent: "grp_hx_conn", layer: "api", name: "ConnectAsync", desc: "异步建链，不阻塞。", tech: ["hixl.h"] },
  { id: "fx_disconnas", parent: "grp_hx_conn", layer: "api", name: "DisconnectAsync", desc: "异步断链。", tech: ["hixl.h"] },
  { id: "fx_getconn", parent: "grp_hx_conn", layer: "api", name: "GetAsyncConnectStatus(单)", desc: "查询单个远端异步建/断链状态。", tech: ["AsyncConnectStatus"] },
  { id: "fx_getconns", parent: "grp_hx_conn", layer: "api", name: "GetAsyncConnectStatus(多)", desc: "批量查询全部远端建/断链状态表。", tech: ["AsyncConnectStatus"] },

  { id: "grp_hx_trans", parent: "hixlapi", layer: "api", name: "数据传输", expandable: true, desc: "单边读写、同步/异步传输。", tech: ["hixl.h"] },
  { id: "fx_tsync", parent: "grp_hx_trans", layer: "api", name: "TransferSync", desc: "同步批量传输（读远/写远）。", tech: ["TransferOp", "TransferOpDesc"] },
  { id: "fx_tasyn", parent: "grp_hx_trans", layer: "api", name: "TransferAsync", desc: "异步批量传输返回 req 句柄。", tech: ["TransferArgs", "TransferReq"] },
  { id: "fx_gtstat", parent: "grp_hx_trans", layer: "api", name: "GetTransferStatus(单)", desc: "查询单个请求传输状态。", tech: ["TransferStatus"] },
  { id: "fx_gtstats", parent: "grp_hx_trans", layer: "api", name: "GetTransferStatus(多)", desc: "批量查询请求状态。", tech: ["GetTransferStatusArgs"] },

  { id: "grp_hx_notify", parent: "hixlapi", layer: "api", name: "通知与能力", expandable: true, desc: "notify 与能力探测。", tech: ["hixl.h"] },
  { id: "fx_sendn", parent: "grp_hx_notify", layer: "api", name: "SendNotify", desc: "Client 向 Server 发送 notify 信息。", tech: ["NotifyDesc"] },
  { id: "fx_getn", parent: "grp_hx_notify", layer: "api", name: "GetNotifies", desc: "获取并清空本端收到的全部 notify。", tech: ["NotifyDesc"] },
  { id: "fx_cap", parent: "grp_hx_notify", layer: "api", name: "GetCapability", desc: "静态查询库能力特性（1 支持 / 0 不支持）。", tech: ["FeatureType"] },

  { id: "grp_hx_types", parent: "hixlapi", layer: "api", name: "核心类型", expandable: true, desc: "hixl_types.h 数据类型。", tech: ["hixl_types.h"] },
  { id: "fx_memdesc", parent: "grp_hx_types", layer: "api", name: "MemDesc / MemType", desc: "内存描述与内存类型（HBM/DDR 等）。", tech: ["hixl_types.h"] },
  { id: "fx_opdesc", parent: "grp_hx_types", layer: "api", name: "TransferOpDesc / Req", desc: "传输操作描述与异步请求句柄。", tech: ["hixl_types.h"] },
  { id: "fx_notifydesc", parent: "grp_hx_types", layer: "api", name: "NotifyDesc / FeatureType", desc: "notify 描述与能力枚举。", tech: ["hixl_types.h"] },

  {
    id: "cscapi",
    layer: "api",
    name: "HixlCS（C 接口）",
    expandable: true,
    desc: "CS(Client-Server) 控制/数据面 C 接口（源：hixl_cs.h），按调用链全量收录。",
    tech: ["hixl_cs.h", "hcomm_res_defs.h", "extern \"C\""]
  },
  /* ---- HixlCS C API 分类 ---- */
  { id: "grp_cs_srv", parent: "cscapi", layer: "api", name: "Server 接口", expandable: true, desc: "Server 侧生命周期与内存。", tech: ["hixl_cs.h"] },
  { id: "cs_srvcreate", parent: "grp_cs_srv", layer: "api", name: "HixlCSServerCreate", desc: "创建 Server。", tech: ["HixlServerDesc"] },
  { id: "cs_srvreg", parent: "grp_cs_srv", layer: "api", name: "HixlCSServerRegMem", desc: "Server 注册内存（mem_tag 标识）。", tech: ["CommMem"] },
  { id: "cs_srvlisten", parent: "grp_cs_srv", layer: "api", name: "HixlCSServerListen", desc: "Server 启动监听（backlog）。", tech: ["hixl_cs.h"] },
  { id: "cs_srvunreg", parent: "grp_cs_srv", layer: "api", name: "HixlCSServerUnregMem", desc: "Server 按 handle 注销内存。", tech: ["MemHandle"] },
  { id: "cs_srvdestroy", parent: "grp_cs_srv", layer: "api", name: "HixlCSServerDestroy", desc: "销毁 Server。", tech: ["hixl_cs.h"] },

  { id: "grp_cs_cli", parent: "cscapi", layer: "api", name: "Client 创建/连接", expandable: true, desc: "Client 生命周期与建链。", tech: ["hixl_cs.h"] },
  { id: "cs_clicreate", parent: "grp_cs_cli", layer: "api", name: "HixlCSClientCreate", desc: "创建 Client（本地/远端 endpoint）。", tech: ["HixlClientDesc"] },
  { id: "cs_cliconn", parent: "grp_cs_cli", layer: "api", name: "HixlCSClientConnect", desc: "同步建链入口。", tech: ["hixl_cs.h"] },
  { id: "cs_clidestroy", parent: "grp_cs_cli", layer: "api", name: "HixlCSClientDestroy", desc: "销毁 Client。", tech: ["hixl_cs.h"] },

  { id: "grp_cs_mem", parent: "cscapi", layer: "api", name: "共享内存访问", expandable: true, desc: "获取远端共享内存与注册。", tech: ["hixl_cs.h"] },
  { id: "cs_getrmem", parent: "grp_cs_mem", layer: "api", name: "HixlCSClientGetRemoteMem", desc: "获取服务端共享内存列表与 mem_tag。", tech: ["CommMem"] },
  { id: "cs_clireg", parent: "grp_cs_mem", layer: "api", name: "HixlCSClientRegMem", desc: "注册 Client 端内存。", tech: ["CommMem"] },
  { id: "cs_cliunreg", parent: "grp_cs_mem", layer: "api", name: "HixlCSClientUnregMem", desc: "注销 Client 端内存。", tech: ["MemHandle"] },

  { id: "grp_cs_xfer", parent: "cscapi", layer: "api", name: "批量传输", expandable: true, desc: "单边批量读/写（异步/同步）。", tech: ["hixl_cs.h"] },
  { id: "cs_putas", parent: "grp_cs_xfer", layer: "api", name: "HixlCSClientBatchPutAsync", desc: "批量向 Server 写入（异步）。", tech: ["HixlOneSideOpDesc"] },
  { id: "cs_getas", parent: "grp_cs_xfer", layer: "api", name: "HixlCSClientBatchGetAsync", desc: "批量读取 Server 内存（异步）。", tech: ["HixlOneSideOpDesc"] },
  { id: "cs_putsy", parent: "grp_cs_xfer", layer: "api", name: "HixlCSClientBatchPutSync", desc: "批量写入（同步阻塞至完成/超时）。", tech: ["HixlOneSideOpDesc"] },
  { id: "cs_getsy", parent: "grp_cs_xfer", layer: "api", name: "HixlCSClientBatchGetSync", desc: "批量读取（同步阻塞）。", tech: ["HixlOneSideOpDesc"] },

  { id: "grp_cs_query", parent: "cscapi", layer: "api", name: "状态查询", expandable: true, desc: "异步任务完成状态。", tech: ["hixl_cs.h"] },
  { id: "cs_query", parent: "grp_cs_query", layer: "api", name: "HixlCSClientQueryCompleteStatus", desc: "查询批量读/写完成状态（WAITING/COMPLETED/TIMEOUT/FAILED）。", tech: ["HixlCompleteStatus"] },

  { id: "grp_cs_types", parent: "cscapi", layer: "api", name: "核心结构", expandable: true, desc: "hixl_cs.h 关键数据类型。", tech: ["hixl_cs.h", "hcomm_res_defs.h"] },
  { id: "cs_desc", parent: "grp_cs_types", layer: "api", name: "HixlServerDesc/HixlClientDesc", desc: "Server/Client 描述结构（endpoint/ip/port）。", tech: ["EndpointDesc"] },
  { id: "cs_opdesc", parent: "grp_cs_types", layer: "api", name: "HixlOneSideOpDesc", desc: "单边读写描述：远端/本地地址与长度。", tech: ["hixl_cs.h"] },
  { id: "cs_compstatus", parent: "grp_cs_types", layer: "api", name: "HixlCompleteStatus", desc: "完成状态枚举（WAITING/COMPLETED/TIMEOUT/FAILED）。", tech: ["hixl_cs.h"] },

  {
    id: "pyapi",
    layer: "api",
    name: "Python 绑定",
    expandable: true,
    desc: "pybind 封装，提供 llm_datadist v1/v2 与 metadef wrapper。",
    tech: ["pybind11", "src/python/"]
  },
  { id: "pydist", parent: "pyapi", layer: "api", name: "llm_datadist v1/v2", desc: "Python 侧 KV 传输绑定，v1/v2 两代实现。", tech: ["pybind", "v1/v2"] },

  /* ===================== 引擎编排层 ===================== */
  // 依据 src/hixl/engine 源码：EngineFactory::CreateEngine 会按配置
  // （EnableFabricMem / LocalCommRes version / protocol_desc / SoC 类型）
  // 恰好返回以下三类引擎之一，不会出现其它 Engine 派生实现。
  {
    id: "engfactory",
    layer: "engine",
    name: "EngineFactory",
    desc: "CreateEngine 解析 HixlOptions，按配置二选一/三选一创建引擎。",
    tech: ["engine_factory.cc", "engine.h(基类)"]
  },
  {
    id: "hixleng",
    parent: "engfactory",
    layer: "engine",
    name: "HixlEngine (hixl_cs)",
    expandable: true,
    desc: "CS 引擎：LocalCommRes version==1.3、或配置 protocol_desc、或 SoC 类型为 v5 时被工厂选中。",
    tech: ["hixl_engine.cc", "hixl_impl.cc"]
  },
  { id: "hxl_server", parent: "hixleng", layer: "engine", name: "HixlServer", desc: "服务端：local_engine 含 host_port>0 时监听端口。", tech: ["hixl_server.cc"] },
  { id: "hxl_clientmgr", parent: "hixleng", layer: "engine", name: "ClientManager", desc: "管理为各远端创建的 Client（经 client_handler_factory 装配）。", tech: ["client_manager.cc", "client_handler_factory.cc"] },
  { id: "hxl_handlers", parent: "hixleng", layer: "engine", name: "Direct / UB ClientHandler", desc: "按 CommType 分发的具体传输后端：直连主机 / UB。", tech: ["direct_client_handler", "ub_client_handler"] },
  { id: "hxl_ep", parent: "hixleng", layer: "engine", name: "EndpointMatcher / Generator", desc: "运行时协议选择：UB-D2D → UBOE → UBG → RoCE-device → RoCE-host。", tech: ["endpoint_generator", "endpoint_matcher"] },
  {
    id: "commeng",
    parent: "engfactory",
    layer: "engine",
    name: "CommEngine (comm)",
    desc: "旧 ADXL 引擎：LocalCommRes 非 1.3，或无 hixl_cs selector 匹配时的兜底引擎；管控面见控制面层。",
    tech: ["comm_engine.cc", "adxl"]
  },

  {
    id: "fabriceng",
    parent: "engfactory",
    layer: "engine",
    name: "FabricMemEngine (fabric_mem)",
    expandable: true,
    desc: "超节点引擎：EnableFabricMem 为 true 时被工厂选中，支持节点间内存池化分配与传输。",
    tech: ["fabric_mem_engine.cc"]
  },
  { id: "fm_transfer", parent: "fabriceng", layer: "engine", name: "FabricMemTransferService", desc: "超节点内存传输服务（数据面；管控面见控制面层）。", tech: ["fabric_mem_transfer_service"] },

  /* ===================== 控制面层 ===================== */
  {
    id: "csc",
    layer: "ctrl",
    name: "HixlCS Server/Client",
    expandable: true,
    desc: "CS 服务端/客户端：监听建链、批量 PUT/GET 与查询（建链消息分发属控制面）。",
    tech: ["hixl_cs.cc", "hixl_cs_client", "hixl_cs_server"]
  },
  { id: "csc_srv", parent: "csc", layer: "ctrl", name: "MsgHandler / Receiver", desc: "消息分发：MatchEndpoint/CreateChannel/GetRemoteMem/DestroyChannel，每连接 receiver。", tech: ["msg_handler", "msg_receiver"] },

  {
    id: "channel",
    layer: "ctrl",
    name: "Channel（按协议）",
    expandable: true,
    desc: "建链的核心通道，按协议类型划分（HixlEngine 经 endpoint_matcher 选择），绑定 listen_port / RDMA 交换。",
    tech: ["channel.cc", "endpoint", "endpoint_store"]
  },
  { id: "ch_ep", parent: "channel", layer: "ctrl", name: "Endpoint / EndpointStore", desc: "端点模型与端点存储表。", tech: ["endpoint.(cc|h)"] },
  /* HixlEngine 协商出的链路类型（endpoint_matcher ParseCommType / MatchRule） */
  { id: "ch_ubd2d", parent: "channel", layer: "ctrl", name: "UB-D2D Channel", desc: "device↔device 的 UB 建链通道（同实例 UB group 首选）。", tech: ["COMM_TYPE_UB_D2D"] },
  { id: "ch_ubh2d", parent: "channel", layer: "ctrl", name: "UB-H2D Channel", desc: "host↔device 的 UB 建链通道。", tech: ["COMM_TYPE_UB_H2D"] },
  { id: "ch_ubd2h", parent: "channel", layer: "ctrl", name: "UB-D2H Channel", desc: "device↔host 的 UB 建链通道。", tech: ["COMM_TYPE_UB_D2H"] },
  { id: "ch_ubh2h", parent: "channel", layer: "ctrl", name: "UB-H2H Channel", desc: "host↔host 的 UB 建链通道（含 H2rH loopback）。", tech: ["COMM_TYPE_UB_H2H"] },
  { id: "ch_uboe", parent: "channel", layer: "ctrl", name: "UBOE Channel", desc: "device UBOE 建链通道（跨实例首选）。", tech: ["COMM_TYPE_UBOE"] },
  { id: "ch_ubg", parent: "channel", layer: "ctrl", name: "UBG Channel", desc: "device UBG 建链通道。", tech: ["COMM_TYPE_UBG"] },
  { id: "ch_hccs", parent: "channel", layer: "ctrl", name: "HCCS Channel", desc: "device HCCS 建链通道（同实例回退）。", tech: ["COMM_TYPE_HCCS"] },
  { id: "ch_rce", parent: "channel", layer: "ctrl", name: "RoCE-device Channel", desc: "设备侧 RoCE 建链通道。", tech: ["COMM_TYPE_ROCE"] },
  { id: "ch_rceh", parent: "channel", layer: "ctrl", name: "RoCE-host Channel", desc: "主机侧 RoCE 建链通道。", tech: ["COMM_TYPE_ROCE"] },

  {
    id: "memstore",
    layer: "ctrl",
    name: "HixlMemStore",
    expandable: true,
    desc: "Client/Server 内存区间表 + 访问校验（GetRemoteMem 导入/导出交换的基础）。",
    tech: ["hixl_mem_store.(cc|h)", "访问校验"]
  },
  { id: "memstore_import", parent: "memstore", layer: "ctrl", name: "导入 / 校验", desc: "远端内存导出/导入描述与合法性校验。", tech: ["GetRemoteMem"] },

  {
    id: "hostreg",
    layer: "ctrl",
    name: "HostRegister（内存注册）",
    desc: "主机侧内存注册代理（设备侧传输内核的加载见数据面 LoadKernel）。",
    tech: ["host_register_proxy"]
  },

  { id: "globalcfg", layer: "ctrl", name: "GlobalConfig", desc: "全局配置（协议、实例、超时等）——初始化入口。", tech: ["global_config.(cc|h)"] },

  /* ---- fabricmem / commengine 管控面 ---- */
  {
    id: "fm_man",
    layer: "ctrl",
    name: "FabricMemEngine 管控面",
    expandable: true,
    desc: "超节点引擎的控制/管理面（StartControlServer + 配置/统计/本地内存）。",
    tech: ["fabric_mem_engine.h", "fabric_mem/"]
  },
  { id: "fm_control", parent: "fm_man", layer: "ctrl", name: "FabricMemControlServer", desc: "超节点控制服务（StartControlServer 启动）。", tech: ["fabric_mem_control.h"] },
  { id: "fm_config", parent: "fm_man", layer: "ctrl", name: "FabricMemConfig", desc: "超节点全局配置（ApplyVirtualMemoryConfig）。", tech: ["fabric_mem_config.h"] },
  { id: "fm_statistic", parent: "fm_man", layer: "ctrl", name: "FabricMemStatistic", desc: "超节点统计/指标采集。", tech: ["fabric_mem_statistic.h"] },
  { id: "fm_localmem", parent: "fm_man", layer: "ctrl", name: "FabricMemLocalMemory", desc: "超节点本地内存池（虚拟内存/池化分配）。", tech: ["fabric_mem_memory.h"] },

  {
    id: "comm_man",
    layer: "ctrl",
    name: "CommEngine 管控面",
    expandable: true,
    desc: "旧 ADXL 引擎的管控面：CommEngine 为薄包装，控制/管理全部委托 AdxlInnerEngine。",
    tech: ["comm_engine.h", "adxl/"]
  },
  { id: "adxl_man", parent: "comm_man", layer: "ctrl", name: "AdxlInnerEngine（管控）", desc: "ADXL 内引擎的配置/控制与状态管理（adxl_types）。", tech: ["adxl_inner_engine.h", "adxl_types.h"] },

  /* ===================== 数据面层 ===================== */
  {
    id: "xfermode",
    layer: "data",
    name: "传输方式（按 URMA 驱动）",
    expandable: true,
    desc: "URMA 由谁驱动：AICPU 驱动（设备侧算子下发，即 hixl 的 batch get/put 内核）vs CPU 驱动（主机侧直驱，hixl 直接操作）。由 endpoint 位置决定 CommEngine。",
    tech: ["endpoint.cc CreateChannel", "comm_engine: CPU/AICPU"]
  },
  {
    id: "xm_urma",
    parent: "xfermode",
    layer: "data",
    name: "URMA 机制（引擎/能力层）",
    desc: "URMA=统一远程内存访问，用 EID 寻址，属引擎/能力层，区别于线上传输协议。host 侧经 urma_admin Host PG EID / DCMI(GetEidList) 管理，device 侧经 URMA 设备索引。URMA 跑在其下 RoCE/UBOE/UBG/HCCS 等传输协议之上，并进一步分为 AICPU 驱动 / CPU 驱动两式。",
    tech: ["urma_admin", "dcmi_proxy.cc", "GetHostPgEid"]
  },
  {
    id: "xm_aicpu",
    parent: "xfermode",
    layer: "data",
    name: "AICPU 驱动 URMA",
    expandable: true,
    desc: "设备端点(COMM_ENGINE_AICPU/AICPU_TS，默认 AICPU_TS)。数据面操作：AcquireSharedSlot 取 slot → 组装 HixlOneSideOpParam → LoadKernel 加载 AICPU 算子(batch_get/put，ops/hixl_kernel, AICPUKernel) → LaunchDeviceKernel 经 aclrtLaunchKernelWithConfig 下发到 slot stream，AICPU 在设备端执行并驱动 URMA → aclrtWaitAndResetNotify 收完成。A5 scale-out 数据面物理承载为 NPU RoCE（1825 RoCE，driver 默认，endpoint_generator kInterconTypeRoceOverNpu），hixl 将其暴露为 UBOE/UBG/UB 等逻辑协议端点（COMM_PROTOCOL_*），均为 AICPU 驱动。",
    tech: ["ops/hixl_kernel", "load_kernel.cc", "transfer_pool.cc", "kInterconTypeRoceOverNpu"]
  },
  { id: "xm_aicpu_d2d", parent: "xm_aicpu", layer: "data", name: "UB-D2D 传输", desc: "device↔device，UB group 首选。", tech: ["COMM_TYPE_UB_D2D"] },
  { id: "xm_aicpu_d2h", parent: "xm_aicpu", layer: "data", name: "UB-D2H 传输", desc: "device↔host 传输。", tech: ["COMM_TYPE_UB_D2H"] },
  { id: "xm_aicpu_uboe", parent: "xm_aicpu", layer: "data", name: "UBOE 传输", desc: "跨实例首选（ScaleOut）。", tech: ["COMM_TYPE_UBOE"] },
  { id: "xm_aicpu_ubg", parent: "xm_aicpu", layer: "data", name: "UBG 传输", desc: "ScaleOut 回退。", tech: ["COMM_TYPE_UBG"] },
  { id: "xm_aicpu_hccs", parent: "xm_aicpu", layer: "data", name: "HCCS 传输", desc: "同实例 device 回退。", tech: ["COMM_TYPE_HCCS"] },
  { id: "xm_aicpu_rcedev", parent: "xm_aicpu", layer: "data", name: "RoCE-device 传输", desc: "设备侧 RoCE：AICPU 在设备端投描述符并敲 DB（COMM_ENGINE_AICPU/AICPU_TS，batch_get/put 算子），CPU 退出数据路径，类 GDA(GPUDirect Async)。物理承载 NPU 1825 RoCE(kInterconTypeRoceOverNpu, driver 默认)。matcher 优先级：同实例 P3.5（UB组→HCCS→UBOE→UBG 之后），跨实例 P3（UBOE→UBG 之后）— 均为 DIRECT handler / COMM_TYPE_ROCE。A5 默认不自动生成该端点对象（AutoGenA5EndpointList 遇 RoCE intercon 仅保留 UB），仅显式 localCommRes 含 roce:device 才可匹配（须本地+远端同时存在）。", tech: ["COMM_TYPE_ROCE", "COMM_ENGINE_AICPU", "GDA"] },
  {
    id: "xm_cpu",
    parent: "xfermode",
    layer: "data",
    name: "CPU 驱动 URMA",
    expandable: true,
    desc: "主机端点(COMM_ENGINE_CPU)。数据面操作：BatchTransferHostAsync → BatchTransferTask 逐 op 走 TransferWithRetry，主机 CPU 线程经 client channel 直接 ReadNbiOnThread(get)/WriteNbiOnThread(put) 发起 URMA，HCCL_E_AGAIN 时 ChannelFenceOnThread 后重试；异步再用 ReadNbiOnThread 把远端 flag 读到 host flag_queue，CheckStatusHost 轮询完成。urma_admin/DCMI URMA EID 取自 local_comm_res_generator_v1.cc 与 dcmi_proxy。",
    tech: ["local_comm_res_generator_v1.cc", "dcmi_proxy.h", "urma_admin"]
  },
  { id: "xm_cpu_h2d", parent: "xm_cpu", layer: "data", name: "UB-H2D 传输", desc: "host↔device 传输，A5 宿主侧支持。", tech: ["COMM_TYPE_UB_H2D"] },
  { id: "xm_cpu_h2h", parent: "xm_cpu", layer: "data", name: "UB-H2H 传输", desc: "host↔host 传输（H2rH loopback）。", tech: ["COMM_TYPE_UB_H2H"] },
  { id: "xm_cpu_rcehost", parent: "xm_cpu", layer: "data", name: "RoCE-host 传输", desc: "主机侧 RoCE(COMM_ENGINE_CPU)：主机线程投描述符并敲 DB(经 ReadNbi/WriteNbiOnThread)，NIC/URMA 设备直读 NPU 内存取数，CPU 管门铃而数据经 NPU 直传，类 GDR(GPUDirect RDMA)。host 端点由 urma_admin Host PG EID(kPlacementHost) 产生。matcher 优先级：无论同实例还是跨实例都是**最后兜底**（同实例 UB组→HCCS→UBOE→UBG→RoCE:device 之后；跨实例 UBOE→UBG→RoCE:device 之后），DIRECT handler / COMM_TYPE_ROCE。A5 上 host 端点默认亦不自动生成，需 localCommRes 显式提供。", tech: ["COMM_TYPE_ROCE", "COMM_ENGINE_CPU", "GDR", "Host PG EID"] },

  {
    id: "transferpool",
    layer: "data",
    name: "TransferPool",
    expandable: true,
    desc: "设备侧流 / 传输线程 / notify 槽位池，每个 NPU 配一个进程级池（传输执行体）。",
    tech: ["transfer_pool.(cc|h)", "流/线程/notify"]
  },
  { id: "tp_slots", parent: "transferpool", layer: "data", name: "notify 槽位", desc: "服务端 endpoint 绑定其流/线程/notify 槽位。", tech: ["slot pool"] },

  { id: "loadk", layer: "data", name: "LoadKernel（传输内核加载）", desc: "从 aicpu json 加载设备 HixlBatchGet/Put 批量传输内核。", tech: ["load_kernel.(cc|h)", "aicpu json"] },

  { id: "notifyres", layer: "data", name: "NotifyAddrResolver", desc: "解析 notify 地址，衔接 hccp/ra 完成通知（传输完成反馈）。", tech: ["notify_addr_resolver"] },

  /* ===================== 驱动/资源代理层 ===================== */
  { id: "dcmi", layer: "proxy", name: "dcmi_proxy", desc: "libdcmi：URMA 设备 / EID / 端口 发现。", tech: ["libdcmi", "URMA 发现"] },
  { id: "dsmi", layer: "proxy", name: "dsmi_proxy", desc: "libdrvdsmi_host：主板 / 槽位 / 互联类型 探测。", tech: ["libdrvdsmi_host"] },
  { id: "hccp", layer: "proxy", name: "hccp_proxy", desc: "libra：notify 地址解析。", tech: ["libra", "notify 地址"] },
  { id: "hcomm", layer: "proxy", name: "hcomm_proxy", desc: "HCOMM 线程 / 批量搬移封装（CommMem/EndpointDesc 资源定义）。", tech: ["HCOMM", "hcomm_res_defs.h"] },

  /* ===================== 设备算子层 ===================== */
  {
    id: "xferkernel",
    layer: "kernel",
    name: "hixl_batch_transfer",
    expandable: true,
    desc: "设备侧算子：HixlBatchPut / HixlBatchGet，承载数据面传输。",
    tech: ["src/ops/hixl_kernel/"]
  },
  { id: "xk_put", parent: "xferkernel", layer: "kernel", name: "HixlBatchPut", desc: "批量 PUT 设备内核。", tech: ["HixlBatchPut"] },
  { id: "xk_get", parent: "xferkernel", layer: "kernel", name: "HixlBatchGet", desc: "批量 GET 设备内核。", tech: ["HixlBatchGet"] },
  { id: "xferctx", layer: "kernel", name: "transfer_context_manager", desc: "transfer_context 同步 / 上下文管理。", tech: ["hixl_sync_transfer_context"] },
  {
    id: "fabricmem_k",
    layer: "kernel",
    name: "fabric_mem 组件",
    expandable: true,
    desc: "超节点内存池化相关模块（channel/slot/control/memory）。",
    tech: ["fabric_mem_*"]
  },
  { id: "fm_ch", parent: "fabricmem_k", layer: "kernel", name: "channel / slot / control", desc: "fabric_mem_channel_manager、slot_pool、control 与统计。", tech: ["fabric_mem/*"] },

  /* ===================== 底层仓/硬件 ===================== */
  {
    id: "hwlib",
    layer: "hw",
    name: "底层仓",
    expandable: true,
    desc: "接入系统底层传输与资源仓。",
    tech: ["HCCL", "RTS", "DCMI", "HCOMM"]
  },
  { id: "hw_hccl", parent: "hwlib", layer: "hw", name: "HCCL / RTS", desc: "集合通信仓与运行时系统仓。", tech: ["HCCL", "RTS"] },
  { id: "hw_dcmi", parent: "hwlib", layer: "hw", name: "DCMI / HCOMM", desc: "设备管理接口与底层资源仓。", tech: ["DCMI", "HCOMM"] },
  {
    id: "hwchannel",
    layer: "hw",
    name: "硬件通道",
    expandable: true,
    desc: "NPU 传输与互联物理通道。",
    tech: ["NPU", "RoCE", "UB", "HCCS", "URMA"]
  },
  { id: "hw_roce", parent: "hwchannel", layer: "hw", name: "RoCE / URMA", desc: "跨节点 RDMA 设备通道（host RNIC / 设备直连）。", tech: ["RDMA", "RoCE", "URMA"] },
  { id: "hw_ub", parent: "hwchannel", layer: "hw", name: "UB / HCCS", desc: "同节点设备直连通道（Unified Buffer 与总线互联）。", tech: ["UB(UBC)", "HCCS"] }
];

/**
 * 连线表：描述节点间调用 / 数据流 / 控制关系。
 * direction：'down' 从上往下，'up' 从下往上，'both' 双向。
 * kind     ：'data' 数据面，'control' 控制面，'type' 类型/物理关系。
 */
const LINKS = [
  /* ---- 应用层 → 接口层 ---- */
  { id: "l1", source: "ldd", target: "hixlapi", kind: "control", direction: "down", label: "调用上层语义" },
  { id: "l2", source: "ldd", target: "pyapi", kind: "control", direction: "down", label: "Python 复用 v1/v2" },

  /* ---- 接口层内部 & 关系 ---- */
  { id: "l3", source: "hixlapi", target: "cscapi", kind: "control", direction: "down", label: "C++ 封装 C 接口" },
  { id: "l4", source: "pyapi", target: "hixlapi", kind: "type", direction: "down", label: "pybind 绑定" },

  /* ---- 接口层 → 引擎层 ---- */
  { id: "l5", source: "cscapi", target: "hixleng", kind: "control", direction: "down", label: "CS 引擎入口" },
  { id: "l6", source: "hixlapi", target: "engfactory", kind: "control", direction: "down", label: "创建引擎" },

  /* ---- 引擎层 → CS 层 ---- */
  { id: "l11", source: "hxl_handlers", target: "csc", kind: "data", direction: "down", label: "下发 PBATCH" },
  { id: "l12", source: "hixleng", target: "channel", kind: "control", direction: "down", label: "建链/收发" },
  { id: "l13", source: "csc", target: "memstore", kind: "control", direction: "down", label: "内存描述交换" },

  /* ---- 控制面 → 数据面 ---- */
  { id: "l14", source: "channel", target: "transferpool", kind: "data", direction: "down", label: "占流/槽位" },
  { id: "l15", source: "channel", target: "notifyres", kind: "control", direction: "down", label: "notify 解析" },
  { id: "l16", source: "hostreg", target: "csc", kind: "control", direction: "up", label: "内存注册" },

  /* ---- 数据面 → Proxy 层 ---- */
  { id: "l17", source: "transferpool", target: "hcomm", kind: "control", direction: "down", label: "批搬移封装" },
  { id: "l18", source: "notifyres", target: "hccp", kind: "control", direction: "down", label: "notify 地址" },
  { id: "l19", source: "hxl_ep", target: "dcmi", kind: "control", direction: "down", label: "拓扑发现" },

  /* ---- 控制/数据面 → 设备算子层 ---- */
  { id: "l20", source: "transferpool", target: "xferkernel", kind: "data", direction: "down", label: "通知设备内核" },
  { id: "l21", source: "loadk", target: "xferkernel", kind: "control", direction: "down", label: "加载算子" },

  /* ---- Proxy 层 → 底层仓 ---- */
  { id: "l22", source: "dcmi", target: "hwlib", kind: "control", direction: "down", label: "设备发现" },
  { id: "l23", source: "dsmi", target: "hwlib", kind: "control", direction: "down", label: "主板/互联" },
  { id: "l24", source: "hccp", target: "hwlib", kind: "control", direction: "down", label: "notify/ra" },
  { id: "l25", source: "hcomm", target: "hwlib", kind: "control", direction: "down", label: "HCOMM 封装" },

  /* ---- 设备算子层 → 硬件通道 ---- */
  { id: "l26", source: "xferkernel", target: "hwchannel", kind: "data", direction: "down", label: "数据面收发" },
  { id: "l27", source: "hwlib", target: "hwchannel", kind: "type", direction: "down", label: "承载传输" },
  { id: "l28", source: "fabricmem_k", target: "hwchannel", kind: "data", direction: "down", label: "超节点池化传输" }
];