# MoonEP 实现分析（代码索引 + 机制解析）

> 分析对象：`m:\commlib\MoonEP`（MoonshotAI，2026）。专家并行通信库，卖点是 **perfect balance**：通过"动态冗余专家"让每个 rank 恒定接收 `S × K` 个 token，与路由倾斜程度无关。
> 本文件夹视角：MoonEP 是继 DeepEP（04 篇）之后的第二个 EP 通信库标杆，单节点 NVLink 路线的极致设计。

---

## 1. 核心思想：把"负载不均"从通信问题转成"权重预取"问题

传统 EP（含 DeepEP）：expert 放置固定 → 热点 rank 收到的 token 多 → 迭代时间被最热 rank 决定（maxvio 越大越慢），且接收 shape 动态变化 → 内存碎片 → 高倾斜下 OOM。

MoonEP 反转思路：

```
token 不动（每 rank 恒定收 S×K，静态 shape），权重动（热点专家复制副本到目标 rank）
```

1. **在线规划**（planning kernel，µs 级）：从当前 router 输出构造性规划——若 rank i 的 token 大量路由到 rank j 的专家，则把这些 expert 的 token 段指向 rank i 的**本地副本槽**，并生成 `experts_to_copy`（要复制的专家清单）
2. **权重预取**（prefetch）：把远端专家权重 TMA 拷到本地 prefetch 槽（`[E+B, H, H']` 的 B 行）
3. **token 直达**：dispatch 把 token 写到远端 rank 的 expert 分组位置（零拷贝，VM group GEMM 按 `cu_seqlens` 消费）
4. **反向**：副本梯度经 reduce buffer 远程读回归约到 home rank

代价与收益：多付规划/预取/展开 kernel 与 B 份权重显存；换来通信量恒定、shape 完全静态、对倾斜免疫。

## 2. 代码库索引

| 文件 | 行数级 | 职责 |
|---|---|---|
| `moonep/api.py` | ~1160 | 唯一入口 `Buffer`：dispatch/prefetch_weight/combine/reduce_grad；comm stream + CUDA event 异步、PDL 开关、zero_copy 契约、资源销毁 |
| `moonep/buffer.py` | ~390 | NVLink 对称内存建立：fabric handle（跨节点）或 POSIX fd + SCM_RIGHTS（unix socket）交换；NVSwitch multicast 视图创建 |
| `moonep/planning.py` | ~1600 | CuTe DSL 规划 kernel（单 cooperative kernel 跑 Phase A/B/C/D）；`MoonEPCommPlan` 数据类（dst/cu_seqlens/experts_to_copy/zero_fill_ranges/remote_stats + dedup 结构） |
| `moonep/dispatch.py` | ~900 | warp 特化 G2S/S2G ring dispatch（cp.async.bulk per-row TMA）；zero-fill warp；dedup builder warps |
| `moonep/dispatch_epilogue.py` | ~350 | 本 shard 重复行展开（primary → duplicates，本地 SM 拷贝） |
| `moonep/combine_prologue.py` | ~350 | 本 shard 重复行 fp32 归约（duplicates → primary，combine 前置） |
| `moonep/combine.py` | ~700 | 3-stage G2S/fp32 ACC/S2G combine：只拉 primary 行，K-sum 回 token-major |
| `moonep/prefetch.py` | ~400 | 持久 warp 特化 2D TMA 权重预取（128×128 tile，warp0 load/warp1 store） |
| `moonep/grad_reduce.py` | ~500 | 5-warp（1 G2S TMA + 4 fp32 ACC）远程梯度归约到 home rank |
| `moonep/inter_rank_sync.py` | ~130 | 单 CTA 跨 rank barrier，规划前对齐 rank 起跑线 |
| `moonep/_common.py` | ~700 | inline PTX 工具箱：cp.async.bulk、cross_rank_barrier、grid_sync、release/acquire 原子、PDL、clock/trap |
| `moonep/constants.py` | 18 | 位编码常量（RANK_BITS=7、KIDX_BITS=7）+ DEDUP_BUILDER_WARPS=4 |
| `csrc/nvl_shared_buffer.cuh` | ~490 | C++ 扩展：cuMemCreate/Map/Import（VMM 对称内存）、multicast create/bind（BindMem） |
| `csrc/bindings.cu` | 小 | pybind11 绑定（`moonep._C`） |
| `benchmarks/bench_vs_deepep.py` | — | 与 DeepEP v2 的通信/端到端对比（H20, EP=8, 扫 maxvio） |
| `tests/` | — | planning/dispatch/combine/e2e/grad_reduce/prefetch 单测 + 参考实现（planning_reference.py） |

技术栈：**CuTe DSL（nvidia-cutlass-dsl 4.4.2，Python 写 kernel + inline PTX）+ 一个小 C++ 扩展（VMM/多播）**，无 NCCL/RDMA 依赖。

## 3. 内存体系

### 3.1 NVLink 对称内存（数据面的物理基础）

`create_nvl_dist_tensor`（[buffer.py](file:///m:/commlib/MoonEP/moonep/buffer.py#L217-L241)）把 R 个 rank 各自 `cuMemCreate` 的 chunk 拼成**一个进程内连续 tensor** `[R × chunk]`：

- 每个远端 chunk 通过 `cuMemImportFromShareableHandle` + `cuMemMap` 映射进本进程 VA → **远端访问 = 普通 NVLink load/store，无任何通信库参与**
- handle 交换双路径：**fabric handle**（uint8[64]，跨节点可用，`MOONEP_MEM_HANDLE_TYPE=auto` 自动选择）或 **POSIX fd**（unix datagram socket + `SCM_RIGHTS`，内核 dup 进接收进程）
- 对齐：chunk 尺寸取 `max(VMM 粒度, multicast 粒度)`，dim0 padding 保证逐 rank chunk 对齐

### 3.2 NVSwitch multicast（控制面广播）

`meta_buf` 额外建 multicast 视图（[buffer.py](file:///m:/commlib/MoonEP/moonep/buffer.py#L277-L335)）：root `cuMulticastCreate` → 广播 handle → 全员 `cuMulticastAddDevice` → barrier → `cuMulticastBindMem`（用 owned handle 而非 BindAddr——后者对 IPC 导入 VA 报 invalid argument）→ barrier。一次 `multimem.st` 硬件扇出写所有 rank 的本地 chunk 同偏移处（rank0 广播 tpe gather 用）。

### 3.3 Buffer 布局

每 rank 两个 NVL 共享 buffer（[api.py `_create_context`](file:///m:/commlib/MoonEP/moonep/api.py#L222-L437)）：

```
hidden_buf: [NvS_padded, H] bf16    —— NvS = S*K + (token_padding-1)*2*E/R（padding 上界）
meta_buf:   每 rank chunk（int32）内分段：
  [weights NvS | tpe gather R*E | planning 输出 | topk0 N4 | ORDER N4 | ORDER0 N4
   | barrier 3 | src_info NvS]      —— 全部按 16B 对齐切分
```

本地 scratch（普通 CUDA tensor）：`grid_sync_bar`（软件 grid barrier 计数器）、`builder_bar`、直方图/打包数组等。两类自复位信号（sentinel 位翻转）初始化一次、永久复用，无需每 launch 清零。

### 3.4 权重/梯度 buffer（框架侧契约）

- 权重：每 projection 一个连续 `[E+B, H, H']`——前 E 行是各 home rank 参数内存的对称映射（**行 0..E-1 本身就是分布式的**），后 B 行是本地 prefetch 槽（进程级全局池，全层共享，显存代价 = B 份专家权重/进程而非/层）
- 梯度：镜像布局 fp32；prefetch 槽梯度落在独立 reduce buffer `[R, B, H, H']`（全员互映射），对框架自身的梯度归约不可见
- VM group GEMM 只按行索引 + `cu_seqlens[E+B]` 寻址——**连续性是硬性要求**

## 4. 运行时流水线

### 4.1 前向

```
dispatch(hidden, weights, topk)                # 规划 + token 散射到远端 expert 分组位
  ├─ inter_rank_sync                            # 对齐起跑线（可选）
  ├─ planning (Phase A/B/C/D, 单 cooperative kernel)
  ├─ dispatch kernel                            # G2S/S2G ring 写 NVL，含 zero-fill/dedup builder
  ├─ dispatch_epilogue                          # 本 shard 重复行展开
  └─ (zero_copy=False 时) 拷出到用户 tensor
prefetch_weight(plan, W_gate/up/down)           # 远端专家权重 → 本地 B 槽（2D TMA）
[VM group GEMM 消费 hidden_nvsh + cu_seqlens，in-place 写回]
combine(plan, hidden_nvsh, weights_nvs)         # 归约重复行 + 拉回 + K-sum
  ├─ combine_prologue                           # 本 shard duplicates → primary（fp32）
  └─ combine kernel                             # 只拉 primary 行，S2G + K-sum 回 token-major
```

### 4.2 反向（plan 全程复用，规划只做一次）

- combine bwd = `dispatch(grad_output, plan=plan)`：跳过规划/prefetch，重散射
- dispatch bwd = `combine(plan, grad_hidden_nvsh)`（token 侧）+ `reduce_grad`（权重侧：每 rank 远程读各 rank reduce buffer 中属于自己专家的槽位，累加进本地参数梯度并清零槽位）

### 4.3 异步与重叠

`async_finish=True`：切到专属 comm stream（priority=-1 高优先级），主流 `record_event` → comm stream `wait_event` → 干活 → `record_event` 返回 event。所有输入/输出/plan tensor 都 `record_stream` 防止提前释放。相邻 kernel 间默认开 **PDL**（programmatic dependent launch）串联。

## 5. 核心机制解析

### 5.1 在线规划（planning.py）

- 单 cooperative kernel（num_sms blocks × 512 线程），软件 grid barrier 分隔 Phase A/B/C/D，跨 rank 用 meta_buf 上的系统域原子 barrier
- **构造式约束**：每个目的 rank 最多从**一个**远端 home group 收 token → 远端专家段 ≤ E/R，加本地 E/R 段 → B = E/R 个 prefetch 槽必然够用（训练硬约束 `B = E/R` 的来源）；推理可 B=3~4，溢出时 group GEMM 直接经对称映射读远端权重（内存语义，慢但正确）
- 产出：`dst[N]`（目标 slot，**负值编码重复 topk 条目**）、`cu_seqlens[E+B]`、`experts_to_copy[R,B]`、`zero_fill_ranges[E+B,2]`、`remote_stats[2]`、`src_info`（发布到 meta_buf 供 dedup builder 消费）

### 5.2 去重协议（dispatch/combine 的独有开销转换）

同一 token 的 K 个 topk 若命中同一目标 slot，只有第一个（primary）真的走 NVLink，其余编码为负：

| 阶段 | kernel | 动作 |
|---|---|---|
| dispatch | dedup builder warps（warp 3..6） | 从 `src_info` 物化 `dup_groups/dup_loffs/dup_counts`（4 warp 分担单 warp 依赖加载链的延迟，隐藏在 NVLink 传输下） |
| dispatch_epilogue | 本地 | primary 行 → 所有 duplicate 槽（SM 本拷贝，一次 NVLink 传输变多份本地副本） |
| combine_prologue | 本地 | duplicate 行 fp32 归约回 primary（反向） |
| combine | NVLink | 只拉 primary 行 → K-sum 回 token-major |

### 5.3 通信原语

- **per-row cp.async.bulk（TMA）**：dispatch/combine 都是 warp 特化 G2S/S2G ring（warp0 producer / warp1 consumer，单 lane 发 TMA），stage 深度按 smem 预算自动选（16→2）；`_common.py` 用 `llvm.inline_asm` 直发 PTX，绕开 cutlass-dsl 4.4.2 两个已知缺陷（TMA descriptor 单维 box ≤256 → H=7168 拆 28 条 UTMA；`CopyBulkG2SOp` 强插 `mapa.shared::cluster` 与 mbar 域不匹配 → 挂死）
- **权重预取**：持久 2D TMA（128×128 tile，H/H' 须 128 倍数；MXFP4 e2m1 以 uint8 支持，scale 张量重排为 [128, nbytes/128]）
- **梯度归约**：5 warp/CTA，1 个 G2S TMA 只流式加载远端 reduce tile，4 个 ACC warp 用本地梯度 tile 做 16B 向量化种子（延迟藏在首个远端 stage 等待下）

### 5.4 同步体系（三层）

| 层 | 机制 | 实现 |
|---|---|---|
| block 间 | 软件 grid barrier | `grid_sync_bar`：全 grid 增量凑 `0x80000000` sentinel 位翻转，自复位、一次分配永久复用；kernel 以 `cooperative=True` 启动保证全驻留 |
| rank 间 | `cross_rank_barrier` | meta_buf 每 rank 3 个 int32（双相位信号 + 相位/符号计数），`atom.add.release.gpu` / acquire 系统域原子，自复位；100s `clock64` 超时 `trap` 快速失败 |
| kernel 间 | PDL + 流序 | `pdl_trigger_dependents`/`pdl_wait_predecessor`（默认 enable_pdl=True），同 stream 串行为兜底 |

dispatch 出口 barrier 负责 NVL 写发布的 release/acquire；combine 入口 barrier 保证读到 peer 已 staging 的行——**跨 rank 可见性全部由这两个 barrier 承担**。

### 5.5 zero_copy 契约

`dispatch(zero_copy=True)` 直接返回 `hidden_buf_local` 视图，FFN 原地写，`combine(zero_copy=True)` 用 `data_ptr()` 断言输入就是同一视图——**全程零边界拷贝**。代价：视图别名会被下一次 dispatch/combine 覆盖，不得跨通信调用持有（autograd 保存必须退回 `zero_copy=False`）；route weights 视图因常被框架存进 autograd 状态，默认不零拷贝、需显式 opt-in。

## 6. 与 DeepEP 对比（竞争分析视角）

| 维度 | DeepEP v2 | MoonEP |
|---|---|---|
| 网络范围 | 跨节点 RDMA（NCCL Gin）+ 节内 NVLink 混合 | **仅单节点 NVLink** 对称内存（SM 直读写远端 HBM） |
| 负载均衡 | expert 放置固定，热点 rank 拖尾，对 maxvio 敏感 | 动态冗余专家，恒定 S×K，**对 maxvio 免疫** |
| 接收 shape | 动态（各 rank 收到的 token 数不同） | **完全静态**（NvS 上界常量），无碎片无 OOM |
| 通信语义 | one-sided RDMA get/put + WQE 聚合 | 普通 NVLink load/store + TMA（无协议栈） |
| 去重 | 无 | dst 负编码 + builder/epilogue/prologue 三段协议 |
| 附加机制 | engram（host 卸载远程读）、low-latency 模式 | 权重 prefetch、grad reduce、multicast 广播 |
| kernel 技术栈 | CUDA C++ JIT（.cu/.cuh） | CuTe DSL（Python）+ inline PTX workaround |
| 同步 | Gin request/flush + hook + NCCL 内部 | 自复位原子 barrier 三件套 + PDL，全自研可见 |
| 计算耦合 | 返回 buffer 视图（类似零拷贝） | 更进一步：combine 输入也零拷贝（in-place FFN） |

两者其实互补：MoonEP 解决的是**均衡与静态 shape**（DeepEP 的结构性弱点），DeepEP 解决的是**跨节点扩展**（MoonEP 未覆盖）。bench_vs_deepep 显示 MoonEP 在 H20×8 上通信时间全程低于 DeepEP v2 且随 maxvio 平坦。

### 对 hixl / nixl 的启示

- **"token 不动权重动"** 是一种可移植的系统策略：hixl 若做 EP 均衡，不必只押 expert 重放置（offload/迁移），动态冗余 + 在线规划证明 µs 级 kernel 可行
- **dedup 协议**（通信一份 + 本地展开/归约）对 hixl 的 aicpu 批量搬移同样适用：多条重复目的的传输可合并
- **自复位 barrier**（sentinel 位翻转 + 系统域原子）免清零、跨 kernel 复用，是比 DeepEP 依赖 NCCL 内部更"白盒"的同步设计，便于调试
- **风险提示**：MoonEP 重度依赖 nvidia-cutlass-dsl 并手工绕过其 4.4.2 缺陷（inline PTX），DSL 成熟度是该库的供应链风险；hixl 自研 C++ kernel 栈无此问题
- MoonEP 的 B 槽显存代价（每 projection B 份专家权重，进程级全层共享池）是常被忽略的成本，评估其收益时需计入
