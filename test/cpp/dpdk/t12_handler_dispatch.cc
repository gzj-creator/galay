#include "check.h"
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include "examples/cpp/dpdk/ring_fixture.h"

#include <chrono>
#include <string_view>
#include <thread>
#include <unistd.h>

namespace dpdk = galay::dpdk;

struct Minimal {
    size_t received = 0;
    void on_packets(dpdk::QueueContext&, std::span<dpdk::Mbuf> packets) { received += packets.size(); }
};

struct Counting : Minimal {
    size_t idle = 0;
    size_t ticks = 0;
    uint64_t now = 0;
    std::atomic<bool> registered{false};

    void on_idle(dpdk::QueueContext&) { ++idle; }
    void on_tick(dpdk::QueueContext& context, uint64_t cycles) {
        ++ticks;
        now = cycles == context.now_tsc() ? cycles : 0;
        registered.store(rte_lcore_id() != LCORE_ID_ANY, std::memory_order_relaxed);
    }
};

static_assert(dpdk::PacketHandler<Minimal> && dpdk::PacketHandler<Counting> && !dpdk::PacketHandler<int>);

int main(int argc, char** argv) {
    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    CHECK(eal);
    auto pool = dpdk::Mempool::create({.capacity = 127});
    CHECK(pool);
    auto rings = dpdk::example::RingPair::create();
    CHECK(rings);
    auto port = dpdk::Port::start({.port_id = rings->local()}, *pool);
    auto peer_port = dpdk::Port::start({.port_id = rings->peer()}, *pool);
    CHECK(port && peer_port);
    auto context = dpdk::QueueContext::create(*port, 0);
    auto peer = dpdk::QueueContext::create(*peer_port, 0);
    CHECK(context && peer);
    Minimal minimal;
    dpdk::PollLoop minimal_loop{minimal, *context};
    if (argc == 2 && std::string_view{argv[1]} == "--idle-window") {
        constexpr std::string_view begin = "dpdk_idle_begin\n";
        constexpr std::string_view end = "dpdk_idle_end\n";
        CHECK(write(STDOUT_FILENO, begin.data(), begin.size()) == static_cast<ssize_t>(begin.size()));
        const auto start = rte_get_tsc_cycles();
        const auto cycles = rte_get_tsc_hz();
        while (rte_get_tsc_cycles() - start < cycles) {
            CHECK(minimal_loop.poll_once().received == 0);
            rte_pause();
        }
        CHECK(write(STDOUT_FILENO, end.data(), end.size()) == static_cast<ssize_t>(end.size()));
        return 0;
    }
    auto packet = peer->allocate(0, 64);
    CHECK(packet && peer->send(std::move(*packet)) && peer->flush().sent == 1);
    CHECK(minimal_loop.poll_once().received == 1 && minimal.received == 1);
    Counting counting;
    dpdk::PollLoop loop{counting, *context};
    CHECK(loop.poll_once().received == 0 && counting.idle == 1 && counting.ticks == 1 && counting.now != 0);
    counting.registered.store(false, std::memory_order_relaxed);
    std::expected<void, dpdk::DpdkError> outcome;
    std::thread worker{[&] { outcome = loop.run(); }};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!counting.registered.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    loop.request_stop();
    worker.join();
    if (!outcome) {
        return dpdk::example::example_error(outcome.error());
    }
    CHECK(loop.is_stopping() && counting.registered.load(std::memory_order_relaxed));
    return 0;
}
