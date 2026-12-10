/*!
 * \file hixl_dev_simt.h
 * \brief HIXL AIV 直驱 Device API —— SIMT 路径（执行空间限定：__simt_callee__ inline）
 *
 * 与 hixl_dev_api.h（SIMD）同名单边原语的 SIMT 形态，对齐 asc-comm hcomm_simt.h 分离模式：
 *  - __simt_callee__ 不可调用 __aicore__，SIMT 无 LocalTensor / pipe 同步原语，
 *    故两个执行空间不共享函数体，本头文件独立携带契约；
 *  - doorbell 以 128B DWQE 窗口整拷 + asc_threadfence + cache line 失效方式敲击
 *    （区别于 SIMD 的 st_dev 标量寄存器写）；
 *  - 不设 hixlDevCommit：DEFER 任务由后续立即提交任务的 doorbell PI 一并带出（无独立提交接口）；
 *  - 不设 hixlDevLock/Unlock：通道由单 lane 私有驱动，无跨核共享模型。
 *
 * 调用约束（对齐 hcomm_simt.h，违者后果与 asc-comm 一致）：
 *  1) 每个接口由单 lane 调用；句柄为 lane 私有状态，不得跨 lane 共享；
 *  2) 同一通道不得携带来自多个 lane 的未提交（DEFER）任务：doorbell 发布的 PI 无法区分
 *     各 lane 写入的基本块——一批任务必须由同一 lane 全部发出；
 *  3) 同一通道不得被 SIMD 与 SIMT 双路径混驱（两者游标存放位置不同）；
 *  4) SQ 余量不足时，发图接口内部轮询已完成 CQE 释放空间并重试；超过重试上限返回
 *     HIXL_DEV_BUSY 且不修改 SQ head；DEFER 发图同时为后续立即提交的 DWQE 预留基本块。
 */

#ifndef HIXL_AIV_HIXL_DEV_SIMT_H
#define HIXL_AIV_HIXL_DEV_SIMT_H

#include "hixl_dev_common.h"

namespace hixl {
namespace aiv {
namespace simt {

/* ========================= 1. 基础单边读写 ========================= */

/*!
 * @brief 单边写（SIMT）。签名以 __gm__ 地址呈现，无 pipe 模板参数。
 * @param [in] ch    通道句柄
 * @param [in] dst   远端目的地址（须落在远端注册内存内）
 * @param [in] src   本端源地址（__gm__）
 * @param [in] len   字节长度，<= UINT32_MAX
 * @param [in] flags 仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 * @note 必须由单 lane 调用；DEFER 语义见文件头说明。
 */
__simt_callee__ inline uint32_t hixlDevPut(
    HixlDevChannel ch, uint64_t dst, __gm__ const void* src, uint32_t len, uint64_t flags = HIXL_DEV_FLAG_NONE);

/*!
 * @brief 单边读（SIMT）。
 * @param [in] ch    通道句柄
 * @param [in] dst   本端目的地址（__gm__）
 * @param [in] src   远端源地址
 * @param [in] len   字节长度，<= UINT32_MAX
 * @param [in] flags 仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 */
__simt_callee__ inline uint32_t hixlDevGet(
    HixlDevChannel ch, __gm__ void* dst, uint64_t src, uint32_t len, uint64_t flags = HIXL_DEV_FLAG_NONE);

/* ========================= 2. 批量操作（地址列表） ========================= */

/*!
 * @brief 批量单边写（SIMT）：整批 WQE 组装后以一条立即提交 DWQE 发布（对齐 hcomm_simt
 *        "DEFER 占一基本块、立即 Write 占两基本块"的发布模型）。
 * @param [in] ch       通道句柄
 * @param [in] descList 描述符列表（__gm__，条目数 <= maxBatchCnt）
 * @param [in] cnt      描述符条目数，>= 1
 * @param [in] flags    仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 * @note 批量原子性：整批发布或整批不发布；SQ 余量不足时内部先排空 CQE 再重试，超限返回
 *       HIXL_DEV_BUSY（整批未发布、SQ head 未变）。
 */
__simt_callee__ inline uint32_t hixlDevPutList(
    HixlDevChannel ch, __gm__ const HixlDevXferDesc* descList, uint32_t cnt, uint64_t flags = HIXL_DEV_FLAG_NONE);

/*!
 * @brief 批量单边读（SIMT）。
 * @param [in] ch       通道句柄
 * @param [in] descList 描述符列表（驻留本端 GM；remote 为远端源地址，local 为本端目的地址）
 * @param [in] cnt      描述符条目数，>= 1
 * @param [in] flags    仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 */
__simt_callee__ inline uint32_t hixlDevGetList(HixlDevChannel ch,
    __gm__ const HixlDevXferDesc* descList, uint32_t cnt, uint64_t flags = HIXL_DEV_FLAG_NONE);

/* ========================= 3. 稀疏访存（gather / scatter） ========================= */

/*!
 * @brief 稀疏读（SIMT）：远端 base+offsets[i] 各 elemLen 字节 → 本端 dst 连续存放。
 * @param [in] ch        通道句柄
 * @param [in] dst       本端连续目的地址（__gm__；总长 offsetCnt*elemLen 字节）
 * @param [in] base      远端基址
 * @param [in] offsets   偏移量列表（驻留本端 GM，__gm__，相对 base 的字节偏移）
 * @param [in] offsetCnt 偏移条目数，>= 1，<= maxBatchCnt
 * @param [in] elemLen   单条目长度（字节）
 * @param [in] flags     仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 * @note 全部条目须落在与 base 相同的远端注册区间内（一次 token 解析）；跨区间用 hixlDevGetList。
 */
__simt_callee__ inline uint32_t hixlDevGather(HixlDevChannel ch, __gm__ void* dst, uint64_t base,
    __gm__ const uint64_t* offsets, uint32_t offsetCnt, uint32_t elemLen, uint64_t flags = HIXL_DEV_FLAG_NONE);

/*!
 * @brief 稀疏写（SIMT）：本端 src 连续数据 → 远端 base+offsets[i] 各 elemLen 字节。
 * @param [in] ch        通道句柄
 * @param [in] src       本端连续源地址（__gm__；总长 offsetCnt*elemLen 字节）
 * @param [in] base      远端基址
 * @param [in] offsets   偏移量列表（驻留本端 GM，__gm__）
 * @param [in] offsetCnt 偏移条目数，>= 1，<= maxBatchCnt
 * @param [in] elemLen   单条目长度（字节）
 * @param [in] flags     仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 */
__simt_callee__ inline uint32_t hixlDevScatter(HixlDevChannel ch, __gm__ const void* src, uint64_t base,
    __gm__ const uint64_t* offsets, uint32_t offsetCnt, uint32_t elemLen, uint64_t flags = HIXL_DEV_FLAG_NONE);

/* ========================= 4. 完成（无 Commit，对齐 hcomm_simt.h） ========================= */

/*!
 * @brief 阻塞排空（SIMT）：循环消费 CQE 直至通道内已提交任务全部完成。
 * @param [in] ch 通道句柄
 * @return HixlDevStatus
 * @note 必须由单 lane 调用，且在该批所有发图 lane 返回之后调用（对齐 hcomm_simt Drain 约束）。
 * @note SIMT 无 hixlDevCommit：DEFER 任务由本 lane 后续立即提交任务的 doorbell PI 一并带出；
 *       一批全 DEFER 任务必须以同 lane 的至少一条立即提交（flags 无 DEFER 的任意发图接口）收尾。
 */
__simt_callee__ inline uint32_t hixlDevDrain(HixlDevChannel ch);

/* ========================= 5. 立即数（Immediate Value） ========================= */

/*!
 * @brief 立即数写（SIMT）：值载荷内联于 WQE。
 * @param [in] ch    通道句柄
 * @param [in] dst   远端目的地址
 * @param [in] value 立即数值（按 len 低字节有效，小端存放）
 * @param [in] len   载荷字节数，取值 1/2/4/8
 * @param [in] flags 仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 */
__simt_callee__ inline uint32_t hixlDevPutImm(
    HixlDevChannel ch, uint64_t dst, uint64_t value, uint32_t len, uint64_t flags = HIXL_DEV_FLAG_NONE);

/* ========================= 6. 信号（Signal） ========================= */

/*!
 * @brief 信号发送（SIMT）：signalVal 强序单边写到对端 flag 地址。
 * @param [in] ch         通道句柄
 * @param [in] remoteFlag 对端 flag 地址（8 字节对齐）
 * @param [in] signalVal  信号值
 * @param [in] flags      仅支持 HIXL_DEV_FLAG_DEFER
 * @return HixlDevStatus
 * @note 强序保证同 SIMD 路径：本通道先前已发布写先于信号到达。
 */
__simt_callee__ inline uint32_t hixlDevSignalPut(
    HixlDevChannel ch, uint64_t remoteFlag, uint64_t signalVal, uint64_t flags = HIXL_DEV_FLAG_NONE);

/*!
 * @brief 信号等待（SIMT）：本端自旋轮询本地 flag 直至等于 expected。
 * @param [in] flag       本端 flag 地址（__gm__ 限定，位于本端 GM；亦可为 hixlDevGetPtr 解析的映射窗口内地址）
 * @param [in] expected   期望值
 * @param [in] retryLimit 自旋上限；HIXL_DEV_WAIT_UNLIMITED（0）表示无限等待
 * @return HixlDevStatus；超限返回 HIXL_DEV_TIMEOUT
 * @note 单 lane 调用。
 */
__simt_callee__ inline uint32_t hixlDevSignalWait(
    __gm__ volatile uint64_t* flag, uint64_t expected, uint32_t retryLimit = HIXL_DEV_WAIT_UNLIMITED);

/* ========================= 7. 控制与状态查询 ========================= */

/*!
 * @brief 查询通道在飞任务数（SIMT，只读游标，单 lane 调用）。
 * @param [in]  ch         通道句柄
 * @param [out] outstanding 在飞 WQE 数（__gm__，结果驻留本端 GM，调用方预置缓冲）
 * @return HixlDevStatus
 */
__simt_callee__ inline uint32_t hixlDevQueryOutstanding(HixlDevChannel ch, __gm__ uint32_t* outstanding);

/*!
 * @brief 查询通道静态信息（SIMT，只读快照）。
 * @param [in]  ch   通道句柄
 * @param [out] info 通道信息（__gm__，结果驻留本端 GM，调用方预置缓冲）
 * @return HixlDevStatus
 */
__simt_callee__ inline uint32_t hixlDevQueryChannelInfo(HixlDevChannel ch, __gm__ HixlDevChannelInfo* info);

/*!
 * @brief 查询最近一次 CQE 错误详情（SIMT）。
 * @param [in]  ch  通道句柄
 * @param [out] err 错误详情（__gm__，结果驻留本端 GM，调用方预置缓冲）
 * @return HixlDevStatus
 * @note 依赖 ChannelEntity 的 last-error 存储槽（对齐 SIMD 路径，见架构文档风险表 #1）。
 */
__simt_callee__ inline uint32_t hixlDevQueryError(HixlDevChannel ch, __gm__ HixlDevErrorInfo* err);

/* ========================= 9. 远端内存映射 ========================= */

/*!
 * @brief 解析远端内存映射表第 remoteIdx 项的 GM 指针（SIMT）。
 * @param [in] ch        通道句柄
 * @param [in] remoteIdx 映射表索引（< remoteBufCnt）
 * @return 映射窗口 GM 指针；越界 / P0 不支持时返回 nullptr
 * @note 只要求是建链时映射的远端注册内存，不要求对称窗口。
 */
__simt_callee__ inline __gm__ uint64_t* hixlDevGetPtr(HixlDevChannel ch, uint32_t remoteIdx);

} // namespace simt
} // namespace aiv
} // namespace hixl

#endif // HIXL_AIV_HIXL_DEV_SIMT_H
