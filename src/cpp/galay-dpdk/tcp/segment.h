/** @file segment.h
 *  @brief 与网卡无关的 TCP 段及共享载荷。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 所有权回调用于在同一工作线程内保留原始报文。
 */
#ifndef GALAY_DPDK_TCP_SEGMENT_H
#define GALAY_DPDK_TCP_SEGMENT_H

#include "../protocol/tcp.h"

namespace galay::dpdk::tcp {

/// @brief 单线程使用的只读载荷，既可借用字节，也可通过引用回调共享其所有权。
class TcpPayload {
public:
    /// @brief 增加或释放底层缓冲区引用的回调；owner 由 adopt 提供。
    using Ref = void (*)(void*) noexcept;

    /// @brief 建立不持有缓冲区引用的空载荷。
    TcpPayload() noexcept = default;
    /// @brief 复制视图；有底层所有者时另取一个引用。
    TcpPayload(const TcpPayload& other) noexcept;
    /// @brief 替换视图并管理新旧所有者的引用。
    TcpPayload& operator=(const TcpPayload& other) noexcept;
    /// @brief 转移视图和引用，并清空源对象。
    TcpPayload(TcpPayload&& other) noexcept;
    /// @brief 释放原有引用后接管源对象，源对象变为空。
    TcpPayload& operator=(TcpPayload&& other) noexcept;
    /// @brief 若持有引用则调用 release；借用视图不释放其来源。
    ~TcpPayload();

    /// @brief 仅借用 bytes；调用者须保证字节在所有借用视图和子切片使用期间有效。
    static TcpPayload borrow(std::span<const std::byte> bytes) noexcept;
    /** @brief 接管 owner 的一个既有引用，不调用 retain。
     *  @param bytes 借用 owner 管理的缓冲区。
     *  @param owner 非空时必须提供有效的 retain 和 release；为空时只借用。
     *  @param retain 复制或切片时增加引用的回调。
     *  @param release 覆盖或销毁载荷时释放引用的回调。
     */
    static TcpPayload adopt(std::span<const std::byte> bytes, void* owner, Ref retain, Ref release) noexcept;
    /// @brief 复制字节到独立的共享缓冲区；空输入返回空载荷。
    static TcpPayload copy(std::span<const std::byte> bytes);

    /// @brief 取得子视图并保留相同的所有者引用；offset 和 count 须满足 span::subspan 的范围要求。
    TcpPayload slice(size_t offset, size_t count = std::dynamic_extent) const noexcept;
    /// @brief 借用字节视图；仅保存此 span 不会延长缓冲区的生命周期。
    std::span<const std::byte> bytes() const noexcept { return m_bytes; }
    /// @brief 返回视图的字节数。
    size_t size() const noexcept { return m_bytes.size(); }
    /// @brief 判断视图是否没有字节，与是否持有所有者引用无关。
    bool empty() const noexcept { return m_bytes.empty(); }
    /// @brief 判断此载荷是否持有底层缓冲区引用。
    bool owns_bytes() const noexcept { return m_owner != nullptr; }

private:
    std::span<const std::byte> m_bytes{};
    void* m_owner = nullptr;
    Ref m_retain = nullptr;
    Ref m_release = nullptr;
};

/// @brief 由本地和远端地址、端口组成的四元组；收发方向不改变本地/远端的角色。
struct TcpFlow {
    Ipv4Address local_address{};
    Ipv4Address remote_address{};
    uint16_t local_port = 0;
    uint16_t remote_port = 0;

    /// @brief 仅当本地和远端的地址及端口全部相等时，视为同一四元组。
    bool operator==(const TcpFlow&) const noexcept = default;
};

/// @brief 协议核心使用的主机序段字段；window 是未缩放的线路窗口值。
struct TcpSegment {
    TcpFlow flow;
    uint32_t sequence = 0;
    uint32_t acknowledgement = 0;
    uint16_t window = 0;
    TcpFlags flags{};
    std::optional<uint16_t> maximum_segment_size{};
    std::optional<uint8_t> window_scale{};
    std::optional<std::pair<uint32_t, uint32_t>> timestamp{};
    bool sack_permitted = false;
    /// @brief SACK 块的左右序号边界（左闭右开）；有效项数由 sack_count 给出。
    std::array<std::pair<uint32_t, uint32_t>, 4> sack{};
    uint8_t sack_count = 0;
    TcpPayload payload{};

    /// @brief 返回段占用的序号空间：数据字节加上 SYN 和 FIN 各占的一个序号。
    uint32_t sequence_length() const noexcept {
        return static_cast<uint32_t>(payload.size()) + flags.syn + flags.fin;
    }
};

/// @brief 将已校验的入站视图译为本地视角的段；payload 须对应 wire 的载荷，可携带其所有权引用。
TcpSegment decode_segment(const Ipv4View& ip, const TcpView& wire, TcpPayload payload) noexcept;
/// @brief 计算序列化所需的 TCP 头长度（含选项和四字节对齐填充）。
size_t segment_header_length(const TcpSegment& segment) noexcept;
/** @brief 序列化出站段的头部、选项及载荷；IPv4 源地址取自 flow.local_address。
 *  @param out 目标范围，大小须等于段头长度与段载荷长度之和。
 *  @param segment 待编码的出站段。
 *  @param skip_checksum 为 true 时写入用于发送卸载的 IPv4 伪首部折叠和，不取反。
 *  @return 成功返回段总字节数，大小或头部不合法时返回解析错误。
 */
std::expected<size_t, ParseError> encode_segment(std::span<std::byte> out, const TcpSegment& segment,
                                               bool skip_checksum) noexcept;

} // namespace galay::dpdk::tcp

#endif
