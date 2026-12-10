/*!
 * \file hixl_dev_common.h
 * \brief HIXL AIV 直驱 Device API 公共定义（SIMD / SIMT 双执行空间共享）
 *
 * 本头文件自包含、零链接依赖，供 hixl_dev_api.h（SIMD 路径，namespace hixl::aiv）
 * 与 hixl_dev_simt.h（SIMT 路径，namespace hixl::aiv::simt）共同引用。
 * 仅定义类型、常量与纯编译期工具，不含任何执行空间限定（__aicore__/__simt_callee__）
 * 的函数体——两个执行空间不可共享函数体（对齐 asc-comm hcomm_simt_utils.h 约定）。
 *
 * 目标硬件：Ascend 950（A5，__NPU_ARCH__ == 3510）。
 */

#ifndef HIXL_AIV_HIXL_DEV_COMMON_H
#define HIXL_AIV_HIXL_DEV_COMMON_H

#include <cstdint>

namespace hixl {
namespace aiv {

/*!
 * @brief 通道句柄。
 * 值为 ChannelEntity 在 HBM slab 中的 device 指针（channel 指针形式）。导出机制与
 * AICPU 直驱路径保持一致：AivEngine 建链后在 host 侧完成解析与登记，随算子 scalar
 * 参数（kernel args）下发，不设独立获取接口。kernel 侧只读消费；host 侧通道重建后
 * 句柄失效（快照语义）。
 */
using HixlDevChannel = uint64_t;

/*!
 * @brief Device API 错误码。
 * 独立于 host 侧 hixlStatus 体系；所有 hixlDev* 接口返回 uint32_t，取值为本枚举。
 */
enum HixlDevStatus : uint32_t {
    HIXL_DEV_OK = 0,           ///< 成功
    HIXL_DEV_INVAL = 1,        ///< 参数非法（cnt 为 0、len 超限、reserved 非 0、flags 含未知位等）
    HIXL_DEV_ALIGN = 2,        ///< 地址/长度不满足对齐要求（如立即数长度、信号 flag 8B 对齐）
    HIXL_DEV_BUSY = 3,         ///< SQ 满：接口内部已轮询 CQE 释放空间并重试，超上限后返回；
                               ///< 调用方可稍后重试，通道状态未被破坏（非错误，属流控行为）
    HIXL_DEV_TIMEOUT = 4,      ///< 等待超时（SignalWait 自旋超上限；Drain 重试上限保护触发）
    HIXL_DEV_NOT_READY = 5,    ///< 通道未初始化或未建链（含句柄失效：对端重连/重注册）
    HIXL_DEV_NOT_SUPPORT = 6,  ///< 当前代际/后端/执行空间不支持该接口（如 P0 的 hixlDevGetPtr）
    HIXL_DEV_REMOTE_FAULT = 7, ///< CQE 上报远端访问错误（token 校验失败、远端 VA 越界等，
                               ///< 详情经 hixlDevQueryError 获取 status/substatus）
    HIXL_DEV_FATAL = 8,        ///< 本端通道状态不可恢复（硬件 CQE 错误、游标不一致），需重建通道
};

/*!
 * @brief 传输 flags 位定义。
 * 契约：仅定义 HIXL_DEV_FLAG_DEFER 一个标志，其余位保留（对齐架构设计文档 5.2）；
 * 同步、排序等语义不设标志位（URMA 强序 odr=5 天然保序）。
 */
constexpr uint64_t HIXL_DEV_FLAG_NONE = 0;
constexpr uint64_t HIXL_DEV_FLAG_DEFER = 1ULL << 0; ///< 延迟攒批：仅组装入队、不敲 doorbell；
                                                    ///< 由后续非 DEFER 提交或 hixlDevCommit 带出

/*!
 * @brief 判断 flags 是否仅含已定义位（编译期/运行期两用工具）。
 */
constexpr inline bool HixlDevFlagsValid(uint64_t flags)
{
    return (flags & ~(HIXL_DEV_FLAG_DEFER)) == 0;
}

/*!
 * @brief 单条传输描述（批量接口的地址列表元素）。
 *
 * 地址指定采用"远端地址 + 本端地址 + 长度"三元组；一条描述生成一个 WQE。
 * 列表本体驻留本端 GM（__gm__ 传入），由 kernel 侧填充。
 */
struct HixlDevXferDesc {
    uint64_t remote;   ///< 远端地址（须落在该通道建链时映射的远端注册内存区间内）
    uint64_t local;    ///< 本端 GM 地址（GM_ADDR 语义；SGE 携带本地 GM va，UB 数据须先落 GM）
    uint32_t len;      ///< 字节长度，<= UINT32_MAX（SGE 32 位长度域约束）
    uint32_t reserved; ///< 保留域，须填 0（校验失败返回 HIXL_DEV_INVAL）
};

/*!
 * @brief 通道静态信息（经 hixlDevQueryChannelInfo 获取，只读快照）。
 */
struct HixlDevChannelInfo {
    uint32_t sqDepth;      ///< SQ 深度（2^n，owner 翻转判有效约束）
    uint32_t cqDepth;      ///< CQ 深度
    uint32_t remoteBufCnt; ///< 远端内存映射表项数（hixlDevGetPtr 合法索引范围）
    uint32_t maxBatchCnt;  ///< 单次批量接口（PutList/GetList/Gather/Scatter）最大条目数
    uint32_t maxInlineLen; ///< 立即数最大载荷字节数（当前规格为 8）
    uint32_t reserved;     ///< 保留
};

/*!
 * @brief 最近一次 CQE 错误详情（经 hixlDevQueryError 获取）。
 */
struct HixlDevErrorInfo {
    uint32_t status;    ///< CQE 主错误码（硬件定义，随通道规格发布）
    uint32_t substatus; ///< CQE 子错误码
    uint64_t wqeIdx;    ///< 出错 WQE 的 SQ 自由计数索引（定位出错任务）
};

/* ------------------------- 常量规格 ------------------------- */

/// 立即数（inline WQE）单次最大载荷字节数（对齐 URMA inline 载荷域，hixl 收敛为 8B 单 WQE）
constexpr uint32_t HIXL_DEV_IMM_MAX_LEN = 8;

/// 信号 flag 地址对齐要求（字节）
constexpr uint32_t HIXL_DEV_SIGNAL_ALIGN = 8;

/// hixlDevSignalWait 的 retryLimit 取值：0 表示无限自旋直到命中
constexpr uint32_t HIXL_DEV_WAIT_UNLIMITED = 0;

} // namespace aiv
} // namespace hixl

#endif // HIXL_AIV_HIXL_DEV_COMMON_H
