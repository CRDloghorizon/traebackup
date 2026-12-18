# 跨机 UB_RTP D2rD 通信 Benchmark 测试指导（C++）

本文档用于指导使用 HIXL 自带的 C++ 通信基准 `hixl_comm_bench`，测试**跨机（双机）UB_RTP 协议 D2rD** 的带宽，覆盖：

- 不同 block size
- 同步传输 / 异步传输
- 单 worker 场景（`async_batch_num=1`，`multi_channel.num_workers=1`）

---

## 1. 测试目标与方向说明

方向名以 **Initiator 视角** 命名，格式为「源 → 远程目标」：

| 方向 | Initiator 本地 | Target 远端 | 操作 | 含义 |
| --- | --- | --- | --- | --- |
| **D2rD** | device | device | write | 本机 Device 写往对端 Device |

因此 D2rD 的 C++ 参数固定为：

- Target：`--memory=device`
- Initiator：`--memory=device --remote_memory=device --op=write`
- 两侧：`--transport=ub_rtp`

> UB_RTP 仅支持 A5（Ascend 950PR / Ascend 950DT），跨机场景使用双机模式。

---

## 2. 环境要求

| 项目 | 要求 |
| --- | --- |
| 芯片 | Ascend 950PR / Ascend 950DT（A5） |
| CANN | 源码构建 >= 9.1.0；本文档使用 CANN 9.2.0（满足要求） |
| HDK | 建议 >= 26.2.RC1.B082（UB_RTP 自动生成 LocalCommRes 场景） |
| LCNE（灵衢） | 自动生成 LocalCommRes 时需 >= UBM_2.0.0.B011；手工传 `LocalCommRes` 可不依赖 |
| 编译依赖 | GCC 7.3.x–14.2.x、CMake >= 3.16、Python 3.9–3.14、bash >= 5.1.16 等 |
| 网络 | 两台机器控制面 IP 互通；开放端口 16000、16001、26000（见第 6 节） |

两台机器（Target 机、Initiator 机）都需要准备源码和编译产物。

### 加载 CANN 环境

```bash
# 按实际安装路径二选一
source /usr/local/Ascend/cann/set_env.sh
# source /usr/local/Ascend/ascend-toolkit/set_env.sh
```

确认环境变量已生效（例如 `echo $ASCEND_HOME_PATH`）。

---

## 3. 下载源码

```bash
git clone https://gitcode.com/cann/hixl.git
cd hixl
```

> 若环境无法联网：在可联网环境进入项目主页下载 ZIP 或克隆后上传/解压到目标机器，再进入解压后的 `hixl` 目录。
>
> GitCode 使用 HTTPS 时需配置个人访问令牌代替登录密码。

---

## 4. 编译 C++ Benchmark

在**仓库根目录**执行：

```bash
source /usr/local/Ascend/cann/set_env.sh
bash build.sh --examples
```

说明：

- `--examples` 会同时编译示例和 benchmark。
- 可选 `-j<N>` 指定并行编译线程数，例如 `bash build.sh --examples -j16`。
- 编译产物路径：

```bash
build/benchmarks/comm_benchmark/hixl_comm_bench
```

- 验证可执行文件存在（无参数运行会打印 usage）：

```bash
ls -l build/benchmarks/comm_benchmark/hixl_comm_bench
./build/benchmarks/comm_benchmark/hixl_comm_bench --help
```

> 若 `build.sh` 失败，先检查 CANN 环境变量是否加载、第三方依赖是否齐全（构建失败时输出 `build failed.`）。

---

## 5. 关键参数说明

| 参数 | 说明 | 本次测试取值 |
| --- | --- | --- |
| `--role` | 角色：`target` / `initiator` | 按机器角色 |
| `--device_id` | 设备 ID | `0`（按实际卡号修改） |
| `--local_engine` | 本机 HIXL endpoint `host:port` | Target `TARGET_IP:16000`；Initiator `INITIATOR_IP:16001` |
| `--remote_engine` | Initiator 指向的 Target endpoint | `TARGET_IP:16000` |
| `--memory` | 本端 buffer 类型 | Target `device`；Initiator `device` |
| `--remote_memory` | 远端 buffer 类型（仅 Initiator） | `device` |
| `--op` | 操作（仅 Initiator） | `write` |
| `--transport` | 传输协议 | `ub_rtp` |
| `--transfer_size` | 每个 block-size 档位的总传输量 | `128M` |
| `--buffer_size` | 分配/注册 buffer 大小，需 >= `transfer_size` | `1G` |
| `--block_sizes` | block 列表或 2 倍递增范围 | `16K:2M` 或 `4K,64K,1M,4M` |
| `--loops` | 完整 block 阶梯重复次数 | `5`（binary 默认 1，建议 >1 看稳态） |
| `--use_async` | 是否异步传输 | 同步 `false`；异步 `true` |
| `--async_batch_num` | 每步并发提交的异步请求数 | `1`（单请求 / 单 worker） |
| `--output_dir` | CSV / JSONL 输出目录 | 按用例区分，如 `output/sync` |
| `-H` | 传给 HIXL `Initialize()` 的选项 | 见下方单 worker 固定项 |
| `--peer_count` | Target 等待的 initiator 数 | `1` |
| `--peer_wait_s` | Target 等待连接超时（秒） | `30` |

约束：

- `block_size <= transfer_size`，且 `transfer_size % block_size == 0`。
- `buffer_size >= transfer_size`。
- 异步 `async_batch_num=1` 时无额外拆分约束；若 >1，需满足 `transfer_size % async_batch_num == 0` 且 `(transfer_size / async_batch_num) % block_size == 0`。

### 单 worker 说明

- `--async_batch_num=1`：每一步只提交 1 个 `TransferAsync` 请求（请求内包含 `transfer_size / block_size` 个描述符），然后轮询等待完成。
- `multi_channel.num_workers` 默认就是 `1`（关闭多通道）。为确保单 worker，可在两侧显式传入：

```bash
-H 'GlobalResourceConfig={"comm_resource_config.protocol_desc":["ub_rtp:device"],"comm_resource_config.multi_channel.num_workers":1}'
```

> 注意：一旦显式传入 `GlobalResourceConfig`，benchmark 不再自动注入默认的 `protocol_desc`，因此 JSON 中必须同时包含 `"comm_resource_config.protocol_desc":["ub_rtp:device"]`。

---

## 6. 测试用例矩阵

固定参数：`direction=D2rD`、`transport=ub_rtp`、`transfer_size=128M`、`buffer_size=1G`、`loops=5`、单 worker。

| 用例 | 传输模式 | block_sizes | 关键参数 | 输出目录 |
| --- | --- | --- | --- | --- |
| S1 | 同步 | `16K:2M`（16K/32K/64K/128K/256K/512K/1M/2M） | `--use_async=false` | `output/sync_16K_2M` |
| A1 | 异步 | `16K:2M`（同上） | `--use_async=true --async_batch_num=1` | `output/async_16K_2M` |
| S2 | 同步 | `4K,64K,1M,4M` | `--use_async=false` | `output/sync_custom` |
| A2 | 异步 | `4K,64K,1M,4M` | `--use_async=true --async_batch_num=1` | `output/async_custom` |

### 端口与网络

- Target HIXL 端口：`16000`
- Initiator HIXL 端口：`16001`
- Peer TCP 协调端口：由各 engine 端口自动派生（+10000 或 -10000）；Target `16000` 对应协调端口 `26000`
- 确保两台机器之间开放上述端口（或关闭防火墙）

---

## 7. 运行命令

**执行顺序：每台机器先启动 Target，再启动 Initiator。** 每个用例跑完后需重新启动两侧。

变量约定（按实际环境替换）：

```bash
TARGET_IP=<Target 机 IP>
INITIATOR_IP=<Initiator 机 IP>
```

### 7.1 同步传输（用例 S1，block_sizes=16K:2M）

**Target 机：**

```bash
cd hixl
./build/benchmarks/comm_benchmark/hixl_comm_bench \
  --role=target --device_id=0 \
  --local_engine=${TARGET_IP}:16000 \
  --memory=device --peer_count=1 --peer_wait_s=30 \
  --transport=ub_rtp \
  -H 'GlobalResourceConfig={"comm_resource_config.protocol_desc":["ub_rtp:device"],"comm_resource_config.multi_channel.num_workers":1}'
```

**Initiator 机：**

```bash
cd hixl
./build/benchmarks/comm_benchmark/hixl_comm_bench \
  --role=initiator --device_id=0 \
  --local_engine=${INITIATOR_IP}:16001 \
  --remote_engine=${TARGET_IP}:16000 \
  --memory=device --remote_memory=device --op=write \
  --transport=ub_rtp \
  --transfer_size=128M --buffer_size=1G \
  --block_sizes=16K:2M --loops=5 \
  --use_async=false \
  --output_dir=output/sync_16K_2M \
  -H 'GlobalResourceConfig={"comm_resource_config.protocol_desc":["ub_rtp:device"],"comm_resource_config.multi_channel.num_workers":1}'
```

### 7.2 异步传输单 worker（用例 A1，block_sizes=16K:2M）

**Target 机：** 与 7.1 完全相同（Target 侧不区分同步/异步）。

**Initiator 机：**

```bash
cd hixl
./build/benchmarks/comm_benchmark/hixl_comm_bench \
  --role=initiator --device_id=0 \
  --local_engine=${INITIATOR_IP}:16001 \
  --remote_engine=${TARGET_IP}:16000 \
  --memory=device --remote_memory=device --op=write \
  --transport=ub_rtp \
  --transfer_size=128M --buffer_size=1G \
  --block_sizes=16K:2M --loops=5 \
  --use_async=true --async_batch_num=1 \
  --output_dir=output/async_16K_2M \
  -H 'GlobalResourceConfig={"comm_resource_config.protocol_desc":["ub_rtp:device"],"comm_resource_config.multi_channel.num_workers":1}'
```

### 7.3 自定义 block size（用例 S2 / A2）

在 7.1 / 7.2 的基础上，仅修改 Initiator 的：

- `--block_sizes=4K,64K,1M,4M`
- `--output_dir=output/sync_custom`（同步）或 `output/async_custom`（异步）

其余参数不变。同步用例保持 `--use_async=false`；异步用例保持 `--use_async=true --async_batch_num=1`。

---

## 8. 结果输出与判定

### 8.1 日志关键字

- 同步成功日志：

```text
Transfer success, loop 1/5, step 0, block size: 16K, transfer num: 8192, time cost: ... us, throughput: ... GB/s
```

- 异步成功日志（单 worker 时 `batch_num: 1`）：

```text
Async transfer success, loop 1/5, step 0, block size: 16K, trans_num: 8192, batch_num: 1, total: ... us (submit: ..., wait: ...), ... GB/s
```

确认以下信息符合预期：

- `transport=ub_rtp`、`direction=D2rD`
- Initiator `memory=device`、`remote_memory=device`、`op=write`
- 异步日志中 `batch_num: 1`
- 每个 block size 都有对应的带宽记录

### 8.2 CSV / JSONL

结果由 Initiator 写入 `--output_dir` 指定的目录：

```text
output/sync_16K_2M/comm_result_<pid>.csv
output/sync_16K_2M/comm_result_<pid>.jsonl
```

CSV 关键字段：

- `transport=ub_rtp`
- `direction=D2rD`
- `initiator_memory=device`、`target_memory=device`
- `block_size`：每个档位一行
- `batch_size`：异步时等于 `async_batch_num`（单 worker 为 1），同步时为 1
- `bandwidth_gbps`：带宽（十进制 GB/s，1 GB = 10^9 字节）

### 8.3 参考值

A5 平台 UB_RTP D2D 代表带宽约 43–45 GB/s（仅作量级参考，实际以环境为准）。

### 8.4 正确性校验说明

- 默认 `consistency=not_checked`。
- `--data_verify=true` 当前仅校验 **read** 方向的数据；D2rD 是 write，不会做数据校验。
- 如需做正确性验证，可另测 `rD2D`（`--op=read`），并在 Target 和 Initiator 两侧都加 `--data_verify=true`。校验位于计时窗口外，建议与性能测试分开执行。

---

## 9. 注意事项

1. `run_comm_benchmark.py` 启动器未暴露 `--use_async` / `--async_batch_num`，异步测试需直接运行 `hixl_comm_bench`。
2. binary 默认值：`loops=1`；未指定 `--block_sizes` 时等于 `--transfer_size`。本文档已显式指定 `--loops=5` 和 `--block_sizes`。
3. 每个用例需重新启动 Target 和 Initiator；两侧的 `transport`、`transfer_size`、`buffer_size`、`block_sizes`、`loops`、`-H` 等配置需保持一致。
4. 默认 HIXL 端口 `16000`；如被占用，两侧同步修改端口：Target 的 `--local_engine` 端口、Initiator 的 `--local_engine` 端口和 `--remote_engine` 端口，并保证 Initiator 的 `--remote_engine` 指向 Target 的 `--local_engine`（协调端口按 ±10000 自动派生）。
5. 若 `ub_rtp:device` 自动生成 LocalCommRes 失败，可改为手工传入本机真实配置：

```bash
-H 'LocalCommRes={"version":"1.3","net_instance_id":"<真实值>","endpoint_list":[{"protocol":"ub_rtp","comm_id":"<真实EID>","placement":"device"}]}'
```

> 上述 JSON 中的值仅为格式示例，必须替换为当前环境实际查询到的值。
