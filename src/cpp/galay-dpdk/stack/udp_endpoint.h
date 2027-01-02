/** @file udp_endpoint.h
 *  @brief O(1) 开放寻址 UDP 端口分发与原地应答。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details 回调期间借用报文视图；需要保留数据时转移 mbuf，之后从持有的缓冲区重新取视图。
 */
#ifndef GALAY_DPDK_STACK_UDP_ENDPOINT_H
#define GALAY_DPDK_STACK_UDP_ENDPOINT_H

#include "../core/queue_context.h"
#include <galay/cpp/galay-udp/protocol/udp.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <concepts>
#include <vector>

namespace galay::dpdk::stack {

/// @brief 入口帧的链路地址及借用原始 RX 数据的 IPv4 视图。
struct Ipv4Ingress {
    net::MacAddress source_mac;
    net::MacAddress destination_mac;
    net::Ipv4View ip;
};

/// @brief 本地 UDP 回调的入站信息；IPv4 和 UDP 视图均借用同一报文。
struct UdpDatagram {
    Ipv4Ingress ingress;
    udp::UdpView udp;
};

/// @brief UDP 处理器契约：在队列线程内处理借用视图，可移动 packet 接管报文。
template <typename Handler>
concept UdpHandler = requires(Handler& handler, QueueContext& context, Mbuf& packet, const UdpDatagram& datagram) {
    { handler.on_udp(context, packet, datagram) } -> std::same_as<void>;
};

/// @brief 本队列的 O(1) UDP 目的端口分发器，不拥有注册的处理器。
template <UdpHandler Handler>
class UdpEndpoint {
public:
    /// @brief 注册非零本地端口；端口已绑定时返回错误，handler 须比本端点活得更久。
    std::expected<void, DpdkError> bind(uint16_t port, Handler& handler) {
        if (port == 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
        }
        if (find_slot(port) != kNotFound) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EADDRINUSE});
        }
        if ((m_count + m_tombstones + 1) * 2 > m_table.size()) {
            try {
                rehash(std::bit_ceil(std::max<size_t>(16, (m_count + 1) * 4)));
            } catch (...) {
                return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
            }
        }
        insert_unchecked(port, &handler);
        ++m_count;
        return {};
    }

    /// @brief 解除已绑定的本地 UDP 端口；端口未绑定时返回 false。
    bool unbind(uint16_t port) noexcept {
        const size_t slot = find_slot(port);
        if (slot == kNotFound) {
            return false;
        }
        m_table[slot].state = SlotState::kTombstone;
        m_table[slot].handler = nullptr;
        --m_count;
        ++m_tombstones;
        return true;
    }

    /// @brief 按目的端口 O(1) 调用处理器；返回值只表示是否找到并调用了处理器。
    bool dispatch(QueueContext& context, Mbuf& packet, const UdpDatagram& datagram) {
        const size_t slot = find_slot(datagram.udp.destination_port());
        if (slot != kNotFound) {
            m_table[slot].handler->on_udp(context, packet, datagram);
            return true;
        }
        return false;
    }

private:
    static constexpr size_t kNotFound = ~size_t{0};
    enum class SlotState : uint8_t { kEmpty, kOccupied, kTombstone };

    struct Slot {
        uint16_t port = 0;
        SlotState state = SlotState::kEmpty;
        Handler* handler = nullptr;
    };

    static size_t hash_port(uint16_t port) noexcept {
        return static_cast<size_t>(static_cast<uint32_t>(port) * 2654435761U >> 16);
    }

    size_t find_slot(uint16_t port) const noexcept {
        if (m_table.empty() || port == 0) {
            return kNotFound;
        }
        const size_t mask = m_table.size() - 1;
        size_t idx = hash_port(port) & mask;
        for (size_t probe = 0; probe < m_table.size(); ++probe) {
            const auto& slot = m_table[idx];
            if (slot.state == SlotState::kEmpty) {
                return kNotFound;
            }
            if (slot.state == SlotState::kOccupied && slot.port == port) {
                return idx;
            }
            idx = (idx + 1) & mask;
        }
        return kNotFound;
    }

    void insert_unchecked(uint16_t port, Handler* handler) noexcept {
        const size_t mask = m_table.size() - 1;
        size_t idx = hash_port(port) & mask;
        while (m_table[idx].state == SlotState::kOccupied) {
            idx = (idx + 1) & mask;
        }
        if (m_table[idx].state == SlotState::kTombstone) {
            --m_tombstones;
        }
        m_table[idx] = Slot{port, SlotState::kOccupied, handler};
    }

    static void insert_into(std::vector<Slot>& table, uint16_t port, Handler* handler) noexcept {
        const size_t mask = table.size() - 1;
        size_t idx = hash_port(port) & mask;
        while (table[idx].state == SlotState::kOccupied) {
            idx = (idx + 1) & mask;
        }
        table[idx] = Slot{port, SlotState::kOccupied, handler};
    }

    void rehash(size_t new_size) {
        std::vector<Slot> next(std::bit_ceil(new_size), Slot{});
        for (const auto& slot : m_table) {
            if (slot.state == SlotState::kOccupied) {
                insert_into(next, slot.port, slot.handler);
            }
        }
        m_table = std::move(next);
        m_tombstones = 0;
    }

    std::vector<Slot> m_table;
    size_t m_count = 0;
    size_t m_tombstones = 0;
};

} // namespace galay::dpdk::stack

#endif
