/** @file arp_resolver.cc
 *  @brief 跨队列邻居更新及未知下一跳的延迟发送。
 */
#include "arp_resolver.h"
#include "../common/binary.h"

#include <algorithm>
#include <cerrno>
#include <utility>
#include <rte_errno.h>
#include <rte_ring.h>

namespace galay::dpdk::stack {
namespace {

constexpr size_t kMaxPending = 128;
constexpr MacAddress kBroadcast{255, 255, 255, 255, 255, 255};

} // namespace

/// @brief 按队列编号创建单消费者更新环；中途失败时由局部对象释放已建的环。
std::expected<ArpFanout, DpdkError> ArpFanout::create(const std::string& name, uint16_t workers) {
    if (name.empty() || workers == 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    ArpFanout fanout;
    fanout.m_rings.reserve(workers);
    for (uint16_t worker = 0; worker < workers; ++worker) {
        const auto ring_name = name + "_" + std::to_string(worker);
        auto* ring = rte_ring_create_elem(ring_name.c_str(), sizeof(ArpUpdate), 256, SOCKET_ID_ANY, RING_F_SC_DEQ);
        if (!ring) {
            return std::unexpected(DpdkError{DpdkErrorCode::kQueueSetupFailed, rte_errno});
        }
        fanout.m_rings.push_back(ring);
    }
    return fanout;
}

/// @brief 移入全部更新环并清空源对象的环列表。
ArpFanout::ArpFanout(ArpFanout&& other) noexcept : m_rings(std::exchange(other.m_rings, {})) {}

/// @brief 释放每个更新环；前提是所有发布者和接收者已停止使用。
ArpFanout::~ArpFanout() {
    for (auto* ring : m_rings) {
        rte_ring_free(ring);
    }
}

/// @brief 将更新按值入环，跳过发送队列并累加各环的入队失败数。
size_t ArpFanout::publish(size_t sender, ArpUpdate update) noexcept {
    size_t dropped = 0;
    for (size_t worker = 0; worker < m_rings.size(); ++worker) {
        if (worker != sender && rte_ring_enqueue_elem(m_rings[worker], &update, sizeof(update)) != 0) {
            ++dropped;
        }
    }
    return dropped;
}

/// @brief 从指定消费者的环取一条完整更新，编号非法或未取到时返回空。
std::optional<ArpUpdate> ArpFanout::receive(size_t worker) noexcept {
    ArpUpdate update;
    if (worker >= m_rings.size() || rte_ring_dequeue_elem(m_rings[worker], &update, sizeof(update)) != 0) {
        return std::nullopt;
    }
    return update;
}

/// @brief 将邻居有效期设为 60 秒，并预留固定上限的待发报文空间。
ArpResolver::ArpResolver(Ipv4Address ip, MacAddress mac, uint64_t tsc_hz, ArpFanout* fanout)
    : m_ip(ip), m_mac(mac), m_second(std::max<uint64_t>(tsc_hz, 1)), m_table(m_second * 60), m_fanout(fanout) {
    m_pending.reserve(kMaxPending);
}

/// @brief 拒绝学习本机 IP，以本轮时钟更新邻居表并记录跨队列发布失败。
bool ArpResolver::learn(QueueContext& context, Ipv4Address ip, MacAddress mac) {
    if (ip == m_ip || !m_table.learn(ip, mac, context.now_tsc())) {
        return false;
    }
    if (m_fanout) {
        m_broadcast_drops += m_fanout->publish(context.queue_id(), ArpUpdate{ip, mac});
    }
    return true;
}

/// @brief 直接改写已验证帧的目的地址并提交给队列，不再查找邻居表。
std::expected<void, DpdkError>
ArpResolver::send_resolved(QueueContext& context, MacAddress mac, Mbuf&& packet) {
    write_octets(packet.data(), 0, mac);
    return context.send(std::move(packet));
}

/// @brief 使用本机 IP 和 MAC 构造二层广播请求，目标 MAC 在 ARP 载荷中置零。
std::expected<void, DpdkError> ArpResolver::solicit(QueueContext& context, Ipv4Address ip) {
    auto request = context.allocate(0, EthernetView::kHeaderLength + ArpMessage::kWireSize);
    if (!request) {
        return std::unexpected(request.error());
    }
    auto frame = request->data();
    if (write_ethernet(frame, kBroadcast, m_mac, kEtherTypeArp) != EthernetView::kHeaderLength ||
        !write_arp(frame.subspan(EthernetView::kHeaderLength), {ArpOperation::kRequest, m_mac, m_ip, {}, ip})) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    return context.send(std::move(*request));
}

/// @brief 命中邻居表时直接排队；未命中时为同一下一跳合并解析请求并暂存报文。
std::expected<void, DpdkError> ArpResolver::transmit(QueueContext& context, Ipv4Address next_hop, Mbuf&& packet) {
    if (!packet.is_contiguous() || packet.data().size() < EthernetView::kHeaderLength ||
        next_hop[0] == 0 || next_hop[0] >= 224 || next_hop == m_ip) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    if (const auto mac = lookup(next_hop, context.now_tsc())) {
        return send_resolved(context, *mac, std::move(packet));
    }
    if (m_pending.size() == kMaxPending) {
        return std::unexpected(DpdkError{DpdkErrorCode::kTxQueueFull, ENOBUFS});
    }
    // 同一下一跳有报文待发时，后续报文复用已发起的解析请求。
    if (std::ranges::none_of(m_pending, [next_hop](const Pending& entry) { return entry.address == next_hop; })) {
        const auto sent = solicit(context, next_hop);
        if (!sent) {
            return std::unexpected(sent.error());
        }
    }
    m_pending.push_back(Pending{next_hop, std::move(packet), context.now_tsc()});
    return {};
}

/// @brief 每轮先吸收最多 32 条更新，再释放超时报文并重试已解析但尚未入队的报文。
void ArpResolver::on_tick(QueueContext& context) {
    if (m_fanout) {
        for (size_t drained = 0; drained < 32; ++drained) {
            const auto update = m_fanout->receive(context.queue_id());
            if (!update) {
                break;
            }
            if (!m_table.learn(update->address, update->mac, context.now_tsc())) {
                ++m_broadcast_drops;
            }
        }
    }
    size_t kept = 0;
    for (size_t index = 0; index < m_pending.size(); ++index) {
        auto& pending = m_pending[index];
        if (context.now_tsc() - pending.queued_at >= m_second) {
            ++m_pending_drops;
            continue;
        }
        const auto mac = lookup(pending.address, context.now_tsc());
        if (mac && send_resolved(context, *mac, std::move(pending.packet))) {
            continue;
        }
        if (kept != index) {
            m_pending[kept] = std::move(pending);
        }
        ++kept;
    }
    m_pending.resize(kept);
}

} // namespace galay::dpdk::stack
