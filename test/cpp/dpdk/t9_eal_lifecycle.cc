#include "check.h"
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/core/poll_thread.h>
#include <galay/cpp/galay-dpdk/stack/arp_resolver.h>
#include <galay/cpp/galay-dpdk/stack/udp_endpoint.h>
#include <galay/cpp/galay-dpdk/stack/udp_receiver.h>
#include <galay/cpp/galay-dpdk/tcp/rss.h>
#include <galay/cpp/galay-utils/system/cpu.hpp>
#include "examples/cpp/dpdk/ring_fixture.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <new>
#include <string>
#include <rte_dev.h>
#include <rte_ethdev.h>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define GALAY_TEST_HAS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define GALAY_TEST_HAS_SANITIZER 1
#endif
#endif

#ifndef GALAY_TEST_HAS_SANITIZER
namespace {

thread_local int g_fail_after_allocs = -1;

struct ScopedAllocFailure {
    explicit ScopedAllocFailure(int fail_after = 0) noexcept { g_fail_after_allocs = fail_after; }
    ~ScopedAllocFailure() { g_fail_after_allocs = -1; }
};

bool should_inject_alloc_failure() noexcept {
    if (g_fail_after_allocs < 0) {
        return false;
    }
    if (g_fail_after_allocs == 0) {
        g_fail_after_allocs = -1;
        return true;
    }
    --g_fail_after_allocs;
    return false;
}

} // namespace

void* operator new(std::size_t size) {
    if (should_inject_alloc_failure()) {
        throw std::bad_alloc{};
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    throw std::bad_alloc{};
}

void* operator new[](std::size_t size) {
    return ::operator new(size);
}

void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }

void* operator new(std::size_t size, std::align_val_t alignment) {
    if (should_inject_alloc_failure()) {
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

void* operator new[](std::size_t size, std::align_val_t alignment) {
    return ::operator new(size, alignment);
}

void operator delete(void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
#endif

namespace dpdk = galay::dpdk;
namespace net = galay::net;
namespace stack = dpdk::stack;
namespace udp = galay::udp;

namespace {

struct CountingUdpHandler {
    size_t hits = 0;

    void on_udp([[maybe_unused]] dpdk::QueueContext& context,
                [[maybe_unused]] dpdk::Mbuf& packet,
                [[maybe_unused]] const stack::UdpDatagram& datagram) {
        ++hits;
    }
};

struct NoopReceiveHandler {
    void on_udp([[maybe_unused]] const stack::UdpDatagram& datagram) {}
};

} // namespace

int main() {
    auto config = dpdk::example::ring_eal_config();

#ifndef GALAY_TEST_HAS_SANITIZER
    // DPDK-R1-04: Eal::init rolls back g_eal_state to kIdle and returns kResourceAllocFailed (ENOMEM) on bad_alloc.
    {
        ScopedAllocFailure fail_eal{0};
        const auto oom_eal = dpdk::Eal::init(config);
        CHECK(!oom_eal && oom_eal.error().code() == dpdk::DpdkErrorCode::kResourceAllocFailed);
        CHECK(oom_eal.error().rte_errno_value() == ENOMEM);
    }
#endif

    auto owner = dpdk::Eal::init(config);
    if (!owner) {
        return dpdk::example::example_error(owner.error());
    }
    auto eal = std::move(*owner);
    CHECK(owner->close());
    const auto duplicate = dpdk::Eal::init(config);
    CHECK(!duplicate && duplicate.error().code() == dpdk::DpdkErrorCode::kEalInitFailed);
    CHECK(duplicate.error().rte_errno_value() == EALREADY);

    auto pool = dpdk::Mempool::create({.name = "t9_pool", .capacity = 255, .cache_size = 0});
    CHECK(pool);
    auto rings = dpdk::example::RingPair::create(64);
    CHECK(rings);
    auto ring_port = dpdk::Port::start({.port_id = rings->local()}, *pool);
    CHECK(ring_port);
    auto ctx = dpdk::QueueContext::create(*ring_port, 0);
    CHECK(ctx);

    // DPDK-R1-05: UdpEndpoint::bind strong exception safety on rehash failure.
    {
        CountingUdpHandler handler;
        stack::UdpEndpoint<CountingUdpHandler> ep;
        for (uint16_t p = 1001; p <= 1008; ++p) {
            CHECK(ep.bind(p, handler));
        }
#ifndef GALAY_TEST_HAS_SANITIZER
        {
            ScopedAllocFailure fail_rehash{0};
            const auto oom_bind = ep.bind(1009, handler);
            CHECK(!oom_bind && oom_bind.error().code() == dpdk::DpdkErrorCode::kResourceAllocFailed);
            CHECK(oom_bind.error().rte_errno_value() == ENOMEM);
        }
#endif
        // All 8 previously bound ports must remain intact and dispatchable!
        auto probe_pkt = ctx->allocate(0, 14 + 20 + 8);
        CHECK(probe_pkt);
        auto frame = probe_pkt->data();
        for (uint16_t p = 1001; p <= 1008; ++p) {
            CHECK(udp::write_udp(frame.subspan(34), {5000, p},
                                 net::Ipv4Address{192, 0, 2, 2}, net::Ipv4Address{192, 0, 2, 1}, false) == 8);
            CHECK(net::write_ipv4(frame.subspan(14), {.source = {192, 0, 2, 2}, .destination = {192, 0, 2, 1},
                                                      .protocol = net::kIpProtocolUdp}, false));
            const auto ip = net::parse_ipv4(frame.subspan(14), true);
            const auto uv = ip ? udp::parse_udp(ip->payload(), ip->source(), ip->destination(), true)
                               : std::unexpected(ip.error());
            CHECK(ip && uv);
            CHECK(ep.dispatch(*ctx, *probe_pkt, stack::UdpDatagram{{{2, 0, 0, 0, 0, 2}, {2, 0, 0, 0, 0, 1}, *ip}, *uv}));
        }
        CHECK(handler.hits == 8);
        CHECK(ep.bind(1009, handler));
        for (uint16_t p = 1001; p <= 1009; ++p) {
            CHECK(ep.unbind(p));
        }
    }

#ifndef GALAY_TEST_HAS_SANITIZER
    // DPDK-R1-06: PollThread::bind_on_socket, ArpFanout::create, Port::start, SourcePortPool::create, UdpReceiver::on_start.
    {
        // 1) PollThread::bind_on_socket
        {
            ScopedAllocFailure fail_bind{0};
            const auto oom_thread = dpdk::PollThread::bind_on_socket(-1, true);
            CHECK(!oom_thread && oom_thread.error().code() == dpdk::DpdkErrorCode::kResourceAllocFailed);
            CHECK(oom_thread.error().rte_errno_value() == ENOMEM);
        }
        auto ok_thread = dpdk::PollThread::bind_on_socket(-1, false);
        CHECK(ok_thread && ok_thread->close());

        // 2) ArpFanout::create (including rollback of worker 0 rte_ring when worker 1 string allocation throws)
        const std::string long_fanout_name = "t9_oom_arp_fanout_01";
        bool fanout_saw_oom = false;
        bool fanout_created = false;
        for (int step = 0; step < 16; ++step) {
            ScopedAllocFailure fail_fanout{step};
            auto fanout = stack::ArpFanout::create(long_fanout_name, 2);
            if (!fanout) {
                CHECK(fanout.error().code() == dpdk::DpdkErrorCode::kResourceAllocFailed);
                CHECK(fanout.error().rte_errno_value() == ENOMEM);
                fanout_saw_oom = true;
            } else {
                fanout_created = true;
                break;
            }
        }
        CHECK(fanout_saw_oom && fanout_created);

        // 3) Port::start (no exception escapes on ring PMD under allocation failure)
        {
            ScopedAllocFailure fail_port_start{0};
            auto peer_port = dpdk::Port::start({.port_id = rings->peer(), .queue_count = 1}, *pool);
            CHECK(peer_port && peer_port->close());
        }

        // 4) SourcePortPool::create
        {
            ScopedAllocFailure fail_spp{0};
            const auto oom_spp = dpdk::tcp::SourcePortPool::create(
                *ring_port, 0, {192, 0, 2, 1}, {192, 0, 2, 2}, 8080, {50000, 50063});
            CHECK(!oom_spp && oom_spp.error().code() == dpdk::DpdkErrorCode::kResourceAllocFailed);
            CHECK(oom_spp.error().rte_errno_value() == ENOMEM);
        }
        const auto ok_spp = dpdk::tcp::SourcePortPool::create(
            *ring_port, 0, {192, 0, 2, 1}, {192, 0, 2, 2}, 8080, {50000, 50063});
        CHECK(ok_spp && ok_spp->capacity() == 64);

        // 5) UdpReceiver::on_start (both subscription array and m_router.emplace ArpResolver vector reserve)
        NoopReceiveHandler rx_handler;
        const std::array subs{
            stack::UdpSubscription{.destination = {192, 0, 2, 1}, .port = 9000, .source = std::nullopt},
        };
        stack::UdpReceiver<NoopReceiveHandler> receiver{
            {.local_address = {192, 0, 2, 1}, .subscriptions = subs,
             .multicast_mode = stack::UdpMulticastMode::kPreconfigured},
            rx_handler};
        bool receiver_saw_oom = false;
        bool receiver_started = false;
        for (int step = 0; step < 16; ++step) {
            ScopedAllocFailure fail_rx{step};
            const auto res = receiver.on_start(*ring_port, *ctx);
            if (!res) {
                CHECK(res.error().code() == dpdk::DpdkErrorCode::kResourceAllocFailed);
                CHECK(res.error().rte_errno_value() == ENOMEM);
                receiver_saw_oom = true;
            } else {
                receiver_started = true;
                break;
            }
        }
        CHECK(receiver_saw_oom && receiver_started);
    }
#endif

    ctx = std::unexpected(dpdk::DpdkError{dpdk::DpdkErrorCode::kParamInvalid, 0});
    CHECK(ring_port->close());
    rings = std::unexpected(dpdk::DpdkError{dpdk::DpdkErrorCode::kParamInvalid, 0});
    CHECK(pool->close());
    CHECK(eal.close() && eal.close());
    const auto after_close = dpdk::Eal::init(config);
    CHECK(!after_close && after_close.error().rte_errno_value() == EALREADY);
    return 0;
}
