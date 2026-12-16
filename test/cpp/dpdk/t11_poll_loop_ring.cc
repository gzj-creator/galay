#include "check.h"
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include "examples/cpp/dpdk/ring_fixture.h"

namespace dpdk = galay::dpdk;

struct Echo {
    size_t errors = 0;

    void on_packets(dpdk::QueueContext& context, std::span<dpdk::Mbuf> packets) {
        for (auto& packet : packets) {
            if (packet.port() != context.port_id() || packet.queue() != context.queue_id() ||
                !context.send(std::move(packet))) {
                ++errors;
            }
        }
    }
};

int main() {
    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    CHECK(eal);
    auto pool = dpdk::Mempool::create({.capacity = 127, .cache_size = 0});
    CHECK(pool);
    auto rings = dpdk::example::RingPair::create(8);
    CHECK(rings);
    auto port = dpdk::Port::start({.port_id = rings->local()}, *pool);
    auto peer_port = dpdk::Port::start({.port_id = rings->peer()}, *pool);
    CHECK(port && peer_port);
    auto context = dpdk::QueueContext::create(*port, 0, 8);
    auto peer = dpdk::QueueContext::create(*peer_port, 0, 8);
    CHECK(context && peer && !dpdk::QueueContext::create(*port, 1));
    Echo handler;
    dpdk::PollLoop loop{handler, *context};
    for (size_t index = 0; index < 8; ++index) {
        auto packet = peer->allocate(0, 64);
        CHECK(packet);
        packet->data().front() = static_cast<std::byte>(index);
        CHECK(peer->send(std::move(*packet)) && !*packet);
    }
    {
        auto packet = peer->allocate(0, 64);
        CHECK(packet);
        const auto full = peer->send(std::move(*packet));
        CHECK(!full && full.error().code() == dpdk::DpdkErrorCode::kTxQueueFull && *packet);
    }
    const auto injected = peer->flush();
    CHECK(injected.sent == 7 && injected.pending == 1 && peer->stats().tx_rejected == 1);
    const auto blocked = peer->flush();
    CHECK(blocked.sent == 0 && blocked.pending == 1);
    const auto iter = loop.poll_once();
    CHECK(iter.received == 7 && iter.tx.sent == 7 && iter.tx.pending == 0 && handler.errors == 0);
    CHECK(context->stats().rx_packets == 7 && context->stats().tx_packets == 7);
    {
        std::array<dpdk::Mbuf, 8> received{};
        CHECK(peer->receive(received) == 7);
        for (size_t index = 0; index < 7; ++index) {
            CHECK(received[index].data().front() == static_cast<std::byte>(index));
        }
    }
    CHECK(peer->flush().sent == 1);
    CHECK(loop.poll_once().received == 1);
    {
        std::array<dpdk::Mbuf, 1> received{};
        CHECK(peer->receive(received) == 1 && received.front().data().front() == std::byte{7});
        CHECK(peer->receive(received) == 0);
    }
    CHECK(pool->available() == 127);
    {
        auto packet = peer->allocate(0, 64);
        CHECK(packet && peer->send(std::move(*packet)));
        auto moved = std::move(*peer);
        CHECK(peer->flush().sent == 0 && !peer->allocate(0, 64));
        CHECK(moved.flush().sent == 1 && loop.poll_once().tx.sent == 1);
        std::array<dpdk::Mbuf, 1> result{};
        CHECK(moved.receive(result) == 1);
    }
    CHECK(pool->available() == 127);
    return 0;
}
