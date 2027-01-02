/** @file udp_receiver.h
 *  @brief 单队列 IPv4 UDP 单播与组播订阅，应用直接处理借用的 datagram。
 */
#ifndef GALAY_DPDK_STACK_UDP_RECEIVER_H
#define GALAY_DPDK_STACK_UDP_RECEIVER_H

#include "ipv4_router.h"

#include <algorithm>
#include <cerrno>
#include <compare>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <rte_cycles.h>

namespace galay::dpdk::stack {

/// @brief 组播二层接收方式。预配置模式依赖部署环境把组播帧送入本端口。
enum class UdpMulticastMode : uint8_t { kExactMacFilter, kPreconfigured };

struct UdpSubscription {
    net::Ipv4Address destination{};
    uint16_t port = 0;
    std::optional<net::Ipv4Address> source{};

    auto operator<=>(const UdpSubscription&) const = default;
};

struct UdpReceiverConfig {
    net::Ipv4Address local_address{};
    /// @brief 启动期间借用，on_start 成功后可释放。单播目的地址须等于 local_address。
    std::span<const UdpSubscription> subscriptions{};
    UdpMulticastMode multicast_mode = UdpMulticastMode::kExactMacFilter;
};

template <typename Handler>
concept UdpReceiveHandler = requires(Handler& handler, const UdpDatagram& datagram) {
    { handler.on_udp(datagram) } -> std::same_as<void>;
};

/** @brief 将单播、组播订阅作为一个 PacketHandler 交给 run_app。
 *  @details handler 须比接收器活得更久。视图只在 on_udp 回调内有效。
 *  组播硬件过滤仅配置 MAC；交换机/网卡的组播投递需在部署时准备。
 *  数据面逐包按完整目的 IPv4、目的端口和可选源 IPv4 匹配。
 */
template <UdpReceiveHandler Handler>
class UdpReceiver {
public:
    UdpReceiver(UdpReceiverConfig config, Handler& handler) noexcept : m_config(config), m_handler(handler) {}
    UdpReceiver(const UdpReceiver&) = delete;
    UdpReceiver& operator=(const UdpReceiver&) = delete;

    std::expected<void, DpdkError> on_start(Port& port, QueueContext& context) {
        if (m_router) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EALREADY});
        }
        const auto configured = m_config.subscriptions;
        if (context.port_id() != port.id() || configured.empty() || !is_unicast(m_config.local_address) ||
            configured.size() > static_cast<size_t>(std::numeric_limits<std::ptrdiff_t>::max()) / sizeof(UdpSubscription) ||
            (m_config.multicast_mode != UdpMulticastMode::kExactMacFilter &&
             m_config.multicast_mode != UdpMulticastMode::kPreconfigured)) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
        }
        size_t group_count = 0;
        for (const auto& subscription : configured) {
            const bool multicast = is_multicast(subscription.destination);
            if (subscription.port == 0 || (!multicast && subscription.destination != m_config.local_address) ||
                (subscription.source && !is_unicast(*subscription.source))) {
                return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
            }
            group_count += multicast;
        }

        const auto mac = port.mac_address();
        if (!mac) {
            return std::unexpected(mac.error());
        }
        auto subscriptions = std::unique_ptr<UdpSubscription[]>{new (std::nothrow) UdpSubscription[configured.size()]};
        if (!subscriptions) {
            return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
        }
        const std::span table{subscriptions.get(), configured.size()};
        std::ranges::copy(configured, table.begin());
        std::ranges::sort(table);
        const auto duplicates = std::ranges::unique(table);

        try {
            m_router.emplace(m_config.local_address, *mac, rte_get_tsc_hz(), this);
        } catch (...) {
            m_router.reset();
            return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
        }

        if (group_count != 0 && m_config.multicast_mode == UdpMulticastMode::kExactMacFilter) {
            auto programmed = program_multicast_macs(port, configured, group_count);
            if (!programmed) {
                m_router.reset();
                return std::unexpected(programmed.error());
            }
        }
        m_subscription_count = static_cast<size_t>(duplicates.begin() - table.begin());
        m_subscriptions = std::move(subscriptions);
        m_config.subscriptions = {};
        return {};
    }

    /// @brief 应在 on_start 成功后由同一队列的 PollLoop 调用。
    void on_packets(QueueContext& context, std::span<Mbuf> packets) {
        m_router->on_packets(context, packets);
    }

    void on_tick(QueueContext& context, uint64_t now) {
        m_router->on_tick(context, now);
    }

private:
    friend class Ipv4Router<UdpReceiver>;

    static bool is_unicast(net::Ipv4Address address) noexcept {
        return address[0] != 0 && address[0] != 127 && address[0] < 224;
    }
    static bool is_multicast(net::Ipv4Address address) noexcept { return address[0] >= 224 && address[0] < 240; }

    static net::MacAddress multicast_mac(net::Ipv4Address address) noexcept {
        return {0x01, 0x00, 0x5e, static_cast<uint8_t>(address[1] & 0x7f), address[2], address[3]};
    }

    /// @brief 验证组播 L2/L3 地址对应关系，具体订阅在获得 UDP 目的端口后查找。
    bool accepts_multicast(net::Ipv4Address destination, net::MacAddress mac) const noexcept {
        return is_multicast(destination) && multicast_mac(destination) == mac;
    }

    bool dispatch([[maybe_unused]] QueueContext& context, [[maybe_unused]] Mbuf& packet, const UdpDatagram& datagram) {
        const std::span<const UdpSubscription> subscriptions{m_subscriptions.get(), m_subscription_count};
        UdpSubscription key{datagram.ingress.ip.destination(), datagram.udp.destination_port(), std::nullopt};
        const auto first = std::ranges::lower_bound(subscriptions, key);
        if (first == subscriptions.end() || first->destination != key.destination || first->port != key.port) {
            return false;
        }
        if (first->source) {
            const auto src = datagram.ingress.ip.source();
            if (*first->source != src) {
                bool matched = false;
                for (auto it = first + 1;
                     it != subscriptions.end() && it->destination == key.destination && it->port == key.port;
                     ++it) {
                    if (!it->source || *it->source == src) {
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    return false;
                }
            }
        }
        m_handler.on_udp(datagram);
        return true;
    }

    static std::expected<void, DpdkError>
    program_multicast_macs(Port& port, std::span<const UdpSubscription> subscriptions, size_t group_count) noexcept {
        auto addresses = std::unique_ptr<net::MacAddress[]>{new (std::nothrow) net::MacAddress[group_count]};
        if (!addresses) {
            return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
        }
        size_t index = 0;
        for (const auto& subscription : subscriptions) {
            if (is_multicast(subscription.destination)) {
                addresses[index++] = multicast_mac(subscription.destination);
            }
        }
        const std::span macs{addresses.get(), group_count};
        std::ranges::sort(macs);
        const auto duplicates = std::ranges::unique(macs);
        return port.set_multicast_macs(macs.first(static_cast<size_t>(duplicates.begin() - macs.begin())));
    }

    UdpReceiverConfig m_config;
    Handler& m_handler;
    size_t m_subscription_count = 0;
    std::unique_ptr<UdpSubscription[]> m_subscriptions;
    std::optional<Ipv4Router<UdpReceiver>> m_router;
};

} // namespace galay::dpdk::stack

#endif
