# TENT UB 传输目录结构设计（ub_cpu / ub_npu / ub_dio）

本文只做目录结构、文件命名与职责注释设计，不改动现有代码。

## 1. 目标与范围

- 统一入口：`mooncake-transfer-engine/tent/src/transport/ub/`，其下分三个子目录，每个子目录对外暴露一个 Transport：
  - `ub_cpu/` → 通算 unified bus，CPU 侧 URMA 数据面。目录内文件集合与命名与现有 `transport/ub` 完全一致（10 个 `.cpp` + `CMakeLists.txt`，头文件 14 个），只做目录搬迁，内容不在本文范围（见第 3 节）。
  - `ub_npu/` → `ub_npu_transport`：智算 unified bus，native 边界为 `ub_udk_adaptor`，能力按 `aiv_urma` / `aiv_ubmem` 分子目录，其余功能做整合精简（传输层 + 单一 native 绑定层）。
  - `ub_dio/` → `ub_dio_transport`：NPU 直驱 SSD IO。
- 头文件与源文件同构：`tent/include/tent/transport/ub/{ub_cpu,ub_npu,ub_dio}/`。
- 新增能力口径：`ub_npu` 提供 **NPU 上 AIV 直驱**——`aiv_urma`（AIV 直驱 URMA 数据面）+ `aiv_ubmem`（AIV 直驱 UB 内存），不依赖 AICPU 引擎与 AICPU 算子包。
- 新增能力口径：`ub_dio` 提供 NPU 直驱 SSD IO 的传输能力（batch 提交、状态查询、取消、buffer 注册）。

## 2. 总体目录树

```text
mooncake-transfer-engine/tent/
├── include/tent/transport/ub/
│   ├── ub_cpu/                      # 与 src/transport/ub/ub_cpu 同构，文件名与现有 transport/ub 一致
│   │   ├── ub_transport.h           # Transport 实现：装配、握手、提交入口
│   │   ├── urma_adapter.h           # 唯一 liburma 边界
│   │   ├── buffers.h                # 内存注册 / 导入 / 元数据
│   │   ├── context.h                # 单设备 context
│   │   ├── endpoint.h               # 端点握手与 Jetty 生命周期
│   │   ├── endpoint_store.h         # 端点缓存与失败隔离
│   │   ├── jfc.h                    # 完成队列包装
│   │   ├── quota.h                  # 配额记账
│   │   ├── rail_monitor.h           # 链路健康与带宽遥测
│   │   ├── workers.h                # 数据通路核心
│   │   ├── params.h                 # 配置解析
│   │   ├── slice.h                  # 切片 / 任务状态机
│   │   ├── topology_attrs.h         # 拓扑设备属性编码
│   │   └── device_selection.h       # 设备选择启发式
│   ├── ub_npu/
│   │   ├── ub_npu_transport.h       # Transport 实现：装配、握手、提交入口
│   │   ├── ub_udk_adaptor.h         # 唯一 UDK native 边界
│   │   ├── udk_types.h              # UDK C ABI 类型与错误码
│   │   ├── ub_npu_workers.h         # 数据通路线程与完成分片
│   │   ├── ub_npu_endpoint.h        # 通道集生命周期与握手
│   │   ├── ub_npu_endpoint_store.h  # 端点缓存与失败隔离
│   │   ├── ub_npu_context.h         # 单设备 context
│   │   ├── device_probe.h           # 设备发现、边匹配、端点优先级
│   │   ├── topology_attrs.h         # 设备元数据与拓扑属性编码
│   │   ├── quota.h                  # 配额记账
│   │   ├── rail_monitor.h           # 链路健康与带宽遥测
│   │   ├── params.h                 # 配置解析
│   │   ├── slice.h                  # 切片 / 任务状态机
│   │   ├── aiv_urma/                # AIV 直驱 URMA 数据路径
│   │   │   ├── aiv_urma_engine.h    # host 侧提交 / 完成 / kernel 下发
│   │   │   └── aiv_urma_params.h    # host/device 共享参数 ABI
│   │   └── aiv_ubmem/               # AIV 直驱 UB 内存
│   │       ├── aiv_ubmem_buffer.h       # 内存注册 / 导入 / 元数据
│   │       └── aiv_ubmem_allocator.h    # 内存分配助手
│   └── ub_dio/
│       ├── ub_dio_transport.h       # Transport 实现
│       ├── ub_nds_adaptor.h         # 唯一 NDS native 边界
│       ├── udk_dio_types.h          # UDK DIO C ABI 类型
│       ├── ub_dio_file.h            # 文件句柄与 O_DIRECT 打开
│       ├── ub_dio_batch.h           # batch 池与状态机
│       ├── ub_dio_buffer.h          # buffer 注册与缓存
│       └── params.h                 # 配置解析
├── src/transport/ub/
│   ├── CMakeLists.txt               # 入口：按 USE_UB / USE_UB_NPU / USE_UB_DIO 分发三个子目录
│   ├── ub_cpu/
│   │   ├── CMakeLists.txt           # target: tent_xport_ub
│   │   ├── ub_transport.cpp         # 装配、握手、提交入口、遥测汇总
│   │   ├── urma_adapter.cpp         # liburma 符号绑定与句柄实现
│   │   ├── buffers.cpp              # 内存注册 / 导入 / 元数据编解码
│   │   ├── context.cpp              # 单设备 context 与故障恢复
│   │   ├── endpoint.cpp             # 端点握手与 Jetty 生命周期
│   │   ├── endpoint_store.cpp       # 端点缓存与失败隔离
│   │   ├── jfc.cpp                  # 完成队列 poll / close 与计数
│   │   ├── quota.cpp                # 配额记账
│   │   ├── rail_monitor.cpp         # 链路健康与带宽遥测
│   │   └── workers.cpp              # posting / polling、路由、完成分发、超时
│   ├── ub_npu/
│   │   ├── CMakeLists.txt               # target: tent_xport_ub_npu + AIV kernel 打包（方式见 6.5）
│   │   ├── ub_npu_transport.cpp         # 装配、握手、提交入口、遥测汇总
│   │   ├── ub_udk_adaptor.cpp           # UDK 符号绑定与错误映射
│   │   ├── ub_npu_workers.cpp           # 包含数据通路线程与完成分片功能
│   │   ├── ub_npu_endpoint.cpp          # 通道集生命周期与握手驱动
│   │   ├── ub_npu_endpoint_store.cpp    # 端点缓存与失败隔离
│   │   ├── ub_npu_context.cpp           # 单设备 context 与故障恢复
│   │   ├── device_probe.cpp             # 包含设备发现、边匹配与端点优先级功能
│   │   ├── topology_attrs.cpp           # 设备元数据与拓扑属性编码
│   │   ├── quota.cpp                    # 配额记账
│   │   ├── rail_monitor.cpp             # 链路健康与带宽遥测
│   │   ├── aiv_urma/
│   │   │   ├── aiv_urma_engine.cpp      # host 侧提交 / 完成 / kernel 下发
│   │   │   └── aiv_urma_kernel.cpp      # device 侧 kernel，weak UDK 符号
│   │   └── aiv_ubmem/
│   │       ├── aiv_ubmem_buffer.cpp     # 内存注册 / 导入 / 元数据编解码
│   │       └── aiv_ubmem_allocator.cpp  # 内存分配助手
│   └── ub_dio/
│       ├── CMakeLists.txt           # target: tent_xport_ub_dio
│       ├── ub_dio_transport.cpp     # 装配、batch 提交、状态与取消
│       ├── ub_nds_adaptor.cpp       # NDS 符号绑定与错误映射
│       ├── ub_dio_file.cpp          # 文件句柄与 O_DIRECT 打开 / 注册
│       ├── ub_dio_batch.cpp         # batch 池：setUp / submit / status / cancel / destroy
│       └── ub_dio_buffer.cpp        # device buffer 注册 / 注销与缓存
└── tests/ub/
    ├── ub_cpu/                      # 现有 ub 测试 + ub_mock/
    ├── ub_npu/                      # ub_npu 单测 + loopback ub_udk adaptor
    └── ub_dio/                      # ub_dio 单测 + loopback ub_nds adaptor
```

命名约定：

- 目录已表达归属，目录内文件一般不再重复目录前缀；例外是 native 边界文件带 `ub_` 前缀以体现 UB 侧归属（`ub_udk_adaptor` / `ub_nds_adaptor`），以及“传输级”文件保留前缀避免与能力子目录文件混淆（`ub_npu_transport` / `ub_npu_workers` / `ub_npu_endpoint*` / `ub_npu_context`）。
- native 边界统一叫 `*_adaptor`（`ub_udk_adaptor` / `ub_nds_adaptor`）；`ub_cpu` 沿用 `urma_adapter` 不变。是否统一拼写见第 8 节。
- 每个 native 边界配一个 `*_types.h` 存放 C ABI 类型，避免把第三方头文件泄漏到传输层。
- 每个文件单独占一行；一个文件承担多项职责时，注释写成“包含 A 与 B 功能”。

## 3. ub_cpu：通算 unified bus（文件与命名保持现状）

原则：`ub_cpu/` 内的文件集合、文件名与内容均保持现状，只做目录搬迁；本文不涉及 `ub_cpu` 的内容改动。

源文件（`src/transport/ub/ub_cpu/`）：

| 文件 | 职责注释 |
| --- | --- |
| `CMakeLists.txt` | `USE_UB` 门控、`Urma::urma` 链接、`TENT_HAS_REAL_URMA`、`USE_UB_MOCK` 引入 loopback 适配器 |
| `ub_transport.cpp` | `Transport` 实现：读配置、初始化 adaptor、发现设备并建 context、装配 buffers/endpoints/rails/quota、注册 bootstrap 回调、启动 workers；`submitTransferTasks` 切片提交；`getNicLoadStats` 汇总遥测 |
| `urma_adapter.cpp` | 唯一 liburma 边界：设备/EID 发现、context/JFC/Jetty 创建删除、本地 segment 注册与远端 segment 导入、post / poll、`quiesceJetty` 栅栏；native 句柄不外泄 |
| `buffers.cpp` | 本地内存注册、远端 segment 导入缓存、buffer 元数据 JSON 编解码与代数失效 |
| `context.cpp` | 单设备 context：持一个 native context + N 个 JFC，状态机（Uninitialized/Active/Failed/Draining/Closed）、故障 epoch 与恢复屏障、inflight 字节与 WR 计数 |
| `endpoint.cpp` | 端点握手与 Jetty 生命周期：`prepare` / `bind` / `makeBootstrapDesc` / `retire` / `quiesce`，进程级 generation |
| `endpoint_store.cpp` | 端点缓存：LRU、失败 key 隔离（quarantine）与冷却重试、可注入时钟 |
| `jfc.cpp` | TENT 侧完成队列包装：`poll` / `close` + 完成数与 poll 错误计数 |
| `quota.cpp` | 配额记账：device / path / aggregate 三层 inflight 字节与 WR 上限，`tryAcquire` / `availability` / 幂等 `release` |
| `rail_monitor.cpp` | 链路健康与带宽遥测：错误窗口、暂停冷却、EWMA 带宽时延、endpoint 重建记录 |
| `workers.cpp` | 数据通路核心：posting / polling 线程、路径打分与端点懒解析、切片 post、完成分发、超时扫描、inflight 记账 |

头文件（`include/tent/transport/ub/ub_cpu/`）：

| 文件 | 职责注释 |
| --- | --- |
| `ub_transport.h` | `UbTransport` 与 `UbSubBatch` 声明 |
| `urma_adapter.h` | native 边界抽象接口、设备能力与 segment 描述符、完成记录类型 |
| `buffers.h` | buffer 元数据结构、编解码接口、本地/远端 segment 引用与 buffer manager 声明 |
| `context.h` | 单设备 context 状态机与恢复屏障接口声明 |
| `endpoint.h` | 端点 key、状态机与握手/退役接口声明 |
| `endpoint_store.h` | 端点缓存接口声明 |
| `jfc.h` | 完成队列包装接口声明 |
| `quota.h` | 配额上限、用量、统计与预留结构声明 |
| `rail_monitor.h` | rail key、配置、统计与监控接口声明 |
| `workers.h` | 数据通路线程、路由与 inflight 结构声明 |
| `params.h` | 配置项与 `FromConfig` 声明 |
| `slice.h` | header-only 切片/任务状态机：切片状态与 attempt/completion token、取消与终态判定、任务聚合与状态映射 |
| `topology_attrs.h` | 拓扑设备属性键与编码函数声明 |
| `device_selection.h` | 设备选择启发式：bonding 设备识别与优先 |

## 4. ub_npu：智算 unified bus（ub_udk_adaptor + 精简整合）

### 4.1 精简原则

1. **传输层与 native 绑定一一对应**：只保留 `ub_npu_transport`（装配、握手、提交入口、遥测汇总）与 `ub_udk_adaptor`（唯一 native 边界 + 错误映射）两层。
2. **按能力分目录，而不是按过程分文件**：`aiv_urma`（host 侧提交 + device 侧 kernel + 参数 ABI）与 `aiv_ubmem`（内存注册 / 导入 / 分配）各自闭环，传输层只做能力选择。
3. **合并同层碎片**：完成分片并入 workers；设备发现、边匹配、端点优先级并入 `device_probe`；内存注册下沉到 `aiv_ubmem`。
4. **不新增抽象**：不为“将来可能”保留空壳；`ub_udk_adaptor` 只暴露数据面需要的能力（能力集见第 8 节）。

### 4.2 文件清单与职责注释

传输层（`ub_npu/`）：

| 文件 | 职责注释 |
| --- | --- |
| `ub_npu_transport.h` | `UbNpuTransport` 与 `UbNpuSubBatch` 声明；`getName()` 返回 `"ub_npu"` |
| `ub_npu_transport.cpp` | `Transport` 实现：`install`（配置 → adaptor 初始化 → 端点探测 → 按 `NIC_UB_NPU` 建 context → 装配 buffers/endpoints/rails/quota → 发布本地设备 → 注册 bootstrap 回调 → 启动 workers）、`resolveEndpoint` / `onBootstrap` 握手、`submitTransferTasks` 切片与 seal、`getNicLoadStats`、失败路径资源处理 |
| `ub_udk_adaptor.h` | 抽象 native 边界接口：端点/通道创建销毁、通道状态查询、线程分配、内存注册、on-thread write/read、drain/fence、post / poll；不感知 TENT Request/Slice |
| `ub_udk_adaptor.cpp` | UDK 符号绑定与句柄实现、AIV 直驱与 host 端点路径选择、token FIFO 完成上报、UDK 错误码到 `Status` 的映射、`createDefaultUbUdkAdaptor`（Real / Unavailable / loopback mock） |
| `udk_types.h` | UDK C ABI 类型与错误码常量，避免第三方头文件扩散到传输层 |
| `ub_npu_workers.h` | 数据通路线程与完成分片的接口声明（批量入队、post、完成处理、超时、路由） |
| `ub_npu_workers.cpp` | 包含数据通路线程与完成分片功能：批量入队、drain → post → 完成处理、超时扫描、路由构建与远端 buffer 覆盖校验、按 worker 分片的 outstanding 记账；按能力（`aiv_urma` / `aiv_ubmem`）选择提交通道 |
| `ub_npu_endpoint.h` | 通道集与握手状态接口声明 |
| `ub_npu_endpoint.cpp` | 通道集生命周期与握手：`makeBootstrapDesc`、校验对端 generation 与边可用性、创建通道、轮询通道状态直至 READY、后台握手驱动、outstanding 限流、`retire` / `quiesce`（未 READY 通道直接销毁，不做 fence/drain） |
| `ub_npu_endpoint_store.h` | 端点缓存接口声明 |
| `ub_npu_endpoint_store.cpp` | 按 generation 的端点缓存：容量上限、失败 key 隔离冷却、`retireAll` / `clear` |
| `ub_npu_context.h` | 单设备 context 接口声明 |
| `ub_npu_context.cpp` | 打开端点与监听端口、失败 epoch 与恢复判定、inflight 计数 |
| `device_probe.h` | 设备发现与边匹配接口声明（含纯函数，供单测） |
| `device_probe.cpp` | 包含设备发现、边匹配与端点优先级功能：驱动库符号动态加载（device 数量、物理/逻辑 id、URMA 设备与 EID 列表、驱动 topo `edge_list`）、host / AIV 端点判定与优先级、EID 十六进制编解码、边 key 构造与匹配、生成 D2D 边 |
| `topology_attrs.h` | 设备元数据与拓扑属性键（`ub_npu.*`）声明 |
| `topology_attrs.cpp` | 设备元数据 JSON 编解码与拓扑属性编码 |
| `quota.h` | 配额接口与统计结构声明 |
| `quota.cpp` | device / path 双层 inflight 字节与 WR 配额及统计 |
| `rail_monitor.h` | 链路健康与带宽遥测接口声明 |
| `rail_monitor.cpp` | 物理 rail 健康：错误窗口、暂停冷却、EWMA 带宽时延、endpoint 重建、带宽聚合 |
| `params.h` | `UbNpuParams` + `FromConfig`：读取 `transports/ub_npu/*` |
| `slice.h` | header-only 切片/任务状态机（post path、attempt/completion token、取消与终态判定、任务聚合） |
| `CMakeLists.txt` | `USE_UB_NPU` 门控；存在 UDK 时定义 `TENT_HAS_REAL_UDK` 并链接，否则剔除 `aiv_urma_engine` 与 kernel 实现；AIV kernel 目标与打包安装（方式见 6.5）；`USE_UB_NPU_MOCK` 引入 loopback adaptor |

AIV 直驱 URMA（`ub_npu/aiv_urma/`）：

| 文件 | 职责注释 |
| --- | --- |
| `aiv_urma_engine.h` | AIV 直驱 URMA 的 host 侧接口：资源准备、提交、完成、fence |
| `aiv_urma_engine.cpp` | host 侧实现：device / context / stream 生命周期、kernel 参数组装与下发、提交与完成回收、回读 device 状态缓冲中的真实返回码；对外暴露与 `ub_udk_adaptor` 一致的 post / poll / fence 语义 |
| `aiv_urma_kernel.cpp` | AIV device 侧 kernel 入口：weak 声明 UDK on-thread 符号（write / read / drain / fence），结果码写入状态缓冲 |
| `aiv_urma_params.h` | AIV host/device 共享参数 ABI（thread、channel、src/dst、len、status_addr 等） |

AIV 直驱 UB 内存（`ub_npu/aiv_ubmem/`）：

| 文件 | 职责注释 |
| --- | --- |
| `aiv_ubmem_buffer.h` | 内存注册 / 导入接口与元数据结构声明 |
| `aiv_ubmem_buffer.cpp` | 本地注册/注销（按 topology id 维护 handle）、远端内存导入与覆盖校验、buffer 元数据 JSON 编解码 |
| `aiv_ubmem_allocator.h` | 内存分配助手接口声明 |
| `aiv_ubmem_allocator.cpp` | device / host 内存分配助手，供需要 TENT 侧分配 UB 内存的场景使用（是否需要见第 8 节） |

## 5. ub_dio：NPU 直驱 SSD IO

拆成“传输层 + native 绑定 + 三个资源文件”，每个文件职责单一。

| 文件 | 职责注释 |
| --- | --- |
| `ub_dio_transport.h` | `UbDioTransport` 与 sub-batch 声明；`getName()` 返回 `"ub_dio"` |
| `ub_dio_transport.cpp` | `Transport` 实现：install（配置 → adaptor 初始化 → 驱动打开）、`submitTransferTasks` 组 batch 提交、`getTransferStatus` 轮询 batch 状态、取消与取消后批次隔离、内存注册入口、nic load / 状态汇总 |
| `ub_nds_adaptor.h` | 抽象 native 边界接口：驱动 open/close、文件句柄注册/注销、buffer 注册/注销、batch setUp/submit/status/cancel/destroy |
| `ub_nds_adaptor.cpp` | NDS 符号绑定与句柄实现、错误码到 `Status` 的映射、`createDefaultUbNdsAdaptor`（Real / Unavailable / loopback mock） |
| `udk_dio_types.h` | UDK DIO C ABI 类型（句柄、batch 参数、状态码） |
| `ub_dio_file.h` | 文件上下文接口声明 |
| `ub_dio_file.cpp` | `O_DIRECT` 打开、native 句柄注册与注销、句柄缓存与复用、失败清理 |
| `ub_dio_batch.h` | batch 池与状态结构声明 |
| `ub_dio_batch.cpp` | 按深度预建、提交、状态查询、取消、销毁；被取消/异常 batch 的隔离与延迟回收 |
| `ub_dio_buffer.h` | buffer 注册接口声明 |
| `ub_dio_buffer.cpp` | device / host buffer 注册与注销、按地址缓存、重复注册去重 |
| `params.h` | `UbDioParams` + `FromConfig`：读取 `transports/ub_dio/*`（如 `io_batch_depth`、队列深度、是否走 device buffer） |
| `CMakeLists.txt` | `USE_UB_DIO` 门控、UDK DIO 链接、`TENT_HAS_REAL_UDK_DIO`、`USE_UB_DIO_MOCK` |

## 6. 构建、配置、注册与兼容

### 6.1 构建

- `tent/src/transport/CMakeLists.txt`：`add_subdirectory(ub)`；`tent_transport_all` 增加 `tent_xport_ub_npu` / `tent_xport_ub_dio`（`tent_xport_ub` 保持现状，保留 `if(TARGET ...)` 守卫）。
- `tent/src/transport/ub/CMakeLists.txt` 作为入口，仅做开关分发：

```cmake
if(USE_UB)
  add_subdirectory(ub_cpu)
endif()
if(USE_UB_NPU)
  add_subdirectory(ub_npu)
endif()
if(USE_UB_DIO)
  add_subdirectory(ub_dio)
endif()
```

| 开关 | target | 编译宏 | mock 开关 / 环境变量 |
| --- | --- | --- | --- |
| `USE_UB` | `tent_xport_ub` | `TENT_HAS_REAL_URMA` | `USE_UB_MOCK` / `MC_TENT_UB_MOCK` |
| `USE_UB_NPU` | `tent_xport_ub_npu` | `TENT_HAS_REAL_UDK` | `USE_UB_NPU_MOCK` / `MC_TENT_UB_NPU_MOCK` |
| `USE_UB_DIO` | `tent_xport_ub_dio` | `TENT_HAS_REAL_UDK_DIO` | `USE_UB_DIO_MOCK` / `MC_TENT_UB_DIO_MOCK` |

### 6.2 配置与注册

- 配置键：`transports/ub/*`（`ub_cpu`，保持现状）、`transports/ub_npu/*`、`transports/ub_dio/*`；`tent/config/transfer-engine.json` 示例补充新增两项。
- 传输名与枚举：新增 `ub_npu`、`ub_dio`；`TransportType` 增加 `UB_NPU` / `UB_DIO`，`transportTypeName` 与 `transport_selector` 策略名同步；`tent/src/runtime/transport_loader.cpp` 按开关与 `getNicCount` 注册新增传输（`ub` 保持现状）。
- 拓扑：新增 `Topology::NIC_UB_NPU`；`tent/src/runtime/topology.cpp` 中新增 `ub_npu` 的设备探测与属性发布（`NIC_UB` 保持现状）。
- 握手 RPC：新增 `BootstrapUbNpu`（`rpc.h` / `control_plane.*`）；`ub_dio` 是否需要握手见第 8 节。
- 环境变量：mock 开关见 6.1；`ub_npu` 驱动 topo 路径使用 `MC_TENT_UB_NPU_TOPO_PATH`。

### 6.3 兼容与迁移

- `ub_cpu` 的文件、命名与配置键均不变，无兼容负担。
- `ub_npu` / `ub_dio` 为新增能力；与现有传输并存时需在 `transport_loader` / `transport_selector` 中明确选择顺序，并按 `AGENTS.md` 在 `docs/` 同步新增配置项。
- 传输注册名是否要从 `ub` 改为 `ub_cpu` 见第 8 节。

### 6.4 测试

- `tent/tests/ub/ub_cpu/`：沿用现有 ub 测试与 `ub_mock/loopback_urma_adapter`，命名不变。
- `tent/tests/ub/ub_npu/`：新增 `loopback_ub_udk_adaptor` mock，覆盖 `device_probe` 纯函数、端点状态机、`aiv_urma` / `aiv_ubmem` 数据路径与端到端 READ/WRITE。
- `tent/tests/ub/ub_dio/`：新增 `loopback_ub_nds_adaptor` mock，覆盖 batch 状态机、取消隔离与 buffer 注册。
- 无硬件路径用 `GTEST_SKIP`，不新增固定时长 sleep。

### 6.5 AIV kernel 打包与部署（方式待确认）

- device kernel 只声明 weak on-thread 符号，不链接 host 侧 native 库；launch 成功不代表提交或传输成功，必须回读 device 状态缓冲中的真实返回码。
- 若走 CANN 算子包：包内目录必须是 `aicpu_kernels_device/<kernel_library>.so`；tar 安装到 `${CANN_ROOT}/opp/built-in/op_impl/aicpu/kernel/`，JSON 安装到 `.../aicpu/config/`，并在 `${CANN_ROOT}/conf/ascend_package_load.ini` 幂等注册（首次修改前备份）；host 能加载 JSON 不代表 device 能找到 kernel `.so`。
- 任何新线程（worker、后台握手线程、RPC 线程）调用 device 侧接口前必须先设置正确的 user device context。
- 若设备侧已有固定入口，则 `aiv_urma_engine` 只做参数传递与完成回收，不产生打包产物。

## 7. 落地步骤

1. **`ub_cpu`**：把现有 `transport/ub` 整体移动到 `ub/ub_cpu`，文件名与内容不变，跑通现有 ub 测试。
2. **`ub_npu`**：实现传输层与 `ub_udk_adaptor`，落地 `aiv_urma` 直驱数据路径与 `aiv_ubmem` 内存能力。
3. **`ub_dio`**：实现 `ub_dio_transport` + `ub_nds_adaptor` + 三个资源文件。
4. **注册与配置**：改 `transport_loader` / `topology` / `types.h` / `control_plane` / `config`，接入两个新增传输。
5. **测试与文档**：补齐 `tests/ub/*`，同步 `docs/` 中传输列表与配置项说明。

## 8. 待确认问题

1. **是否允许第四个目录**：`ub_cpu` 与 `ub_npu` 都需要 quota / rail_monitor / slice 状态机 / endpoint 缓存。若严格保持“三个子目录”，两者各保留一份；若允许 `ub/common/`（或 `tent/src/transport/ub_common/`），可抽出公共层，`ub_npu` 进一步精简为“传输 + adaptor + 能力子目录”。本文按“三个子目录”给出结构，公共层作为可选阶段。
2. **UDK 能力集与错误码**：`ub_udk_adaptor` 需要 UDK 暴露哪些能力（端点/通道创建与销毁、通道状态查询、线程分配、内存注册、on-thread write/read、drain/fence）以及错误码如何映射到 `Status`；这决定 adaptor 接口与 `udk_types.h` 内容。
3. **AIV 下发与部署**：AIV kernel 是否走 CANN 算子包（`opp/built-in` + `ascend_package_load.ini`，见 6.5），还是设备侧已有固定入口；这决定 `aiv_urma_engine` 是否需要 JSON 加载与打包产物。
4. **aiv_ubmem 边界**：AIV 直驱 UB 内存是仅做注册/导入，还是包含 device 内存分配与跨进程共享（决定是否保留 `aiv_ubmem_allocator`）；与 `aiv_urma` 的内存注册职责如何划分（是否共用同一 handle）。
5. **ub_dio native 依赖**：`ub_nds_adaptor` 依赖的 NDS 接口能力范围（驱动 open、文件句柄注册、buffer 注册、batch 提交/状态/取消）；是否需要与对端交换文件/内存描述（决定是否新增握手 RPC）。
6. **adaptor / adapter 拼写**：`ub_npu` / `ub_dio` 使用 `*_adaptor`，`ub_cpu` 沿用 `urma_adapter`；是否统一拼写。
7. **传输注册名**：是否需要把传输名、配置键、拓扑属性键从 `ub` 改为 `ub_cpu`；本文按“文件名与内容不变”处理，只做目录层级变化。

## 附录 A：实施参考（不属于 RFC 正文）

现有 `transport/npu_urma` 到 `ub_npu` 的迁移对照，仅供实施时参考：

| 现有文件 | 新位置 | 处理方式 |
| --- | --- | --- |
| `npu_urma_transport.{h,cpp}` | `ub_npu/ub_npu_transport.{h,cpp}` | 改名 + 能力选择改造 |
| `hcomm_adapter.{h,cpp}` | `ub_npu/ub_udk_adaptor.{h,cpp}` + `udk_types.h` | native 边界替换 |
| `workers.{h,cpp}`、`completion.{h,cpp}` | `ub_npu/ub_npu_workers.{h,cpp}` | 合并 |
| `endpoint.{h,cpp}`、`endpoint_store.{h,cpp}`、`context.{h,cpp}` | `ub_npu/ub_npu_endpoint*`、`ub_npu_context` | 改名保留 |
| `driver_probe.{h,cpp}`、`edge_match.{h,cpp}`、`device_selection.h` | `ub_npu/device_probe.{h,cpp}` | 合并 |
| `buffers.{h,cpp}` | `ub_npu/aiv_ubmem/aiv_ubmem_buffer.{h,cpp}` | 下沉到能力子目录 |
| `aicpu_launcher.{h,cpp}`、`aicpu/aicpu_kernel.cpp`、`aicpu_params.h` | — | 不迁移：`ub_npu` 只做 AIV 直驱 |
| `quota`、`rail_monitor`、`params.h`、`slice.h`、`topology_attrs` | `ub_npu/` 同名文件 | 保留（配置前缀与属性键改名） |
| — | `ub_npu/aiv_urma/*`、`ub_npu/aiv_ubmem/aiv_ubmem_allocator.*` | 新增能力 |

规模对照：传输层 `.cpp` 由 15 个收敛为 10 个，新增能力 `aiv_urma`、`aiv_ubmem` 各 2 个文件，整体 14 个 `.cpp` 分布在顶层与 2 个能力子目录；src 目录不再放头文件；native 边界仍只有一个（`ub_udk_adaptor`）。
