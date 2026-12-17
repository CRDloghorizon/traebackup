# TENT npu_urma 传输后端实现总结

日期：2026-12-14
范围：`mooncake-transfer-engine/tent` 新增 `npu_urma` 后端，基于 hcomm host 侧 API（UB CTP / URMA CTP），支持 NPU↔NPU 与 NPU↔CPU(host) 单边读写。

## 1. 交付内容

**新增后端**（`tent/include/ent/transport/npu_urma/` 与 `tent/src/transport/npu_urma/`，一一对应）

| 文件 | 说明 |
|---|---|
| `hcomm_adapter.{h,cpp}` | 唯一原生边界（薄适配层）。6 组接口：endpoint / 本地内存注册 / 通道 / 数据面 / limits / 运行时。内部只做令牌 FIFO + drain 聚合、channel 生命周期表、错误归一化、mock 注入点 |
| `driver_probe.{h,cpp}` | 自研端点发现：device 侧走 ACL + DCMI（EID 列表、spod/server/mainboard）+ DSMI `62/3`；host 侧解析 `urma_admin show`。全部 dlopen + 符号回退链 + 缺符号降级 |
| `context.{h,cpp}` | 一个 hcomm endpoint；失败 epoch 与恢复冷却 |
| `completion.{h,cpp}` | 每 worker 的 channel 分片与 drain 调度（替代 UB 的 jfc） |
| `endpoint.{h,cpp}` | 一代不可复用的 channel 集合；角色由 NIC 路径字典序确定性推导；`connect()` 创建通道并轮询状态机至整批 READY |
| `endpoint_store.{h,cpp}` | generation 感知缓存 + 失败隔离冷却 + 析构泄漏兜底 |
| `buffers.{h,cpp}` | 本地 `HcommMemReg`（DEVICE/HOST）+ range→handle；**不做远端 import**（远端内存由 hcomm 握手交换） |
| `slice.h` / `quota.{h,cpp}` / `rail_monitor.{h,cpp}` | 由 UB 复制改写（命名空间与符号重命名为 `npu_urma`） |
| `workers.{h,cpp}` | 每 worker 独占 channel，同线程 post + drain；超时先 fence 再判定 |
| `params.h` / `device_selection.h` / `topology_attrs.{h,cpp}` | 配置（`transports/npu_urma/*`）、设备排序、拓扑属性与设备元数据编解码 |
| `npu_urma_transport.{h,cpp}` | `Transport` 实现：install/uninstall、批次、提交、内存注册、握手回调（含被动侧） |
| `CMakeLists.txt` | `USE_NPU_URMA` / `USE_NPU_URMA_MOCK`，`HCOMM_INCLUDE_DIR` / `HCOMM_LIBRARY` 可选 |

**集成点改动**：`common/types.h`（`TransportType::NPU_URMA`）、`runtime/topology.h`（`NIC_NPU_URMA = 4`）、`rpc/rpc.h`（`BootstrapNpuUrma`）、`runtime/control_plane.{h,cpp}`（`NpuUrmaBootstrapDesc` + 回调 + RPC）、`runtime/topology.cpp`（发现分支）、`runtime/transport_loader.cpp`、`src/transport/CMakeLists.txt`、`src/CMakeLists.txt`、`mooncake-common/common.cmake`、`tests/CMakeLists.txt`。

**测试**：`tests/npu_urma_mock/loopback_hcomm_adapter.{h,cpp}`（回环适配层 + 故障注入环境变量）、`tests/npu_urma_loopback_engine_test.cpp`（双引擎 WRITE/READ、无 hint、越界目标）。

## 2. 关键实现决策

1. **数据面**：`thread = 0`，`HcommWriteNbiOnThread` / `HcommReadNbiOnThread`；不自行拆分（hcomm 通道内部已按设备上限切片）；不使用 `HcommBatchTransferOnThread`（host 内置通道 `NOT_SUPPORT`）与 notify（URMA host 通道 `NOT_SUPPORT`）。
2. **完成模型**：整通道阻塞 `HcommChannelDrainOnThread`，令牌按“channel + 提交顺序”匹配；`drain_batch` 控制累积量。
3. **并发**：同一 `ChannelHandle` 不可并发 → 每 worker 独占一组 channel，post 与 drain 同线程；`worker_count` 不得超过 `channel_per_endpoint`（参数校验）。
4. **内存**：`exchangeAllMems` 恒为 true（内置通道 `memFromDescAllowed=false`）；本地注册必须先于建链；缓冲区集合变化时 retire 全部端点并 bump generation。
5. **握手**：两端交换 `EndpointDesc` + `role` + `listen_port` + `channel_name`（不含 memDesc）；`channelName` 由排序后的路径对确定性生成，保证两端一致；被动侧按 NIC 路径建端点并复用。
6. **fence 与泄漏兜底**：超时/停机先 `fence`（`HcommChannelFenceOnThread`）→ drain → destroy；fence 失败保留全部原生资源并返回错误；析构路径失败时把句柄移入进程级泄漏容器，宁可泄漏也不 DMA-after-free。
7. **发现失败语义**：单项缺失 → 跳过该条边 + WARN；设备数为 0 → install 失败。

## 3. 与原计划的偏差

- **取消独立完成线程**：因“同一 ChannelHandle 不可并发”，改为每 worker 自持 channel 并同线程 post+drain；`completion_thread_count` 参数随之取消（`completion.{h,cpp}` 变为 per-worker 分片与 drain 调度）。
- **未改 `transport_selector.cpp`**：设备内存能力已由 `caps`（`gpu_to_*` / `dram_to_*`）表达，无需额外特判；如需强制 staging 再补。
- **适配层不含 export/import**（远端内存由 hcomm 握手交换），与设计文档 5.3/5.4 的薄接口一致。

## 4. 已执行的静态自检（未编译、未运行）

- 新增 31 个文件（15 个头 + 13 个实现 + 2 个测试 + CMakeLists），其中 29 个 `.h`/`.cpp` 做了花括号/圆括号配对检查：全部平衡。
- `tent/...` 包含路径全部可解析。
- 原生符号边界：`Hcomm*` API 仅出现在 `hcomm_adapter.cpp`（`context.h` 注释提及一次）；`dcmiv2_*` / `dsmi_*` / `urma_admin` / `aclrtGet*` 仅出现在 `driver_probe.cpp`。
- 复制改写的 `slice.h` / `quota` / `rail_monitor` 中无残留 `Ub*` 符号或 `tent::ub` 命名空间。
- 集成点枚举与字符串映射成对（`NPU_URMA` ↔ `"npu_urma"`、`NIC_NPU_URMA`、`BootstrapNpuUrma` 注册与调用）。

## 5. 未验证 / 真机首验清单

本机为 Windows，无 NPU、hcomm、ACL 运行环境，TENT 为 Linux-only，**本次未编译、未运行任何测试**。以下必须在 950/960 真机验证：

1. UB_CTP host 通道的 NBI 单边读写是否可用（文档称仅 RoCE，代码无协议分支）。
2. 建链后新增注册内存是否对已有 channel 可见（决定是否必须 retire 重建）。
3. `HcommChannelGetStatus` 轮询间隔、失败细分码；SERVER 监听端口与通信域端口范围是否冲突。
4. `HcommEndpointGetListenPort` 在 host endpoint 上的返回值；`exchangeAllMems` 的暴露面（install 已打 WARN）。
5. EID byte6 解码规则（PG / die / port）与 scale-out 掩码是否与硬件一致。
6. `dcmiv2_*` / `dsmi 62/3` 的实际签名与结构体布局（本实现按 hixl/hcomm 的用法手写，需与驱动核对）。
7. 取消语义：host 数据面 `thread=0`，`HcommThreadAbort` 不适用，取消仅能阻止未提交部分。

## 5.1 真机首验进展（2026-12-15）

探针：`CRDloghorizon/traebackup` 仓库的 `npu_urma_firstcheck/`（`hcomm_probe.cpp` + `run_firstcheck.sh`），独立于 TENT 编译运行。

已确认：

- 机器上 CANN 9.3.0 目录下的 hcomm 头文件属于 **9.2.0 世代**（缺 `HcommThreadAbort`、`hcomm_exception.h`、`HcommMemHostMap2Dev/UnmapFromDev` 与异常回调）；后端用到的接口、枚举值、结构体字段两版完全一致，**无需改代码**。
- hcomm 头经 `securec.h` 内联引入 `memset_s`，由 `libc_sec.so` 提供 → 真实适配层必须链接 `libc_sec`（`tent_xport_npu_urma` 已加 `find_library(c_sec)`）。
- **hcomm 不支持同卡同 EID 的自回环建链** → 两端必须是不同 endpoint（两张卡或两台机器）；后端 `NpuUrmaEndpoint::connect()` 已显式拒绝“远端 endpoint == 本地 endpoint”。
- `env` / `eid` 场景通过：ACL 设备枚举、DCMI EID 列表、DSMI `62/3` UB 设备名、`urma_admin show` 解析均正常 → `driver_probe` 的函数签名与结构体布局假设在真机成立。

待验证：ITEM1（NBI 单边读写是否完成，**阻塞项**）、ITEM2（建链后新增注册内存是否可见）、ITEM3（握手耗时与端口冲突）、ITEM4（listen port 与 `exchangeAllMems` 暴露面）。

探针健壮性：SIGALRM 看门狗（`PROBE_WATCHDOG_SEC`，默认 180s）、OOB 套接字 60s 超时、每个可能阻塞调用前的 `-> 调用名` 进度标记、服务端“先监听再慢活”+ 客户端重试 60s、驱动脚本外层 `timeout`（`PROBE_TIMEOUT_SEC`，默认 240s）。

## 6. 构建与测试（Linux）

```bash
# 先 source CANN 的 set_env.sh；USE_NPU_URMA 会自动从 ASCEND_HOME_PATH /
# ASCEND_TOOLKIT_HOME / ASCEND_OPP_PATH 等环境变量定位 hcomm 头与库
source /path/to/cann/set_env.sh
cmake -DUSE_NPU_URMA=ON ...
# 需要显式指定时仍可覆盖
cmake -DUSE_NPU_URMA=ON -DHCOMM_INCLUDE_DIR=/path/to/hcomm/include \
      -DHCOMM_LIBRARY=/path/to/libhcomm.so ...
# 无硬件自测
cmake -DUSE_NPU_URMA=ON -DUSE_NPU_URMA_MOCK=ON ...
ctest -R tent_npu_urma_loopback_engine_test   # 需 MC_TENT_NPU_URMA_MOCK=1（已由 CMake 设置）
```

故障注入：`MC_TENT_NPU_URMA_MOCK_FAIL_POST` / `_FAIL_DRAIN` / `_FAIL_FENCE` / `_FAIL_DESTROY` / `_FAIL_HANDSHAKE`。
