# NPU URMA 与 Ascend Direct Perf 编译、安装及运行 Handoff

日期：2026-12-30

## 1. 范围

本文档用于在 Ascend Linux 真机上构建并运行以下两个 Mooncake 示例：

- `transfer_engine_npu_urma_perf`：TENT NPU URMA，基于 hcomm UB CTP 和自定义 AICPU kernel。
- `transfer_engine_ascend_direct_perf`：Ascend Direct，支持 Classic ADXL 和 TENT HIXL 两种运行方式。

示例约定：

| 项目 | 取值 |
|---|---|
| Mooncake 源码 | `/path/to/Mooncake` |
| CANN | `/path/to/CANN/cann-9.3.0` |
| 构建目录 | `build-npu-urma` |
| Initiator | NPU 6 |
| Target | NPU 7 |
| 默认测试方向 | Initiator Device 写往 Target Device（D2D） |
| 控制面地址 | 同机示例使用 `127.0.0.1`；跨机时替换为实际 IP |

注意：NPU URMA D2D 不支持同卡、同 EID 自回环，两端必须使用不同 NPU endpoint。两个进程需要同时运行，先启动 Target，再启动 Initiator。

## 2. 环境准备

在每个用于编译或运行的 shell 中执行：

```bash
cd /path/to/Mooncake
source /path/to/CANN/cann-9.3.0/set_env.sh
```

检查：

```bash
echo "$ASCEND_HOME_PATH"
which cmake
which ninja
```

要求：

- `ASCEND_HOME_PATH` 指向本次使用的 CANN 包。
- CANN 包提供 ACL、hcomm、ADXL/HIXL 头文件和运行库。
- 构建与运行使用同一个 CANN 环境和兼容的驱动环境。
- 如果 Target 和 Initiator 使用两份独立源码，两边都需要同步代码并分别构建。

## 3. 普通版构建

### 3.1 从头配置

如需真正从头构建，先备份旧目录，避免复用 ASan 或其他配置的 CMake 缓存：

```bash
cd /path/to/Mooncake
mv build-npu-urma "build-npu-urma.backup.$(date +%Y%m%d-%H%M%S)"
```

配置两个示例共用的构建目录：

```bash
cmake -S . -B build-npu-urma -G Ninja \
  -DCMAKE_TLS_VERIFY=OFF \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DENABLE_ASAN=OFF \
  -DUSE_TENT=ON \
  -DUSE_ASCEND_DIRECT=ON \
  -DUSE_NPU_URMA=ON \
  -DUSE_NPU_URMA_MOCK=OFF \
  -DBUILD_EXAMPLES=ON \
  -DBUILD_UNIT_TESTS=OFF \
  -DBUILD_BENCHMARK=OFF
```

关键选项：

- `ENABLE_ASAN=OFF`：普通版，不链接 ASan。
- `USE_TENT=ON`：构建 TENT。
- `USE_NPU_URMA=ON`：构建真实 NPU URMA/hcomm 后端。
- `USE_NPU_URMA_MOCK=OFF`：禁止使用 mock 替代真实硬件路径。
- `USE_ASCEND_DIRECT=ON`：构建 Ascend Direct，同时提供 NPU URMA 所需的 Ascend Platform。
- `BUILD_EXAMPLES=ON`：生成两个 perf 可执行文件。

### 3.2 编译两个示例及 AICPU package

```bash
ninja -C build-npu-urma -j"$(nproc)" \
  transfer_engine_npu_urma_perf \
  tent_npu_urma_aicpu_package \
  transfer_engine_ascend_direct_perf
```

只修改 host 侧代码后的增量编译也使用同一条命令，不需要重新配置。

产物：

```bash
build-npu-urma/mooncake-transfer-engine/example/transfer_engine_npu_urma_perf
build-npu-urma/mooncake-transfer-engine/example/transfer_engine_ascend_direct_perf
build-npu-urma/mooncake-transfer-engine/tent/src/transport/npu_urma/tent_npu_urma_aicpu.tar.gz
build-npu-urma/mooncake-transfer-engine/tent/src/transport/npu_urma/tent_npu_urma_aicpu_kernel.json
```

确认普通版没有链接 ASan，以下命令预期无输出：

```bash
ldd build-npu-urma/mooncake-transfer-engine/example/transfer_engine_npu_urma_perf | grep -i asan
ldd build-npu-urma/mooncake-transfer-engine/example/transfer_engine_ascend_direct_perf | grep -i asan
```

## 4. 部署 NPU URMA AICPU package

Ascend Direct 不需要这个自定义 AICPU package；只有 NPU URMA 需要。

如果当前 CANN 的 `opp/built-in` 已经安装过相同 kernel package 和 JSON，且本次只修改 host 侧代码，可以跳过本节。首次部署、device kernel/JSON 变化或 device 报找不到 `.so` 时，执行：

```bash
cd /path/to/Mooncake
source /path/to/CANN/cann-9.3.0/set_env.sh

cmake -DCMAKE_TLS_VERIFY=OFF -P \
  build-npu-urma/mooncake-transfer-engine/tent/src/transport/npu_urma/cmake_install.cmake
```

该子目录安装脚本只部署 NPU URMA 所需内容：

- `tent_npu_urma_aicpu.tar.gz` 安装到 CANN `opp/built-in/op_impl/aicpu/kernel/`。
- `tent_npu_urma_aicpu_kernel.json` 安装到 CANN `opp/built-in/op_impl/aicpu/config/`。
- 在 CANN `conf/ascend_package_load.ini` 中幂等注册 package。

运行用户必须能写 CANN 的 `opp` 和 `conf` 目录。不要在只构建部分目标后直接执行顶层 `cmake --install build-npu-urma`，否则可能因其他未构建目标报 `file INSTALL cannot find ...`。

安装后重新加载环境，并重启 Target/Initiator 旧进程：

```bash
source /path/to/CANN/cann-9.3.0/set_env.sh
```

## 5. 运行 NPU URMA perf

设置：

```bash
cd /path/to/Mooncake
source /path/to/CANN/cann-9.3.0/set_env.sh
BIN=build-npu-urma/mooncake-transfer-engine/example/transfer_engine_npu_urma_perf
```

### 5.1 D2D：NPU 6 写往 NPU 7

终端 1，先启动 Target（device 7）：

```bash
$BIN \
  --metadata_server=P2PHANDSHAKE \
  --local_server_name=127.0.0.1:12345 \
  --mode=target \
  --device_logicid=7 \
  --operation=write \
  --block_size=16384 \
  --batch_size=32 \
  --block_iteration=10 \
  --slice_size=65536
```

等待出现 `Target ready`，其中会打印 Target 发布的 segment 名称。

终端 2，启动 Initiator（device 6）：

```bash
$BIN \
  --metadata_server=P2PHANDSHAKE \
  --local_server_name=127.0.0.1:12346 \
  --mode=initiator \
  --device_logicid=6 \
  --operation=write \
  --block_size=16384 \
  --batch_size=32 \
  --block_iteration=10 \
  --slice_size=65536 \
  --segment_id=127.0.0.1:12345
```

跨机运行时：

- 两个 `127.0.0.1` 不能照搬。
- Target 使用本机控制面 IP。
- Initiator 的 `--local_server_name` 使用 Initiator 本机地址。
- `--segment_id` 使用 Target 的实际地址和 RPC 端口，并保证网络与端口可达。

只做快速冒烟时，可将两侧都改为 `--block_iteration=1`。默认 `block_iteration=10` 会逐轮倍增 block size，并预留全部轮次缓冲区，内存占用明显增加。

### 5.2 D2H：NPU 6 写往 Target Host DRAM

Target 在上一条命令基础上增加：

```bash
--target_host_mem=true
```

Initiator 命令保持不变。Host target 仍需要有效的 `--device_logicid` 用于 ACL/HCOMM 上下文。

### 5.3 验证点与退出

Initiator 每轮应打印：

```text
Test completed: duration ...
```

正常结束时检查：

- 所有 `post_return` 均为 `posted=1 data.status=OK`。
- 没有 `post_failed`、握手超时或 `getTransferStatus FAILED`。
- `NPU URMA transport cleanup phase=complete`。
- `NPU URMA perf cleanup phase=complete`。
- Initiator 返回码为 `0`，可用 `echo $?` 检查。

Initiator 完成后，在 Target 终端按 Ctrl+C，等待 Target 清理退出。

如果当前源码包含“跳过显式 `aclrtBinaryUnLoad`”的对照验证，退出日志应为：

```text
NPU URMA AICPU kernel binary explicit unload skipped: ...
```

这种实验代码不会再打印 `kernel binary unloaded ... ret=0`，不要据此误判为遗漏清理。

## 6. 运行 Ascend Direct perf

设置：

```bash
cd /path/to/Mooncake
source /path/to/CANN/cann-9.3.0/set_env.sh
ADBIN=build-npu-urma/mooncake-transfer-engine/example/transfer_engine_ascend_direct_perf
```

Ascend Direct 示例使用 `mooncake::TransferEngine`：

- 不设置 `MC_USE_TENT` 时走 Classic ADXL。
- 设置 `MC_USE_TENT=1` 时走 TENT HIXL，要求 CANN/HIXL 9.2.0 或更新版本。

### 6.1 Classic ADXL 运行方式

在两个 shell 中都清理 TENT 兼容开关：

```bash
unset MC_USE_TENT MC_USE_TEV1
```

终端 1，启动 Target：

```bash
$ADBIN \
  --metadata_server=P2PHANDSHAKE \
  --local_server_name=127.0.0.1:12345 \
  --protocol=ascend_direct \
  --mode=target \
  --device_logicid=7 \
  --operation=write \
  --block_size=16384 \
  --batch_size=32 \
  --block_iteration=10
```

记录 Target 日志中的实际 RPC 监听地址，例如：

```text
Transfer Engine RPC using ... listening on 127.0.0.1:<actual_port>
```

终端 2，启动 Initiator：

```bash
$ADBIN \
  --metadata_server=P2PHANDSHAKE \
  --local_server_name=127.0.0.1:12346 \
  --protocol=ascend_direct \
  --mode=initiator \
  --device_logicid=6 \
  --operation=write \
  --block_size=16384 \
  --batch_size=32 \
  --block_iteration=10 \
  --segment_id=127.0.0.1:<actual_port>
```

如果 Target 实际端口就是 `12345`，则使用 `--segment_id=127.0.0.1:12345`。跨机时使用 Target 的实际 IP，不使用 loopback。

Classic 默认使用同步传输。需要异步 ADXL 时，在 Initiator 环境设置：

```bash
export MC_ASCEND_USE_ASYNC_TRANSFER=1
```

### 6.2 TENT HIXL 运行方式

在两个 shell 中执行：

```bash
export MC_USE_TENT=1
```

Target 和 Initiator 参数与 Classic 相同。TENT 使用 HIXL AutoConnect，并默认使用异步传输，不需要再设置 `MC_ASCEND_USE_ASYNC_TRANSFER`。

TENT HIXL 要求 CANN/HIXL 9.2.0 或更新版本；更老版本应使用 Classic 路径。

### 6.3 Host target 与验证点

Ascend Direct 同样支持 Target Host DRAM，只需在 Target 命令中增加：

```bash
--target_host_mem=true
```

Initiator 预期看到：

```text
open segment suc.
get segment desc suc.
Test completed: duration ...
```

Initiator 完成后返回；Target 按 Ctrl+C 退出。默认 `block_iteration=10` 的内存注意事项与 NPU URMA 相同，快速验证可改为 `1`。

## 7. 可选：构建 ASan 对照版

ASan 对照版应使用独立目录，避免污染普通版缓存：

```bash
cd /path/to/Mooncake
source /path/to/CANN/cann-9.3.0/set_env.sh

cmake -S . -B build-asan -G Ninja \
  -DCMAKE_TLS_VERIFY=OFF \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DENABLE_ASAN=ON \
  -DUSE_TENT=ON \
  -DUSE_ASCEND_DIRECT=ON \
  -DUSE_NPU_URMA=ON \
  -DUSE_NPU_URMA_MOCK=OFF \
  -DBUILD_EXAMPLES=ON \
  -DBUILD_UNIT_TESTS=OFF \
  -DBUILD_BENCHMARK=OFF

ninja -C build-asan -j"$(nproc)" \
  transfer_engine_npu_urma_perf \
  tent_npu_urma_aicpu_package \
  transfer_engine_ascend_direct_perf
```

运行时将 `BIN` 或 `ADBIN` 改为 `build-asan/...` 下的对应路径。

进行普通版/ASan 对照时，两边必须使用同一份源码和相同构建目标。ASan 零报错只说明本次运行没有检测到其覆盖范围内的错误，不能单独证明未插桩 CANN/HCOMM 库、DMA 或数据竞争完全没有问题。

## 8. 常见故障处理

### 8.1 `No usable NPU URMA endpoint`

检查：

- 是否已 `source` 正确的 `set_env.sh`。
- Initiator/Target 的 `--device_logicid` 是否正确。
- 两端是否使用不同 NPU endpoint。
- 驱动拓扑、EID 和 UB 设备信息是否可见。

### 8.2 `open so failed`、`ACL_ERROR_RT_AICPU_EXCEPTION` 或 `rc=507018`

优先检查 AICPU package 部署，而不是先判断为数据面问题：

- tar 内是否采用 `aicpu_kernels_device/<kernel_library>.so` 布局。
- package/JSON 是否安装到当前 CANN 的 `opp/built-in`。
- `ascend_package_load.ini` 是否已注册且没有重复条目。
- 安装后是否重新 `source set_env.sh` 并重启进程。
- 同时检查 CANN plog 中的真实 device 错误。

### 8.3 建链一直显示 `native_states=1,1,...`

检查：

- Target 是否先启动，Initiator 是否随后运行；握手需要两端并发推进。
- `--segment_id` 是否等于 Target 实际发布的 RPC 地址。
- 两端的 CANN、device ID 和端口是否正确。
- 是否误用同卡、同 EID 自回环。

### 8.4 构建目录或生成器报错

从头排查时使用新的构建目录，或先备份旧目录。不要混用 ASan/普通版缓存，也不要把 `-D` 配置参数拼到 Ninja 命令中。

### 8.5 退出阶段 `corrupted size vs. prev_size`

先保存：

- Initiator/Target 完整日志。
- CANN plog。
- core 及 `thread apply all bt full` 堆栈。
- 普通版和 ASan 版各自的精确源码 revision、构建选项和运行参数。

堆错误在退出时被发现，不等于损坏就发生在退出阶段。不要盲目追加 `aclFinalize()` 或重复销毁 ACL context；应先完成同源码的普通版/ASan 及 binary load/unload 对照实验。

## 9. 交接检查清单

- [ ] 两端源码 revision 一致。
- [ ] 普通版 `ENABLE_ASAN=OFF`，`ldd | grep asan` 无输出。
- [ ] 两个 perf 目标均构建成功。
- [ ] NPU URMA AICPU package 和 JSON 已按当前 CANN 环境部署。
- [ ] 已重新 `source set_env.sh`，旧进程已退出。
- [ ] Target 先启动，Initiator 后启动。
- [ ] `--segment_id` 与 Target 实际 RPC 地址一致。
- [ ] 已保存完整日志、返回码和必要的 core/plog。
