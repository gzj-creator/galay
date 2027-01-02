/** @file arp_resolver.cc
 *  @brief 跨队列邻居更新、默认网关选路、ARP 250ms 重传与 45s 单播预刷新实现。
 */
// DPDK 25.11 includes <rte_ring_elem.h> before extern "C" in <rte_ring.h>,
// leaving rte_ring_create_elem() with C++ linkage unless wrapped here first.
#include <rte_ring_core.h>
extern "C" {
#include <rte_ring_elem.h>
#include <rte_ring.h>
}

#include "arp_resolver.h"
#include <galay/cpp/galay-net/common/binary.h>

#include <algorithm>
#include <cerrno>
#include <utility>
#include <rte_errno.h>

namespace galay::dpdk::stack {
namespace {

constexpr size_t kMaxPending = 128;
constexpr size_t kMaxSolicitations = 256 + kMaxPending;
constexpr uint8_t kMaxSolicitAttempts = 4;
constexpr net::MacAddress kBroadcast{255, 255, 255, 255, 255, 255};

bool same_subnet(net::Ipv4Address a, net::Ipv4Address b, net::Ipv4Address mask) noexcept {
    for (size_t i = 0; i < 4; ++i) {
        if ((a[i] & mask[i]) != (b[i] & mask[i])) {
            return false;
        }
    }
    return true;
}

size_t publish_fanout(const detail::ArpFanoutState* state, size_t sender, ArpUpdate update) noexcept {
    if (!state) {
        return 0;
    }
    size_t dropped = 0;
    for (size_t worker = 0; worker < state->rings.size(); ++worker) {
        if (worker != sender && rte_ring_enqueue_elem(state->rings[worker], &update, sizeof(update)) != 0) {
            ++dropped;
        }
    }
    return dropped;
}

} // namespace

detail::ArpFanoutState::~ArpFanoutState() {
    for (auto* ring : rings) {
        rte_ring_free(ring);
    }
}

std::expected<ArpFanout, DpdkError> ArpFanout::create(const std::string& name, uint16_t workers, int socket_id) {
    if (name.empty() || workers == 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    try {
        auto state = std::make_shared<detail::ArpFanoutState>();
        state->rings.reserve(workers);
        const int numa = socket_id < 0 ? SOCKET_ID_ANY : socket_id;
        for (uint16_t worker = 0; worker < workers; ++worker) {
            const auto ring_name = name + "_" + std::to_string(worker);
            auto* ring = rte_ring_create_elem(ring_name.c_str(), sizeof(ArpUpdate), 256, numa, RING_F_SC_DEQ);
            if (!ring) {
                return std::unexpected(DpdkError{DpdkErrorCode::kRingCreateFailed, rte_errno});
            }
            state->rings.push_back(ring);
        }
        return ArpFanout{std::move(state)};
    } catch (...) {
        return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
    }
}

size_t ArpFanout::publish(size_t sender, ArpUpdate update) noexcept {
    return publish_fanout(m_state.get(), sender, update);
}

std::optional<ArpUpdate> ArpFanout::receive(size_t worker) noexcept {
    if (!m_state || worker >= m_state->rings.size()) {
        return std::nullopt;
    }
    ArpUpdate update;
    if (rte_ring_dequeue_elem(m_state->rings[worker], &update, sizeof(update)) != 0) {
        return std::nullopt;
    }
    return update;
}

ArpResolver::ArpResolver(net::Ipv4Address ip, net::MacAddress mac, uint64_t tsc_hz, ArpFanout* fanout,
                         Ipv4RouteConfig route)
    : m_ip(ip), m_mac(mac), m_route(route), m_second(std::max<uint64_t>(tsc_hz, 1)),
      m_retry_interval(std::max<uint64_t>(m_second / 4, 1)), m_table(m_second * 60),
      m_fanout(fanout ? fanout->m_state : nullptr) {
    m_pending.reserve(kMaxPending);
    m_solicitations.reserve(kMaxSolicitations);
}

net::Ipv4Address ArpResolver::resolve_next_hop(net::Ipv4Address destination) const noexcept {
    return same_subnet(destination, m_ip, m_route.netmask) ? destination : m_route.gateway;
}

bool ArpResolver::is_valid_neighbor(net::Ipv4Address ip) const noexcept {
    if (ip == m_ip || ip[0] == 0 || ip[0] == 127 || ip[0] >= 224) {
        return false;
    }
    return same_subnet(ip, m_ip, m_route.netmask) ||
           (m_route.gateway != net::Ipv4Address{} && ip == m_route.gateway);
}

bool ArpResolver::within_solicitation_window(const SolicitTracker& tracker, uint64_t now) const noexcept {
    return now < tracker.last_solicited || now - tracker.last_solicited < m_second;
}

void ArpResolver::record_solicitation(net::Ipv4Address ip, uint64_t now, uint8_t attempts) noexcept {
    const auto tracker = std::ranges::find(m_solicitations, ip, &SolicitTracker::address);
    if (tracker != m_solicitations.end()) {
        *tracker = SolicitTracker{ip, now, now, now, attempts};
        return;
    }
    if (m_solicitations.size() < kMaxSolicitations) {
        m_solicitations.push_back(SolicitTracker{ip, now, now, now, attempts});
        return;
    }
    auto oldest_non_pending = m_solicitations.end();
    auto oldest_any = m_solicitations.begin();
    for (auto it = m_solicitations.begin(); it != m_solicitations.end(); ++it) {
        if (it->last_solicited < oldest_any->last_solicited) {
            oldest_any = it;
        }
        if (it->attempts == 0 || !has_pending_for(it->address)) {
            if (oldest_non_pending == m_solicitations.end() ||
                it->last_solicited < oldest_non_pending->last_solicited) {
                oldest_non_pending = it;
            }
        }
    }
    const auto victim = oldest_non_pending != m_solicitations.end() ? oldest_non_pending : oldest_any;
    *victim = SolicitTracker{ip, now, now, now, attempts};
}

void ArpResolver::erase_solicitation(net::Ipv4Address ip) noexcept {
    if (!m_solicitations.empty()) {
        std::erase_if(m_solicitations, [ip](const SolicitTracker& tracker) { return tracker.address == ip; });
    }
}

bool ArpResolver::is_solicited_or_known(net::Ipv4Address ip, uint64_t now) noexcept {
    if (!is_valid_neighbor(ip)) {
        return false;
    }
    if (lookup(ip, now).has_value() || has_pending_for(ip)) {
        return true;
    }
    return std::ranges::any_of(m_solicitations, [this, ip, now](const SolicitTracker& tracker) {
        return tracker.address == ip && within_solicitation_window(tracker, now);
    });
}

bool ArpResolver::learn_reply(QueueContext& context, net::Ipv4Address ip, net::MacAddress mac) {
    if (is_solicited_or_known(ip, context.now_tsc())) {
        return learn(context, ip, mac);
    }
    if (m_fanout && is_valid_neighbor(ip)) {
        m_broadcast_drops += publish_fanout(m_fanout.get(), context.queue_id(), {ip, mac, true, context.now_tsc()});
    }
    return false;
}

bool ArpResolver::has_pending_for(net::Ipv4Address ip) const noexcept {
    return !m_pending.empty() &&
           std::ranges::any_of(m_pending, [ip](const Pending& entry) { return entry.address == ip; });
}

bool ArpResolver::flush_pending_for(QueueContext& context, net::MacAddress mac, net::Ipv4Address ip) {
    if (m_pending.empty()) {
        return false;
    }
    bool any_remaining_for_ip = false;
    size_t kept = 0;
    for (size_t index = 0; index < m_pending.size(); ++index) {
        auto& pending = m_pending[index];
        if (pending.address == ip) {
            if (!any_remaining_for_ip && !context.tx_is_full() &&
                send_resolved(context, mac, std::move(pending.packet))) {
                continue;
            }
            any_remaining_for_ip = true;
        }
        if (kept != index) {
            m_pending[kept] = std::move(pending);
        }
        ++kept;
    }
    m_pending.resize(kept);
    return any_remaining_for_ip;
}

bool ArpResolver::learn(QueueContext& context, net::Ipv4Address ip, net::MacAddress mac) {
    if (!is_valid_neighbor(ip) || !m_table.learn(ip, mac, context.now_tsc())) {
        return false;
    }
    m_broadcast_drops += publish_fanout(m_fanout.get(), context.queue_id(), {ip, mac});
    erase_solicitation(ip);
    // TX 满时剩余待发帧留待后续 on_tick 继续冲刷。
    static_cast<void>(flush_pending_for(context, mac, ip));
    return true;
}

bool ArpResolver::update_existing(QueueContext& context, net::Ipv4Address ip, net::MacAddress mac) {
    if (!is_valid_neighbor(ip) || !m_table.update_existing(ip, mac, context.now_tsc())) {
        return false;
    }
    m_broadcast_drops += publish_fanout(m_fanout.get(), context.queue_id(), {ip, mac});
    erase_solicitation(ip);
    // TX 满时剩余待发帧留待后续 on_tick 继续冲刷。
    static_cast<void>(flush_pending_for(context, mac, ip));
    return true;
}

void ArpResolver::confirm_reachable(net::Ipv4Address destination, uint64_t now) noexcept {
    if (m_table.confirm_reachable(resolve_next_hop(destination), now)) {
        ++m_reachable_confirmations;
    }
}

std::expected<void, DpdkError>
ArpResolver::send_resolved(QueueContext& context, net::MacAddress mac, Mbuf&& packet) {
    net::write_octets(packet.data(), 0, mac);
    return context.send(std::move(packet));
}

std::expected<void, DpdkError> ArpResolver::solicit(QueueContext& context, net::Ipv4Address ip,
                                                  std::optional<net::MacAddress> unicast_target) {
    auto request = context.allocate_header(0, net::EthernetView::kHeaderLength + arp::ArpMessage::kWireSize);
    if (!request) {
        return std::unexpected(request.error());
    }
    auto frame = request->data();
    const net::MacAddress dst_mac = unicast_target.value_or(kBroadcast);
    const net::MacAddress arp_target_mac = unicast_target.value_or(net::MacAddress{});
    if (!net::write_ethernet(frame, dst_mac, m_mac, net::kEtherTypeArp) ||
        !arp::write_arp(frame.subspan(net::EthernetView::kHeaderLength),
                        {arp::ArpOperation::kRequest, m_mac, m_ip, arp_target_mac, ip})) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPacketEncodeFailed, EINVAL});
    }
    return context.send(std::move(*request));
}

arp::ArpLookupResult ArpResolver::resolve_for_tx(QueueContext& context, net::Ipv4Address destination) {
    const net::Ipv4Address next_hop = resolve_next_hop(destination);
    if (has_pending_for(next_hop)) {
        return {};
    }
    const uint64_t now = context.now_tsc();
    const auto status = m_table.lookup_status(next_hop, now);
    if (status.mac && status.should_refresh && context.tx_free_slots() >= 2) {
        if (solicit(context, next_hop, status.mac)) {
            record_solicitation(next_hop, now, 0);
        } else {
            ++m_refresh_drops;
        }
    }
    return status;
}

std::expected<void, DpdkError> ArpResolver::transmit(QueueContext& context, net::Ipv4Address destination, Mbuf&& packet) {
    if (!packet || packet.data().size() < net::EthernetView::kHeaderLength ||
        destination[0] == 0 || destination[0] == 127 || destination[0] >= 224 || destination == m_ip) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const net::Ipv4Address next_hop = resolve_next_hop(destination);
    if (next_hop == net::Ipv4Address{}) {
        return std::unexpected(DpdkError{DpdkErrorCode::kNetworkUnreachable, ENETUNREACH});
    }
    if (next_hop[0] == 0 || next_hop[0] == 127 || next_hop[0] >= 224 || next_hop == m_ip) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const uint64_t now = context.now_tsc();
    const auto resolved = m_table.lookup_status(next_hop, now);
    if (resolved.mac) {
        if (flush_pending_for(context, *resolved.mac, next_hop)) {
            if (m_pending.size() == kMaxPending) {
                return std::unexpected(DpdkError{DpdkErrorCode::kArpPendingFull, ENOBUFS});
            }
            m_pending.push_back(Pending{next_hop, std::move(packet), now});
            return {};
        }
        if (resolved.should_refresh && context.tx_free_slots() >= 2) {
            if (solicit(context, next_hop, resolved.mac)) {
                record_solicitation(next_hop, now, 0);
            } else {
                ++m_refresh_drops;
            }
        }
        return send_resolved(context, *resolved.mac, std::move(packet));
    }
    if (m_pending.size() == kMaxPending) {
        return std::unexpected(DpdkError{DpdkErrorCode::kArpPendingFull, ENOBUFS});
    }
    const bool had_pending = has_pending_for(next_hop);
    const auto tracker = std::ranges::find(m_solicitations, next_hop, &SolicitTracker::address);
    if (tracker == m_solicitations.end() || tracker->attempts == 0 ||
        (!had_pending && !within_solicitation_window(*tracker, now))) {
        const auto sent = solicit(context, next_hop);
        if (!sent) {
            return std::unexpected(sent.error());
        }
        record_solicitation(next_hop, now, 1);
    } else {
        tracker->last_queued = now;
    }
    m_pending.push_back(Pending{next_hop, std::move(packet), now});
    return {};
}

void ArpResolver::on_tick(QueueContext& context) {
    const uint64_t now = context.now_tsc();
    if (m_fanout && context.queue_id() < m_fanout->rings.size()) {
        auto* ring = m_fanout->rings[context.queue_id()];
        for (size_t drained = 0; drained < 32; ++drained) {
            ArpUpdate update;
            if (rte_ring_dequeue_elem(ring, &update, sizeof(update)) != 0) {
                break;
            }
            if (update.requires_solicitation) {
                const auto tracker = std::ranges::find(m_solicitations, update.address, &SolicitTracker::address);
                if (tracker == m_solicitations.end() || update.received_at < tracker->first_solicited ||
                    !within_solicitation_window(*tracker, update.received_at) ||
                    !within_solicitation_window(*tracker, now)) {
                    continue;
                }
            }
            if (!is_valid_neighbor(update.address) || !m_table.learn(update.address, update.mac, now)) {
                ++m_broadcast_drops;
                continue;
            }
            erase_solicitation(update.address);
            if (update.requires_solicitation) {
                m_broadcast_drops += publish_fanout(m_fanout.get(), context.queue_id(), {update.address, update.mac});
            }
        }
    }
    std::optional<net::Ipv4Address> cached_addr;
    std::optional<net::MacAddress> cached_mac;
    size_t kept = 0;
    for (size_t index = 0; index < m_pending.size(); ++index) {
        auto& pending = m_pending[index];
        if (now >= pending.queued_at && now - pending.queued_at >= m_second) {
            ++m_pending_drops;
            continue;
        }
        if (!cached_addr || *cached_addr != pending.address) {
            cached_addr = pending.address;
            cached_mac = lookup(pending.address, now);
        }
        if (cached_mac && send_resolved(context, *cached_mac, std::move(pending.packet))) {
            continue;
        }
        if (kept != index) {
            m_pending[kept] = std::move(pending);
        }
        ++kept;
    }
    m_pending.resize(kept);

    // 对仍有待发报文且尚未解析的下一跳，前 4 次按 250ms 重试，之后以 1Hz 持续重探测；
    // 无待发报文时仅保留最近一次请求后 1 秒应答接收窗口（覆盖单播预刷新跨 60s 过期及 1s 超时后迟到应答），不再重发请求。
    size_t kept_solicits = 0;
    for (size_t index = 0; index < m_solicitations.size(); ++index) {
        auto& tracker = m_solicitations[index];
        // 学习成功时同步删除 tracker，未解析报文只会按固定寿命过期，故只需检查最新一帧。
        const bool still_pending = tracker.attempts != 0 &&
                                   (now < tracker.last_queued || now - tracker.last_queued < m_second);
        if (!still_pending) {
            if (!within_solicitation_window(tracker, now)) {
                continue;
            }
        } else {
            if (lookup(tracker.address, now).has_value()) {
                continue;
            }
            const uint64_t interval = tracker.attempts < kMaxSolicitAttempts ? m_retry_interval : m_second;
            if (now >= tracker.last_solicited && now - tracker.last_solicited >= interval && !context.tx_is_full()) {
                if (solicit(context, tracker.address)) {
                    tracker.last_solicited = now;
                    if (tracker.attempts < kMaxSolicitAttempts) {
                        ++tracker.attempts;
                    }
                }
            }
        }
        if (kept_solicits != index) {
            m_solicitations[kept_solicits] = tracker;
        }
        ++kept_solicits;
    }
    m_solicitations.resize(kept_solicits);
}

} // namespace galay::dpdk::stack
