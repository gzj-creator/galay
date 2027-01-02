#include "check.h"
#include "tcp_fixture.h"

#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/stack/ipv4_router.h>
#include <galay/cpp/galay-dpdk/tcp/endpoint.h>
#include <galay/cpp/galay-kernel/async/async_byte_stream.h>
#include <galay/cpp/galay-kernel/core/timeout.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#define private public
#include <galay/cpp/galay-dpdk/tcp/async_stream.h>
#undef private
#include "examples/cpp/dpdk/ring_fixture.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>
#include <vector>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define GALAY_TEST_HAS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define GALAY_TEST_HAS_SANITIZER 1
#endif
#endif

#ifndef GALAY_TEST_HAS_SANITIZER
namespace {

thread_local int g_t28_fail_after_allocs = -1;

struct ScopedAllocFailure {
    explicit ScopedAllocFailure(int fail_after = 0) noexcept { g_t28_fail_after_allocs = fail_after; }
    ~ScopedAllocFailure() { g_t28_fail_after_allocs = -1; }
};

bool should_inject_t28_alloc_failure() noexcept {
    if (g_t28_fail_after_allocs < 0) {
        return false;
    }
    if (g_t28_fail_after_allocs == 0) {
        g_t28_fail_after_allocs = -1;
        return true;
    }
    --g_t28_fail_after_allocs;
    return false;
}

} // namespace

void* operator new(std::size_t size) {
    if (should_inject_t28_alloc_failure()) {
        throw std::bad_alloc{};
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    throw std::bad_alloc{};
}

void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }

void* operator new(std::size_t size, std::align_val_t alignment) {
    if (should_inject_t28_alloc_failure()) {
        throw std::bad_alloc{};
    }
    const std::size_t align = std::max<std::size_t>(static_cast<std::size_t>(alignment), sizeof(void*));
    const std::size_t rounded = ((size == 0 ? 1 : size) + align - 1) & ~(align - 1);
    void* ptr = nullptr;
    if (::posix_memalign(&ptr, align, rounded) == 0 && ptr != nullptr) {
        return ptr;
    }
    throw std::bad_alloc{};
}

void* operator new[](std::size_t size, std::align_val_t alignment) { return ::operator new(size, alignment); }
void operator delete(void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
#endif

namespace net = galay::net;
namespace arp = galay::arp;
namespace dpdk = galay::dpdk;
namespace stack = dpdk::stack;
namespace tcp = galay::tcp;
namespace fixture = tcp::test;

using galay::dpdk::tcp::DpdkAsyncByteStream;
using galay::dpdk::tcp::DpdkStreamHub;

namespace {

int test_channel_pool_lifetime() {
    auto hub = std::make_unique<DpdkStreamHub>(2);
    const std::weak_ptr pool(hub->m_channel_pool);
    auto cached = hub->acquire_channel({0, 1});
    auto retained = hub->acquire_channel({1, 1});
    CHECK(cached && retained);
    cached.reset();
    hub.reset();
    CHECK(pool.expired());
    CHECK(retained->id == (tcp::ConnectionId{1, 1}));
    retained.reset();
    return 0;
}

// B10 & B11: ARP loopback/off-subnet/unsolicited-reply rejection, GARP Merge_flag update, 42B reply trim, 1Hz re-solicit.
int test_arp_and_router_security(dpdk::QueueContext& local, dpdk::QueueContext& peer) {
    constexpr net::Ipv4Address kLocalIp{192, 0, 2, 1};
    constexpr net::Ipv4Address kKnownPeerIp{192, 0, 2, 10};
    constexpr net::Ipv4Address kUnknownPeerIp{192, 0, 2, 20};
    constexpr net::Ipv4Address kOffSubnetIp{8, 8, 8, 8};
    constexpr net::Ipv4Address kLoopbackIp{127, 0, 0, 1};
    constexpr net::MacAddress kLocalMac{2, 0, 0, 0, 0, 1};
    constexpr net::MacAddress kMac1{2, 0, 0, 0, 0, 10};
    constexpr net::MacAddress kMac2{2, 0, 0, 0, 0, 99};
    constexpr net::MacAddress kBroadcast{255, 255, 255, 255, 255, 255};

    const uint64_t router_hz = std::max<uint64_t>(rte_get_tsc_hz(), 1000000ULL);
    stack::Ipv4Router<void, void> router{kLocalIp, kLocalMac, router_hz, nullptr};
    dpdk::PollLoop loop{router, local};
    local.set_now_tsc(rte_rdtsc());

    // 1) Reject 127.0.0.0/8 and off-subnet IP (!= gateway) in ArpTable & ArpResolver.
    CHECK(!router.arp().learn(local, kLoopbackIp, kMac1));
    CHECK(!router.arp().learn(local, kOffSubnetIp, kMac1));
    CHECK(router.arp().learn(local, kKnownPeerIp, kMac1));
    const uint64_t epoch_before = router.arp().table().epoch();

    // 2) Broadcast Gratuitous ARP for UNKNOWN IP must be filtered (no cache pollution).
    auto make_arp_frame = [&](size_t frame_len, net::MacAddress dst_mac, arp::ArpOperation op,
                              net::MacAddress sha, net::Ipv4Address spa,
                              net::MacAddress tha, net::Ipv4Address tpa) {
        auto pkt = peer.allocate(0, frame_len);
        if (!pkt) {
            return dpdk::Mbuf{};
        }
        std::ranges::fill(pkt->data(), std::byte{0xdd});
        if (!net::write_ethernet(pkt->data(), dst_mac, sha, net::kEtherTypeArp) ||
            !arp::write_arp(pkt->data().subspan(14), {op, sha, spa, tha, tpa})) {
            return dpdk::Mbuf{};
        }
        return std::move(*pkt);
    };

    auto garp_unknown = make_arp_frame(60, kBroadcast, arp::ArpOperation::kRequest,
                                       kMac2, kUnknownPeerIp, kBroadcast, kUnknownPeerIp);
    CHECK(garp_unknown && peer.send(std::move(garp_unknown)) && peer.flush().sent == 1);
    CHECK(loop.poll_once().received == 1);
    CHECK(!router.arp().lookup(kUnknownPeerIp, local.now_tsc()).has_value());

    // 3) Broadcast Gratuitous ARP for EXISTING neighbor (VRRP failover) MUST update MAC & increment epoch!
    auto garp_known = make_arp_frame(60, kBroadcast, arp::ArpOperation::kRequest,
                                     kMac2, kKnownPeerIp, kBroadcast, kKnownPeerIp);
    CHECK(garp_known && peer.send(std::move(garp_known)) && peer.flush().sent == 1);
    CHECK(loop.poll_once().received == 1);
    CHECK(router.arp().lookup(kKnownPeerIp, local.now_tsc()) == kMac2);
    CHECK(router.arp().table().epoch() > epoch_before);

    // 4) Unsolicited unicast ARP Reply for un-solicited new IP must be rejected!
    auto unsol_reply = make_arp_frame(60, kLocalMac, arp::ArpOperation::kReply,
                                      kMac1, kUnknownPeerIp, kLocalMac, kLocalIp);
    CHECK(unsol_reply && peer.send(std::move(unsol_reply)) && peer.flush().sent == 1);
    CHECK(loop.poll_once().received == 1);
    CHECK(!router.arp().lookup(kUnknownPeerIp, local.now_tsc()).has_value());

    // 5) Oversized 100-byte ARP Request must produce a trimmed 42-byte ARP Reply (no Etherleak of 0xdd padding!).
    auto padded_req = make_arp_frame(100, kBroadcast, arp::ArpOperation::kRequest,
                                     kMac1, kUnknownPeerIp, {}, kLocalIp);
    CHECK(padded_req && peer.send(std::move(padded_req)) && peer.flush().sent == 1);
    const auto polled = loop.poll_once();
    CHECK(polled.received == 1 && polled.tx.sent == 1);
    std::array<dpdk::Mbuf, 1> reply_rx;
    CHECK(peer.receive(reply_rx) == 1);
    CHECK(reply_rx[0].packet_length() == 42 && reply_rx[0].data().size() == 42);

    // 6) B10: 1Hz re-solicitation after initial 4 x 250ms attempts when pending packets remain queued.
    const uint64_t hz = 1000000;
    stack::ArpResolver resolver{kLocalIp, kLocalMac, hz};
    constexpr net::Ipv4Address kSlowBootIp{192, 0, 2, 99};
    uint64_t tsc = 1000;
    local.set_now_tsc(tsc);
    auto p0 = local.allocate(0, 60);
    CHECK(p0 && resolver.transmit(local, kSlowBootIp, std::move(*p0)) && local.flush().sent == 1);
    CHECK(peer.receive(reply_rx) == 1); // Initial attempt #1 at t=0

    // Advance 3 x 250ms -> attempts #2, #3, #4 (reaches kMaxSolicitAttempts == 4 at t=750ms).
    for (int i = 1; i <= 3; ++i) {
        tsc += hz / 4;
        local.set_now_tsc(tsc);
        resolver.on_tick(local);
        CHECK(local.flush().sent == 1 && peer.receive(reply_rx) == 1);
    }
    // Queue a fresh TCP SYN retry packet at t=900ms so still_pending stays true past t=1000ms.
    tsc = 1000 + (hz * 9) / 10;
    local.set_now_tsc(tsc);
    auto syn_retry = local.allocate(0, 60);
    CHECK(syn_retry && resolver.transmit(local, kSlowBootIp, std::move(*syn_retry)));
    CHECK(local.flush().sent == 0);

    // At t = 750ms + 1000ms = 1750ms, 1Hz re-solicitation MUST emit another ARP request!
    tsc = 1000 + (hz * 175) / 100;
    local.set_now_tsc(tsc);
    resolver.on_tick(local);
    CHECK(local.flush().sent == 1 && peer.receive(reply_rx) == 1);

    // 7) R1-17: Pre-refresh unicast solicitation reply arriving across the 60.0s TTL boundary MUST be accepted,
    // and post-pending solicitation reply arriving in (1.0s, 1.75s) MUST be accepted without re-soliciting!
    {
        constexpr net::Ipv4Address kRefreshPeerIp{192, 0, 2, 31};
        constexpr net::Ipv4Address kLatePeerIp{192, 0, 2, 32};
        constexpr net::Ipv4Address kExpiredSolicitIp{192, 0, 2, 33};
        const uint64_t r_hz = 1000000;
        stack::Ipv4Router<void, void> r_router{kLocalIp, kLocalMac, r_hz, nullptr};
        const auto deliver_at = [&](uint64_t at_tsc, dpdk::Mbuf&& frame) {
            if (!frame || !peer.send(std::move(frame)) || peer.flush().sent != 1) {
                return false;
            }
            std::array<dpdk::Mbuf, 1> rx_batch;
            if (local.receive(rx_batch) != 1) {
                return false;
            }
            local.set_now_tsc(at_tsc);
            r_router.on_packets(local, rx_batch);
            return true;
        };

        uint64_t r_tsc = 1000000;
        local.set_now_tsc(r_tsc);
        CHECK(r_router.arp().learn(local, kRefreshPeerIp, kMac1));

        // At 59.9s (age >= 45s, < 60s), resolve_for_tx emits unicast pre-refresh and records m_solicitations window.
        r_tsc += 59 * r_hz + (r_hz * 9) / 10;
        local.set_now_tsc(r_tsc);
        const auto pre = r_router.arp().resolve_for_tx(local, kRefreshPeerIp);
        CHECK(pre.mac == kMac1 && pre.should_refresh);
        CHECK(local.flush().sent == 1 && peer.receive(reply_rx) == 1);

        // Tick at 59.95s (still in ArpTable) and 60.02s (expired from ArpTable): must retain window & NOT re-solicit!
        local.set_now_tsc(1000000 + 59 * r_hz + (r_hz * 95) / 100);
        r_router.on_tick(local, local.now_tsc());
        CHECK(local.flush().sent == 0);
        local.set_now_tsc(1000000 + 60 * r_hz + (r_hz * 2) / 100);
        r_router.on_tick(local, local.now_tsc());
        CHECK(local.flush().sent == 0);

        // At 60.05s (past 60.0s TTL, within 1.0s of 59.9s pre-refresh), unicast ARP Reply MUST be accepted!
        const uint64_t t_refresh_reply = 1000000 + 60 * r_hz + (r_hz * 5) / 100;
        CHECK(deliver_at(t_refresh_reply, make_arp_frame(60, kLocalMac, arp::ArpOperation::kReply,
                                                         kMac2, kRefreshPeerIp, kLocalMac, kLocalIp)));
        CHECK(r_router.arp().lookup(kRefreshPeerIp, t_refresh_reply) == kMac2);

        // Post-pending window (1.0s, 1.75s): solicit at 0, 250ms, 500ms, 750ms; pending drops at 1.0s; reply at 1.3s!
        const uint64_t u0 = 100 * r_hz;
        local.set_now_tsc(u0);
        auto late_pkt = local.allocate(0, 60);
        CHECK(late_pkt && r_router.arp().transmit(local, kLatePeerIp, std::move(*late_pkt)) && local.flush().sent == 1);
        CHECK(peer.receive(reply_rx) == 1);
        for (int i = 1; i <= 3; ++i) {
            local.set_now_tsc(u0 + static_cast<uint64_t>(i) * (r_hz / 4));
            r_router.on_tick(local, local.now_tsc());
            CHECK(local.flush().sent == 1 && peer.receive(reply_rx) == 1);
        }
        // At u0 + 1.0s, pending packet expires (m_pending becomes empty), no new ARP request is sent.
        local.set_now_tsc(u0 + r_hz);
        r_router.on_tick(local, local.now_tsc());
        CHECK(r_router.arp().pending_drops() == 1 && !r_router.arp().has_pending() && local.flush().sent == 0);

        // At u0 + 1.3s (< 0.75s + 1.0s), late unicast ARP Reply MUST be accepted!
        const uint64_t t_late_reply = u0 + (r_hz * 13) / 10;
        CHECK(deliver_at(t_late_reply, make_arp_frame(60, kLocalMac, arp::ArpOperation::kReply,
                                                      kMac1, kLatePeerIp, kLocalMac, kLocalIp)));
        CHECK(r_router.arp().lookup(kLatePeerIp, t_late_reply) == kMac1);

        // At >= 1.75s (>= 0.75s + 1.0s), late unicast ARP Reply MUST be rejected!
        const uint64_t v0 = 200 * r_hz;
        local.set_now_tsc(v0);
        auto exp_pkt = local.allocate(0, 60);
        CHECK(exp_pkt && r_router.arp().transmit(local, kExpiredSolicitIp, std::move(*exp_pkt)) && local.flush().sent == 1);
        CHECK(peer.receive(reply_rx) == 1);
        for (int i = 1; i <= 3; ++i) {
            local.set_now_tsc(v0 + static_cast<uint64_t>(i) * (r_hz / 4));
            r_router.on_tick(local, local.now_tsc());
            CHECK(local.flush().sent == 1 && peer.receive(reply_rx) == 1);
        }
        local.set_now_tsc(v0 + r_hz);
        r_router.on_tick(local, local.now_tsc());
        CHECK(!r_router.arp().has_pending() && local.flush().sent == 0);
        const uint64_t t_too_late = v0 + (r_hz * 175) / 100;
        CHECK(deliver_at(t_too_late, make_arp_frame(60, kLocalMac, arp::ArpOperation::kReply,
                                                    kMac1, kExpiredSolicitIp, kLocalMac, kLocalIp)));
        CHECK(!r_router.arp().lookup(kExpiredSolicitIp, t_too_late).has_value());
    }

    // 8) R1-17 + R1-90: Unconditional m_solicitations pruning in learn(), update_existing(), and on_tick() fanout learn
    // even when m_pending is empty, plus ArpFanout broadcast dedup verification.
    {
        auto fanout = stack::ArpFanout::create("galay_r1_17_fanout", 2);
        CHECK(fanout.has_value());
        const uint64_t p_hz = 1000000;
        const stack::Ipv4RouteConfig wide_route{.netmask = {255, 255, 0, 0}};
        stack::ArpResolver r0{{10, 99, 0, 1}, kLocalMac, p_hz, &*fanout, wide_route};
        const auto evict_lru = [&](stack::ArpResolver& target_resolver, uint64_t at_tsc) {
            local.set_now_tsc(at_tsc);
            for (uint32_t idx = 0; idx < 256; ++idx) {
                const net::Ipv4Address filler{10, 99, static_cast<uint8_t>(10 + (idx >> 8)),
                                              static_cast<uint8_t>(idx & 0xff)};
                if (!target_resolver.learn(local, filler, kMac1)) {
                    return false;
                }
            }
            while (fanout->receive(1).has_value()) {}
            return true;
        };

        // Case A: learn() with empty m_pending prunes m_solicitations & broadcasts via fanout.
        constexpr net::Ipv4Address kTargetA{10, 99, 1, 1};
        local.set_now_tsc(10 * p_hz);
        CHECK(r0.learn(local, kTargetA, kMac1));
        const auto fan_a = fanout->receive(1);
        CHECK(fan_a && fan_a->address == kTargetA && fan_a->mac == kMac1);
        local.set_now_tsc(60 * p_hz);
        CHECK(r0.resolve_for_tx(local, kTargetA).should_refresh);
        CHECK(local.flush().sent == 1 && peer.receive(reply_rx) == 1);
        local.set_now_tsc(60 * p_hz + 10000);
        CHECK(!r0.has_pending() && r0.learn(local, kTargetA, kMac2));
        CHECK(evict_lru(r0, 60 * p_hz + 20000));
        CHECK(!r0.lookup(kTargetA, 60 * p_hz + 20000).has_value());
        CHECK(!r0.is_solicited_or_known(kTargetA, 60 * p_hz + 20000));

        // Case B: update_existing() with empty m_pending prunes m_solicitations & broadcasts via fanout.
        constexpr net::Ipv4Address kTargetB{10, 99, 1, 2};
        local.set_now_tsc(100 * p_hz);
        CHECK(r0.learn(local, kTargetB, kMac1));
        while (fanout->receive(1).has_value()) {}
        local.set_now_tsc(150 * p_hz);
        CHECK(r0.resolve_for_tx(local, kTargetB).should_refresh);
        CHECK(local.flush().sent == 1 && peer.receive(reply_rx) == 1);
        local.set_now_tsc(150 * p_hz + 10000);
        CHECK(!r0.has_pending() && r0.update_existing(local, kTargetB, kMac2));
        const auto fan_b = fanout->receive(1);
        CHECK(fan_b && fan_b->address == kTargetB && fan_b->mac == kMac2);
        CHECK(evict_lru(r0, 150 * p_hz + 20000));
        CHECK(!r0.lookup(kTargetB, 150 * p_hz + 20000).has_value());
        CHECK(!r0.is_solicited_or_known(kTargetB, 150 * p_hz + 20000));

        // Case C: on_tick() fanout learn prunes m_solicitations even when m_pending is empty.
        constexpr net::Ipv4Address kTargetC{10, 99, 1, 3};
        local.set_now_tsc(200 * p_hz);
        CHECK(r0.learn(local, kTargetC, kMac1));
        while (fanout->receive(1).has_value()) {}
        local.set_now_tsc(250 * p_hz);
        CHECK(r0.resolve_for_tx(local, kTargetC).should_refresh);
        CHECK(local.flush().sent == 1 && peer.receive(reply_rx) == 1);
        CHECK(fanout->publish(1, {kTargetC, kMac2}) == 0);
        local.set_now_tsc(250 * p_hz + 10000);
        r0.on_tick(local);
        CHECK(r0.lookup(kTargetC, 250 * p_hz + 10000) == kMac2);
        CHECK(evict_lru(r0, 250 * p_hz + 20000));
        CHECK(!r0.lookup(kTargetC, 250 * p_hz + 20000).has_value());
        CHECK(!r0.is_solicited_or_known(kTargetC, 250 * p_hz + 20000));
    }
    return 0;
}

// B3 (endpoint TSO <536 guard) + B15 (non-TSO jumbo multi-seg chain).
int test_endpoint_tso_floor_and_non_tso_jumbo(dpdk::QueueContext& local_ctx,
                                              dpdk::QueueContext& peer_ctx) {
    // RingPair ports automatically have software MULTI_SEGS enabled and NO hardware TSO!
    CHECK(local_ctx.has_multi_seg_tx() && !local_ctx.has_tso());

    constexpr net::Ipv4Address kSrcIp{192, 0, 2, 1};
    constexpr net::Ipv4Address kDstIp{192, 0, 2, 2};
    constexpr net::MacAddress kSrcMac{2, 0, 0, 0, 0, 1};
    constexpr net::MacAddress kDstMac{2, 0, 0, 0, 0, 2};
    stack::ArpResolver arp{kSrcIp, kSrcMac, 1000000};
    CHECK(arp.learn(local_ctx, kDstIp, kDstMac));

    // 4000-byte non-TSO jumbo TCP segment (> single 2048B mbuf room) MUST succeed via allocate_chain!
    std::vector<std::byte> jumbo_payload(4000);
    for (size_t i = 0; i < jumbo_payload.size(); ++i) {
        jumbo_payload[i] = static_cast<std::byte>((i * 19 + 5) & 0xff);
    }
    tcp::TcpSegment jumbo_seg{
        .flow = {kSrcIp, kDstIp, 40000, 8080},
        .sequence = 5000,
        .acknowledgement = 1000,
        .window = 32768,
        .flags = {.psh = true, .ack = true},
        .gso_mss = 0,
        .payload = tcp::TcpPayload::borrow(jumbo_payload),
    };
    CHECK(dpdk::tcp::detail::transmit_segment(local_ctx, arp, kSrcMac, jumbo_seg, nullptr).has_value());
    CHECK(local_ctx.flush().sent == 1);

    std::array<dpdk::Mbuf, 1> rx_jumbo;
    CHECK(peer_ctx.receive(rx_jumbo, 0, true) == 1);
    CHECK(rx_jumbo[0].segment_count() >= 3);
    CHECK(rx_jumbo[0].packet_length() == 14 + 20 + 20 + jumbo_payload.size());
    std::vector<std::byte> linearized;
    rx_jumbo[0].for_each_segment([&](std::span<const std::byte> seg_bytes) {
        linearized.insert(linearized.end(), seg_bytes.begin(), seg_bytes.end());
    });
    const auto parsed_ip = net::parse_ipv4(std::span{linearized}.subspan(14), false);
    CHECK(parsed_ip.has_value());
    const auto parsed_tcp = tcp::parse_tcp(parsed_ip->payload(), kSrcIp, kDstIp, false);
    CHECK(parsed_tcp && std::ranges::equal(parsed_tcp->payload(), jumbo_payload));
    rx_jumbo[0] = dpdk::Mbuf{};

    // Crafted gso_mss = 100 (< 536) must NOT set RTE_MBUF_F_TX_TCP_SEG!
    const std::array<std::byte, 200> tiny_payload{std::byte{0x42}};
    tcp::TcpSegment tiny_gso_seg{
        .flow = {kSrcIp, kDstIp, 40000, 8080},
        .sequence = 9000,
        .acknowledgement = 1000,
        .window = 32768,
        .flags = {.psh = true, .ack = true},
        .gso_mss = 100,
        .payload = tcp::TcpPayload::borrow(tiny_payload),
    };
    CHECK(dpdk::tcp::detail::transmit_segment(local_ctx, arp, kSrcMac, tiny_gso_seg, nullptr).has_value());
    CHECK(local_ctx.flush().sent == 1);
    CHECK(peer_ctx.receive(rx_jumbo) == 1);
    CHECK((rx_jumbo[0].raw()->ol_flags & RTE_MBUF_F_TX_TCP_SEG) == 0);
    rx_jumbo[0] = dpdk::Mbuf{};

    return 0;
}

// B1: Direct stress test of RecvAwaitable multi-chunk dequeue vs concurrent DpdkStreamHub reset/drain race.
int test_rx_queue_concurrent_reset_no_midstream_corruption() {
    auto cfg = fixture::tcp_config();
    auto stack = tcp::TcpStack::create(cfg, 100);
    CHECK(stack);
    DpdkStreamHub hub{16};

    for (uint32_t round = 1; round <= 300; ++round) {
        const tcp::ConnectionId cid{0, round};
        hub.on_tcp_event(*stack, tcp::TcpEvent{.type = tcp::TcpEventType::kConnected, .connection = cid});
        auto stream_opt = hub.try_take_stream();
        CHECK(stream_opt.has_value());
        auto stream = std::move(*stream_opt);

        // Enqueue 4 ordered 32-byte chunks ('A', 'B', 'C', 'D').
        const std::string expected = std::string(32, 'A') + std::string(32, 'B') +
                                     std::string(32, 'C') + std::string(32, 'D');
        for (char tag : {'A', 'B', 'C', 'D'}) {
            std::array<std::byte, 32> chunk{};
            std::ranges::fill(chunk, static_cast<std::byte>(tag));
            hub.on_tcp_event(*stack, tcp::TcpEvent{
                .type = tcp::TcpEventType::kData,
                .connection = cid,
                .data = tcp::TcpPayload::copy(chunk),
            });
        }

        std::atomic<bool> go{false};
        std::string read_bytes;
        std::thread reader([&]() {
            while (!go.load(std::memory_order_acquire)) {}
            char buf[48]{};
            for (;;) {
                auto aw = stream.recv(buf, sizeof(buf));
                if (!aw.await_ready()) {
                    break;
                }
                auto res = aw.await_resume();
                if (!res || *res == 0) {
                    break;
                }
                read_bytes.append(buf, *res);
            }
        });
        go.store(true, std::memory_order_release);
        hub.on_tcp_event(*stack, tcp::TcpEvent{
            .type = tcp::TcpEventType::kError,
            .connection = cid,
            .error = tcp::TcpErrorCode::kReset,
        });
        reader.join();

        // Whatever bytes were read before RST MUST be an exact contiguous prefix of expected (NEVER "AA..CC.." skipping 'B'!).
        CHECK(read_bytes.size() <= expected.size());
        CHECK(std::string_view(expected).substr(0, read_bytes.size()) == read_bytes);
    }
    // P3: Channel instances were recycled across the 300 iterations!
    CHECK(hub.stats().channels_reused > 0);
    return 0;
}

galay::kernel::Task<bool> auto_tick_echo_server(DpdkStreamHub& hub) {
    auto accepted = co_await hub.accept_stream();
    if (!accepted) {
        co_return false;
    }
    auto stream = std::move(*accepted);
    std::string total;
    char buf[512]{};
    while (total.size() < 1024) {
        auto rd = co_await stream.recv(buf, sizeof(buf));
        if (!rd || *rd == 0) {
            co_return false;
        }
        total.append(buf, *rd);
    }
    auto wr = co_await stream.send("OK", 2);
    if (!wr || *wr != 2u) {
        co_return false;
    }
    auto cl = co_await stream.close();
    co_return cl.has_value();
}

galay::kernel::Task<bool> auto_tick_echo_client(DpdkStreamHub& hub) {
    auto connected = co_await hub.accept_stream();
    if (!connected) {
        co_return false;
    }
    auto stream = std::move(*connected);
    const std::string big_payload(1024, 'M'); // >256B so RX uses zero-copy rte_mbuf adopted into TcpPayload!
    auto wr = co_await stream.send(big_payload.data(), big_payload.size());
    if (!wr || *wr != big_payload.size()) {
        co_return false;
    }
    char reply[16]{};
    auto rd = co_await stream.recv(reply, sizeof(reply));
    if (!rd || std::string_view(reply, *rd) != "OK") {
        co_return false;
    }
    auto cl = co_await stream.close();
    co_return cl.has_value();
}

// P1-76 + P1-78 + P1-79: MbufReturnRing teardown quiesce + final drain (Mempool::close succeeds with 0 leaks),
// intrusive zero-control-block ChannelPtr reuse, and multi-thread shared zero-copy mbuf release acquire sync.
int test_p1_return_ring_teardown_race_and_shared_mbuf_release() {
    // 1) P1-78: Intrusive ChannelPtr copy/move/awaitable retention & pool reuse
    {
        auto cfg = fixture::tcp_config();
        auto stack = tcp::TcpStack::create(cfg, 100);
        CHECK(stack);
        DpdkStreamHub hub{4};
        for (uint32_t i = 1; i <= 32; ++i) {
            const tcp::ConnectionId cid{0, i};
            hub.on_tcp_event(*stack, tcp::TcpEvent{.type = tcp::TcpEventType::kConnected, .connection = cid});
            auto s = hub.try_take_stream();
            CHECK(s.has_value());
            char buf[8]{};
            auto r_aw = s->recv(buf, sizeof(buf));
            auto c_aw = s->close();
            hub.on_tcp_event(*stack, tcp::TcpEvent{.type = tcp::TcpEventType::kClosed, .connection = cid});
            (void)r_aw;
            (void)c_aw;
        }
        CHECK(hub.stats().channels_reused >= 28);
    }

    // 2) P1-76 + P1-79: Scoped Mempool + QueueContext destroyed concurrently while 4 non-EAL threads
    // read & drop shared/sliced zero-copy TcpPayloads -> 0 leaked mbufs, Mempool::close() succeeds!
    {
        auto isolated_pool = dpdk::Mempool::create({.name = "galay_p1_iso", .capacity = 63, .cache_size = 0});
        CHECK(isolated_pool.has_value());
        rte_ring* rx_ring = rte_ring_create("galay_p1_rx", 256, SOCKET_ID_ANY, RING_F_SP_ENQ | RING_F_SC_DEQ);
        rte_ring* tx_ring = rte_ring_create("galay_p1_tx", 256, SOCKET_ID_ANY, RING_F_SP_ENQ | RING_F_SC_DEQ);
        CHECK(rx_ring != nullptr && tx_ring != nullptr);
        const int iso_port_id = rte_eth_from_rings("galay_p1_port", &rx_ring, 1, &tx_ring, 1, SOCKET_ID_ANY);
        CHECK(iso_port_id >= 0);
        auto isolated_port = dpdk::Port::start({.port_id = static_cast<uint16_t>(iso_port_id)}, *isolated_pool);
        CHECK(isolated_port.has_value());

        std::atomic<bool> payload_corrupted{false};
        for (int round = 0; round < 24; ++round) {
            auto created_ctx = dpdk::QueueContext::create(*isolated_port, 0);
            CHECK(created_ctx.has_value());
            std::optional<dpdk::QueueContext> ctx(std::move(*created_ctx));

            std::vector<tcp::TcpPayload> shared_payloads;
            shared_payloads.reserve(12);
            for (int m = 0; m < 12; ++m) {
                auto pkt = ctx->allocate(0, 512);
                CHECK(pkt.has_value());
                auto span = pkt->data();
                std::ranges::fill(span, static_cast<std::byte>((round + m) & 0xff));
                shared_payloads.push_back(dpdk::tcp::detail::retain_input(*pkt, span));
            }

            std::vector<std::vector<tcp::TcpPayload>> per_thread(4);
            for (int t = 0; t < 4; ++t) {
                per_thread[t].reserve(shared_payloads.size());
                for (const auto& p : shared_payloads) {
                    per_thread[t].push_back(p.slice(static_cast<size_t>(t * 64), 128));
                }
            }
            shared_payloads.clear();

            std::atomic<int> ready{0};
            std::atomic<bool> start{false};
            std::vector<std::thread> workers;
            workers.reserve(4);
            for (int t = 0; t < 4; ++t) {
                workers.emplace_back([&, t]() {
                    ready.fetch_add(1, std::memory_order_acq_rel);
                    while (!start.load(std::memory_order_acquire)) {
                        std::this_thread::yield();
                    }
                    for (size_t idx = 0; idx < per_thread[t].size(); ++idx) {
                        const auto expected_byte = static_cast<std::byte>((round + static_cast<int>(idx)) & 0xff);
                        const auto bytes = per_thread[t][idx].bytes();
                        if (bytes.size() != 128 || bytes.front() != expected_byte || bytes.back() != expected_byte) {
                            payload_corrupted.store(true, std::memory_order_relaxed);
                        }
                        per_thread[t][idx] = tcp::TcpPayload{};
                    }
                });
            }
            while (ready.load(std::memory_order_acquire) < 4) {
                std::this_thread::yield();
            }
            start.store(true, std::memory_order_release);
            // Destroy QueueContext concurrently with the 4 non-EAL threads releasing their mbuf refs!
            ctx.reset();
            for (auto& w : workers) {
                w.join();
            }
            CHECK(!payload_corrupted.load(std::memory_order_relaxed));
            CHECK(isolated_pool->available() == 63);
        }

        CHECK(isolated_port->close().has_value());
        rte_ring_free(rx_ring);
        rte_ring_free(tx_ring);
        CHECK(isolated_pool->close().has_value());
    }
    return 0;
}

galay::kernel::Task<std::expected<size_t, galay::kernel::IOError>>
send_oom_probe_task(DpdkAsyncByteStream& stream, const char* data, size_t len) {
    co_return co_await stream.send(data, len);
}

// DPDK-R1-01: map_tcp_error(kCapacity) -> kSendFailed/ENOMEM, and flush_channel_write OOM completes write_slot to kDone.
int test_stream_hub_send_oom_and_kcapacity() {
    const auto mapped = dpdk::tcp::detail::map_tcp_error(tcp::TcpErrorCode::kCapacity);
    CHECK(galay::kernel::IOError::contains(mapped.code(), galay::kernel::kSendFailed));
    CHECK(static_cast<uint32_t>(mapped.code() >> 32) == ENOMEM);

#ifndef GALAY_TEST_HAS_SANITIZER
    auto srv_stack = tcp::TcpStack::create(fixture::tcp_config(), 100);
    auto cli_stack = tcp::TcpStack::create(fixture::tcp_config(fixture::kClientIp), 100);
    CHECK(srv_stack && cli_stack);
    fixture::Connection conn{*cli_stack, *srv_stack};
    CHECK(conn.open());

    DpdkStreamHub hub{cli_stack->slot_capacity()};
    hub.on_tcp_event(*cli_stack, tcp::TcpEvent{.type = tcp::TcpEventType::kConnected, .connection = conn.client_id});
    auto stream_opt = hub.try_take_stream();
    CHECK(stream_opt.has_value());
    auto stream = std::move(*stream_opt);
    auto* ch = hub.m_slots[conn.client_id.slot].get();
    CHECK(ch != nullptr);

    galay::kernel::RuntimeConfig rt_cfg;
    rt_cfg.io_scheduler_count = 1;
    rt_cfg.parallel_scheduler_count = 0;
    galay::kernel::Runtime runtime(rt_cfg);
    CHECK(runtime.start().has_value());

    const std::string payload(1024, 'Z'); // >256B forces heap allocation in TcpPayload::copy
    auto join_handle = runtime.spawn_io(send_oom_probe_task(stream, payload.data(), payload.size()));
    CHECK(join_handle.has_value());

    while (ch->write_slot.state.load(std::memory_order_acquire) != DpdkStreamHub::WaitState::kPending) {
        std::this_thread::yield();
    }
    {
        ScopedAllocFailure fail_flush{0};
        hub.drive_commands(*cli_stack);
    }
    const auto slot_state_after = ch->write_slot.state.load(std::memory_order_acquire);
    CHECK(slot_state_after != DpdkStreamHub::WaitState::kProcessing);
    CHECK(slot_state_after != DpdkStreamHub::WaitState::kPending);

    const auto joined = join_handle->join();
    runtime.stop();
    CHECK(joined.has_value());
    const auto& send_res = *joined;
    CHECK(!send_res);
    CHECK(galay::kernel::IOError::contains(send_res.error().code(), galay::kernel::kSendFailed));
    CHECK(static_cast<uint32_t>(send_res.error().code() >> 32) == ENOMEM);
#endif
    return 0;
}

// DPDK-R1-08, DPDK-R1-09 & DPDK-R1-RED-01:
// 1) ArpResolver::resolve_for_tx preserves sole remaining TX slot (tx_burst == 1) in >=45s pre-refresh window;
// 2) transmit_segment rejects l3 + l4 + payload > 65535 with kPacketEncodeFailed (EMSGSIZE);
// 3) Regression-verifies all 4 merged finalize_and_submit_tcp_packet branches.
int test_arp_last_tx_slot_and_transmit_segment_bounds(dpdk::Port& client_port,
                                                      dpdk::QueueContext& local_ctx,
                                                      dpdk::QueueContext& peer_ctx) {
    constexpr net::Ipv4Address kSrcIp{192, 0, 2, 1};
    constexpr net::Ipv4Address kDstIp{192, 0, 2, 2};
    constexpr net::MacAddress kSrcMac{2, 0, 0, 0, 0, 1};
    constexpr net::MacAddress kDstMac{2, 0, 0, 0, 0, 2};
    const uint64_t hz = 1000000;

    // 1) DPDK-R1-08: tx_burst = 1 (tx_free_slots() == 1) during [45s, 60s) pre-refresh window.
    {
        auto single_slot_ctx = dpdk::QueueContext::create(client_port, 0, 1);
        CHECK(single_slot_ctx && single_slot_ctx->tx_free_slots() == 1);
        stack::ArpResolver arp{kSrcIp, kSrcMac, hz};
        single_slot_ctx->set_now_tsc(1000000);
        CHECK(arp.learn(*single_slot_ctx, kDstIp, kDstMac));

        // Advance 50s (>= 45s pre-refresh threshold, < 60s TTL).
        single_slot_ctx->set_now_tsc(1000000 + 50 * hz);
        const std::array<std::byte, 16> body{std::byte{'D'}, std::byte{'A'}, std::byte{'T'}, std::byte{'A'}};
        tcp::TcpSegment seg{
            .flow = {kSrcIp, kDstIp, 41000, 8080},
            .sequence = 1234,
            .acknowledgement = 5678,
            .window = 16384,
            .flags = {.psh = true, .ack = true},
            .payload = tcp::TcpPayload::borrow(body),
        };
        const auto tx_res = dpdk::tcp::detail::transmit_segment(*single_slot_ctx, arp, kSrcMac, seg, nullptr);
        CHECK(tx_res.has_value());
        CHECK(single_slot_ctx->flush().sent == 1);
        std::array<dpdk::Mbuf, 1> rx;
        CHECK(peer_ctx.receive(rx) == 1);
        const auto eth = net::parse_ethernet(rx[0].data());
        CHECK(eth && eth->ether_type() == net::kEtherTypeIpv4 && eth->destination() == kDstMac);
        const auto ip = net::parse_ipv4(eth->payload(), false);
        const auto tw = ip ? tcp::parse_tcp(ip->payload(), kSrcIp, kDstIp, false)
                           : std::unexpected(ip.error());
        CHECK(tw && tw->sequence() == 1234 && std::ranges::equal(tw->payload(), body));
    }

    // 2) DPDK-R1-09: Oversized l3 + l4 + payload > 65535 rejected with kPacketEncodeFailed (EMSGSIZE), 0 packets sent.
    {
        stack::ArpResolver arp{kSrcIp, kSrcMac, hz};
        CHECK(arp.learn(local_ctx, kDstIp, kDstMac));
        std::vector<std::byte> over_payload(65535 - 20 - 32 + 1, std::byte{0x7e}); // 20B IP + 32B TCP(TS) + 65484 = 65536
        tcp::TcpSegment over_seg{
            .flow = {kSrcIp, kDstIp, 41001, 8080},
            .sequence = 1,
            .acknowledgement = 1,
            .window = 32768,
            .flags = {.ack = true},
            .timestamp = {{100, 90}},
            .payload = tcp::TcpPayload::borrow(over_payload),
        };
        const auto over_res = dpdk::tcp::detail::transmit_segment(local_ctx, arp, kSrcMac, over_seg, nullptr);
        CHECK(!over_res && over_res.error().code() == dpdk::DpdkErrorCode::kPacketEncodeFailed);
        CHECK(over_res.error().rte_errno_value() == EMSGSIZE);
        CHECK(local_ctx.flush().sent == 0);
    }

    // 3) DPDK-R1-RED-01: Verify all 4 merged encoding branches (control frame, attach_payload_chain,
    // allocate_chain, and single contiguous mbuf).
    {
        stack::ArpResolver arp{kSrcIp, kSrcMac, hz};
        CHECK(arp.learn(local_ctx, kDstIp, kDstMac));
        std::array<dpdk::Mbuf, 1> rx;

        // Branch A: Pure control frame (SYN+ACK with MSS + TS + WS + SACK_PERMITTED)
        tcp::TcpSegment ctrl_seg{
            .flow = {kSrcIp, kDstIp, 8080, 41002},
            .sequence = 700,
            .acknowledgement = 800,
            .window = 65535,
            .flags = {.syn = true, .ack = true},
            .maximum_segment_size = 1460,
            .window_scale = 7,
            .timestamp = {{111, 222}},
            .sack_permitted = true,
        };
        CHECK(dpdk::tcp::detail::transmit_segment(local_ctx, arp, kSrcMac, ctrl_seg, nullptr));
        CHECK(local_ctx.flush().sent == 1 && peer_ctx.receive(rx) == 1);
        auto ip_a = net::parse_ipv4(rx[0].data().subspan(14), false);
        auto tcp_a = ip_a ? tcp::parse_tcp(ip_a->payload(), kSrcIp, kDstIp, false) : std::unexpected(ip_a.error());
        CHECK(tcp_a && tcp_a->flags().syn && tcp_a->flags().ack && tcp_a->maximum_segment_size() == 1460);

        // Branch B: attach_payload_chain (zero-copy DPDK mbuf payload via retain_input)
        auto zc_src = local_ctx.allocate(64, 96);
        CHECK(zc_src);
        for (size_t i = 0; i < 96; ++i) {
            zc_src->data()[i] = static_cast<std::byte>((i * 3 + 1) & 0xff);
        }
        std::vector<std::byte> expected_b(zc_src->data().begin() + 8, zc_src->data().begin() + 72);
        auto zc_payload = dpdk::tcp::detail::retain_input(*zc_src, zc_src->data().subspan(8, 64));
        tcp::TcpSegment attach_seg{
            .flow = {kSrcIp, kDstIp, 41002, 8080},
            .sequence = 900,
            .acknowledgement = 701,
            .window = 32768,
            .flags = {.psh = true, .ack = true},
            .payload = std::move(zc_payload),
        };
        CHECK(dpdk::tcp::detail::transmit_segment(local_ctx, arp, kSrcMac, attach_seg, nullptr));
        CHECK(local_ctx.flush().sent == 1 && peer_ctx.receive(rx, 0, true) == 1);
        CHECK(rx[0].segment_count() == 2);
        std::vector<std::byte> lin_b;
        rx[0].for_each_segment([&](std::span<const std::byte> s) { lin_b.insert(lin_b.end(), s.begin(), s.end()); });
        auto ip_b = net::parse_ipv4(std::span{lin_b}.subspan(14), false);
        auto tcp_b = ip_b ? tcp::parse_tcp(ip_b->payload(), kSrcIp, kDstIp, false) : std::unexpected(ip_b.error());
        CHECK(tcp_b && std::ranges::equal(tcp_b->payload(), expected_b));

        // Branch C: allocate_chain (> single mbuf data room) is verified in test_endpoint_tso_floor_and_non_tso_jumbo;
        // Branch D: single contiguous mbuf with scattered payload spans
        std::array<std::byte, 40> p1{};
        std::array<std::byte, 60> p2{};
        std::ranges::fill(p1, std::byte{0x31});
        std::ranges::fill(p2, std::byte{0x32});
        const std::array<std::span<const std::byte>, 2> spans{p1, p2};
        tcp::TcpSegment single_seg{
            .flow = {kSrcIp, kDstIp, 41002, 8080},
            .sequence = 964,
            .acknowledgement = 701,
            .window = 32768,
            .flags = {.psh = true, .ack = true},
            .payload = tcp::TcpPayload::borrow_spans(spans),
        };
        CHECK(dpdk::tcp::detail::transmit_segment(local_ctx, arp, kSrcMac, single_seg, nullptr));
        CHECK(local_ctx.flush().sent == 1 && peer_ctx.receive(rx) == 1);
        CHECK(rx[0].segment_count() == 1);
        auto ip_d = net::parse_ipv4(rx[0].data().subspan(14), false);
        auto tcp_d = ip_d ? tcp::parse_tcp(ip_d->payload(), kSrcIp, kDstIp, false) : std::unexpected(ip_d.error());
        CHECK(tcp_d && tcp_d->payload().size() == 100 &&
              tcp_d->payload().front() == std::byte{0x31} && tcp_d->payload().back() == std::byte{0x32});
    }
    return 0;
}

// DPDK-R2-01: ArpResolver::m_solicitations pre-reservation, zero-alloc TX hot path (>16 neighbors),
// and bounded oldest non-pending eviction past kMaxSolicitations (384).
int test_arp_solicitation_zero_alloc_and_bound(dpdk::QueueContext& local, dpdk::QueueContext& peer) {
    constexpr net::Ipv4Address kLocalIp{10, 0, 0, 1};
    constexpr net::MacAddress kLocalMac{2, 0, 0, 0, 0, 1};
    constexpr net::MacAddress kPeerMac{2, 0, 0, 0, 0, 2};
    const uint64_t hz = 1000000;
    const stack::Ipv4RouteConfig route{.netmask = {255, 255, 0, 0}};

    const auto drain_wire = [&]() {
        static_cast<void>(local.flush());
        std::array<dpdk::Mbuf, 32> rx;
        while (peer.receive(rx) != 0) {}
    };

    // 1) >16 (32) distinct unknown same-subnet neighbors calling transmit() within 1s perform zero heap allocations.
    {
        stack::ArpResolver resolver{kLocalIp, kLocalMac, hz, nullptr, route};
        uint64_t tsc = 10 * hz;
        local.set_now_tsc(tsc);
        for (uint8_t i = 0; i < 32; ++i) {
            const net::Ipv4Address target{10, 0, 0, static_cast<uint8_t>(10 + i)};
            auto pkt = local.allocate(0, 60);
            CHECK(pkt.has_value());
            {
#ifndef GALAY_TEST_HAS_SANITIZER
                ScopedAllocFailure no_alloc{0};
#endif
                CHECK(resolver.transmit(local, target, std::move(*pkt)).has_value());
            }
            if ((i + 1) % 8 == 0) {
                drain_wire();
            }
        }
        drain_wire();
        for (uint8_t i = 0; i < 32; ++i) {
            const net::Ipv4Address target{10, 0, 0, static_cast<uint8_t>(10 + i)};
            CHECK(resolver.is_solicited_or_known(target, tsc + hz / 2));
        }
        tsc += 2 * hz;
        local.set_now_tsc(tsc);
        resolver.on_tick(local);
        drain_wire();
        CHECK(!resolver.has_pending());
        CHECK(resolver.pending_drops() == 32);

        // 2) >16 (32) distinct cached neighbors past 75% lifetime triggering pre-refresh in resolve_for_tx()
        // perform zero heap allocations.
        tsc = 20 * hz;
        local.set_now_tsc(tsc);
        for (uint8_t i = 0; i < 32; ++i) {
            const net::Ipv4Address target{10, 0, 0, static_cast<uint8_t>(100 + i)};
            CHECK(resolver.learn(local, target, kPeerMac));
        }
        tsc += 50 * hz;
        local.set_now_tsc(tsc);
        for (uint8_t i = 0; i < 32; ++i) {
            const net::Ipv4Address target{10, 0, 0, static_cast<uint8_t>(100 + i)};
            arp::ArpLookupResult res{};
            {
#ifndef GALAY_TEST_HAS_SANITIZER
                ScopedAllocFailure no_alloc{0};
#endif
                res = resolver.resolve_for_tx(local, target);
            }
            CHECK(res.mac == kPeerMac && res.should_refresh);
            if ((i + 1) % 8 == 0) {
                drain_wire();
            }
        }
        drain_wire();
    }

    // 3) Saturation past kMaxSolicitations (384): 2 active pending neighbors + 400 distinct pre-refreshes
    // across 10.0.1.x / 10.0.2.x perform zero heap allocations, evict oldest non-pending trackers, and preserve
    // active pending trackers.
    {
        stack::ArpResolver sat_resolver{kLocalIp, kLocalMac, hz, nullptr, route};
        constexpr net::Ipv4Address kPendingA{10, 0, 0, 2};
        constexpr net::Ipv4Address kPendingB{10, 0, 0, 3};

        const uint64_t t_wave1_learn = 100 * hz;
        local.set_now_tsc(t_wave1_learn);
        for (uint16_t i = 1; i <= 200; ++i) {
            CHECK(sat_resolver.learn(local, {10, 0, 1, static_cast<uint8_t>(i)}, kPeerMac));
        }

        const uint64_t t_pending = 150 * hz;
        local.set_now_tsc(t_pending);
        for (const auto pending_ip : {kPendingA, kPendingB}) {
            auto pkt = local.allocate(0, 60);
            CHECK(pkt.has_value());
            {
#ifndef GALAY_TEST_HAS_SANITIZER
                ScopedAllocFailure no_alloc{0};
#endif
                CHECK(sat_resolver.transmit(local, pending_ip, std::move(*pkt)).has_value());
            }
        }
        drain_wire();

        for (uint16_t i = 1; i <= 200; ++i) {
            local.set_now_tsc(t_pending + 1000 + i);
            arp::ArpLookupResult res{};
            {
#ifndef GALAY_TEST_HAS_SANITIZER
                ScopedAllocFailure no_alloc{0};
#endif
                res = sat_resolver.resolve_for_tx(local, {10, 0, 1, static_cast<uint8_t>(i)});
            }
            CHECK(res.mac == kPeerMac && res.should_refresh);
            if (i % 16 == 0) {
                drain_wire();
            }
        }
        drain_wire();

        const uint64_t t_wave2_learn = t_pending + 50000;
        local.set_now_tsc(t_wave2_learn);
        for (uint16_t i = 1; i <= 200; ++i) {
            CHECK(sat_resolver.learn(local, {10, 0, 2, static_cast<uint8_t>(i)}, kPeerMac));
        }

        const uint64_t t_wave2_refresh = t_wave2_learn + 50 * hz;
        for (uint16_t i = 1; i <= 200; ++i) {
            local.set_now_tsc(t_wave2_refresh + i);
            arp::ArpLookupResult res{};
            {
#ifndef GALAY_TEST_HAS_SANITIZER
                ScopedAllocFailure no_alloc{0};
#endif
                res = sat_resolver.resolve_for_tx(local, {10, 0, 2, static_cast<uint8_t>(i)});
            }
            CHECK(res.mac == kPeerMac && res.should_refresh);
            if (i % 16 == 0) {
                drain_wire();
            }
        }
        drain_wire();

        // 2 pending + 200 Wave 1 + 200 Wave 2 = 402 > 384 -> exactly 18 oldest non-pending entries
        // (10.0.1.1 .. 10.0.1.18) evicted while 10.0.1.19 and the 2 older pending trackers remain.
        CHECK(!sat_resolver.lookup({10, 0, 1, 18}, t_pending + 1018).has_value());
        CHECK(!sat_resolver.is_solicited_or_known({10, 0, 1, 18}, t_pending + 1018));
        CHECK(!sat_resolver.lookup({10, 0, 1, 19}, t_pending + 1019).has_value());
        CHECK(sat_resolver.is_solicited_or_known({10, 0, 1, 19}, t_pending + 1019));
        CHECK(sat_resolver.is_solicited_or_known(kPendingA, t_wave2_refresh));
        CHECK(sat_resolver.is_solicited_or_known(kPendingB, t_wave2_refresh));

        local.set_now_tsc(t_wave2_refresh + 2 * hz);
        sat_resolver.on_tick(local);
        drain_wire();
        CHECK(!sat_resolver.has_pending());
        CHECK(sat_resolver.pending_drops() == 2);
    }
    return 0;
}

} // namespace

int main() {
    CHECK(test_channel_pool_lifetime() == 0);
    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    CHECK(eal);
    auto pool = dpdk::Mempool::create({.capacity = 255, .cache_size = 0});
    CHECK(pool);

    CHECK(test_rx_queue_concurrent_reset_no_midstream_corruption() == 0);
    CHECK(test_p1_return_ring_teardown_race_and_shared_mbuf_release() == 0);

    auto rings = dpdk::example::RingPair::create();
    CHECK(rings);
    auto client_port = dpdk::Port::start({.port_id = rings->local()}, *pool);
    auto server_port = dpdk::Port::start({.port_id = rings->peer()}, *pool);
    CHECK(client_port && server_port);

    auto client_ctx = dpdk::QueueContext::create(*client_port, 0);
    auto server_ctx = dpdk::QueueContext::create(*server_port, 0);
    CHECK(client_ctx && server_ctx);

    CHECK(test_stream_hub_send_oom_and_kcapacity() == 0);
    CHECK(test_arp_and_router_security(*client_ctx, *server_ctx) == 0);
    CHECK(test_endpoint_tso_floor_and_non_tso_jumbo(*client_ctx, *server_ctx) == 0);
    CHECK(test_arp_last_tx_slot_and_transmit_segment_bounds(*client_port, *client_ctx, *server_ctx) == 0);
    CHECK(test_arp_solicitation_zero_alloc_and_bound(*client_ctx, *server_ctx) == 0);

    // B16: select_source_port & SourcePortPool prefer free ports first, then reuse >=1000ms TIME_WAIT on exhaustion.
    {
        auto tw_cli_cfg = fixture::tcp_config(fixture::kClientIp);
        tw_cli_cfg.time_wait_ms = 60000;
        auto tw_srv_cfg = fixture::tcp_config();
        tw_srv_cfg.time_wait_ms = 60000;
        auto tw_cli = tcp::TcpStack::create(tw_cli_cfg, 100);
        auto tw_srv = tcp::TcpStack::create(tw_srv_cfg, 100);
        CHECK(tw_cli && tw_srv);
        fixture::Connection tw_conn{*tw_cli, *tw_srv};
        CHECK(tw_conn.open(55000));
        CHECK(tw_cli->shutdown_write(tw_conn.client_id));
        tw_cli->drain(tw_conn.from_client);
        fixture::transfer(tw_conn.from_client, *tw_srv);
        tw_srv->drain(tw_conn.from_server);
        fixture::transfer(tw_conn.from_server, *tw_cli);
        CHECK(tw_srv->shutdown_write(tw_conn.server_id));
        tw_srv->drain(tw_conn.from_server);
        fixture::transfer(tw_conn.from_server, *tw_cli);
        tw_cli->drain(tw_conn.from_client);
        fixture::transfer(tw_conn.from_client, *tw_srv);
        CHECK(tw_cli->connection_info(tw_conn.client_id)->state == tcp::TcpState::kTimeWait);

        const dpdk::tcp::EphemeralPorts tiny_range{55000, 55001};
        auto port_pool = dpdk::tcp::SourcePortPool::create(
            *client_port, 0, fixture::kClientIp, fixture::kServerIp, fixture::kServerPort, tiny_range);
        CHECK(port_pool.has_value());

        tw_cli->advance(1200); // 55000 is now aged >= 1000ms in TIME_WAIT; 55001 is completely free.
        // Even starting scan at 55000 (entropy=0), free port 55001 must be selected first!
        const auto picked_free = dpdk::tcp::select_source_port(
            *tw_cli, *client_port, 0, fixture::kServerIp, fixture::kServerPort, 0, tiny_range);
        const auto single_free = dpdk::tcp::select_source_port(
            *tw_cli, fixture::kServerIp, fixture::kServerPort, 0, tiny_range);
        CHECK(picked_free && *picked_free == 55001 && single_free && *single_free == 55001);
        CHECK(tw_cli->connect(fixture::kServerIp, fixture::kServerPort, 55001).has_value());

        // Now 55001 is active SYN_SENT and 55000 is aged TIME_WAIT -> both select_source_port overloads & SourcePortPool reuse 55000!
        const auto picked_tw = dpdk::tcp::select_source_port(
            *tw_cli, *client_port, 0, fixture::kServerIp, fixture::kServerPort, 0, tiny_range);
        const auto single_tw = dpdk::tcp::select_source_port(
            *tw_cli, fixture::kServerIp, fixture::kServerPort, 0, tiny_range);
        CHECK(picked_tw && *picked_tw == 55000 && single_tw && *single_tw == 55000);
        const auto pooled_tw = port_pool->acquire(*tw_cli);
        CHECK(pooled_tw && *pooled_tw == 55000);
    }

    // B12 + P1: PollLoop::poll_once() drives DpdkStreamHub commands automatically via TcpEndpoint::on_tick
    // (WITHOUT manual hub.drive_commands calls!), and non-EAL worker threads return RX rte_mbufs via MPSC ring!
    constexpr net::MacAddress client_mac{2, 0, 0, 0, 0, 51};
    constexpr net::MacAddress server_mac{2, 0, 0, 0, 0, 52};
    auto client_cfg = fixture::tcp_config(fixture::kClientIp);
    auto server_cfg = fixture::tcp_config();
    client_cfg.mtu = 1500;
    server_cfg.mtu = 1500;
    auto client_stack = tcp::TcpStack::create(client_cfg);
    auto server_stack = tcp::TcpStack::create(server_cfg);
    CHECK(client_stack && server_stack && server_stack->listen({.port = fixture::kServerPort}));

    DpdkStreamHub client_hub{client_stack->slot_capacity()};
    DpdkStreamHub server_hub{server_stack->slot_capacity()};
    const auto hz = rte_get_tsc_hz();
    auto client_ep = dpdk::tcp::TcpEndpoint<DpdkStreamHub>::create(
        *client_ctx, *client_stack, client_mac, client_hub, hz, 0, &*client_port);
    auto server_ep = dpdk::tcp::TcpEndpoint<DpdkStreamHub>::create(
        *server_ctx, *server_stack, server_mac, server_hub, hz, 0, &*server_port);
    CHECK(client_ep && server_ep);

    stack::Ipv4Router client_router{*client_ep};
    stack::Ipv4Router server_router{*server_ep};
    CHECK(client_router.arp().learn(*client_ctx, fixture::kServerIp, server_mac));
    CHECK(server_router.arp().learn(*server_ctx, fixture::kClientIp, client_mac));

    dpdk::PollLoop client_loop{client_router, *client_ctx};
    dpdk::PollLoop server_loop{server_router, *server_ctx};

    galay::kernel::RuntimeConfig rt_cfg;
    rt_cfg.io_scheduler_count = 1;
    rt_cfg.parallel_scheduler_count = 0;
    galay::kernel::Runtime runtime(rt_cfg);
    CHECK(runtime.start().has_value());

    CHECK(client_ep->connect(fixture::kServerIp, fixture::kServerPort, 1).has_value());
    auto s_join = runtime.spawn_io(auto_tick_echo_server(server_hub));
    auto c_join = runtime.spawn_io(auto_tick_echo_client(client_hub));
    CHECK(s_join && c_join);

    std::atomic<bool> stop_dpdk{false};
    std::thread dpdk_driver([&]() {
        while (!stop_dpdk.load(std::memory_order_acquire)) {
            // Note: NO manual client_hub.drive_commands / server_hub.drive_commands calls here!
            const auto ci = client_loop.poll_once();
            const auto si = server_loop.poll_once();
            if (ci.received == 0 && ci.tx.sent == 0 && si.received == 0 && si.tx.sent == 0) {
                std::this_thread::yield();
            }
        }
    });

    const auto s_res = s_join->join();
    const auto c_res = c_join->join();
    stop_dpdk.store(true, std::memory_order_release);
    dpdk_driver.join();
    runtime.stop();

    CHECK(s_res && *s_res && c_res && *c_res);
    // P1: Non-EAL coroutine worker thread released the 1024B zero-copy RX mbuf via server_ctx's MPSC return ring!
    // Drain any residual off-thread returned mbufs to update QueueContext stats before asserting.
    static_cast<void>(client_ctx->drain_returned_mbufs());
    static_cast<void>(server_ctx->drain_returned_mbufs());
    CHECK(server_ctx->stats().async_mbuf_returns >= 1);

    {
        std::array<dpdk::Mbuf, 32> leftover;
        while (client_ctx->receive(leftover) != 0) {}
        while (server_ctx->receive(leftover) != 0) {}
    }
    CHECK(pool->available() == 255);
    return 0;
}
