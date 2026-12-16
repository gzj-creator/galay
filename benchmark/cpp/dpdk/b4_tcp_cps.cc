#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/tcp/endpoint.h>
#include "examples/cpp/dpdk/ring_fixture.h"

#include <chrono>
#include <cstdio>

namespace net = galay::net;
namespace dpdk = galay::dpdk;
namespace stack = dpdk::stack;
namespace tcp = galay::tcp;

namespace {

constexpr net::MacAddress kClientMac{2, 0, 0, 0, 0, 1};
constexpr net::MacAddress kServerMac{2, 0, 0, 0, 0, 2};
constexpr net::Ipv4Address kClientIp{192, 0, 2, 21};
constexpr net::Ipv4Address kServerIp{192, 0, 2, 22};
constexpr uint16_t kServerPort = 9001;

struct CpsApp {
    size_t connected = 0;
    size_t closed = 0;
    size_t errors = 0;
    bool initiate_close = false;

    void on_tcp_event(tcp::TcpStack& socket, tcp::TcpEvent event) {
        if (event.type == tcp::TcpEventType::kConnected) {
            ++connected;
            if (initiate_close && !socket.shutdown_write(event.connection)) { ++errors; }
        } else if (event.type == tcp::TcpEventType::kPeerClosed) {
            const auto info = socket.connection_info(event.connection);
            if (info && info->state == tcp::TcpState::kCloseWait && !socket.shutdown_write(event.connection)) {
                ++errors;
            }
        } else if (event.type == tcp::TcpEventType::kClosed) {
            ++closed;
        } else if (event.type == tcp::TcpEventType::kError) {
            ++errors;
        }
    }
};

} // namespace

int main() {
    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    if (!eal) { return dpdk::example::example_error(eal.error()); }
    auto pool = dpdk::Mempool::create({.name = "bench_cps_rx", .capacity = 4095});
    if (!pool) { return dpdk::example::example_error(pool.error()); }
    auto rings = dpdk::example::RingPair::create(1024);
    if (!rings) { return dpdk::example::example_error(rings.error()); }
    auto cport = dpdk::Port::start({.port_id = rings->local()}, *pool);
    auto sport = dpdk::Port::start({.port_id = rings->peer()}, *pool);
    if (!cport || !sport) { return dpdk::example::example_error(!cport ? cport.error() : sport.error()); }
    auto cctx = dpdk::QueueContext::create(*cport, 0, 128);
    auto sctx = dpdk::QueueContext::create(*sport, 0, 128);
    if (!cctx || !sctx) { return dpdk::example::example_error(!cctx ? cctx.error() : sctx.error()); }

    tcp::TcpConfig ccfg{.address = kClientIp, .isn_secret = {0x123456789abcdef0ULL, 0xfedcba9876543210ULL},
                        .max_connections = 2048, .time_wait_ms = 1, .nagle = false};
    tcp::TcpConfig scfg = ccfg;
    scfg.address = kServerIp;
    auto cstack = tcp::TcpStack::create(ccfg);
    auto sstack = tcp::TcpStack::create(scfg);
    if (!cstack || !sstack || !sstack->listen({.port = kServerPort, .backlog = 1024})) { return 1; }

    auto port_pool = dpdk::tcp::SourcePortPool::create(*cport, 0, kClientIp, kServerIp, kServerPort, {16384, 65535});
    if (!port_pool) { return dpdk::example::example_error(port_pool.error()); }

    CpsApp capp{.initiate_close = true};
    CpsApp sapp{.initiate_close = false};
    const uint64_t hz = rte_get_tsc_hz();
    auto cep = dpdk::tcp::TcpEndpoint<CpsApp>::create(*cctx, *cstack, kClientMac, capp, hz, 0, &*cport);
    auto sep = dpdk::tcp::TcpEndpoint<CpsApp>::create(*sctx, *sstack, kServerMac, sapp, hz, 0, &*sport);
    if (!cep || !sep) { return dpdk::example::example_error(!cep ? cep.error() : sep.error()); }
    stack::Ipv4Router crouter{*cep};
    stack::Ipv4Router srouter{*sep};
    dpdk::PollLoop cloop{crouter, *cctx, {.rx_burst = 64}};
    dpdk::PollLoop sloop{srouter, *sctx, {.rx_burst = 64}};

    constexpr size_t target_connections = 20000;
    constexpr size_t max_inflight = 64;
    size_t started = 0;

    const auto start = std::chrono::steady_clock::now();
    while (sapp.closed < target_connections) {
        while (started < target_connections && (started - capp.connected) < max_inflight) {
            if (!cep->connect_with_pool(kServerIp, kServerPort, *port_pool)) {
                break;
            }
            ++started;
        }
        static_cast<void>(cloop.poll_once());
        static_cast<void>(sloop.poll_once());
    }
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (capp.errors || sapp.errors) { return 1; }
    return std::printf("connections=%zu seconds=%.3f cps=%.0f\n",
                       target_connections, elapsed, static_cast<double>(target_connections) / elapsed) < 0 ? 1 : 0;
}
