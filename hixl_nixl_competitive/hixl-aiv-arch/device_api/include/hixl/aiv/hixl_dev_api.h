/*!
 * \file hixl_dev_api.h
 * \brief HIXL AIV 直驱 Device API —— SIMD/AICORE 路径（执行空间限定：__aicore__ inline）
 *
 * 设计基线：
 *  - 极简单边语义（对齐 nixl nixlPut/nixlGetPtr），单边读写 + 攒批 + 完成 + 映射解析；
 *  - 提交机制与 asc-comm hcomm（hcomm.h）完全兼容：
 *      HIXL_DEV_FLAG_DEFER   <=> hcomm 模板参 commit=false
 *      hixlDevCommit         <=> hcomm Commit(channel)（一次 doorbell 带出全部 DEFER WQE，不产生额外 WQE）
 *      hixlDevPutList/GetList <=> hcomm MakeBatchHandle + WriteNbi/ReadNbi(batchHandle) + BatchCommit
 *                                （以描述符列表隐式承载批句柄，整批一次 doorbell 发布）
 *      hixlDevDrain          <=> hcomm Drain(channel)（阻塞排空）
 *      hixlDevLock/Unlock    <=> hcomm Lock/Unlock（跨 AI Core 通道互斥）
 *  - 本头文件为契约冻结稿：inline 实现体随 primitives/aiv 交付（架构设计文档 4.2 路径），
 *    届时经 HIXL_INCLUDE_INTERNAL_HEADERS 保护宏内联实现头（对齐 hcomm.h / hcomm_impl.h 组织）。
 *
 * 调用约束（对齐 asc-comm）：
 *  1) 同一通道只能被 SIMD 本头文件驱动，禁止与 hixl_dev_simt.h 混驱（两者游标存放位置不同）；
 *  2) 多 AI Core 共享同一通道时，所有更新通道状态的调用须以 hixlDevLock/Unlock 保护，或按核分片；
 *  3) DEFER 任务必须由同通道后续非 DEFER 提交或 hixlDevCommit 带出；全 DEFER 不敲 doorbell；
 *  4) 保证最后一条任务 cqe=1 再调 hixlDevDrain（全 cqe=0 时 Drain 立即返回不代表硬件完成）。
 */

#ifndef HIXL_AIV_HIXL_DEV_API_H
#define HIXL_AIV_HIXL_DEV_API_H

#include "hixl_dev_common.h"

namespace hixl {
namespace aiv {

/* ========================= 1. 基础单边读写 ========================= */

/*!
 * @brief 单边写：将本端 src 起始的 len 字节写入远端 dst（对齐 nixlPut / hcomm WriteNbi）。
 * @param [in] ch     通道句柄（channel 指针形式，随算子 scalar 参数下发，见 hixl_dev_common.h）
 * @param [in] dst    远端目的地址（须落在建链时映射的远端注册内存内，每次调用查表校验 token）
 * @param [in] src    本端源地址（GM 地址，GM_ADDR 语义；SGE 携带本地 GM va，UB 数据须先落 GM）
 * @param [in] len    字节长度，<= UINT32_MAX（SGE 32 位 len 域约束）
 * @param [in] flags  仅支持 HIXL_DEV_FLAG_DEFER（入队不敲 doorbell）
 * @return HixlDevStatus；HIXL_DEV_BUSY 表示 SQ 满且重试超限，通道状态未破坏
 * @note 默认（非 DEFER）：WQE 落 SQ 后立即 st_dev 敲 doorbell 发布 PI，UDMA 即刻消费。
 * @note 远端寻址要素：远端四元组（tpId/tokenId/tokenValue/rmtEid）由 primitives 查
 *       ChannelEntity 远端 MR 表解析；[dst, dst+len) 必须被同一注册区间覆盖。
 */
__aicore__ inline uint32_t hixlDevPut(
    HixlDevChannel ch, uint64_t dst, uint64_t src, uint32_t len, uint64_t flags = HIXL_DEV_FLAG_NONE);

/*!
 * @brief 单边读：将远端 src 起始的 len 字节读入本端 dst（对齐 hcomm ReadNbi）。
 * @param [in] ch     通道句柄
 * @param [in] dst    本端目的地址（GM 地址，GM_ADDR 语义）
 * @param [in] src    远端源地址（须落在远端注册内存内）
 * @param [in] len    字节长度，<= UINT32_MAX
 * @param [in] flags  仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 */
__aicore__ inline uint32_t hixlDevGet(
    HixlDevChannel ch, uint64_t dst, uint64_t src, uint32_t len, uint64_t flags = HIXL_DEV_FLAG_NONE);

/* ========================= 2. 批量操作（地址列表） ========================= */

/*!
 * @brief 批量单边写：按描述符列表一次发布多条写任务（对齐 hcomm BatchHandle + BatchCommit）。
 * @param [in] ch       通道句柄
 * @param [in] descList 描述符列表（驻留本端 GM，元素连续，条目数 <= HixlDevChannelInfo::maxBatchCnt）
 * @param [in] cnt      描述符条目数，>= 1
 * @param [in] flags    仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 * @note 批量原子性：整批 WQE 全部落 SQ 后才敲一次 doorbell——要么整批发布、要么整批不发布
 *       （对齐 BatchCommit 提交语义，返回非 OK 时无任何 WQE 进入发布窗口）。
 * @note 列表内各描述符的远端地址可分属不同注册区间（逐条查 token）；跨区间大列表建议按区间分批以摊薄查表开销。
 * @note SQ 余量不足时，内部先轮询 CQE 释放空间再续装；超过重试上限返回 HIXL_DEV_BUSY（整批未发布）。
 */
__aicore__ inline uint32_t hixlDevPutList(HixlDevChannel ch,
    __gm__ const HixlDevXferDesc* descList, uint32_t cnt, uint64_t flags = HIXL_DEV_FLAG_NONE);

/*!
 * @brief 批量单边读：按描述符列表一次发布多条读任务。
 * @param [in] ch       通道句柄
 * @param [in] descList 描述符列表（驻留本端 GM；remote 为远端源地址，local 为本端目的地址）
 * @param [in] cnt      描述符条目数，>= 1
 * @param [in] flags    仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 * @note 批量原子性语义同 hixlDevPutList。
 */
__aicore__ inline uint32_t hixlDevGetList(HixlDevChannel ch,
    __gm__ const HixlDevXferDesc* descList, uint32_t cnt, uint64_t flags = HIXL_DEV_FLAG_NONE);

/* ========================= 3. 稀疏访存（gather / scatter） ========================= */

/*!
 * @brief 稀疏读（gather）：远端 base+offsets[i] 处各 elemLen 字节 → 本端 dst 连续存放。
 * @param [in] ch        通道句柄
 * @param [in] dst       本端连续目的地址（GM 地址，GM_ADDR 语义；总长 offsetCnt*elemLen 字节）
 * @param [in] base      远端基址（须落在远端注册内存内）
 * @param [in] offsets   偏移量列表（驻留本端 GM，元素为相对 base 的字节偏移，uint64_t）
 * @param [in] offsetCnt 偏移条目数，>= 1，<= maxBatchCnt
 * @param [in] elemLen   单条目长度（字节），>= 1，<= UINT32_MAX
 * @param [in] flags     仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 * @note 地址指定为"基址 + 偏移量"形式：一次调用仅解析一次 base 的 token，
 *       要求全部 base+offsets[i]+elemLen 落在与 base 相同的远端注册区间内；
 *       跨区间的非连续访问请改用 hixlDevGetList（逐条带远端地址）。
 * @note 典型场景：KV Cache 按块索引离散拉取（offsets[i] = blockIdx[i] * blockSize）。
 */
__aicore__ inline uint32_t hixlDevGather(HixlDevChannel ch, uint64_t dst, uint64_t base,
    __gm__ const uint64_t* offsets, uint32_t offsetCnt, uint32_t elemLen, uint64_t flags = HIXL_DEV_FLAG_NONE);

/*!
 * @brief 稀疏写（scatter）：本端 src 连续数据 → 远端 base+offsets[i] 处各 elemLen 字节。
 * @param [in] ch        通道句柄
 * @param [in] src       本端连续源地址（GM 地址，GM_ADDR 语义；总长 offsetCnt*elemLen 字节）
 * @param [in] base      远端基址（须落在远端注册内存内）
 * @param [in] offsets   偏移量列表（驻留本端 GM，相对 base 的字节偏移）
 * @param [in] offsetCnt 偏移条目数，>= 1，<= maxBatchCnt
 * @param [in] elemLen   单条目长度（字节）
 * @param [in] flags     仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 * @note 地址指定与 token 约束同 hixlDevGather。
 * @note 典型场景：本端连续产出结果按槽位离散写回对端 KV/状态区。
 */
__aicore__ inline uint32_t hixlDevScatter(HixlDevChannel ch, uint64_t src, uint64_t base,
    __gm__ const uint64_t* offsets, uint32_t offsetCnt, uint32_t elemLen, uint64_t flags = HIXL_DEV_FLAG_NONE);

/* ========================= 4. 提交与完成（asc-comm 兼容） ========================= */

/*!
 * @brief 显式批量提交：一次 doorbell 带出全部 DEFER 积攒 WQE（对齐 hcomm Commit(channel)）。
 * @param [in] ch 通道句柄
 * @return HixlDevStatus
 * @note Commit 不产生额外 WQE（发布即 doorbell PI 覆盖）；通道内无 DEFER 任务时调用合法（幂等，直接返回 OK）。
 * @note 本接口仅 SIMD 提供；SIMT 路径无 Commit（DEFER 由后续立即提交任务的 doorbell PI 一并带出，
 *       对齐 hcomm_simt.h）。
 */
__aicore__ inline uint32_t hixlDevCommit(HixlDevChannel ch);

/*!
 * @brief 阻塞排空：循环消费 CQE 直至通道内已提交任务全部完成（对齐 hcomm Drain(channel)）。
 * @param [in] ch 通道句柄
 * @return HixlDevStatus；CQE 上报错误时返回 HIXL_DEV_REMOTE_FAULT / HIXL_DEV_FATAL，
 *         详情经 hixlDevQueryError 获取
 * @note 正确性要点：须保证最后一条任务 cqe=1 再 Drain（全部 cqe=0 时 Drain 立即返回不代表完成）；
 *       "延迟攒批 + 最后一次提交"场景只让最后一次产生 CQE（中间任务 CQE 压制由 primitives 内部完成）。
 */
__aicore__ inline uint32_t hixlDevDrain(HixlDevChannel ch);

/* ========================= 5. 立即数（Immediate Value） ========================= */

/*!
 * @brief 立即数写：值载荷内联于 WQE 本体，不发起本端数据搬移（对齐 hcomm WriteValueNbi inline）。
 * @param [in] ch    通道句柄
 * @param [in] dst   远端目的地址
 * @param [in] value 立即数值（按 len 低字节有效，小端存放）
 * @param [in] len   载荷字节数，取值 1/2/4/8（<= HIXL_DEV_IMM_MAX_LEN）
 * @param [in] flags 仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus；len 不合法返回 HIXL_DEV_ALIGN
 * @note 典型场景：写同步值 / 计数器 / 心跳，免本地 DataCopy、单 WQE 提交。
 */
__aicore__ inline uint32_t hixlDevPutImm(
    HixlDevChannel ch, uint64_t dst, uint64_t value, uint32_t len, uint64_t flags = HIXL_DEV_FLAG_NONE);

/* ========================= 6. 信号（Signal） ========================= */

/*!
 * @brief 信号发送：将 signalVal 强序单边写到对端约定 flag 地址（对齐 hcomm WriteWithNotifyNbi 的
 *        notify 语义；hixl 不写对端 notify 队列，仅约定 flag 地址）。
 * @param [in] ch        通道句柄
 * @param [in] remoteFlag 对端 flag 地址（8 字节对齐，违反返回 HIXL_DEV_ALIGN；须经远端 token
 *                        寻址，故须落在建链时映射的远端注册内存区间内）
 * @param [in] signalVal 信号值（约定俗成：递增序号或完成标记）
 * @param [in] flags     仅支持 HIXL_DEV_FLAG_DEFER（DEFER 信号随批带出，仍保持批内强序）
 * @return HixlDevStatus
 * @note 强序保证：URMA odr=5 下，本通道先前已发布的写先于本信号到达对端——对端见到 signalVal
 *       即可安全消费先前数据（release 语义）。
 */
__aicore__ inline uint32_t hixlDevSignalPut(
    HixlDevChannel ch, uint64_t remoteFlag, uint64_t signalVal, uint64_t flags = HIXL_DEV_FLAG_NONE);

/*!
 * @brief 信号等待：本端自旋轮询本地 flag 直至其值等于 expected（acquire 语义由调用方保证消费顺序）。
 * @param [in] flag       本端 flag 地址（__gm__ 限定，位于本端 GM；亦可为 hixlDevGetPtr 解析的
 *                        远端映射窗口内地址——UBMem 直访轮询）
 * @param [in] expected   期望值
 * @param [in] retryLimit 自旋上限；HIXL_DEV_WAIT_UNLIMITED（0）表示无限等待
 * @return HixlDevStatus；超过 retryLimit 未命中返回 HIXL_DEV_TIMEOUT
 * @note flag 初值与信号值约定由上层协议负责（如初值 0、信号值递增 seq）。
 * @note SIMT 路径同样提供本接口，须单 lane 调用。
 */
__aicore__ inline uint32_t hixlDevSignalWait(
    __gm__ volatile uint64_t* flag, uint64_t expected, uint32_t retryLimit = HIXL_DEV_WAIT_UNLIMITED);

/* ========================= 7. 原子操作（URMA 后端） ========================= */

/*!
 * @brief 远端原子 Fetch-and-Add：对远端 dst 原子加 addVal，旧值写回本端 fetch
 *        （对齐 hcomm AtomicFAA；URMA 后端 FAA 双基本块 WQE）。
 * @param [in] ch     通道句柄
 * @param [in] dst    远端目的地址（须落在建链时映射的远端注册内存内）
 * @param [in] fetch  本端旧值回写地址（GM 地址，GM_ADDR 语义）
 * @param [in] addVal 加值（按 len 低字节有效，小端存放）
 * @param [in] len    载荷字节数，取值 4/8（<= HIXL_DEV_ATOMIC_MAX_LEN；对应 int32/uint32/int64/uint64）
 * @param [in] flags  仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus；len 不合法返回 HIXL_DEV_ALIGN
 * @note 原子性由 URMA 引擎保证；仅 URMA 后端支持，其余后端返回 HIXL_DEV_NOT_SUPPORT。
 */
__aicore__ inline uint32_t hixlDevAtomicFAA(HixlDevChannel ch, uint64_t dst, uint64_t fetch,
    uint64_t addVal, uint32_t len, uint64_t flags = HIXL_DEV_FLAG_NONE);

/*!
 * @brief 远端原子比较交换（CAS）：远端 dst 值等于 compareVal 时写入 swapVal，
 *        旧值写回本端 fetch（对齐 hcomm AtomicCAS）。
 * @param [in] ch         通道句柄
 * @param [in] dst        远端目的地址（须落在远端注册内存内）
 * @param [in] fetch      本端旧值回写地址（GM 地址，GM_ADDR 语义）
 * @param [in] compareVal 比较值（按 len 低字节有效）
 * @param [in] swapVal    交换值（按 len 低字节有效）
 * @param [in] len        载荷字节数，取值 4/8
 * @param [in] flags      仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus；len 不合法返回 HIXL_DEV_ALIGN
 * @note 仅 URMA 后端支持，其余后端返回 HIXL_DEV_NOT_SUPPORT。
 */
__aicore__ inline uint32_t hixlDevAtomicCAS(HixlDevChannel ch, uint64_t dst, uint64_t fetch,
    uint64_t compareVal, uint64_t swapVal, uint32_t len, uint64_t flags = HIXL_DEV_FLAG_NONE);

/* ========================= 8. 写归约（URMA 后端，SIMD 独有） ========================= */

/*!
 * @brief 远端写归约：本端 src 数据单边写到远端 dst 并按 op 就地归约
 *        （对齐 hcomm WriteReduceNbi；URMA 编码为 WRITE + UDF_FLAG + reduceDataType/Opcode）。
 * @param [in] ch    通道句柄
 * @param [in] dst   远端归约目的地址（须落在远端注册内存内）
 * @param [in] src   本端源地址（GM 地址，GM_ADDR 语义）
 * @param [in] len   字节数，须为 type 对应元素大小的整数倍
 * @param [in] op    归约操作（SUM/MAX/MIN）
 * @param [in] type  归约数据类型（INT8/INT16/INT32/UINT32/FP16/FP32/BF16）
 * @param [in] flags 仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus；len 与 type 不匹配返回 HIXL_DEV_INVAL
 * @note 仅 URMA 后端支持（RoCE NDA/UBMem 后端返回 HIXL_DEV_NOT_SUPPORT）；
 *       SIMT 路径不提供本接口（对齐 hcomm_simt.h）。
 */
__aicore__ inline uint32_t hixlDevWriteReduce(HixlDevChannel ch, uint64_t dst, uint64_t src,
    uint32_t len, HixlDevReduceOp op, HixlDevReduceType type, uint64_t flags = HIXL_DEV_FLAG_NONE);

/* ========================= 9. 控制与状态查询 ========================= */

/*!
 * @brief 查询通道在飞任务数（已提交未完成 WQE 数：sqHead - cqTail 的模意义差值）。
 * @param [in]  ch         通道句柄
 * @param [out] outstanding 在飞 WQE 数（__gm__，结果驻留本端 GM，调用方预置缓冲）
 * @return HixlDevStatus
 * @note 非阻塞；对齐 nixlGpuGetXferStatus 的非阻塞完成查询语义，可用于流水化提交（post → query → drain）。
 */
__aicore__ inline uint32_t hixlDevQueryOutstanding(HixlDevChannel ch, __gm__ uint32_t* outstanding);

/*!
 * @brief 查询通道静态信息（SQ/CQ 深度、映射表容量、批量上限等），只读快照。
 * @param [in]  ch   通道句柄
 * @param [out] info 通道信息（__gm__，结果驻留本端 GM，调用方预置缓冲）
 * @return HixlDevStatus
 */
__aicore__ inline uint32_t hixlDevQueryChannelInfo(HixlDevChannel ch, __gm__ HixlDevChannelInfo* info);

/*!
 * @brief 查询最近一次 CQE 错误详情（status/substatus/出错 WQE 索引）。
 * @param [in]  ch  通道句柄
 * @param [out] err 错误详情（__gm__，结果驻留本端 GM，调用方预置缓冲）
 * @return HixlDevStatus；无未读错误时 err 置零并返回 HIXL_DEV_OK
 * @note 依赖 ChannelEntity 中的 last-error 存储槽（由 primitives 消费 CQE 时回填）；
 *       槽位字段为 hcomm pkg_inc ChannelEntity 的扩展预留，P1 与 hcomm 仓对齐冻结（见架构文档风险表 #1）。
 */
__aicore__ inline uint32_t hixlDevQueryError(HixlDevChannel ch, __gm__ HixlDevErrorInfo* err);

/*!
 * @brief 获取通道跨 AI Core 互斥锁（对齐 hcomm Lock，阻塞直至获得，不保证获得顺序）。
 * @param [in] ch 通道句柄
 * @return HixlDevStatus
 * @note 多 AI Core 共享同一通道且未按核分片时，所有更新通道状态的调用必须由 Lock/Unlock 保护。
 */
__aicore__ inline uint32_t hixlDevLock(HixlDevChannel ch);

/*!
 * @brief 冲刷通道状态并释放跨 AI Core 互斥锁（对齐 hcomm Unlock）。
 * @param [in] ch 通道句柄
 * @return HixlDevStatus
 * @note 必须由成功获得锁的 AI Core 在最后一次通道状态更新后调用。
 */
__aicore__ inline uint32_t hixlDevUnlock(HixlDevChannel ch);

/* ========================= 8. 远端内存映射 ========================= */

/*!
 * @brief 解析远端内存映射表第 remoteIdx 项的 GM 指针（对齐 nixlGetPtr / hcomm RemoteBufferAddr）。
 * @param [in] ch        通道句柄
 * @param [in] remoteIdx 远端内存映射表索引（建链时交换的远端注册内存映射表，< remoteBufCnt）
 * @return 映射窗口的 GM 指针；越界 / 不支持（P0）/ 句柄失效时返回 nullptr
 * @note 只要求是建链时映射的远端注册内存，不要求对称窗口。
 * @note UBMem 后端接入后，返回指针可 load/store 直访（零 WQE 零 doorbell）并可与
 *       hixlDevSignalWait 配合做直访轮询同步；URMA 后端 P0 返回 nullptr（HIXL_DEV_NOT_SUPPORT 语义）。
 */
__aicore__ inline __gm__ uint64_t* hixlDevGetPtr(HixlDevChannel ch, uint32_t remoteIdx);

} // namespace aiv
} // namespace hixl

#endif // HIXL_AIV_HIXL_DEV_API_H
