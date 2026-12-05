#include "check.h"
#include "tcp_fixture.h"

#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/tcp/async_stream.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include "ring_fixture.h"

#include <atomic>
#include <cstring>
#include <string>
#include <thread>

namespace net = galay::net;
namespace dpdk = galay::dpdk;
namespace stack = dpdk::stack;
namespace tcp = galay::tcp;
namespace fixture = tcp::test;

using galay::dpdk::tcp::DpdkAsyncByteStream;
using galay::dpdk::tcp::DpdkStreamHub;

static_assert(galay::async::AsyncByteStream<DpdkAsyncByteStream>);

namespace {

galay::kernel::Task<bool> server_echo_coro(DpdkStreamHub& hub) {
    auto accepted = co_await hub.accept_stream();
    if (!accepted) {
        co_return false;
    }
    auto stream = std::move(*accepted);

    char buf[64]{};
    auto rd = co_await stream.recv(buf, sizeof(buf));
    if (!rd || *rd != 11 || std::string_view(buf, *rd) != "hello-dpdk!") {
        co_return false;
    }

    const std::string reply = "ack:" + std::string(buf, *rd);
    auto wr = co_await stream.send(reply.data(), reply.size());
    if (!wr || *wr != reply.size()) {
        co_return false;
    }

    auto cl = co_await stream.close();
    co_return cl.has_value();
}

galay::kernel::Task<bool> client_coro(DpdkStreamHub& hub) {
    auto connected = co_await hub.accept_stream();
    if (!connected) {
        co_return false;
    }
    auto stream = std::move(*connected);

    const std::string msg = "hello-dpdk!";
    auto wr = co_await stream.send(msg.data(), msg.size());
    if (!wr || *wr != msg.size()) {
        co_return false;
    }

    char buf[64]{};
    auto rd = co_await stream.recv(buf, sizeof(buf));
    if (!rd || std::string_view(buf, *rd) != "ack:hello-dpdk!") {
        co_return false;
    }

    // 读取对端关闭 EOF
    auto eof = co_await stream.recv(buf, sizeof(buf));
    if (!eof || *eof != 0) {
        co_return false;
    }

    auto cl = co_await stream.close();
    co_return cl.has_value();
}

} // namespace

int main() {
    constexpr net::MacAddress client_mac{2, 0, 0, 0, 0, 41};
    constexpr net::MacAddress server_mac{2, 0, 0, 0, 0, 42};

    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    CHECK(eal);
    auto pool = dpdk::Mempool::create({.capacity = 255});
    CHECK(pool);
    auto rings = dpdk::example::RingPair::create();
    CHECK(rings);
    auto client_port = dpdk::Port::start({.port_id = rings->local()}, *pool);
    auto server_port = dpdk::Port::start({.port_id = rings->peer()}, *pool);
    CHECK(client_port && server_port);

    auto client_stack = tcp::TcpStack::create(fixture::tcp_config(fixture::kClientIp));
    auto server_stack = tcp::TcpStack::create(fixture::tcp_config());
    CHECK(client_stack && server_stack && server_stack->listen({.port = fixture::kServerPort}));

    auto client_ctx = dpdk::QueueContext::create(*client_port, 0);
    auto server_ctx = dpdk::QueueContext::create(*server_port, 0);
    CHECK(client_ctx && server_ctx);

    DpdkStreamHub client_hub(client_stack->slot_capacity());
    DpdkStreamHub server_hub(server_stack->slot_capacity());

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

    auto server_join = runtime.spawn_io(server_echo_coro(server_hub));
    auto client_join = runtime.spawn_io(client_coro(client_hub));
    CHECK(server_join.has_value() && client_join.has_value());

    // 启动 DPDK 轮询线程协同驱动两端协议栈与协程命令队列
    std::atomic<bool> stop_dpdk{false};
    CHECK(client_ep->connect(fixture::kServerIp, fixture::kServerPort, 1));
    std::thread dpdk_driver([&]() {
        while (!stop_dpdk.load(std::memory_order_acquire)) {
            client_hub.drive_commands(*client_stack);
            client_loop.poll_once();
            server_hub.drive_commands(*server_stack);
            server_loop.poll_once();
            std::this_thread::yield();
        }
    });

    auto s_res = server_join->join();
    auto c_res = client_join->join();
    stop_dpdk.store(true, std::memory_order_release);
    dpdk_driver.join();
    runtime.stop();

    CHECK(s_res.has_value() && *s_res);
    CHECK(c_res.has_value() && *c_res);
    return 0;
}
