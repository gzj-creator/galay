/**
 * @file t238_early_destroy_and_stop_cleanup.cc
 * @brief 验证协程帧提前销毁（AsyncMutex / AsyncWaiter / 6 类通道零丢消息）与 Runtime::stop() 挂起非 accept 协程清理。
 */

#include <galay/cpp/galay-kernel/async/async_mutex.h>
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/concurrency/mpmc/bounded_channel.h>
#include <galay/cpp/galay-kernel/concurrency/mpmc/unbounded_channel.h>
#include <galay/cpp/galay-kernel/concurrency/mpsc/bounded_channel.h>
#include <galay/cpp/galay-kernel/concurrency/mpsc/unbounded_channel.h>
#include <galay/cpp/galay-kernel/concurrency/spsc/bounded_channel.h>
#include <galay/cpp/galay-kernel/concurrency/spsc/unbounded_channel.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <sys/socket.h>
#include <unistd.h>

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
    int fds[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds) != 0) {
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
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds) != 0) {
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

} // namespace

int main()
{
    if (!verify_mutex_early_frame_destroy() ||
        !verify_waiter_early_frame_destroy() ||
        !verify_all_six_channels_early_destroy() ||
        !verify_runtime_stop_wakes_parked_non_accept_io() ||
        !verify_optimistic_state_machine_await_ready()) {
        return 1;
    }

    std::cout << "t238_early_destroy_and_stop_cleanup PASSED\n";
    return 0;
}
