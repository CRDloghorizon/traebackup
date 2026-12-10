# 07 - NIXL API 与后端通信能力全景分析

> 分析对象：`m:\commlib\nixl`（ai-dynamo/nixl @ 9b46177）
> 覆盖范围：`src/api`（host/device API）、核心架构实现、`src/plugins`（UCX / GDS / GPUNetIO 为主）、`examples`（cpp / device）、`docs`（nixl.md / BackendGuide.md 规划路标）
> 配套图表：`nixl-arch/nixl-architecture.html`（总体架构）、`nixl-arch/nixl-ucx-gpunetio-arch.html`（UCX vs GPUNetIO 对比）

---

## 1. API 支持情况

### 1.1 Host 侧 C++ API（`src/api/cpp/nixl.h`）

`nixlAgent` 是唯一入口类，API 分为七组：

| API 组 | 方法 | 说明 |
|---|---|---|
| 初始化/插件 | `getAvailPlugins` / `getPluginParams` / `getBackendParams` / `createBackend` | 插件发现、参数查询、后端实例化（动态/静态插件统一） |
| 内存注册 | `registerMem` / `deregisterMem` / `queryMem` | 按 descriptor list 注册，可用 `extra_params.backends` 限定后端 |
| 连接 | `makeConnection` | 可选 proactive 建连（否则首次传输时惰性建连） |
| 传输准备 | `prepXferDlist`（basic + **strided** 两类，各带 agent_name/local 重载）、`makeXferReq`（deprecated vector 版 + span 版）、`createXferReq`（合并快捷路径） | strided 版本面向 KV cache 等规则布局，跳过逐块展开合并 |
| 传输执行 | `postXferReq` / `getXferStatus` / `releaseXferReq` / `estimateXferCost` / `getXferTelemetry` / `queryXferBackend` | 异步提交 + 轮询；estimateXferCost 为可选成本预估；telemetry 取传输度量 |
| Device API 布线 | `prepMemView`（remote/local 两版）/ `releaseMemView` | 为 GPU kernel 内 `nixlPut/nixlAtomicAdd/nixlGetPtr` 生成 `nixlMemViewH` 句柄 |
| 通知 | `getNotifs` / `genNotif` | 通知收取（map<agent, msgs>）与独立控制通知生成 |
| 元数据 | `getLocalMD` / `getLocalPartialMD` / `loadRemoteMD` / `invalidateRemoteMD`；直连通道版 `sendLocalMD(-Partial)` / `fetchRemoteMD` / `invalidateLocalMD` / `checkRemoteMD` | side-channel 序列化 blob 交换 + 内置 socket/etcd 直连通道；支持 partial MD（按 descs/label 过滤） |

要点：
- **partial metadata**（`getLocalPartialMD` 等）是为 KV cache 场景引入的增量元数据机制，可按 descriptor 子集和 label 收发，减少元数据交换量。
- descriptor 体系（`nixl_descriptors.h`）：`nixlBlobDesc`（注册）、`nixlBasicDesc`（传输）、`nixlRemoteDesc`（远端），内存类型覆盖 DRAM/VRAM/FILE/OBJ 等。
- 同目录还有 Python（`_api.py`，含 `prep_mem_view` 暴露 uintptr 句柄给 CUDA 算子）与 Rust binding（`src/bindings/rust`）。

### 1.2 GPU Device API（`src/api/gpu/ucx/nixl_device.cuh`）

可直接在 CUDA kernel 内调用的 `__device__` 原语（当前仅 UCX 后端）：

| 原语 | 底层 UCX 调用 | 语义 |
|---|---|---|
| `nixlPut<level>(src, dst, size, channel_id, flags, status?)` | `ucp_device_put<level>` | kernel 内发起 RMA put；`nixlMemViewElem{mvh, index, offset}` 定位两端缓冲 |
| `nixlAtomicAdd<level>(value, counter, ...)` | `ucp_device_counter_inc<level>` | 远端原子自增（完成计数/同步） |
| `nixlGetPtr(mvh, index)` | `ucp_device_get_ptr` | 取远端内存本地映射指针（NVLink/shm 直写路径），不可用返回 nullptr |
| `nixlGpuGetXferStatus<level>(status)` | `ucp_device_progress_req<level>` | kernel 内轮询传输完成 |

- 协作粒度 `nixl_gpu_level_t`：THREAD / WARP / BLOCK / GRID。
- flags 仅 `nixl_gpu_flags::defer`（去掉 `UCP_DEVICE_FLAG_NODELAY`，延迟提交）。
- `nixlGpuXferStatusH` 可选：不传则为 fire-and-forget，靠应用层计数器同步。
- 编译开关 `HAVE_UCX_GPU_DEVICE_API`：nvcc 试编译 `ucp_device_impl.h` + g++ 试编译 `ucp_host.h` 双重通过才启用（meson.build），要求 UCX 以 device API 支持构建。

### 1.3 SB API——后端插件南向接口（`src/api/cpp/backend/backend_engine.h`）

所有后端继承 `nixlBackendEngine`，按能力裁剪必须实现的方法：

| 能力指示器 | 决定必须实现的方法 |
|---|---|
| 必需（恒真） | `registerMem/deregisterMem`、`connect/disconnect`、`unloadMD`、`prepXfer/postXfer/checkXfer/releaseReqH` |
| `supportsRemote()` | `getConnInfo/loadRemoteConnInfo`、`getPublicData/loadRemoteMD` |
| `supportsLocal()` | `loadLocalMD`（loopback 转移） |
| `supportsNotif()` | `getNotifs/genNotif` |
| 可选 | `queryMem/estimateXferCost/prepXferCost/prepMemView` 等 |

Plugin Manager API（每个插件还需导出）：`get_plugin_name/version`、`create_engine/destroy_engine`、`get_backend_mems`、`get_backend_options`；带 API 版本管理，支持静态内建与动态 .so 两种加载方式。

---

## 2. 核心架构实现（`src/core`）

### 2.1 控制面 / 数据面分离

```
应用 (vLLM/SGLang/Dynamo)
  │
  ▼
nixlAgent (nixl_agent.cpp)
  ├─ 控制面：元数据交换 (nixl_listener.cpp)
  │    ├─ TCP socket 侧信道：NIXLCOMM: 帧协议 (LOAD/SEND/INVL)
  │    └─ etcd 中央元数据 (HAVE_ETCD)：/nixl/agents/{name}/{type} + watcher
  └─ 数据面：nixlBackendEngine 插件 (自动选路)
       UCX │ Mooncake │ GDS │ GPUNetIO │ Libfabric │ POSIX │ S3 │ ...
```

- **元数据**（`getLocalMD`）：每后端的公共内存描述（`getPublicData`→rkey 等）+ 连接信息（`getConnInfo`），带 backend 类型标签路由；`loadRemoteMD` 不建连（prefetch 语义），首次传输或 `makeConnection` 时才建。
- **后端选择**（`createXferReq`）：local/remote `queryBackends` 交集 → 逐后端 `populate` 双侧描述符，first-fit 命中；用户可用 `extra_params.backends` 指定。
- **动态伸缩**：`invalidateRemoteMD` 触发 disconnect + unloadMD；etcd watcher 收 DELETE 事件异步失效；generation-aware 防误删。
- **可观测性**：`NIXL_TRACE_SCOPE` 复合 tracer（NVTX 插件）+ telemetry 插件（Prometheus / DOCA，含 prometheus_mp 多进程选举版）。

### 2.2 元数据通道

- socket 模式：非阻塞 connect + poll（1s 超时），commWorker 线程循环 accept/命令队列/轮询远端 socket。
- etcd 模式：`fetchOrWaitForMetadataFromEtcd`（GET + Watcher 5s 超时）、`setupAgentWatcher`（DELETE 入队失效）、递归 rmdir 删除。

---

## 3. 后端插件通信能力

### 3.1 UCX（`src/plugins/ucx`）——通用网络后端

**能力矩阵**：`supportsRemote/local/Notif` 全 true；内存 DRAM+VRAM。

**UCP 功能集**：`RMA`（ucp_put/get 数据面）、`AMO32/64`（远端原子）、`AM`（完成通知 notifSendPriv）、`DEVICE`（GPU device API 底座）、`WAKEUP`（prog thread 省_cpu）。

**关键配置**：`RNDV_THRESH=inf`（纯 one-sided RMA）、`MAX_RMA_RAILS=2`、`RC_FENCE=none`、`IB_PCI_RELAXED_ORDERING=try`；UCX≥1.21：`RC_GDA_NUM_CHANNELS`（GPU 直发 doorbell 通道）+ `MAX_HCA_PER_GPU=auto`。错误处理模式 `ucx_error_handling_mode=peer/none`（影响 UCP lane 选择与远端故障可见性）。

**协议覆盖**：
- Host API：IB/RoCE、TCP、shm（posix/sysv/xpmem）、NVLink（cuda_ipc）、cuda_copy/gdr_copy——UCX 自动选路；有 NVIDIA GPU 时强制 TLS 含 cuda_copy/cuda。
- Device API（GPU-initiated）：**GDA 模式**（GPU kernel 直接写 WQE/doorbell，UCX 原生 `rc_gda` 传输，需 UCX≥1.21 + mlx5 DevX）+ `nixlGetPtr` 映射直写（NVLink/shm）。与 GDR（CPU 提交 WQE、数据直达）的区别在控制路径归属。TCP 等不支持 kernel 内发起。

**结构**：多 worker 通道（`mt_workers_shared` 多线程模式）、rkey 打包进元数据（`rkey.cpp`）、内存列表（`mem_list.cpp`，device API 用 rkey+ep+addr 三元组）。

### 3.2 GDS（`src/plugins/cuda_gds` + `gds_mt`）——本地存储后端

- **cuda_gds**：cuFile **Batch API**（`cuFileBatchIOSubmit/GetStatus`，`gds_utils.cpp`）；CPU 提交 + GPU↔NVMe DMA 直达（数据路径 GDS，控制路径 CPU）。
- **gds_mt**：Taskflow CPU 线程池并行发同步 `cuFileRead/Write`。
- 能力：`supportsLocal()=true`，remote/notif 均 false；VRAM+DRAM ↔ FILE。
- **无 SCADA/GPU-initiated IO**：未使用 cuFile 1.7+ device 侧 API；若需 kernel 内发起存储 IO 须自行扩展。
- 文件注册支持 path-mode（`nixl::parsePathMeta()`，按路径而非 fd 注册）。

### 3.3 GPUNetIO（`src/plugins/gpunetio`）——GPU-initiated RDMA 专用后端

- 底座：DOCA GPUNetIO（GDAKI）；头文件 `doca_gpunetio_dev_verbs_onesided/twosided.cuh`。
- **stream 模式**：`postXfer` 把后端自带的 `kernel_read/kernel_write` launch 到 CUDA stream（用户指定 stream attached 或内部 pool），与计算 kernel 流级编排。
- kernel 内流程：`reserve_wq_slots → wqe_prepare_read/write → mark_wqes_ready → submit`，完成检测 kernel 内 poll CQ（`doca_gpu_dev_verbs_poll_cq_at`）。
- 能力：仅 RDMA R/W（one-sided verbs）；当前限单网卡 + 单 GPU；无 notif。
- 与 UCX device API 对比：UCX=原语嵌入用户 kernel（指令级融合）；GPUNetIO=通信 kernel 挂 stream（kernel 级编排，非侵入）。

### 3.4 其他后端速览

| 后端 | 底座 | 能力/定位 |
|---|---|---|
| mooncake | Mooncake TE（P2PHANDSHAKE） | RDMA/TCP/CXL/NVMe-oF，KV cache 特化；元数据接口空置（TE 自管），无 ProgThread，[Preview] |
| libfabric | libfabric | 多 fabric 通用网络 |
| uccl | UCCL | 专用集合通信栈 |
| posix | io_uring/AIO/POSIX | 本地文件，多 io engine |
| obj (S3/s3_crt/s3_accel/dell) | AWS SDK | 对象存储；s3_accel 含 RDMA 加速 |
| gusli / hf3fs / infinia / azure_blob | 各自客户端 | 存储生态扩展 |
| telemetry/tracing (nvtx 等) | — | 非数据面插件 |

---

## 4. 使用示例

### 4.1 Host 侧（`examples/cpp/nixl_example.cpp`）

标准三段式：初始化 → 元数据 → 传输。

```cpp
// 1. 初始化：双 agent + backend + 注册内存
A1.createBackend(backend, init1, bknd1);
A1.registerMem(dlist1, &extra_params1);          // extra_params.backends 限定后端
// 2. 元数据：side-channel 交换
A1.getLocalMD(meta1);  A2.getLocalMD(meta2);
A1.loadRemoteMD(meta2, ret_s1);                  // 不建连，惰性
// 3. 传输：create → post → 轮询状态 + 通知
extra_params1.notif = "notification";
A1.createXferReq(NIXL_WRITE, src_descs, dst_descs, agent2, req_handle, &extra_params1);
status = A1.postXferReq(req_handle);
while (status != NIXL_SUCCESS || n_notifs == 0) {
    if (status != NIXL_SUCCESS) status = A1.getXferStatus(req_handle);
    if (n_notifs == 0) ret2 = A2.getNotifs(notif_map);
}
```

另有 `nixl_etcd_example.cpp` 演示中央元数据模式（`sendLocalMD`/`fetchRemoteMD` 无 IP 参数即走 etcd）。

### 4.2 Device 侧（`examples/device/ep`，DeepEP 的 nixl 改写）

host 一次性布线 → kernel 热路径直发：

```
Host: registerMem → 元数据交换 → prepMemView×N（local/remote/barrier）
      → 打包 gpu_nixl_ctx{各 mvh, p2p_ptrs, rank...} → cudaMemcpyAsync 到显存
Kernel（每 token 热路径）:
  p2p 可达? → UNROLLED_WARP_COPY 直写（nixlGetPtr 缓存的 NVLink 指针）
  否则     → nixlPut<WARP>(msg)   fire-and-forget
           → nixlAtomicAdd(count) 完成计数（RDMA 原子，与 put 顺序一致）
  接收侧 kernel 自旋 rdma_recv_count[expert]
  barrier: nixlPut<THREAD> 写对端 sync buffer + 自旋等待（超时 mask，弹性容错）
```

弹性伸缩：rank 增删时 host 重建 memory view（`nixl_null_agent` 占位未连接 rank），kernel 无感。相比 DeepEP 原版（NVSHMEM `nvshmem_put/atomic`），获得统一 RDMA/NVLink 选路、rank 级容错、无中断伸缩。

---

## 5. 规划与路标（docs/nixl.md + BackendGuide.md）

**定位**：面向分布式推理（NVIDIA Dynamo 等）的点对点传输抽象库——统一内存/存储类型（HBM/DRAM/SSD/对象存储）+ 模块化后端插件；数据面由 conductor 进程驱动，元数据走 side-channel 或 etcd/Redis。

**明确的规划方向**：
- 后端生态扩展：DFS、块存储、对象存储 in development（nixl.md Overview）；现有 13+ 后端持续收敛。
- 传输语义：tensor/bytes/object 通用接口；后端选择目前 first-fit，**preference list** 为规划项（代码注释与 BackendGuide 均提及）。
- Partial metadata / marginal updates：KV cache 增量元数据交换，central KV service 模式规划中（BackendGuide "marginal updates" 一节）。
- 动态性：元数据缓存 + invalidate 体系支撑 agent 动态增删/故障摘除（heartbeat 触发）。
- 可观测性：telemetry 插件化（Prometheus/DOCA/多进程）、NVTX tracing。
- Device API：UCX-device 单后端先行（`prepMemView` + GDA），EP 例子验证通算融合可行性；尚未提供 communicator/collective 抽象（对比 HCCL/NCCL）。

**BackendGuide 强调的设计约束**（对自研后端有参考价值）：
- 4 个能力指示器（remote/local/notif/mems）裁剪必选方法——网络后端必须 remote+notif，存储后端 local 即可（远端即本地客户端 loopback）。
- `releaseXferReq` 不得阻塞（abort 可后台线程做）；请求 prep 一次可 post 多次，但同 handle 同时仅一个活跃传输。
- 无跨请求排序保证、无内存锁——正确性由用户负责。

---

## 6. 小结：NIXL 通信能力全景

| 维度 | 现状 |
|---|---|
| Host API | C++/Python/Rust；注册→元数据→异步传输→通知全链路；strided/partial-MD 等 KV cache 特化 |
| Device API | UCX 单后端；nixlPut/AtomicAdd/GetPtr（GDA + NVLink 映射）；EP 例子验证 DeepEP 级通算融合 |
| 网络后端 | UCX（通用多协议）、Mooncake（KV 特化）、Libfabric、UCCL、GPUNetIO（GPU-initiated RDMA 专用） |
| 存储后端 | cuda_gds/gds_mt（GDS）、posix（io_uring）、obj/S3 系、gusli/hf3fs/infinia/azure |
| GPU 控制路径 | UCX device API（GDA，指令级）与 GPUNetIO（verbs kernel，流级）两条平行路线；GDS 无 |
| 控制面 | socket 侧信道 + etcd 双模；partial MD + generation 失效；动态伸缩 |
| 待补 | 后端 preference list、collective/communicator 抽象、GDS GPU-initiated IO、Mooncake 元数据对齐 |
