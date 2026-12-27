#include "../common/test_socket.h"
/**
 * @file t238_early_destroy_and_stop_cleanup.cc
 * @brief 验证协程帧提前销毁（AsyncMutex / AsyncWaiter / 6 类通道零丢消息）与 Runtime::stop() 挂起非 accept 协程清理。
 */

#include <galay/cpp/galay-kernel/async/async_file.h>
#include <galay/cpp/galay-kernel/async/async_mutex.h>
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/async/async_udp.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/concurrency/mpmc/bounded_channel.h>
#include <galay/cpp/galay-kernel/concurrency/mpmc/unbounded_channel.h>
#include <galay/cpp/galay-kernel/concurrency/mpsc/bounded_channel.h>
#include <galay/cpp/galay-kernel/concurrency/mpsc/unbounded_channel.h>
#include <galay/cpp/galay-kernel/concurrency/spsc/bounded_channel.h>
#include <galay/cpp/galay-kernel/concurrency/spsc/unbounded_channel.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/timeout.hpp>
#include <galay/cpp/galay-kernel/parallel/parallel.h>
#include <galay/cpp/galay-kernel/parallel/parallel_scheduler.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <netinet/in.h>
#include <span>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace galay::kernel;
using namespace std::chrono_literals;

namespace
{

bool verify_mutex_early_frame_destroy()
{
    AsyncMutex mutex;
    {
        Task<void> holder = [](AsyncMutex* m) -> Task<void> {
            auto lk = co_await m->lock();
            if (lk) {
                co_await std::suspend_always{};
                m->unlock();
            }
        }(&mutex);
        detail::TaskAccess::task_ref(holder).state()->m_handle.resume();
        if (!mutex.is_locked()) {
            std::cerr << "[T238] holder failed to lock AsyncMutex\n";
            return false;
        }

        // 1. Queued waiter frame destroyed while still waiting -> must abort cleanly without hanging.
        {
            Task<void> waiter1 = [](AsyncMutex* m) -> Task<void> {
                auto lk = co_await m->lock();
                if (lk) {
                    m->unlock();
                }
            }(&mutex);
            detail::TaskAccess::task_ref(waiter1).state()->m_handle.resume();
            if (!detail::destroy_task_frame(detail::TaskAccess::task_ref(waiter1).state())) {
                return false;
            }
        }

        // 2. Queued waiter granted ownership by unlock(), then destroyed BEFORE await_resume()!
        //    ~AsyncMutexAwaitable() must release ownership so mutex does not stay deadlocked!
        {
            Task<void> waiter2 = [](AsyncMutex* m) -> Task<void> {
                auto lk = co_await m->lock();
                if (lk) {
                    m->unlock();
                }
            }(&mutex);
            detail::TaskAccess::task_ref(waiter2).state()->m_handle.resume();
            mutex.unlock(); // Grants ownership to waiter2 (state -> kGranted), waiter2 not resumed!
        } // waiter2 destroyed here before await_resume()!

        if (mutex.is_locked()) {
            std::cerr << "[T238] granted-but-unresumed AsyncMutexAwaitable leaked lock on destroy\n";
            return false;
        }
    }
    return !mutex.is_locked();
}

bool verify_waiter_early_frame_destroy()
{
    AsyncWaiter<int> typed_waiter;
    {
        Task<void> w = [](AsyncWaiter<int>* aw) -> Task<void> {
            (void)co_await aw->wait();
        }(&typed_waiter);
        detail::TaskAccess::task_ref(w).state()->m_handle.resume();
        if (!typed_waiter.is_waiting()) {
            return false;
        }
        if (!detail::destroy_task_frame(detail::TaskAccess::task_ref(w).state())) {
            return false;
        }
    }
    if (typed_waiter.is_waiting()) {
        std::cerr << "[T238] AsyncWaiter<int> remained waiting after coroutine frame destruction\n";
        return false;
    }

    AsyncWaiter<void> void_waiter;
    {
        Task<void> w = [](AsyncWaiter<void>* aw) -> Task<void> {
            (void)co_await aw->wait();
        }(&void_waiter);
        detail::TaskAccess::task_ref(w).state()->m_handle.resume();
        if (!void_waiter.is_waiting()) {
            return false;
        }
        if (!detail::destroy_task_frame(detail::TaskAccess::task_ref(w).state())) {
            return false;
        }
    }
    if (void_waiter.is_waiting()) {
        return false;
    }

    // Also verify destroying AsyncWaiter while a coroutine is still parked on it (re-entrancy safety).
    {
        AsyncWaiter<int> waiter_destroyed_first;
        Task<void> w = [](AsyncWaiter<int>* aw) -> Task<void> {
            (void)co_await aw->wait();
        }(&waiter_destroyed_first);
        detail::TaskAccess::task_ref(w).state()->m_handle.resume();
    }
    return true;
}

template <typename Channel>
bool verify_channel_early_recv_destroy_preserves_messages(const char* name, Channel& channel)
{
    // Case A: Parked receiver frame destroyed while channel is empty -> disarms cleanly.
    {
        Task<void> r1 = [](Channel* ch) -> Task<void> {
            (void)co_await ch->recv();
        }(&channel);
        detail::TaskAccess::task_ref(r1).state()->m_handle.resume();
        if (!detail::destroy_task_frame(detail::TaskAccess::task_ref(r1).state())) {
            return false;
        }
    }

    // Case B: Parked receiver fulfilled by a send BEFORE frame destruction (without await_resume)!
    //         Message MUST NOT be dropped!
    {
        Task<void> r2 = [](Channel* ch) -> Task<void> {
            (void)co_await ch->recv();
        }(&channel);
        detail::TaskAccess::task_ref(r2).state()->m_handle.resume();

        if constexpr (requires(Channel& c) { c.try_send(777); }) {
            if (!channel.try_send(777)) {
                std::cerr << "[T238] " << name << " try_send failed\n";
                return false;
            }
        } else {
            if (!channel.send(777)) {
                std::cerr << "[T238] " << name << " send failed\n";
                return false;
            }
        }
    } // r2 destroyed here BEFORE await_resume()!

    auto recovered = channel.try_recv();
    if (!recovered.has_value() || *recovered != 777) {
        std::cerr << "[T238] " << name << " dropped message 777 on early recv frame destruction\n";
        return false;
    }
    return true;
}

bool verify_all_six_channels_early_destroy()
{
    galay::mpmc::BoundedChannel<int> mpmc_bounded(4);
    galay::mpsc::BoundedChannel<int> mpsc_bounded(4);
    galay::spsc::BoundedChannel<int> spsc_bounded(4);
    galay::mpmc::UnboundedChannel<int> mpmc_unbounded;
    galay::mpsc::UnboundedChannel<int> mpsc_unbounded;
    galay::spsc::UnboundedChannel<int> spsc_unbounded(galay::spsc::WakeMode::Deferred);

    if (!verify_channel_early_recv_destroy_preserves_messages("mpmc::Bounded", mpmc_bounded) ||
        !verify_channel_early_recv_destroy_preserves_messages("mpsc::Bounded", mpsc_bounded) ||
        !verify_channel_early_recv_destroy_preserves_messages("spsc::Bounded", spsc_bounded) ||
        !verify_channel_early_recv_destroy_preserves_messages("mpmc::Unbounded", mpmc_unbounded) ||
        !verify_channel_early_recv_destroy_preserves_messages("mpsc::Unbounded", mpsc_unbounded) ||
        !verify_channel_early_recv_destroy_preserves_messages("spsc::Unbounded", spsc_unbounded)) {
        return false;
    }

    // Also verify early BoundedSendAwaitable destruction when channel is full.
    if (!spsc_bounded.try_send(1) || !spsc_bounded.try_send(2) ||
        !spsc_bounded.try_send(3) || !spsc_bounded.try_send(4)) {
        return false;
    }
    {
        Task<void> sender = [](galay::spsc::BoundedChannel<int>* ch) -> Task<void> {
            (void)co_await ch->send(99);
        }(&spsc_bounded);
        detail::TaskAccess::task_ref(sender).state()->m_handle.resume();
        if (!detail::destroy_task_frame(detail::TaskAccess::task_ref(sender).state())) {
            return false;
        }
    } // Destroyed while parked on full spsc::BoundedChannel (&m_value must be disarmed before free!)

    for (int expected = 1; expected <= 4; ++expected) {
        auto v = spsc_bounded.try_recv();
        if (!v || *v != expected) {
            std::cerr << "[T238] spsc::Bounded corrupted after early send destroy\n";
            return false;
        }
    }
    return spsc_bounded.empty();
}

bool verify_runtime_stop_wakes_parked_non_accept_io()
{
    // Check the logical close before the pending coroutines get a chance to resume.
    {
        auto controller = std::make_unique<IOController>(GHandle::invalid());
        char byte{};
        RecvAwaitable reader(controller.get(), &byte, 1);
        SendAwaitable writer(controller.get(), &byte, 1);
        if (!controller->fill_awaitable(RECV, &reader) ||
            !controller->fill_awaitable(SEND, &writer)) {
            return false;
        }
        std::vector<Waker> wakers;
        detail::fail_parked_controller_awaitables(controller.get(), wakers);
        if (reader.m_controller != nullptr || writer.m_controller != nullptr || wakers.size() != 2) {
            std::cerr << "[T238] closed awaiters retained a controller borrow\n";
            return false;
        }
        controller.reset();
        auto read_result = reader.await_resume();
        auto write_result = writer.await_resume();
        if (read_result || !IOError::contains(read_result.error().code(), kClosed) ||
            write_result || !IOError::contains(write_result.error().code(), kClosed)) {
            return false;
        }
    }

    int fds[2]{-1, -1};
    if (test_socket_pair(fds) != 0) {
        std::cerr << "[T238] socketpair failed\n";
        return false;
    }

    std::atomic<bool> parked{false};
    std::atomic<bool> closed_woken{false};

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        ::close(fds[0]);
        ::close(fds[1]);
        return false;
    }

    auto reader_coro = [](int fd,
                          std::atomic<bool>* is_parked,
                          std::atomic<bool>* got_closed) -> Task<bool> {
        galay::async::AsyncTcpSocket sock(GHandle{fd});
        char buf[64]{};
        is_parked->store(true, std::memory_order_release);
        auto res = co_await sock.recv(buf, sizeof(buf));
        if (!res.has_value() && IOError::contains(res.error().code(), kClosed)) {
            got_closed->store(true, std::memory_order_release);
            co_return true;
        }
        co_return false;
    }(fds[0], &parked, &closed_woken);

    auto handle = rt.spawn_io(std::move(reader_coro));
    if (!handle) {
        rt.stop();
        ::close(fds[1]);
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!parked.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(2ms);
    }
    std::this_thread::sleep_for(10ms);

    // Stop runtime while peer fds[1] is STILL OPEN and no bytes were written!
    // drain_owner_work_after_stop() must fail & wake the parked recv with kClosed so join() completes!
    rt.stop();
    auto join_res = handle->join();
    ::close(fds[1]);

    if (!join_res.has_value() || !*join_res || !closed_woken.load(std::memory_order_acquire)) {
        std::cerr << "[T238] Runtime::stop() did not wake parked non-accept recv with kClosed\n";
        return false;
    }
    return true;
}

bool verify_optimistic_state_machine_await_ready()
{
    int fds[2]{-1, -1};
    if (test_socket_pair(fds) != 0) {
        return false;
    }
    const char payload[] = "GALAY_SM_FAST";
    if (::send(fds[1], payload, sizeof(payload) - 1, 0) != static_cast<ssize_t>(sizeof(payload) - 1)) {
        ::close(fds[0]);
        ::close(fds[1]);
        return false;
    }

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        ::close(fds[0]);
        ::close(fds[1]);
        return false;
    }

    auto check = [](int fd) -> Task<bool> {
        galay::async::AsyncTcpSocket sock(GHandle{fd});
        char buf[13]{};
        auto aw = sock.read_exact(buf, sizeof(buf));
        // Data is already in kernel socket buffer and we are on the owner IOScheduler thread:
        // StateMachineAwaitable::await_ready() should complete synchronously on epoll/kqueue
        // or via co_await on io_uring cleanly!
        auto res = co_await std::move(aw);
        co_return res.has_value() && *res == sizeof(buf) &&
                  std::memcmp(buf, "GALAY_SM_FAST", sizeof(buf)) == 0;
    }(fds[0]);

    auto ok = rt.block_on_io(std::move(check));
    rt.stop();
    ::close(fds[1]);
    return ok.has_value() && *ok;
}

bool verify_p0_iouring_cancel_dma_deferred_waker_parallel_and_udp_batch()
{
    // 1. P0-04: Concurrent DeferredWaker::set_waker()+arm() / clear_waker() / request_wake() race
    for (int round = 0; round < 500; ++round) {
        detail::DeferredWaker dw;
        std::atomic<int> start_gate{0};
        std::atomic<bool> issued{false};
        dw.set_waker(Waker{});
        (void)dw.arm();
        std::thread t1([&]() {
            start_gate.fetch_add(1, std::memory_order_acq_rel);
            while (start_gate.load(std::memory_order_acquire) < 2) {}
            issued.store(dw.request_wake(), std::memory_order_release);
        });
        start_gate.fetch_add(1, std::memory_order_acq_rel);
        while (start_gate.load(std::memory_order_acquire) < 2) {}
        dw.clear_waker();
        t1.join();
    }

    // 2. Release the external owner after the producer fulfills a parked receiver.
    // The frame must keep the channel alive until its unconsumed value is returned.
    for (int round = 0; round < 64; ++round) {
        using Channel = galay::mpmc::UnboundedChannel<int>;
        auto ch = std::make_shared<Channel>();
        std::weak_ptr<Channel> lifetime = ch;
        Task<void> receiver = [](std::shared_ptr<Channel> c) -> Task<void> {
            const auto received = co_await c->recv();
            if (!received) {
                std::cerr << "[T238] channel receive failed\n";
            }
        }(ch);
        detail::TaskAccess::task_ref(receiver).state()->m_handle.resume();
        bool sent = false;
        std::thread producer([owner = ch, &sent]() { sent = owner->send(42); });
        ch.reset();
        producer.join();
        if (!sent || lifetime.expired() ||
            !detail::destroy_task_frame(detail::TaskAccess::task_ref(receiver).state()) ||
            !lifetime.expired()) {
            std::cerr << "[T238] channel lifetime did not follow the receiver frame\n";
            return false;
        }
    }

    // 3. P0-01/P0-06 (timed-out recv stack buffer never overwritten after return),
    //    P0-16 (ParallelAwaitable inline completion keepalive), and P0-49 (>64 UDP send_batch)
    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(2).build();
    if (!rt.start()) {
        return false;
    }

    auto combined_ok = rt.block_on_io([&rt]() -> Task<bool> {
        // P0-01/P0-06: Submit recv on stack buffer, time out while SQE is already in kernel,
        // then immediately send bytes from peer; stack sentinel after recv frame exits must remain intact!
        int sv[2]{-1, -1};
        if (test_socket_pair(sv) != 0) {
            co_return false;
        }
        galay::async::AsyncTcpSocket reader(GHandle{sv[0]});
        std::array<char, 64> canary{};
        canary.fill('S');
        auto timed = co_await reader.recv(canary.data(), canary.size()).timeout(10ms);
        if (timed.has_value()) {
            ::close(sv[1]);
            (void)co_await reader.close();
            co_return false;
        }
        // Peer writes immediately after timeout cancellation returned to coroutine!
        const char late_bytes[] = "LATE_DMA_WRITE_ATTEMPT";
        (void)::send(sv[1], late_bytes, sizeof(late_bytes) - 1, MSG_NOSIGNAL);
        co_await sleep(10ms);
        for (char c : canary) {
            if (c != 'S') {
                ::close(sv[1]);
                (void)co_await reader.close();
                co_return false;
            }
        }
        ::close(sv[1]);
        (void)co_await reader.close();

        // P0-16: Fast trivial ParallelGraph rounds exercising inline worker completion during await_suspend
        for (int r = 0; r < 40; ++r) {
            std::atomic<int> sum{0};
            ParallelGraph graph;
            for (std::size_t idx = 0; idx < 8; ++idx) {
                if (!graph.add([&sum, idx]() noexcept {
                        sum.fetch_add(static_cast<int>(idx + 1), std::memory_order_relaxed);
                    }).has_value()) {
                    co_return false;
                }
            }
            auto pres = co_await parallel(std::move(graph));
            if (!pres.has_value() || sum.load(std::memory_order_relaxed) != 36) {
                co_return false;
            }
        }

        // P0-49: UdpSendBatch > 64 datagrams (96 datagrams = 2 sendmmsg chunks + tight SO_SNDBUF)
        galay::async::AsyncUdpSocket udp_srv;
        galay::async::AsyncUdpSocket udp_cli;
        (void)udp_srv.option().handle_non_block();
        (void)udp_cli.option().handle_non_block();
        int small_snd = 4096;
        (void)::setsockopt(udp_cli.handle().fd, SOL_SOCKET, SO_SNDBUF, &small_snd, sizeof(small_snd));
        int big_rcv = 262144;
        (void)::setsockopt(udp_srv.handle().fd, SOL_SOCKET, SO_RCVBUF, &big_rcv, sizeof(big_rcv));
        if (!udp_srv.bind(Host(IPType::IPV4, "127.0.0.1", 0)) ||
            !udp_cli.bind(Host(IPType::IPV4, "127.0.0.1", 0))) {
            co_return false;
        }
        sockaddr_in saddr{};
        socklen_t slen = sizeof(saddr);
        if (::getsockname(udp_srv.handle().fd, reinterpret_cast<sockaddr*>(&saddr), &slen) != 0) {
            co_return false;
        }
        const Host target(IPType::IPV4, "127.0.0.1", ntohs(saddr.sin_port));

        static constexpr size_t kTotalDgrams = 96;
        std::vector<std::string> payloads(kTotalDgrams, std::string(64, 'U'));
        std::vector<galay::async::UdpSendPacket> pkts;
        pkts.reserve(kTotalDgrams);
        for (const auto& p : payloads) {
            pkts.push_back(galay::async::UdpSendPacket{p, target});
        }
        auto sent = co_await udp_cli.send_batch(pkts).timeout(1s);
        (void)co_await udp_cli.close();
        (void)co_await udp_srv.close();
        co_return sent.has_value() && *sent == kTotalDgrams;
    }());

    rt.stop();
    return combined_ok.has_value() && *combined_ok;
}

bool verify_p1_kernel_regressions()
{
    // 1. P1-05: Concurrent 2nd wait() on AsyncWaiter<int> and AsyncWaiter<void> must fail with kNotReady
    //    WITHOUT wiping the 1st parked waiter's waker/timer!
    {
        AsyncWaiter<int> int_waiter;
        std::optional<std::expected<int, IOError>> first_res;
        std::optional<std::expected<int, IOError>> second_res;
        Task<void> w1 = [](AsyncWaiter<int>* aw,
                           std::optional<std::expected<int, IOError>>* out) -> Task<void> {
            *out = co_await aw->wait();
        }(&int_waiter, &first_res);
        detail::TaskAccess::task_ref(w1).state()->m_handle.resume();
        if (!int_waiter.is_waiting() || first_res.has_value()) {
            std::cerr << "[T238][P1-05] w1 failed to park on AsyncWaiter<int>\n";
            return false;
        }

        Task<void> w2 = [](AsyncWaiter<int>* aw,
                           std::optional<std::expected<int, IOError>>* out) -> Task<void> {
            *out = co_await aw->wait();
        }(&int_waiter, &second_res);
        detail::TaskAccess::task_ref(w2).state()->m_handle.resume();
        if (!second_res.has_value() || second_res->has_value() ||
            !IOError::contains(second_res->error().code(), kNotReady)) {
            std::cerr << "[T238][P1-05] concurrent 2nd wait on AsyncWaiter<int> did not return kNotReady\n";
            return false;
        }
        if (!int_waiter.notify(1234)) {
            std::cerr << "[T238][P1-05] AsyncWaiter<int>::notify failed after rejected 2nd wait\n";
            return false;
        }
        // w1 has no scheduler attached, so resume manually to consume ready value
        detail::TaskAccess::task_ref(w1).state()->m_handle.resume();
        if (!first_res.has_value() || !first_res->has_value() || **first_res != 1234) {
            std::cerr << "[T238][P1-05] 1st AsyncWaiter<int> waiter corrupted by rejected 2nd wait\n";
            return false;
        }

        AsyncWaiter<void> void_waiter;
        std::optional<std::expected<void, IOError>> v1_res;
        std::optional<std::expected<void, IOError>> v2_res;
        Task<void> vw1 = [](AsyncWaiter<void>* aw,
                            std::optional<std::expected<void, IOError>>* out) -> Task<void> {
            *out = co_await aw->wait();
        }(&void_waiter, &v1_res);
        detail::TaskAccess::task_ref(vw1).state()->m_handle.resume();

        Task<void> vw2 = [](AsyncWaiter<void>* aw,
                            std::optional<std::expected<void, IOError>>* out) -> Task<void> {
            *out = co_await aw->wait();
        }(&void_waiter, &v2_res);
        detail::TaskAccess::task_ref(vw2).state()->m_handle.resume();
        if (!v2_res.has_value() || v2_res->has_value() ||
            !IOError::contains(v2_res->error().code(), kNotReady)) {
            std::cerr << "[T238][P1-05] concurrent 2nd wait on AsyncWaiter<void> did not return kNotReady\n";
            return false;
        }
        if (!void_waiter.notify()) {
            return false;
        }
        detail::TaskAccess::task_ref(vw1).state()->m_handle.resume();
        if (!v1_res.has_value() || !v1_res->has_value()) {
            std::cerr << "[T238][P1-05] 1st AsyncWaiter<void> waiter corrupted by rejected 2nd wait\n";
            return false;
        }
    }

    // 2. P1-09: ChannelRequeueList multi-producer / multi-consumer count must never underflow
    {
        detail::ChannelRequeueList<int> req_list;
        static constexpr int kProducers = 2;
        static constexpr int kConsumers = 2;
        static constexpr int kPerProducer = 2000;
        std::atomic<int> pushed{0};
        std::atomic<int> popped{0};
        std::atomic<bool> underflow_seen{false};
        std::atomic<bool> producers_done{false};

        std::vector<std::thread> threads;
        for (int p = 0; p < kProducers; ++p) {
            threads.emplace_back([&]() {
                for (int i = 0; i < kPerProducer; ++i) {
                    int val = i + 1;
                    if (req_list.push(std::move(val))) {
                        pushed.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        for (int c = 0; c < kConsumers; ++c) {
            threads.emplace_back([&]() {
                int out = 0;
                while (!producers_done.load(std::memory_order_acquire) || !req_list.empty()) {
                    const size_t sz = req_list.size();
                    if (sz > static_cast<size_t>(kProducers * kPerProducer * 2)) {
                        underflow_seen.store(true, std::memory_order_release);
                        break;
                    }
                    if (req_list.try_pop(out)) {
                        popped.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        std::this_thread::yield();
                    }
                }
            });
        }
        for (int p = 0; p < kProducers; ++p) {
            threads[static_cast<size_t>(p)].join();
        }
        producers_done.store(true, std::memory_order_release);
        for (int c = 0; c < kConsumers; ++c) {
            threads[static_cast<size_t>(kProducers + c)].join();
        }
        int extra = 0;
        while (req_list.try_pop(extra)) {
            popped.fetch_add(1, std::memory_order_relaxed);
        }
        if (underflow_seen.load(std::memory_order_acquire) ||
            pushed.load() != kProducers * kPerProducer ||
            popped.load() != pushed.load()) {
            std::cerr << "[T238][P1-09] ChannelRequeueList underflow or count mismatch\n";
            return false;
        }
    }

    // 3. P1-10: ParallelScheduler single-owner start()/stop() drains concurrent schedule_work() submitters
    {
        ParallelScheduler psched;
        for (int round = 0; round < 32; ++round) {
            if (!psched.start()) {
                std::cerr << "[T238][P1-10] ParallelScheduler start() failed\n";
                return false;
            }
            std::atomic<int> accepted{0};
            std::atomic<int> executed{0};
            std::atomic<int> gate{0};
            std::thread stopper([&]() {
                gate.fetch_add(1, std::memory_order_acq_rel);
                while (gate.load(std::memory_order_acquire) < 3) {}
                psched.stop();
            });
            auto run_submitter = [&]() {
                gate.fetch_add(1, std::memory_order_acq_rel);
                while (gate.load(std::memory_order_acquire) < 3) {}
                for (int i = 0; i < 64; ++i) {
                    ParallelWorkItem item(
                        &executed,
                        0,
                        [](void* ctx, std::size_t) noexcept {
                            static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
                        },
                        nullptr);
                    if (psched.schedule_work(std::move(item))) {
                        accepted.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            };
            std::thread submitter1(run_submitter);
            std::thread submitter2(run_submitter);
            submitter1.join();
            submitter2.join();
            stopper.join();
            psched.stop();
            if (psched.is_running() || executed.load() != accepted.load()) {
                std::cerr << "[T238][P1-10] ParallelScheduler failed to drain accepted work on stop()\n";
                return false;
            }
        }
    }

    // 4. P1-01, P1-02, P1-06: add_close() wakes parked non-ACCEPT recv with kClosed,
    //    UDP multishot high-water backpressure & synchronous UDP drop port release
    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        return false;
    }

    auto io_ok = rt.block_on_io([](Runtime* runtime) -> Task<bool> {
        // P1-01: Coroutine A parks on sock.recv(); Coroutine B calls co_await sock.close() on same scheduler
        int sv[2]{-1, -1};
        if (test_socket_pair(sv) != 0) {
            co_return false;
        }
        galay::async::AsyncTcpSocket shared_sock(GHandle{sv[0]});
        AsyncWaiter<void> recv_parked;
        AsyncWaiter<bool> recv_finished;

        auto spawned = runtime->spawn_io(
            [](galay::async::AsyncTcpSocket* sock,
               AsyncWaiter<void>* parked_sig,
               AsyncWaiter<bool>* done_sig) -> Task<void> {
                char buf[32]{};
                (void)parked_sig->notify();
                auto r = co_await sock->recv(buf, sizeof(buf)).timeout(500ms);
                const bool closed_err = !r.has_value() && IOError::contains(r.error().code(), kClosed);
                (void)done_sig->notify(closed_err);
            }(&shared_sock, &recv_parked, &recv_finished));
        if (!spawned) {
            ::close(sv[1]);
            (void)co_await shared_sock.close();
            co_return false;
        }
        (void)co_await recv_parked.wait().timeout(500ms);
        co_await sleep(5ms);
        (void)co_await shared_sock.close();
        auto woke_with_closed = co_await recv_finished.wait().timeout(500ms);
        ::close(sv[1]);
        if (!woke_with_closed.has_value() || !*woke_with_closed) {
            std::cerr << "[T238][P1-01] sock.close() failed to wake parked recv() with kClosed\n";
            co_return false;
        }

        // P1-02 & P1-06: Arm UDP multishot recvfrom, flood 40 unread datagrams, verify port release on sync drop
        uint16_t bound_port = 0;
        {
            galay::async::AsyncUdpSocket udp_slow;
            galay::async::AsyncUdpSocket udp_sender;
            (void)udp_slow.option().handle_non_block();
            (void)udp_sender.option().handle_non_block();
            if (!udp_slow.bind(Host(IPType::IPV4, "127.0.0.1", 0)) ||
                !udp_sender.bind(Host(IPType::IPV4, "127.0.0.1", 0))) {
                co_return false;
            }
            sockaddr_in addr{};
            socklen_t len = sizeof(addr);
            if (::getsockname(udp_slow.handle().fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
                co_return false;
            }
            bound_port = ntohs(addr.sin_port);
            const Host slow_host(IPType::IPV4, "127.0.0.1", bound_port);

            // Park recvfrom first so io_uring arms multishot recvmsg, then deliver 1 datagram
            AsyncWaiter<bool> armed_done;
            auto arm_handle = runtime->spawn_io(
                [](galay::async::AsyncUdpSocket* s, AsyncWaiter<bool>* done) -> Task<void> {
                    char rbuf[32]{};
                    Host from;
                    auto r = co_await s->recvfrom(rbuf, sizeof(rbuf), &from).timeout(500ms);
                    (void)done->notify(r.has_value() && *r == 4);
                }(&udp_slow, &armed_done));
            if (!arm_handle) {
                co_return false;
            }
            co_await sleep(5ms);
            if (!(co_await udp_sender.sendto("PING", 4, slow_host)).has_value()) {
                co_return false;
            }
            auto arm_ok = co_await armed_done.wait().timeout(500ms);
            if (!arm_ok.has_value() || !*arm_ok) {
                co_return false;
            }

            // Send 40 datagrams without consuming (exceeds kReadyRecvHighWaterMark=16, exercising P1-02 cancel64)
            for (int i = 0; i < 40; ++i) {
                (void)co_await udp_sender.sendto("FLOOD", 5, slow_host);
            }
            co_await sleep(5ms);
            (void)co_await udp_sender.close();
            // Drop udp_slow WITHOUT calling co_await udp_slow.close() -> exercises P1-06 sync release on owner!
        }

        co_await sleep(5ms);
        galay::async::AsyncUdpSocket udp_rebind;
        (void)udp_rebind.option().handle_non_block();
        const bool rebound = udp_rebind.bind(Host(IPType::IPV4, "127.0.0.1", bound_port)).has_value();
        (void)co_await udp_rebind.close();
        if (!rebound) {
            std::cerr << "[T238][P1-06] UDP port still held by uncancelled multishot recvmsg after socket drop\n";
            co_return false;
        }

        // R1-09: Arm TCP multishot accept + stream recv on owner scheduler, drop sockets via RAII
        // without calling co_await close() or SO_REUSEADDR, and verify immediate port release.
        uint16_t tcp_bound_port = 0;
        {
            galay::async::AsyncTcpSocket tcp_listener;
            (void)tcp_listener.option().handle_non_block();
            if (!tcp_listener.bind(Host(IPType::IPV4, "127.0.0.1", 0)) ||
                !tcp_listener.listen(16)) {
                co_return false;
            }
            sockaddr_in addr{};
            socklen_t len = sizeof(addr);
            if (::getsockname(tcp_listener.handle().fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
                co_return false;
            }
            tcp_bound_port = ntohs(addr.sin_port);

            Host peer_host;
            auto timed_accept = co_await tcp_listener.accept(&peer_host).timeout(5ms);
            if (timed_accept.has_value()) {
                co_return false;
            }

            int stream_sv[2]{-1, -1};
            if (test_socket_pair(stream_sv) != 0) {
                co_return false;
            }
            {
                galay::async::AsyncTcpSocket armed_stream(GHandle{stream_sv[0]});
                char sbuf[16]{};
                (void)co_await armed_stream.recv(sbuf, sizeof(sbuf)).timeout(5ms);
                // RAII drop of armed_stream on owner scheduler without explicit close()
            }
            ::close(stream_sv[1]);
            // RAII drop of tcp_listener on owner scheduler without explicit close()
        }

        co_await sleep(5ms);
        galay::async::AsyncTcpSocket tcp_rebind;
        (void)tcp_rebind.option().handle_non_block();
        const bool tcp_rebound =
            tcp_rebind.bind(Host(IPType::IPV4, "127.0.0.1", tcp_bound_port)).has_value();
        (void)co_await tcp_rebind.close();
        if (!tcp_rebound) {
            std::cerr << "[T238][R1-09] TCP port still pinned after owner-scheduler AsyncTcpSocket RAII drop\n";
            co_return false;
        }

        // Non-socket fd without O_NONBLOCK (e.g. blocking pipe with 256 KiB write > pipe buffer)
        // must fail fast instead of blocking the reactor thread in try_immediate_send(::write)
        {
            int pfd[2]{-1, -1};
            if (::pipe(pfd) != 0) {
                co_return false;
            }
            galay::async::AsyncTcpSocket pipe_writer(GHandle{pfd[1]});
            std::vector<char> big_pipe_payload(256 * 1024, 'P');
            auto blk_res = co_await pipe_writer.send(big_pipe_payload.data(), big_pipe_payload.size()).timeout(100ms);
            ::close(pfd[0]);
            (void)co_await pipe_writer.close();
            if (blk_res.has_value()) {
                std::cerr << "[T238] blocking pipe 256 KiB send unexpectedly succeeded without O_NONBLOCK\n";
                co_return false;
            }
        }

#if defined(USE_IOURING) || defined(USE_KQUEUE)
        // AsyncFile completion during accept, with a sibling socket read. epoll uses AsyncAio.
        {
            const std::string tmp_path = "/tmp/galay_t238_cqe_reentrant_" + std::to_string(::getpid()) + ".dat";
            {
                galay::async::AsyncFile writer;
                if (!writer.open(tmp_path, galay::async::FileOpenMode::ReadWrite, 0600)) {
                    co_return false;
                }
                const std::string data(4096, 'R');
                auto wr = co_await writer.write(data.data(), data.size(), 0);
                (void)co_await writer.close();
                if (!wr.has_value() || *wr != data.size()) {
                    ::unlink(tmp_path.c_str());
                    co_return false;
                }
            }

            galay::async::AsyncTcpSocket listener;
            (void)listener.option().handle_reuse_addr();
            (void)listener.option().handle_non_block();
            if (!listener.bind(Host(IPType::IPV4, "127.0.0.1", 0)) || !listener.listen(16)) {
                ::unlink(tmp_path.c_str());
                co_return false;
            }
            sockaddr_in laddr{};
            socklen_t llen = sizeof(laddr);
            if (::getsockname(listener.handle().fd, reinterpret_cast<sockaddr*>(&laddr), &llen) != 0) {
                ::unlink(tmp_path.c_str());
                co_return false;
            }
            const Host listen_host(IPType::IPV4, "127.0.0.1", ntohs(laddr.sin_port));

            std::atomic<int> sibling_completions{0};
            int sib[2]{-1, -1};
            if (test_socket_pair(sib) != 0) {
                ::unlink(tmp_path.c_str());
                co_return false;
            }
            galay::async::AsyncTcpSocket sib_reader(GHandle{sib[0]});
            AsyncWaiter<void> sib_done;
            auto sib_task = runtime->spawn_io(
                [](galay::async::AsyncTcpSocket* s,
                   std::atomic<int>* count,
                   AsyncWaiter<void>* done) -> Task<void> {
                    char b[16]{};
                    auto r = co_await s->recv(b, sizeof(b)).timeout(500ms);
                    if (r.has_value() && *r == 4) {
                        count->fetch_add(1, std::memory_order_acq_rel);
                    }
                    (void)done->notify();
                }(&sib_reader, &sibling_completions, &sib_done));
            if (!sib_task) {
                ::close(sib[1]);
                ::unlink(tmp_path.c_str());
                co_return false;
            }

            AsyncWaiter<bool> accept_done;
            auto accept_task = runtime->spawn_io(
                [](galay::async::AsyncTcpSocket* srv,
                   std::string path,
                   AsyncWaiter<bool>* done) -> Task<void> {
                    Host peer;
                    auto acc = co_await srv->accept(&peer).timeout(500ms);
                    if (!acc.has_value()) {
                        (void)done->notify(false);
                        co_return;
                    }
                    galay::async::AsyncTcpSocket accepted(*acc);
                    // Inside inline ACCEPT resume: start & immediately cancel/close a borrowed-DMA file read
                    galay::async::AsyncFile f;
                    if (f.open(path, galay::async::FileOpenMode::Read)) {
                        std::array<char, 4096> fbuf{};
                        auto fread_aw = f.read(fbuf.data(), fbuf.size(), 0);
                        // Start and cancel via 0ms timeout / close to exercise remove() inside ACCEPT completion
                        (void)co_await std::move(fread_aw).timeout(100ms);
                        (void)co_await f.close();
                    }
                    (void)co_await accepted.close();
                    (void)done->notify(true);
                }(&listener, tmp_path, &accept_done));
            if (!accept_task) {
                ::close(sib[1]);
                ::unlink(tmp_path.c_str());
                co_return false;
            }

            co_await sleep(5ms);
            galay::async::AsyncTcpSocket cli;
            (void)cli.option().handle_non_block();
            (void)co_await cli.connect(listen_host).timeout(500ms);
            (void)::send(sib[1], "PING", 4, MSG_NOSIGNAL);

            auto acc_ok = co_await accept_done.wait().timeout(1s);
            (void)co_await sib_done.wait().timeout(1s);
            ::close(sib[1]);
            (void)co_await cli.close();
            (void)co_await sib_reader.close();
            (void)co_await listener.close();
            ::unlink(tmp_path.c_str());
            if (!acc_ok.has_value() || !*acc_ok || sibling_completions.load() != 1) {
                std::cerr << "[T238] CQE reentrancy check failed\n";
                co_return false;
            }
        }
#endif

        co_return true;
    }(&rt));

    rt.stop();
    return io_ok.has_value() && *io_ok;
}

bool verify_p2_kernel_regressions()
{
    // P2-07: RecvBatchAwaitable::await_resume / await_ready must NOT carry erroneous noexcept.
    static_assert(!noexcept(std::declval<galay::mpsc::BoundedRecvBatchAwaitable<int>&>().await_resume()));
    static_assert(!noexcept(std::declval<galay::mpmc::BoundedRecvBatchAwaitable<int>&>().await_resume()));
    static_assert(!noexcept(std::declval<galay::mpmc::UnboundedRecvBatchAwaitable<int>&>().await_resume()));

    // P2-04: Duration conversion must saturate before overflowing the nanosecond representation.
    constexpr auto limit = std::chrono::nanoseconds::max() / 2;
    constexpr auto last_ms = std::chrono::duration_cast<std::chrono::milliseconds>(limit);
    static_assert(detail::clamp_timer_delay_ns(-1ms) == 0);
    static_assert(detail::clamp_timer_delay_ns(10ms) == 10'000'000);
    static_assert(detail::clamp_timer_delay_ns(last_ms) == last_ms.count() * 1'000'000);
    static_assert(detail::clamp_timer_delay_ns(last_ms + 1ms) == limit.count());
    static_assert(detail::clamp_timer_delay_ns(std::chrono::milliseconds::max()) == limit.count());
    static_assert(detail::clamp_timer_delay_ns(std::chrono::duration<uint64_t>::max()) == limit.count());
    SleepAwaitable max_sleep(std::chrono::milliseconds::max());
    if (max_sleep.await_ready() || max_sleep.m_delay_ns != limit.count()) {
        std::cerr << "[T238] P2-04 SleepAwaitable(milliseconds::max()) did not saturate\n";
        return false;
    }

    // P2-03: Runtime::stop() followed by Runtime::start() must reactivate BlockingExecutor (spawn_blocking).
    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        return false;
    }
    rt.stop();
    if (!rt.start()) {
        std::cerr << "[T238] P2-03 second Runtime::start() failed\n";
        return false;
    }

    auto blk_handle = rt.handle().spawn_blocking([]() -> int { return 777; });
    if (!blk_handle.has_value()) {
        std::cerr << "[T238] P2-03 spawn_blocking submission failed after Runtime restart\n";
        rt.stop();
        return false;
    }
    auto blk_res = blk_handle->join();
    if (!blk_res.has_value() || *blk_res != 777) {
        std::cerr << "[T238] P2-03 spawn_blocking join failed after Runtime restart\n";
        rt.stop();
        return false;
    }

    auto ok = rt.block_on_io([]() -> Task<bool> {
        int sv[2]{-1, -1};
        if (test_socket_pair(sv) != 0) {
            co_return false;
        }
        const char msg[] = "OK";
        (void)::send(sv[1], msg, 2, MSG_NOSIGNAL);
        galay::async::AsyncTcpSocket sock(GHandle{sv[0]});
        char buf[4]{};
        // InlineIoTimeoutTimer armed with milliseconds::max() must NOT immediately time out!
        auto r = co_await sock.recv(buf, 2).timeout(std::chrono::milliseconds::max());
        ::close(sv[1]);
        (void)co_await sock.close();
        co_return r.has_value() && *r == 2 && buf[0] == 'O' && buf[1] == 'K';
    }());
    rt.stop();
    return ok.has_value() && *ok;
}

} // namespace

int main()
{
    if (!verify_mutex_early_frame_destroy() ||
        !verify_waiter_early_frame_destroy() ||
        !verify_all_six_channels_early_destroy() ||
        !verify_runtime_stop_wakes_parked_non_accept_io() ||
        !verify_optimistic_state_machine_await_ready() ||
        !verify_p0_iouring_cancel_dma_deferred_waker_parallel_and_udp_batch() ||
        !verify_p1_kernel_regressions() ||
        !verify_p2_kernel_regressions()) {
        return 1;
    }

    std::cout << "t238_early_destroy_and_stop_cleanup PASSED\n";
    return 0;
}
