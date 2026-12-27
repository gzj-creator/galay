#include "check.h"
#include "tcp_fixture.h"

#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/tcp/async_stream.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include "examples/cpp/dpdk/ring_fixture.h"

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

struct InlineWakeProbeState {
    galay::kernel::detail::ResumeTokenHeader header{};
    galay::kernel::Scheduler* owner = nullptr;
    DpdkStreamHub::WaitSlot* slot = nullptr;
    DpdkStreamHub::WaitState state_on_wake = DpdkStreamHub::WaitState::kIdle;
    int resume_calls = 0;
    int refs = 0;
};

galay::kernel::Scheduler* probe_owner_scheduler(void* raw) noexcept {
    return static_cast<InlineWakeProbeState*>(raw)->owner;
}

bool probe_request_resume(void* raw) noexcept {
    auto* state = static_cast<InlineWakeProbeState*>(raw);
    ++state->resume_calls;
    state->state_on_wake = state->slot->state.load(std::memory_order_acquire);
    if (state->state_on_wake == DpdkStreamHub::WaitState::kDone) {
        state->slot->release_slot();
    }
    return true;
}

void probe_retain(void* raw) noexcept {
    ++static_cast<InlineWakeProbeState*>(raw)->refs;
}

void probe_release(void* raw) noexcept {
    --static_cast<InlineWakeProbeState*>(raw)->refs;
}

constexpr galay::kernel::detail::ResumeTokenHooks kInlineWakeProbeHooks{
    .owner_scheduler = &probe_owner_scheduler,
    .request_resume = &probe_request_resume,
    .retain = &probe_retain,
    .release = &probe_release,
};

bool verify_wait_slot_wake_order_and_stats(galay::kernel::Scheduler* scheduler) {
    if (scheduler == nullptr) {
        return false;
    }
    DpdkStreamHub::WaitSlot slot;
    galay::dpdk::tcp::DpdkStreamHubStats stats{};

    // 1) Armed waker: finish_complete must publish kDone BEFORE calling wake_up(), and count immediate_wakes.
    alignas(8) InlineWakeProbeState immediate_probe{
        .header = {.hooks = &kInlineWakeProbeHooks},
        .owner = scheduler,
        .slot = &slot,
    };
    {
        galay::kernel::Waker waker(galay::kernel::detail::ResumeToken::from_c_coroutine(&immediate_probe));
        if (!slot.try_begin_prepare(std::move(waker))) {
            return false;
        }
    }
    slot.publish_pending();
    if (!slot.arm() || !slot.try_begin_complete()) {
        return false;
    }
    slot.finish_complete(stats);
    if (immediate_probe.resume_calls != 1 ||
        immediate_probe.state_on_wake != DpdkStreamHub::WaitState::kDone ||
        slot.state.load(std::memory_order_acquire) != DpdkStreamHub::WaitState::kIdle ||
        stats.immediate_wakes != 1 || stats.deferred_wakes != 0 || immediate_probe.refs != 0) {
        return false;
    }

    // 2) Arming waker: completion before arm() must record deferred_wakes without invoking wake_up().
    alignas(8) InlineWakeProbeState deferred_probe{
        .header = {.hooks = &kInlineWakeProbeHooks},
        .owner = scheduler,
        .slot = &slot,
    };
    {
        galay::kernel::Waker waker(galay::kernel::detail::ResumeToken::from_c_coroutine(&deferred_probe));
        if (!slot.try_begin_prepare(std::move(waker))) {
            return false;
        }
    }
    slot.publish_pending();
    if (!slot.try_begin_complete()) {
        return false;
    }
    slot.finish_complete(stats);
    if (deferred_probe.resume_calls != 0 ||
        slot.state.load(std::memory_order_acquire) != DpdkStreamHub::WaitState::kDone ||
        stats.immediate_wakes != 1 || stats.deferred_wakes != 1 || slot.arm()) {
        return false;
    }
    slot.release_slot();
    return slot.state.load(std::memory_order_acquire) == DpdkStreamHub::WaitState::kIdle &&
           deferred_probe.refs == 0;
}

// 回归测试 4：多块数据 + 对端紧接关闭（DATA+FIN 同批到达）绝不因 peer_closed TOCTOU 丢弃尾部未读块，且合并 kConsume。
galay::kernel::Task<bool> multi_chunk_fin_server_coro(DpdkStreamHub& hub) {
    auto accepted = co_await hub.accept_stream();
    if (!accepted) {
        co_return false;
    }
    auto stream = std::move(*accepted);
    const std::string c1 = "chunk-1|";
    const std::string c2 = "chunk-2|";
    const std::string c3 = "tail-3!";
    auto w1 = co_await stream.send(c1.data(), c1.size());
    auto w2 = co_await stream.send(c2.data(), c2.size());
    auto w3 = co_await stream.send(c3.data(), c3.size());
    if (!w1 || *w1 != c1.size() || !w2 || *w2 != c2.size() || !w3 || *w3 != c3.size()) {
        co_return false;
    }
    auto cl = co_await stream.close();
    co_return cl.has_value();
}

galay::kernel::Task<bool> multi_chunk_fin_client_coro(DpdkStreamHub& hub) {
    auto connected = co_await hub.accept_stream();
    if (!connected) {
        co_return false;
    }
    auto stream = std::move(*connected);

    std::string collected;
    char buf[64]{};
    for (;;) {
        auto rd = co_await stream.recv(buf, sizeof(buf));
        if (!rd) {
            co_return false;
        }
        if (*rd == 0) {
            break;
        }
        collected.append(buf, *rd);
    }
    auto cl = co_await stream.close();
    co_return cl.has_value() && collected == "chunk-1|chunk-2|tail-3!";
}

// 回归测试 5：构造 stream.close() 但不 co_await 直接丢弃 CloseAwaitable，析构流时仍须执行 close_on_drop() 发送 FIN。
galay::kernel::Task<bool> unawaited_close_client_coro(DpdkStreamHub& hub) {
    auto connected = co_await hub.accept_stream();
    if (!connected) {
        co_return false;
    }
    auto stream = std::move(*connected);
    {
        auto unawaited = stream.close();
        if (unawaited.await_ready()) {
            co_return false;
        }
    }
    co_return stream.is_valid();
}

// 回归测试 6：验证 SendAwaitable / CloseAwaitable::await_resume 先原子 try_reclaim_slot，未执行可安全回收，已执行绝不丢失结果。
struct ManualDummyCoro {
    struct promise_type {
        galay::kernel::TaskRef empty_ref{};
        const galay::kernel::TaskRef& task_ref_view() const noexcept { return empty_ref; }
        ManualDummyCoro get_return_object() noexcept {
            return ManualDummyCoro{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };

    std::coroutine_handle<promise_type> handle{};
    explicit ManualDummyCoro(std::coroutine_handle<promise_type> h) noexcept : handle(h) {}
    ManualDummyCoro(const ManualDummyCoro&) = delete;
    ManualDummyCoro& operator=(const ManualDummyCoro&) = delete;
    ~ManualDummyCoro() {
        if (handle) {
            handle.destroy();
        }
    }
};

ManualDummyCoro make_dummy_coro() { co_return; }

galay::kernel::Task<bool> reclaim_send_client_coro(DpdkStreamHub& hub,
                                                   std::atomic<int>& phase) {
    auto connected = co_await hub.accept_stream();
    if (!connected) {
        co_return false;
    }
    auto stream = std::move(*connected);
    auto dummy = make_dummy_coro();

    // 阶段 A：DPDK 线程尚未消费 kWrite 时提前恢复 -> 原子回收 write_slot 并返回 EAGAIN，0 字节发出。
    const char cancelled_msg[] = "NEVER";
    auto canceled_send = stream.send(cancelled_msg, 5);
    if (canceled_send.await_ready()) {
        co_return false;
    }
    const bool suspended_a = canceled_send.await_suspend(dummy.handle);
    auto res_a = canceled_send.await_resume();
    const auto expected_eagain = galay::kernel::IOError(galay::kernel::kNotReady, EAGAIN).code();
    if (!suspended_a || res_a.has_value() || res_a.error().code() != expected_eagain) {
        co_return false;
    }

    // 阶段 B：DPDK 线程在 await_resume 前已完成发送 -> try_reclaim_slot 失败后必须读回已提交字节数而非返回 EAGAIN！
    const char committed_msg[] = "COMMIT";
    auto committed_send = stream.send(committed_msg, 6);
    if (committed_send.await_ready() || !committed_send.await_suspend(dummy.handle)) {
        co_return false;
    }
    phase.store(1, std::memory_order_release);
    while (phase.load(std::memory_order_acquire) < 2) {
        std::this_thread::yield();
    }
    auto res_b = committed_send.await_resume();
    if (!res_b.has_value() || *res_b != 6u) {
        co_return false;
    }

    // 阶段 C：CloseAwaitable::await_resume 在 DPDK 线程消费 kClose 前提前恢复 -> 原子回收 close_slot 且不丢关闭命令；
    // R1-16：close_slot 尚在占用且连接尚未进入 closed 时，第二个并发 CloseAwaitable 必须返回 EBUSY 而非静默成功！
    phase.store(3, std::memory_order_release);
    while (phase.load(std::memory_order_acquire) < 4) {
        std::this_thread::yield();
    }
    auto reclaimed_close = stream.close();
    if (reclaimed_close.await_ready() || !reclaimed_close.await_suspend(dummy.handle)) {
        phase.store(5, std::memory_order_release);
        co_return false;
    }
    auto contended_close = stream.close();
    const auto expected_ebusy = galay::kernel::IOError(galay::kernel::kNotReady, EBUSY).code();
    if (contended_close.await_ready() || contended_close.await_suspend(dummy.handle)) {
        phase.store(5, std::memory_order_release);
        co_return false;
    }
    auto contended_res = contended_close.await_resume();
    if (contended_res.has_value() || contended_res.error().code() != expected_ebusy) {
        phase.store(5, std::memory_order_release);
        co_return false;
    }
    auto cl_res = reclaimed_close.await_resume();
    phase.store(5, std::memory_order_release);
    co_return cl_res.has_value();
}

galay::kernel::Task<bool> reclaim_send_server_coro(DpdkStreamHub& hub) {
    auto accepted = co_await hub.accept_stream();
    if (!accepted) {
        co_return false;
    }
    auto stream = std::move(*accepted);
    std::string received;
    char buf[32]{};
    for (;;) {
        auto rd = co_await stream.recv(buf, sizeof(buf));
        if (!rd) {
            co_return false;
        }
        if (*rd == 0) {
            break;
        }
        received.append(buf, *rd);
    }
    auto cl = co_await stream.close();
    co_return cl.has_value() && received == "COMMIT";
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

    // 0. WaitSlot 完成唤醒顺序（先置 kDone 再 wake_up）及 immediate_wakes / deferred_wakes 精确记账
    CHECK(verify_wait_slot_wake_order_and_stats(runtime.get_next_io_scheduler()));

    // 1. 常规双向收发 + 优雅 EOF 关闭
    CHECK(run_pair(1, server_echo_coro(server_hub), client_coro(client_hub)));

    // 2. 不调用 close() 直接丢弃流（无未读数据时自动发 FIN）
    CHECK(run_pair(2, drop_clean_server_coro(server_hub), drop_clean_client_coro(client_hub)));

    // 3. 携带未读零拷贝 mbuf 时丢弃流 -> 发送 RST、立即归还 mbuf、对端观测 ECONNRESET 而非 0 EOF
    CHECK(run_pair(3, rst_server_coro(server_hub), rst_client_drop_with_unread_coro(client_hub)));

    // 4. 多块数据 + FIN 同批到达（DATA+FIN TOCTOU 防护 + kConsume 合并）
    {
        std::atomic<bool> stop_dpdk{false};
        std::atomic<bool> poll_failed{false};
        std::atomic<uint64_t> dpdk_iters{0};
        CHECK(client_ep->connect(fixture::kServerIp, fixture::kServerPort, 5));
        auto s_join = runtime.spawn_io(multi_chunk_fin_server_coro(server_hub));
        CHECK(s_join.has_value());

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

        auto s_res = s_join->join();
        CHECK(s_res.has_value() && *s_res);
        // 等待 DPDK 驱动将全部 3 个数据块与对端 FIN (peer_closed=true) 投递至客户端 Channel 后再启动客户端读取
        const uint64_t base_iter = dpdk_iters.load(std::memory_order_acquire);
        while (dpdk_iters.load(std::memory_order_acquire) - base_iter < 32) {
            std::this_thread::yield();
        }

        auto c_join = runtime.spawn_io(multi_chunk_fin_client_coro(client_hub));
        CHECK(c_join.has_value());
        auto c_res = c_join->join();
        stop_dpdk.store(true, std::memory_order_release);
        dpdk_driver.join();
        CHECK(!poll_failed.load(std::memory_order_acquire) && c_res.has_value() && *c_res);
    }

    // 5. 构造 stream.close() 但不 co_await 直接丢弃 CloseAwaitable，流析构仍自动发 FIN 关闭
    CHECK(run_pair(6, drop_clean_server_coro(server_hub), unawaited_close_client_coro(client_hub)));

    // 6. SendAwaitable::await_resume 原子回收 vs 已提交字节不丢失回归测试
    {
        std::atomic<int> phase{0};
        std::atomic<bool> stop_dpdk{false};
        std::atomic<bool> poll_failed{false};
        CHECK(client_ep->connect(fixture::kServerIp, fixture::kServerPort, 7));
        auto s_join = runtime.spawn_io(reclaim_send_server_coro(server_hub));
        auto c_join = runtime.spawn_io(reclaim_send_client_coro(client_hub, phase));
        CHECK(s_join.has_value() && c_join.has_value());

        std::thread dpdk_driver([&]() {
            while (!stop_dpdk.load(std::memory_order_acquire)) {
                const int p = phase.load(std::memory_order_acquire);
                if (p == 3) {
                    phase.store(4, std::memory_order_release);
                    std::this_thread::yield();
                    continue;
                }
                if (p == 4) {
                    std::this_thread::yield();
                    continue;
                }
                if (p == 1) {
                    client_hub.drive_commands(*client_stack);
                    phase.store(2, std::memory_order_release);
                } else {
                    client_hub.drive_commands(*client_stack);
                }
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
        auto s_res = s_join->join();
        auto c_res = c_join->join();
        stop_dpdk.store(true, std::memory_order_release);
        dpdk_driver.join();
        CHECK(!poll_failed.load(std::memory_order_acquire));
        CHECK(s_res.has_value() && *s_res && c_res.has_value() && *c_res);
    }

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
