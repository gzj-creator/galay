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

ArpFanout::ArpFanout(ArpFanout&& other) noexcept : m_rings(std::exchange(other.m_rings, {})) {}

ArpFanout::~ArpFanout() {
    for (auto* ring : m_rings) {
        rte_ring_free(ring);
    }
}

size_t ArpFanout::publish(size_t sender, ArpUpdate update) noexcept {
    size_t dropped = 0;
    for (size_t worker = 0; worker < m_rings.size(); ++worker) {
        if (worker != sender && rte_ring_enqueue_elem(m_rings[worker], &update, sizeof(update)) != 0) {
            ++dropped;
        }
    }
    return dropped;
}

std::optional<ArpUpdate> ArpFanout::receive(size_t worker) noexcept {
    ArpUpdate update;
    if (worker >= m_rings.size() || rte_ring_dequeue_elem(m_rings[worker], &update, sizeof(update)) != 0) {
        return std::nullopt;
    }
    return update;
}

ArpResolver::ArpResolver(Ipv4Address ip, MacAddress mac, uint64_t tsc_hz, ArpFanout* fanout)
    : m_ip(ip), m_mac(mac), m_second(std::max<uint64_t>(tsc_hz, 1)), m_table(m_second * 60), m_fanout(fanout) {
    m_pending.reserve(kMaxPending);
}

bool ArpResolver::learn(QueueContext& context, Ipv4Address ip, MacAddress mac) {
    if (ip == m_ip || !m_table.learn(ip, mac, context.now_tsc())) {
        return false;
    }
    if (m_fanout) {
        m_broadcast_drops += m_fanout->publish(context.queue_id(), ArpUpdate{ip, mac});
    }
    return true;
}

std::expected<void, DpdkError>
ArpResolver::send_resolved(QueueContext& context, MacAddress mac, Mbuf&& packet) {
    write_octets(packet.data(), 0, mac);
    return context.send(std::move(packet));
}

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
    if (std::ranges::none_of(m_pending, [next_hop](const Pending& entry) { return entry.address == next_hop; })) {
        const auto sent = solicit(context, next_hop);
        if (!sent) {
            return std::unexpected(sent.error());
        }
    }
    m_pending.push_back(Pending{next_hop, std::move(packet), context.now_tsc()});
    return {};
}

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
