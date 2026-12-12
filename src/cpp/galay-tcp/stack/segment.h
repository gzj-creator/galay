/** @file segment.h
 *  @brief 与网卡无关的 TCP 段、带 truesize 记账的共享载荷及头部分离编码器。
 *  @author galay-tcp
 *  @version 2.0
 *  @details 支持共享外部缓冲区、truesize 记账、TSO 超大段与链式发送。
 */
#ifndef GALAY_TCP_STACK_SEGMENT_H
#define GALAY_TCP_STACK_SEGMENT_H

#include "../protocol/tcp.h"

#include <vector>

namespace galay::tcp {

/// @brief 紧凑 8 字节队列内连接句柄；支持 O(1) 槽位直接寻址与代次防悬挂。
struct ConnectionId {
    uint32_t slot = 0;
    uint32_t generation = 0;

    constexpr bool valid() const noexcept { return generation != 0; }
    bool operator==(const ConnectionId&) const noexcept = default;
};

/// @brief 单线程使用的只读载荷，既可借用字节，也可通过引用回调共享底层缓冲区所有权。
class TcpPayload {
public:
    /// @brief 增加或释放底层缓冲区引用的回调；owner 由 adopt 提供。
    using Ref = void (*)(void*) noexcept;

    TcpPayload() noexcept = default;
    TcpPayload(const TcpPayload& other) noexcept;
    TcpPayload& operator=(const TcpPayload& other) noexcept;
    TcpPayload(TcpPayload&& other) noexcept;
    TcpPayload& operator=(TcpPayload&& other) noexcept;
    ~TcpPayload();

    /// @brief 仅借用 bytes；调用者须保证字节在所有借用视图和子切片使用期间有效。
    static TcpPayload borrow(std::span<const std::byte> bytes) noexcept;
    /// @brief 借用多段散列载荷切片视图；若被拷贝（如测试捕获 Sink）会自动实体化为连续拥有载荷。
    static TcpPayload borrow_spans(std::span<const std::span<const std::byte>> spans) noexcept;
    /** @brief 接管 owner 的一个既有引用，不调用 retain。
     *  @param bytes 借用 owner 管理的缓冲区。
     *  @param owner 非空时必须提供有效的 retain 和 release；为空时只借用。
     *  @param retain 复制或切片时增加引用的回调。
     *  @param release 覆盖或销毁载荷时释放引用的回调。
     *  @param truesize 底层物理缓冲区占用字节数；0 表示等于 bytes.size()。
     */
    static TcpPayload adopt(std::span<const std::byte> bytes, void* owner, Ref retain, Ref release,
                            uint32_t truesize = 0) noexcept;
    /// @brief 复制字节到独立的共享缓冲区；空输入返回空载荷。
    static TcpPayload copy(std::span<const std::byte> bytes);
    /// @brief 将多段散列字节单次复制到独立的连续共享缓冲区。
    static TcpPayload copy_spans(std::span<const std::span<const std::byte>> spans, size_t total_size);
    /// @brief 接管已有字节向量的所有权构造共享载荷，避免二次分配与拷贝；空输入返回空载荷。
    static TcpPayload from_vector(std::vector<std::byte>&& bytes);

    /// @brief 取得子视图并保留相同的所有者引用；offset 和 count 须满足 span::subspan 的范围要求。
    TcpPayload slice(size_t offset, size_t count = std::dynamic_extent) const noexcept;
    /// @brief 借用字节视图；仅保存此 span 不会延长缓冲区的生命周期。
    std::span<const std::byte> bytes() const noexcept { return m_bytes; }
    /// @brief 判断当前是否为多段散列借用视图。
    bool is_scattered() const noexcept { return !m_scatter_spans.empty(); }
    /// @brief 返回多段散列切片视图（仅当 is_scattered() 为 true 时非空）。
    std::span<const std::span<const std::byte>> scatter_spans() const noexcept { return m_scatter_spans; }
    /// @brief 返回视图的有效载荷字节数。
    size_t size() const noexcept { return m_scatter_spans.empty() ? m_bytes.size() : m_scatter_size; }
    /// @brief 返回底层物理缓冲区估算占用（用于接收窗口防小包耗尽内存池记账）。
    uint32_t truesize() const noexcept { return m_truesize; }
    /// @brief 判断视图是否没有字节，与是否持有所有者引用无关。
    bool empty() const noexcept { return size() == 0; }
    /// @brief 判断此载荷是否持有底层缓冲区引用。
    bool owns_bytes() const noexcept { return m_owner != nullptr; }
    /// @brief 判断底层缓冲区是否由指定的 retain 回调类型托管（用于零拷贝适配器识别）。
    bool owned_by(Ref retain_fn) const noexcept { return m_owner != nullptr && m_retain == retain_fn; }
    /// @brief 返回底层所有者指针，供传输适配器复用缓冲区。
    void* owner() const noexcept { return m_owner; }

private:
    std::span<const std::byte> m_bytes{};
    std::span<const std::span<const std::byte>> m_scatter_spans{};
    size_t m_scatter_size = 0;
    void* m_owner = nullptr;
    Ref m_retain = nullptr;
    Ref m_release = nullptr;
    uint32_t m_truesize = 0;
};

/// @brief 由本地和远端地址、端口组成的四元组；收发方向不改变本地/远端的角色。
struct TcpFlow {
    net::Ipv4Address local_address{};
    net::Ipv4Address remote_address{};
    uint16_t local_port = 0;
    uint16_t remote_port = 0;

    bool operator==(const TcpFlow&) const noexcept = default;
};

/// @brief 协议核心使用的主机序段字段；window 是未缩放的线路窗口值。
struct TcpSegment {
    TcpFlow flow{};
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
    /// @brief 非零时表示此段为 TSO 超大段，硬件须按 gso_mss 切片。
    uint16_t gso_mss = 0;
    /// @brief 关联的连接句柄；无状态出站段使用无效句柄。
    ConnectionId connection{};
    TcpPayload payload{};

    /// @brief 返回段占用的序号空间：数据字节加上 SYN 和 FIN 各占的一个序号。
    uint32_t sequence_length() const noexcept {
        return static_cast<uint32_t>(payload.size()) + flags.syn + flags.fin;
    }
};

/// @brief 将已校验的入站视图译为本地视角的段；payload 须对应 wire 的载荷，可携带其所有权引用。
TcpSegment decode_segment(const net::Ipv4View& ip, const TcpView& wire, TcpPayload payload) noexcept;
/// @brief 计算序列化所需的 TCP 头长度（含选项和四字节对齐填充）。
size_t segment_header_length(const TcpSegment& segment) noexcept;

/** @brief 仅编码 TCP 头与选项到 header_out，不拷贝载荷（用于多段零拷贝 TX 与 TSO）。
 *  @param header_out 长度至少等于 segment_header_length(segment) 的可写范围。
 *  @param segment 待编码出站段。
 *  @param mode 软件校验、常规硬件校验和卸载或硬件 TSO 卸载。
 *  @return 成功返回写入的头部字节数；参数非法返回解析错误。
 */
std::expected<size_t, net::ParseError> encode_segment_header(std::span<std::byte> header_out,
                                                        const TcpSegment& segment,
                                                        TcpChecksumMode mode) noexcept;

/** @brief 序列化出站段的头部、选项及载荷；IPv4 源地址取自 flow.local_address。
 *  @param out 目标范围，大小须等于段头长度与段载荷长度之和。
 *  @param segment 待编码的出站段。
 *  @param skip_checksum 为 true 时写入用于发送卸载的 IPv4 伪首部折叠和，不取反。
 *  @return 成功返回段总字节数，大小或头部不合法时返回解析错误。
 */
std::expected<size_t, net::ParseError> encode_segment(std::span<std::byte> out, const TcpSegment& segment,
                                                 bool skip_checksum) noexcept;

} // namespace galay::tcp

#endif
