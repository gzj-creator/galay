/** @file endpoint.h
 *  @brief 两阶段批处理、无热路径除法、拉模式背压与支持硬件 TSO/MAC 缓存的 DPDK TCP 端点。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details RX Burst 内批量入栈并在批次末尾统一排水，瞬态 TX 满/池忙不静默丢段。
 */
#ifndef GALAY_DPDK_TCP_ENDPOINT_H
#define GALAY_DPDK_TCP_ENDPOINT_H

#include "rss.h"
#include "../stack/ipv4_router.h"

#include <galay/cpp/galay-tcp/protocol/tcp.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <utility>
#include <variant>
#include <rte_cycles.h>

namespace galay::dpdk::tcp {

/// @brief 本队列的 TCP 端点收发计数。
struct TcpEndpointStats {
    /// @brief TCP 结构解析失败的报文数，不含校验失败。
    uint64_t malformed = 0;
    uint64_t bad_checksum = 0;
    /// @brief 仅记录不可恢复的永久编码/参数错误；瞬态背压由拉模式保留重试，不计入丢包。
    uint64_t tx_errors = 0;
    /// @brief 因 TX 批次满、池暂时空或 ARP 暂存满触发的背压暂缓次数（非丢包）。
    uint64_t tx_backpressured = 0;
    /// @brief 最近一次导致永久丢段的错误。
    std::optional<DpdkError> last_tx_error{};
};

/// @brief 主动连接失败原因：TCP 核心错误，或 DPDK/RSS 源端口选择错误。
using TcpConnectError = std::variant<galay::tcp::TcpErrorCode, DpdkError>;

namespace detail {
/// @brief 每个连接槽位的 MAC 缓存；连接代次、ARP epoch 与预刷新时间共同约束命中。
struct TcpNeighborCacheEntry {
    uint64_t arp_epoch = 0;
    uint64_t refresh_at = 0;
    uint32_t generation = 0;
    net::MacAddress mac{};
};

/// @brief 载荷非空时将原始 RX mbuf 引用与底层 buf_len(truesize) 转入 TcpPayload；空载荷不移动 packet。
galay::tcp::TcpPayload retain_input(Mbuf& packet, std::span<const std::byte> payload) noexcept;
/// @brief 利用连接 MAC 缓存、隔离头池及可选硬件 Checksum/TSO 序列化并提交出站 TCP 帧。
std::expected<void, DpdkError> transmit_segment(QueueContext& context, stack::ArpResolver& arp,
                                               net::MacAddress mac, const galay::tcp::TcpSegment& segment,
                                               TcpNeighborCacheEntry* cache);
} // namespace detail

/// @brief 应用回调契约：在队列线程接收事件，可通过传入的核心操作对应连接。
template <typename App>
concept TcpApplication = requires(App& app, galay::tcp::TcpStack& stack, galay::tcp::TcpEvent event) {
    { app.on_tcp_event(stack, std::move(event)) } -> std::same_as<void>;
};

/** @brief 将单队列高性能 TCP 核心连接到两阶段 IPv4 分发、零除法 TSC 时钟与拉模式 TX 队列。
 *  @details 自动检测端口 TSO 能力并开启硬件分段；热路径借助每连接 MAC 缓存避免逐包查 ARP 表。
 */
template <TcpApplication App>
class TcpEndpoint {
public:
    /** @brief 预分配邻居缓存，初始化无除法 TSC 毫秒时钟并自动协商 TSO。
     *  @note 借用 context、stack、app 及非空 port，端点由一个 IPv4 路由器驱动。
     */
    static std::expected<TcpEndpoint, DpdkError> create(
        QueueContext& context, galay::tcp::TcpStack& stack, net::MacAddress mac, App& app,
        uint64_t tsc_hz, uint64_t now_ms = 0, const Port* port = nullptr) noexcept {
        const size_t slots = stack.slot_capacity();
        if (slots > static_cast<size_t>(std::numeric_limits<std::ptrdiff_t>::max()) /
                        sizeof(detail::TcpNeighborCacheEntry)) {
            return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, EOVERFLOW});
        }
        auto cache = std::unique_ptr<detail::TcpNeighborCacheEntry[]>{
            new (std::nothrow) detail::TcpNeighborCacheEntry[slots]};
        if (!cache) {
            return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
        }
        return TcpEndpoint{context, stack, mac, app, tsc_hz, now_ms, port, std::move(cache)};
    }

    TcpEndpoint(TcpEndpoint&&) noexcept = default;
    TcpEndpoint& operator=(TcpEndpoint&&) = delete;

    net::Ipv4Address address() const noexcept { return m_stack.config().address; }
    net::MacAddress mac() const noexcept { return m_mac; }
    uint64_t tsc_hz() const noexcept { return m_tsc_hz; }

    /** @brief 为当前队列选择源端口并启动主动握手；多队列时须在构造时传入 Port 或使用 connect_with_pool。
     */
    std::expected<galay::tcp::ConnectionId, TcpConnectError>
    connect(net::Ipv4Address remote, uint16_t remote_port, uint32_t entropy, EphemeralPorts range = {}) {
        if (m_port) {
            const auto local = select_source_port(m_stack, *m_port, m_context.queue_id(),
                                                  remote, remote_port, entropy, range);
            if (!local) {
                return std::unexpected(TcpConnectError{local.error()});
            }
            const auto connected = m_stack.connect(remote, remote_port, *local);
            if (!connected) {
                return std::unexpected(TcpConnectError{connected.error()});
            }
            return make_connect_ok(*connected);
        }
        // 未传入 Port 时仅适用于单队列：直接按 entropy 扫描可用临时端口。
        if (!range.first || range.first > range.last || !remote_port) {
            return std::unexpected(TcpConnectError{DpdkError{DpdkErrorCode::kParamInvalid, EINVAL}});
        }
        const uint32_t count = static_cast<uint32_t>(range.last) - range.first + 1;
        const uint32_t start = entropy % count;
        std::optional<uint16_t> reusable_tw;
        for (uint32_t offset = 0; offset < count; ++offset) {
            const auto candidate = static_cast<uint16_t>(range.first + (start + offset) % count);
            if (m_stack.port_available(remote, remote_port, candidate)) {
                const auto connected = m_stack.connect(remote, remote_port, candidate);
                if (!connected) {
                    return std::unexpected(TcpConnectError{connected.error()});
                }
                return make_connect_ok(*connected);
            }
            if (!reusable_tw && m_stack.port_reusable_time_wait(remote, remote_port, candidate)) {
                reusable_tw = candidate;
            }
        }
        if (reusable_tw) {
            const auto connected = m_stack.connect(remote, remote_port, *reusable_tw);
            if (!connected) {
                return std::unexpected(TcpConnectError{connected.error()});
            }
            return make_connect_ok(*connected);
        }
        return std::unexpected(TcpConnectError{DpdkError{DpdkErrorCode::kSourcePortUnavailable, EADDRNOTAVAIL}});
    }

    /// @brief 使用预分桶 O(1) SourcePortPool 启动主动连接。
    std::expected<galay::tcp::ConnectionId, TcpConnectError>
    connect_with_pool(net::Ipv4Address remote, uint16_t remote_port, SourcePortPool& pool) {
        const auto local = pool.acquire(m_stack);
        if (!local) {
            return std::unexpected(TcpConnectError{local.error()});
        }
        const auto connected = m_stack.connect(remote, remote_port, *local);
        if (!connected) {
            return std::unexpected(TcpConnectError{connected.error()});
        }
        return make_connect_ok(*connected);
    }

    /// @brief 第一阶段（RX Burst 内逐包）：仅校验解析并批量入栈，不触发逐包 drain 与逐包除法。
    void on_tcp_packet(QueueContext& context, Mbuf& packet, const stack::Ipv4Ingress& ingress,
                       [[maybe_unused]] stack::ArpResolver& arp) {
        if (&context != &m_context) {
            return;
        }
        const auto status = packet.l4_checksum();
        if (status == ChecksumStatus::kBad) {
            ++m_stats.bad_checksum;
            return;
        }
        const auto wire = galay::tcp::parse_tcp(ingress.ip.payload(), ingress.ip.source(), ingress.ip.destination(),
                                               status == ChecksumStatus::kGood);
        if (!wire) {
            if (wire.error().code() == net::ParseErrorCode::kBadChecksum) {
                ++m_stats.bad_checksum;
            } else {
                ++m_stats.malformed;
            }
            return;
        }
        if (!m_in_burst) {
            advance();
            m_stack.begin_rx_burst();
            m_in_burst = true;
        }
        m_stack.input(galay::tcp::decode_segment(ingress.ip, *wire, detail::retain_input(packet, wire->payload())));
    }

    /// @brief 第二阶段（RX Burst 末尾）：合并提交本批 ACK 与邻居可达续期，再统一交付事件与按配额拉取发包。
    void on_rx_burst_complete(QueueContext& context, stack::ArpResolver& arp) {
        if (&context != &m_context) {
            return;
        }
        // 顺带批量释放跨线程归还的 mbuf，忽略本次回收计数。
        static_cast<void>(m_context.drain_returned_mbufs());
        if (m_in_burst) {
            const uint64_t now = m_context.now_tsc();
            m_stack.finish_rx_burst([&](net::Ipv4Address peer_ip) noexcept {
                arp.confirm_reachable(peer_ip, now);
            });
            m_in_burst = false;
        }
        drain(arp);
    }

    /// @brief 每轮推进毫秒定时器、驱动异步流命令并按底层剩余槽位拉取待发段。
    void on_tick(QueueContext& context, stack::ArpResolver& arp) {
        if (&context != &m_context) {
            return;
        }
        // 顺带批量释放跨线程归还的 mbuf，忽略本次回收计数。
        static_cast<void>(m_context.drain_returned_mbufs());
        advance();
        if constexpr (requires { m_app.drive_commands(m_stack); }) {
            m_app.drive_commands(m_stack);
        }
        drain(arp);
    }

    const TcpEndpointStats& stats() const noexcept { return m_stats; }

private:
    TcpEndpoint(QueueContext& context, galay::tcp::TcpStack& stack, net::MacAddress mac, App& app,
                uint64_t tsc_hz, uint64_t now_ms, const Port* port,
                std::unique_ptr<detail::TcpNeighborCacheEntry[]> cache) noexcept
        : m_context(context), m_stack(stack), m_port(port), m_mac(mac), m_app(app),
          m_neighbor_cache(std::move(cache)), m_tsc_hz(tsc_hz), m_base(dpdk::detail::read_tsc()),
          m_ticks_per_ms(std::max<uint64_t>(1, tsc_hz / 1000)),
          m_next_ms_tsc(m_base + m_ticks_per_ms), m_start_ms(now_ms), m_current_ms(now_ms) {
        if (!m_context.has_tso() || !m_context.has_multi_seg_tx()) {
            m_stack.set_max_tso_size(0);
        } else if (m_stack.config().max_tso_size == 0) {
            m_stack.set_max_tso_size(65535u - 60u);
        }
    }

    struct EventDriver {
        TcpEndpoint& endpoint;
        void on_event(galay::tcp::TcpEvent event) { endpoint.m_app.on_tcp_event(endpoint.m_stack, std::move(event)); }
    };

    struct SegmentDriver {
        TcpEndpoint& endpoint;
        stack::ArpResolver& arp;

        bool on_segment(const galay::tcp::TcpSegment& segment) {
            return endpoint.transmit(arp, segment);
        }
    };

    /// @brief 瞬态资源满返回 false 触发拉模式背压（不丢段）；永久性编码错误记入 tx_errors 并跳过。
    bool transmit(stack::ArpResolver& arp, const galay::tcp::TcpSegment& segment) {
        if (m_context.tx_is_full() && m_context.flush().sent == 0) {
            ++m_stats.tx_backpressured;
            return false;
        }
        const auto id = segment.connection;
        auto* cache = id.valid() && id.slot < m_stack.slot_capacity() ? &m_neighbor_cache[id.slot] : nullptr;
        const auto sent = detail::transmit_segment(m_context, arp, m_mac, segment, cache);
        if (!sent) {
            const auto code = sent.error().code();
            if (code == DpdkErrorCode::kMbufAllocFailed || code == DpdkErrorCode::kTxQueueFull ||
                code == DpdkErrorCode::kArpPendingFull) {
                ++m_stats.tx_backpressured;
                return false;
            }
            ++m_stats.tx_errors;
            m_stats.last_tx_error = sent.error();
        }
        return true;
    }

    /// @brief 无除法快速毫秒时钟推进：99.9% 轮次仅执行一次比较，跨越 1ms 仅递增，无 64 位 divq 开销。
    void advance() {
        const uint64_t now = m_context.now_tsc();
        if (now < m_next_ms_tsc) {
            return;
        }
        if (now - m_next_ms_tsc < m_ticks_per_ms) {
            ++m_current_ms;
            m_next_ms_tsc += m_ticks_per_ms;
        } else {
            const uint64_t delta = (now - m_base) / m_ticks_per_ms;
            m_current_ms = m_start_ms + delta;
            m_next_ms_tsc = m_base + (delta + 1) * m_ticks_per_ms;
        }
        m_stack.advance(m_current_ms);
    }

    void drain(stack::ArpResolver& arp) {
        EventDriver events{*this};
        SegmentDriver segments{*this, arp};
        m_stack.drain_events(events);
        // 最多连续拉取两轮 TX 批次（给高速回显充足带宽，同时受实际 PMD TX 环背压自然限流）。
        for (size_t round = 0; round < 2 && m_stack.has_pending_tx(); ++round) {
            uint16_t budget = m_context.tx_free_slots();
            if (budget == 0) {
                if (m_context.flush().sent == 0) {
                    break;
                }
                budget = m_context.tx_free_slots();
            }
            if (budget == 0) {
                break;
            }
            const size_t emitted = m_stack.drain_segments(budget, segments);
            if (emitted < budget) {
                break;
            }
            if (m_context.tx_is_full() && m_context.flush().sent == 0) {
                break;
            }
        }
        m_stack.drain_events(events);
    }

    static std::expected<galay::tcp::ConnectionId, TcpConnectError>
    make_connect_ok(galay::tcp::ConnectionId id) noexcept {
        std::expected<galay::tcp::ConnectionId, TcpConnectError> result{
            std::unexpect, TcpConnectError{DpdkError{DpdkErrorCode::kParamInvalid, 0}}};
        result.emplace(id);
        return result;
    }

    QueueContext& m_context;
    galay::tcp::TcpStack& m_stack;
    const Port* m_port = nullptr;
    net::MacAddress m_mac;
    App& m_app;
    std::unique_ptr<detail::TcpNeighborCacheEntry[]> m_neighbor_cache;
    uint64_t m_tsc_hz;
    uint64_t m_base;
    uint64_t m_ticks_per_ms;
    uint64_t m_next_ms_tsc;
    uint64_t m_start_ms;
    uint64_t m_current_ms;
    bool m_in_burst = false;
    TcpEndpointStats m_stats{};
};

} // namespace galay::dpdk::tcp

#endif
