#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/tcp/endpoint.h>
#include "examples/cpp/dpdk/ring_fixture.h"

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <vector>

namespace net = galay::net;
namespace dpdk = galay::dpdk;
namespace stack = dpdk::stack;
namespace tcp = galay::tcp;

namespace {

constexpr net::MacAddress kClientMac{2, 0, 0, 0, 0, 1};
constexpr net::MacAddress kServerMac{2, 0, 0, 0, 0, 2};
constexpr net::Ipv4Address kClientIp{192, 0, 2, 11};
constexpr net::Ipv4Address kServerIp{192, 0, 2, 12};
constexpr uint16_t kServerPort = 9000;

struct BenchApp {
    std::optional<tcp::ConnectionId> id;
    size_t received = 0;
    size_t errors = 0;

    void on_tcp_event(tcp::TcpStack& socket, tcp::TcpEvent event) {
        if (event.type == tcp::TcpEventType::kConnected) {
            id = event.connection;
        } else if (event.type == tcp::TcpEventType::kData) {
            received += event.data.size();
            if (!socket.consume(event.connection, event.data.size())) { ++errors; }
        } else if (event.type == tcp::TcpEventType::kError) {
            ++errors;
        }
    }
};

} // namespace

int main() {
    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    if (!eal) { return dpdk::example::example_error(eal.error()); }
    auto pool = dpdk::Mempool::create({.name = "bench_tcp_rx", .capacity = 8191});
    auto hdr_pool = dpdk::Mempool::create({.name = "bench_tcp_hdr", .capacity = 4095, .data_room_size = 512});
    if (!pool || !hdr_pool) { return dpdk::example::example_error(!pool ? pool.error() : hdr_pool.error()); }
    auto rings = dpdk::example::RingPair::create(1024);
    if (!rings) { return dpdk::example::example_error(rings.error()); }
    auto cport = dpdk::Port::start({.port_id = rings->local()}, *pool);
    auto sport = dpdk::Port::start({.port_id = rings->peer()}, *pool);
    if (!cport || !sport) { return dpdk::example::example_error(!cport ? cport.error() : sport.error()); }
    auto cctx = dpdk::QueueContext::create(*cport, 0, *hdr_pool, 128);
    auto sctx = dpdk::QueueContext::create(*sport, 0, *hdr_pool, 128);
    if (!cctx || !sctx) { return dpdk::example::example_error(!cctx ? cctx.error() : sctx.error()); }

    tcp::TcpConfig ccfg{.address = kClientIp, .isn_secret = {0x1122334455667788ULL, 0x99aabbccddeeff00ULL},
                        .receive_capacity = 524288, .send_capacity = 524288, .nagle = false};
    tcp::TcpConfig scfg = ccfg;
    scfg.address = kServerIp;
    auto cstack = tcp::TcpStack::create(ccfg);
    auto sstack = tcp::TcpStack::create(scfg);
    if (!cstack || !sstack || !sstack->listen({.port = kServerPort})) { return 1; }

    BenchApp capp;
    BenchApp sapp;
    const uint64_t hz = rte_get_tsc_hz();
    auto cep = dpdk::tcp::TcpEndpoint<BenchApp>::create(*cctx, *cstack, kClientMac, capp, hz, 0, &*cport);
    auto sep = dpdk::tcp::TcpEndpoint<BenchApp>::create(*sctx, *sstack, kServerMac, sapp, hz, 0, &*sport);
    if (!cep || !sep) { return dpdk::example::example_error(!cep ? cep.error() : sep.error()); }
    stack::Ipv4Router crouter{*cep};
    stack::Ipv4Router srouter{*sep};
    dpdk::PollLoop cloop{crouter, *cctx, {.rx_burst = 64}};
    dpdk::PollLoop sloop{srouter, *sctx, {.rx_burst = 64}};

    const auto cid = cep->connect(kServerIp, kServerPort, 1);
    if (!cid) { return 1; }
    while (!capp.id || !sapp.id) {
        static_cast<void>(cloop.poll_once());
        static_cast<void>(sloop.poll_once());
    }

    constexpr size_t total_bytes = 256ULL * 1024 * 1024;
    std::vector<std::byte> chunk(65536, std::byte{0x42});
    const auto payload = tcp::TcpPayload::copy(chunk);
    size_t submitted = 0;

    const auto start = std::chrono::steady_clock::now();
    while (sapp.received < total_bytes) {
        while (submitted < total_bytes) {
            const size_t remain = std::min(chunk.size(), total_bytes - submitted);
            const auto res = cstack->send(*cid, remain == chunk.size() ? payload : payload.slice(0, remain));
            if (!res) { break; }
            submitted += *res;
        }
        static_cast<void>(cloop.poll_once());
        static_cast<void>(sloop.poll_once());
    }
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const double mib_s = static_cast<double>(total_bytes) / (1024.0 * 1024.0) / elapsed;
    const double gbps = static_cast<double>(total_bytes) * 8.0 / 1e9 / elapsed;
    if (capp.errors || sapp.errors || cep->stats().tx_errors || sep->stats().tx_errors) {
        return 1;
    }
    return std::printf("bytes=%zu seconds=%.3f mib_s=%.2f gbps=%.2f tx_backpressured=%" PRIu64 "\n",
                       total_bytes, elapsed, mib_s, gbps, cep->stats().tx_backpressured) < 0 ? 1 : 0;
}
