#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include "examples/cpp/dpdk/ring_fixture.h"

#include <chrono>

namespace dpdk = galay::dpdk;

struct Bounce {
    size_t rejected = 0;
    void on_packets(dpdk::QueueContext& context, std::span<dpdk::Mbuf> packets) {
        for (auto& packet : packets) {
            if (!context.send(std::move(packet))) {
                ++rejected;
            }
        }
    }
};

int main() {
    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    if (!eal) { return dpdk::example::example_error(eal.error()); }
    auto pool = dpdk::Mempool::create({.capacity = 127});
    if (!pool) { return dpdk::example::example_error(pool.error()); }
    auto rings = dpdk::example::RingPair::create();
    if (!rings) { return dpdk::example::example_error(rings.error()); }
    auto local_port = dpdk::Port::start({.port_id = rings->local()}, *pool);
    auto peer_port = dpdk::Port::start({.port_id = rings->peer()}, *pool);
    if (!local_port || !peer_port) { return dpdk::example::example_error(!local_port ? local_port.error() : peer_port.error()); }
    auto local = dpdk::QueueContext::create(*local_port, 0);
    auto peer = dpdk::QueueContext::create(*peer_port, 0);
    if (!local || !peer) { return dpdk::example::example_error(!local ? local.error() : peer.error()); }
    constexpr size_t batch = 32;
    constexpr size_t rounds = 200000;
    for (size_t index = 0; index < batch; ++index) {
        auto packet = peer->allocate(0, 64);
        if (!packet) { return dpdk::example::example_error(packet.error()); }
        const auto queued = peer->send(std::move(*packet));
        if (!queued) { return dpdk::example::example_error(queued.error()); }
    }
    if (peer->flush().sent != batch) { return 1; }
    Bounce local_handler;
    Bounce peer_handler;
    dpdk::PollLoop local_loop{local_handler, *local};
    dpdk::PollLoop peer_loop{peer_handler, *peer};
    const auto start = std::chrono::steady_clock::now();
    for (size_t attempt = 0; attempt < rounds; ++attempt) {
        if (local_loop.poll_once().tx.sent != batch || peer_loop.poll_once().tx.sent != batch) { return 1; }
    }
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start);
    constexpr auto packets = rounds * batch * 2;
    std::array<dpdk::Mbuf, batch> drain{};
    if (local->receive(drain) != batch || local_handler.rejected || peer_handler.rejected) { return 1; }
    return std::printf("packets=%zu pps=%.0f avg_ns=%.2f\n", packets, packets / elapsed.count(),
                       elapsed.count() * 1e9 / packets) < 0 ? 1 : 0;
}
