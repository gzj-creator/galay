/** @file tcp.h
 *  @brief TCP 段视图、选项迭代与构造。
 *  @author galay-tcp
 *  @version 1.0
 *  @details 头部及选项先整体校验，迭代与载荷访问不分配内存。
 */
#ifndef GALAY_TCP_PROTOCOL_TCP_H
#define GALAY_TCP_PROTOCOL_TCP_H

#include <galay/cpp/galay-net/protocol/ipv4.h>

#include <optional>
#include <utility>

namespace galay::tcp {

/// @brief TCP 头的八个控制标志；按字段读写，不依赖位域内存布局。
struct TcpFlags {
    bool fin : 1 = false;
    bool syn : 1 = false;
    bool rst : 1 = false;
    bool psh : 1 = false;
    bool ack : 1 = false;
    bool urg : 1 = false;
    bool ece : 1 = false;
    bool cwr : 1 = false;
};

/// @brief 已知 TCP 选项的线路编号；迭代时也可遇到未列举的编号。
enum class TcpOptionKind : uint8_t {
    kEnd = 0, kNoOperation = 1, kMaximumSegmentSize = 2, kWindowScale = 3,
    kSackPermitted = 4, kSack = 5, kTimestamp = 8,
};

/// @brief 借用一个已校验选项的数据，不包含 kind 或 length 字节；NOP 的数据为空。
struct TcpOption {
    TcpOptionKind kind;
    std::span<const std::byte> data;
};

/// @brief 顺序遍历已验证的选项；遇到 EOL 或选项结束即到达末尾。
class TcpOptionIterator {
public:
    /// @brief 读取当前选项；不得在末尾迭代器上解引用。
    TcpOption operator*() const noexcept;
    /// @brief 前进至下一选项；要求当前迭代器尚未到达末尾。
    TcpOptionIterator& operator++() noexcept;
    /// @brief 比较迭代位置；末尾迭代器彼此相等。
    bool operator==(const TcpOptionIterator& other) const noexcept;

private:
    friend class TcpOptionRange;
    /// @brief 从已验证的选项余量构造迭代位置；为空或遇到 EOL 时移至末尾。
    explicit TcpOptionIterator(std::span<const std::byte> remaining) noexcept;

    std::span<const std::byte> m_remaining;
};

/// @brief 借用 TCP 头内的选项区间；不延长原报文的生命周期。
class TcpOptionRange {
public:
    /// @brief 返回首个选项的位置；无选项时等于 end()。
    TcpOptionIterator begin() const noexcept { return TcpOptionIterator{m_options}; }
    /// @brief 返回遍历结束的位置。
    TcpOptionIterator end() const noexcept { return TcpOptionIterator{{}}; }

private:
    friend class TcpView;
    /// @brief 借用已验证的选项区间，不重新解析选项。
    explicit TcpOptionRange(std::span<const std::byte> options) noexcept : m_options(options) {}

    std::span<const std::byte> m_options;
};

/// @brief 借用已校验结构的 TCP 段；数值字段均以主机序返回。
class TcpView {
public:
    static constexpr size_t kMinHeaderLength = 20;

    /// @brief 返回源端口。
    uint16_t source_port() const noexcept;
    /// @brief 返回目的端口。
    uint16_t destination_port() const noexcept;
    /// @brief 返回该段在发送方向的起始序号。
    uint32_t sequence() const noexcept;
    /// @brief 返回 ACK 字段的原始值；是否有效由 ACK 标志决定。
    uint32_t acknowledgement() const noexcept;
    /// @brief 返回含选项和填充的 TCP 头部字节数。
    uint8_t header_length() const noexcept;
    /// @brief 解码 TCP 控制标志。
    TcpFlags flags() const noexcept;
    /// @brief 返回线路窗口值，不应用协商的窗口缩放。
    uint16_t window() const noexcept;
    /// @brief 返回紧急指针字段的原始值，不检查 URG 标志。
    uint16_t urgent_pointer() const noexcept;
    /// @brief 借用选项区间，迭代不会访问 EOL 后的填充。
    TcpOptionRange options() const noexcept;
    /// @brief 借用 TCP 头之后的载荷。
    std::span<const std::byte> payload() const noexcept;

    /// @brief 返回 MSS 选项的字节数；选项缺失时为空。
    std::optional<uint16_t> maximum_segment_size() const noexcept;
    /// @brief 返回窗口缩放移位值，不做协商或限幅；选项缺失时为空。
    std::optional<uint8_t> window_scale() const noexcept;
    /// @brief 判断是否存在 SACK Permitted 选项。
    bool sack_permitted() const noexcept;
    /// @brief 返回时间戳值与回显值（TSval, TSecr）；选项缺失时为空。
    std::optional<std::pair<uint32_t, uint32_t>> timestamp() const noexcept;
    /// @brief 将 SACK 左、右边界（左闭右开）写入 out，返回写入的块数，无选项时返回 0。
    size_t sack_blocks(std::span<std::pair<uint32_t, uint32_t>, 4> out) const noexcept;

private:
    /// @brief 保存已通过结构验证的段及其头部字节数。
    TcpView(std::span<const std::byte> bytes, uint8_t header_length) noexcept
        : m_bytes(bytes), m_header_length(header_length) {}
    /// @brief 验证 TCP 头、选项及所要求的校验和，再构造段视图。
    friend std::expected<TcpView, net::ParseError> parse_tcp(std::span<const std::byte>,
        std::span<const uint8_t, 4>, std::span<const uint8_t, 4>, bool) noexcept;
    /// @brief 借用首个指定类型选项的数据部分；缺失或不带数据时返回空视图。
    std::span<const std::byte> find_option(TcpOptionKind kind) const noexcept;

    std::span<const std::byte> m_bytes;
    uint8_t m_header_length;
};

/// @brief 写入 TCP 头所需的主机序字段和已编码的选项。
struct TcpSpec {
    uint16_t source_port = 0;
    uint16_t destination_port = 0;
    uint32_t sequence = 0;
    uint32_t acknowledgement = 0;
    TcpFlags flags{};
    uint16_t window = 0;
    uint16_t urgent_pointer = 0;
    /// @brief 借用含填充的选项字节，长度须为 4 的倍数且不超过 40 字节。
    std::span<const std::byte> options{};
};

/** @brief 校验 TCP 段的头部、选项和传输层校验和。
 *  @param segment IPv4 载荷中完整的 TCP 段，不含链路层填充。
 *  @param source_address 用于 IPv4 伪首部的源地址。
 *  @param destination_address 用于 IPv4 伪首部的目的地址。
 *  @param skip_checksum 为 true 时仅跳过软件校验和检查，仍验证段结构。
 *  @return 成功返回借用 segment 的视图；失败返回对应解析错误。
 */
std::expected<TcpView, net::ParseError>
parse_tcp(std::span<const std::byte> segment, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept;

/// @brief TCP 校验和生成模式：全软件计算、常规 TX 硬件卸载或 TSO 卸载。
enum class TcpChecksumMode : uint8_t { kSoftware, kHardwareChecksum, kHardwareTso };

/** @brief 仅写入 TCP 头和选项，载荷可位于独立链式分段中。
 *  @param header_out 长度至少为 20 + spec.options.size() 的可写头部缓冲区。
 *  @param spec TCP 头部字段及已填充到 4 字节边界的选项。
 *  @param payload_length 紧随头部之后的载荷总字节数。
 *  @param payload_checksum_sum 仅 kSoftware 模式使用：载荷的未取反主机序累加和（net::internet_checksum_sum）。
 *  @param source_address 用于 IPv4 伪首部的源地址。
 *  @param destination_address 用于 IPv4 伪首部的目的地址。
 *  @param mode 软件计算、常规硬件校验和卸载或硬件 TSO 卸载。
 *  @return 成功返回写入的 TCP 头长；参数或选项非法时返回解析错误。
 */
std::expected<size_t, net::ParseError>
write_tcp_header(std::span<std::byte> header_out, const TcpSpec& spec, size_t payload_length,
                 uint32_t payload_checksum_sum, std::span<const uint8_t, 4> source_address,
                 std::span<const uint8_t, 4> destination_address, TcpChecksumMode mode) noexcept;

/** @brief 写入 TCP 头和选项；载荷须预先位于最小头和填充后的选项之后。
 *  @param out 恰好覆盖整个 TCP 段的目标范围。
 *  @param spec TCP 头部字段及已填充到 4 字节边界的选项。
 *  @param source_address 用于 IPv4 伪首部的源地址。
 *  @param destination_address 用于 IPv4 伪首部的目的地址。
 *  @param skip_checksum 为 true 时校验和字段填入未取反的伪首部折叠和，供发送卸载使用。
 *  @return 成功返回段总字节数；选项或长度非法时返回错误。
 */
std::expected<size_t, net::ParseError>
write_tcp(std::span<std::byte> out, const TcpSpec& spec, std::span<const uint8_t, 4> source_address,
          std::span<const uint8_t, 4> destination_address, bool skip_checksum) noexcept;

} // namespace galay::tcp

#endif
