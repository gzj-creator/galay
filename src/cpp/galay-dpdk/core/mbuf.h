/** @file mbuf.h
 *  @brief 管理单个 mbuf 引用的报文缓冲区句柄。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details data() 借用第一个分段；连续报文必须先检查 is_contiguous()。
 */
#ifndef GALAY_DPDK_CORE_MBUF_H
#define GALAY_DPDK_CORE_MBUF_H

#include "../common/error.h"

#include <cstddef>
#include <span>
#include <rte_mbuf.h>

namespace galay::dpdk {

/// @brief PMD 提供的 RX 校验结果；kUnverified 不代表校验通过。
enum class ChecksumStatus : uint8_t { kUnverified, kGood, kBad };

/// @brief 持有一个 rte_mbuf 引用，移动或释放后原对象为空。
class Mbuf {
public:
    /// @brief 构造不持有报文的句柄。
    Mbuf() noexcept = default;
    /// @brief 转移报文引用及队列编号。
    Mbuf(Mbuf&& other) noexcept;
    /// @brief 释放当前引用，再接管源对象持有的引用。
    Mbuf& operator=(Mbuf&& other) noexcept;
    /// @brief 归还仍由本对象持有的引用。
    ~Mbuf();

    /// @brief 检查句柄是否持有报文。
    explicit operator bool() const noexcept { return m_raw != nullptr; }
    /// @brief 仅在持有单分段报文时返回 true。
    bool is_contiguous() const noexcept;
    /// @brief 借用第一个分段的数据；空句柄返回空视图，调整缓冲区后须重新取视图。
    std::span<std::byte> data() noexcept;
    /// @brief 只读借用首段数据；空句柄返回空视图，调整缓冲区后须重新取视图。
    std::span<const std::byte> data() const noexcept;
    /// @brief 借用首段数据起点之前的可写空间；空句柄返回空视图。
    std::span<std::byte> headroom() noexcept;
    /// @brief 将 length 个头部预留字节纳入数据区；成功返回新增区域，空间不足返回 kMbufBounds。
    std::expected<std::span<std::byte>, DpdkError> prepend_span(size_t length) noexcept;
    /// @brief 从首段数据起点移除 length 字节；空句柄或越界返回 kMbufBounds。
    std::expected<void, DpdkError> adjust_head(size_t length) noexcept;
    /// @brief 从连续报文尾部移除 length 字节；非连续或越界返回 kMbufBounds。
    std::expected<void, DpdkError> trim(size_t length) noexcept;
    /// @brief 返回报文端口元数据；空句柄返回 RTE_MBUF_PORT_INVALID。
    uint16_t port() const noexcept;
    /// @brief 返回随句柄记录的队列编号，仅在持有报文时作为队列元数据使用。
    uint16_t queue() const noexcept { return m_queue; }
    /// @brief 读取 PMD 标记的 RX IPv4 头校验结果。
    ChecksumStatus ip_checksum() const noexcept;
    /// @brief 读取 PMD 标记的 RX 传输层校验结果。
    ChecksumStatus l4_checksum() const noexcept;

    /** @brief 设置 mbuf 的 TX 卸载标志及各层头长，不修改报文字段或端口配置。
     *  @param flags RTE_MBUF_F_TX_* 标志，替换原有 TX 标志并保留其他元数据标志。
     *  @param l2_length 链路层头部字节数。
     *  @param l3_length 网络层头部字节数。
     *  @param l4_length 传输层头部字节数。
     *  @param segment_size 分段卸载的每段载荷字节数；非分段时为 0。
     */
    void set_tx_offload(uint64_t flags, uint16_t l2_length, uint16_t l3_length,
                        uint16_t l4_length = 0, uint16_t segment_size = 0) noexcept;

    /// @brief 交出底层引用而不释放，清空本句柄；接收者负责后续提交或释放。
    rte_mbuf* release() noexcept;
    /// @brief 接管 raw 的既有引用，不增加引用计数；raw 为空时得到空句柄。
    static Mbuf adopt(rte_mbuf* raw, uint16_t queue = 0) noexcept;

private:
    /// @brief 记录底层报文和队列编号，接管既有引用而不增加引用计数。
    Mbuf(rte_mbuf* raw, uint16_t queue) noexcept : m_raw(raw), m_queue(queue) {}

    rte_mbuf* m_raw = nullptr;
    uint16_t m_queue = 0;
};

} // namespace galay::dpdk

#endif
