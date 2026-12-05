#include "check.h"
#include "tcp_fixture.h"

#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/tcp/async_stream.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include "ring_fixture.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <string_view>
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
    if (!rd || *rd != 11u || std::string_view(buf, *rd) != "hello-dpdk!") {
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
    if (!eof || *eof != 0u) {
        co_return false;
    }

    auto cl = co_await stream.close();
    co_return cl.has_value();
}

// 回归测试 1：不显式调用 close() 直接析构流（无未读数据时自动发送 FIN，对端收到干净 EOF 0）。
galay::kernel::Task<bool> drop_clean_client_coro(DpdkStreamHub& hub) {
    auto connected = co_await hub.accept_stream();
    if (!connected) {
        co_return false;
    }
    auto stream = std::move(*connected);
    co_return stream.is_valid();
}

galay::kernel::Task<bool> drop_clean_server_coro(DpdkStreamHub& hub) {
    auto accepted = co_await hub.accept_stream();
    if (!accepted) {
        co_return false;
    }
    auto stream = std::move(*accepted);
    char buf[32]{};
    auto eof = co_await stream.recv(buf, sizeof(buf));
    co_return eof.has_value() && *eof == 0u;
}

// 回归测试 2：持有零拷贝未读 RX mbuf 时直接析构流 -> 立即排空归还 mbuf 并发送 RST；
// 对端 recv() 与 send() 必须观测到错误（ECONNRESET）而非干净 0 EOF。
galay::kernel::Task<bool> rst_server_coro(DpdkStreamHub& hub) {
    auto accepted = co_await hub.accept_stream();
    if (!accepted) {
        co_return false;
    }
    auto stream = std::move(*accepted);
    const std::string payload(1024, 'Z');
    auto wr = co_await stream.send(payload.data(), payload.size());
    if (!wr || *wr != payload.size()) {
        co_return false;
    }
    char buf[64]{};
    auto rd = co_await stream.recv(buf, sizeof(buf));
    if (rd.has_value()) {
        // 绝不能把 kReset 误报为 0 字节 EOF！
        co_return false;
    }
    const char probe = 'x';
    auto wr_after_rst = co_await stream.send(&probe, 1);
    co_return !wr_after_rst.has_value();
}

galay::kernel::Task<bool> rst_client_drop_with_unread_coro(DpdkStreamHub& hub) {
    auto connected = co_await hub.accept_stream();
    if (!connected) {
        co_return false;
    }
    auto stream = std::move(*connected);
    char first_byte = 0;
    auto rd = co_await stream.recv(&first_byte, 1);
    if (!rd || *rd != 1u || first_byte != 'Z') {
        co_return false;
    }
    // 剩余 1023 字节仍驻留在 rx_current 中持有零拷贝 rte_mbuf；此处不调 close() 直接析构！
    co_return true;
}

// 回归测试 3：send() 因发送缓冲与对端零窗口背压挂起时，并发/后续 close() 必须立即失败唤醒挂起的 send()，绝不死锁。
galay::kernel::Task<bool> backpressured_writer_coro(DpdkStreamHub& hub,
                                                    DpdkAsyncByteStream& shared_stream,
                                                    std::atomic<bool>& writer_blocking) {
    auto connected = co_await hub.accept_stream();
    if (!connected) {
        co_return false;
    }
    shared_stream = std::move(*connected);
    const std::string chunk(2048, 'B');

    // 第 1 次 2048B 填满服务端 2048B 接收窗口；第 2 次 2048B 填满客户端 2048B 发送缓冲。
    auto wr1 = co_await shared_stream.send(chunk.data(), chunk.size());
    if (!wr1 || *wr1 != chunk.size()) {
        co_return false;
    }
    auto wr2 = co_await shared_stream.send(chunk.data(), chunk.size());
    if (!wr2 || *wr2 != chunk.size()) {
        co_return false;
    }

    writer_blocking.store(true, std::memory_order_release);
    // 第 3 次 send 必然遭遇 kWouldBlock 挂起，等待 close() 唤醒并返回错误（EPIPE）。
    auto wr3 = co_await shared_stream.send(chunk.data(), chunk.size());
    co_return !wr3.has_value();
}

galay::kernel::Task<bool> close_shared_stream_coro(DpdkAsyncByteStream& shared_stream) {
    auto cl = co_await shared_stream.close();
    co_return cl.has_value();
}

galay::kernel::Task<bool> accept_and_drop_coro(DpdkStreamHub& hub) {
    auto accepted = co_await hub.accept_stream();
    co_return accepted.has_value();
}

} // namespace

int main() {
    constexpr net::MacAddress client_mac{2, 0, 0, 0, 0, 41};
    constexpr net::MacAddress server_mac{2, 0, 0, 0, 0, 42};

    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    CHECK(eal);
    auto pool = dpdk::Mempool::create({.capacity = 255, .cache_size = 0});
    CHECK(pool);
    auto rings = dpdk::example::RingPair::create();
    CHECK(rings);
    auto client_port = dpdk::Port::start({.port_id = rings->local()}, *pool);
    auto server_port = dpdk::Port::start({.port_id = rings->peer()}, *pool);
    CHECK(client_port && server_port);

    auto client_cfg = fixture::tcp_config(fixture::kClientIp);
    auto server_cfg = fixture::tcp_config();
    client_cfg.mtu = 1500;
    server_cfg.mtu = 1500;
    client_cfg.send_capacity = 2048;
    server_cfg.receive_capacity = 2048;

    auto client_stack = tcp::TcpStack::create(client_cfg);
    auto server_stack = tcp::TcpStack::create(server_cfg);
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

    const auto run_pair = [&](uint32_t entropy,
                              galay::kernel::Task<bool> server_task,
                              galay::kernel::Task<bool> client_task) -> bool {
        if (!client_ep->connect(fixture::kServerIp, fixture::kServerPort, entropy)) {
            return false;
        }
        auto server_join = runtime.spawn_io(std::move(server_task));
        auto client_join = runtime.spawn_io(std::move(client_task));
        if (!server_join.has_value() || !client_join.has_value()) {
            return false;
        }
        std::atomic<bool> stop_dpdk{false};
        std::atomic<bool> poll_failed{false};
        std::thread dpdk_driver([&]() {
            while (!stop_dpdk.load(std::memory_order_acquire)) {
                client_hub.drive_commands(*client_stack);
                const auto c_iter = client_loop.poll_once();
                server_hub.drive_commands(*server_stack);
                const auto s_iter = server_loop.poll_once();
                if (c_iter.tx.pending > dpdk::kMaxBurst || s_iter.tx.pending > dpdk::kMaxBurst) {
                    poll_failed.store(true, std::memory_order_release);
                }
                if (c_iter.received == 0 && c_iter.tx.sent == 0 &&
                    s_iter.received == 0 && s_iter.tx.sent == 0) {
                    std::this_thread::yield();
                }
            }
        });
        auto s_res = server_join->join();
        auto c_res = client_join->join();
        stop_dpdk.store(true, std::memory_order_release);
        dpdk_driver.join();
        return !poll_failed.load(std::memory_order_acquire) &&
               s_res.has_value() && *s_res && c_res.has_value() && *c_res;
    };

    // 1. 常规双向收发 + 优雅 EOF 关闭
    CHECK(run_pair(1, server_echo_coro(server_hub), client_coro(client_hub)));

    // 2. 不调用 close() 直接丢弃流（无未读数据时自动发 FIN）
    CHECK(run_pair(2, drop_clean_server_coro(server_hub), drop_clean_client_coro(client_hub)));

    // 3. 携带未读零拷贝 mbuf 时丢弃流 -> 发送 RST、立即归还 mbuf、对端观测 ECONNRESET 而非 0 EOF
    CHECK(run_pair(3, rst_server_coro(server_hub), rst_client_drop_with_unread_coro(client_hub)));

    // 4. 背压挂起的 send() 被 close() 立即失败唤醒（防死锁）
    {
        DpdkAsyncByteStream bp_client_stream;
        std::atomic<bool> writer_blocking{false};
        std::atomic<uint64_t> dpdk_iters{0};
        std::atomic<bool> stop_dpdk{false};
        std::atomic<bool> poll_failed{false};

        CHECK(client_ep->connect(fixture::kServerIp, fixture::kServerPort, 4));
        auto writer_join = runtime.spawn_io(
            backpressured_writer_coro(client_hub, bp_client_stream, writer_blocking));
        CHECK(writer_join.has_value());

        std::thread dpdk_driver([&]() {
            while (!stop_dpdk.load(std::memory_order_acquire)) {
                client_hub.drive_commands(*client_stack);
                const auto c_iter = client_loop.poll_once();
                server_hub.drive_commands(*server_stack);
                const auto s_iter = server_loop.poll_once();
                if (c_iter.tx.pending > dpdk::kMaxBurst || s_iter.tx.pending > dpdk::kMaxBurst) {
                    poll_failed.store(true, std::memory_order_release);
                }
                dpdk_iters.fetch_add(1, std::memory_order_release);
                if (c_iter.received == 0 && c_iter.tx.sent == 0 &&
                    s_iter.received == 0 && s_iter.tx.sent == 0) {
                    std::this_thread::yield();
                }
            }
        });

        while (!writer_blocking.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        const uint64_t base_iter = dpdk_iters.load(std::memory_order_acquire);
        while (dpdk_iters.load(std::memory_order_acquire) - base_iter < 32) {
            std::this_thread::yield();
        }

        auto close_join = runtime.spawn_io(close_shared_stream_coro(bp_client_stream));
        CHECK(close_join.has_value());
        auto w_res = writer_join->join();
        auto cl_res = close_join->join();
        CHECK(w_res.has_value() && *w_res);
        CHECK(cl_res.has_value() && *cl_res);

        // 取出服务端积压 2048B 未读数据的流并直接析构，验证 rx_queue 内 mbuf 被立即排空释放。
        auto srv_drop_join = runtime.spawn_io(accept_and_drop_coro(server_hub));
        CHECK(srv_drop_join.has_value());
        auto srv_res = srv_drop_join->join();
        CHECK(srv_res.has_value() && *srv_res);

        // 推进 60ms 使 40ms TIME_WAIT 连接彻底过期回收，验证无连接槽位泄漏且无 mbuf 钉死。
        const auto drain_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(60);
        while (std::chrono::steady_clock::now() < drain_until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        stop_dpdk.store(true, std::memory_order_release);
        dpdk_driver.join();
        CHECK(!poll_failed.load(std::memory_order_acquire));
        bp_client_stream = DpdkAsyncByteStream{};
    }

    runtime.stop();

    // 清空虚拟环中可能残留的最后控制帧，验证 Mempool 255 个 mbuf 全数归还、连接数为 0 且内部无错误计数。
    {
        std::array<dpdk::Mbuf, 32> leftover;
        while (client_ctx->receive(leftover) != 0) {}
        while (server_ctx->receive(leftover) != 0) {}
    }
    CHECK(pool->available() == 255);
    CHECK(client_stack->connection_count() == 0 && server_stack->connection_count() == 0);
    CHECK(client_hub.stats().consume_errors == 0 && server_hub.stats().consume_errors == 0);
    CHECK(client_hub.stats().reset_errors == 0 && server_hub.stats().reset_errors == 0);
    return 0;
}
