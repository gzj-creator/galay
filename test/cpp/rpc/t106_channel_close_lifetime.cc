#include <galay/cpp/galay-rpc/kernel/rpc_conn.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

#define private public
#include <galay/cpp/galay-rpc/kernel/rpc_channel.h>
#undef private

using namespace galay::kernel;
using namespace galay::rpc;

namespace {
struct TestState {
    bool controller_alive = false;
    std::optional<JoinHandle<void>> reader;
};

Task<void> finish_pending_reader(RpcChannel* channel, TestState* state)
{
    co_await sleep(std::chrono::milliseconds(50));
    state->controller_alive = channel->socket().controller() != nullptr;
    channel->m_active_loops.store(0, std::memory_order_release);
}

Task<bool> check_close_order(RpcChannel* channel, TestState* state)
{
    auto runtime = RuntimeHandle::try_current();
    if (!runtime) {
        co_return false;
    }
    channel->m_active_loops.store(1, std::memory_order_release);
    auto reader = runtime->spawn_io(finish_pending_reader(channel, state));
    if (!reader) {
        channel->m_active_loops.store(0, std::memory_order_release);
        co_return false;
    }
    state->reader.emplace(std::move(*reader));
    auto closed = co_await channel->close();
    co_return closed && *closed && state->controller_alive &&
        channel->socket().controller() == nullptr;
}

Task<void> run_cross_scheduler_close(RpcChannel* channel,
                                     std::atomic<bool>* ok_out,
                                     std::atomic<bool>* done_out)
{
    auto closed = co_await channel->close();
    ok_out->store(closed.has_value() && closed->has_value() &&
                  channel->socket().controller() == nullptr,
                  std::memory_order_release);
    done_out->store(true, std::memory_order_release);
    done_out->notify_all();
    co_return;
}

Task<void> run_cross_scheduler_early_destroy_close(RpcChannel* channel,
                                                   std::atomic<bool>* done_out)
{
    auto close_task = channel->close();
    TaskRef ref = galay::kernel::detail::TaskAccess::detach_task(std::move(close_task));
    ref.state()->m_scheduler = galay::kernel::detail::current_scheduler();
    ref.state()->m_handle.resume();
    // Destroy the caller's close() frame immediately after scheduling close_socket_on_owner.
    galay::kernel::detail::destroy_task_frame(ref.state());
    done_out->store(true, std::memory_order_release);
    done_out->notify_all();
    co_return;
}
}

int main()
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    RpcChannel channel;
    channel.m_socket = std::make_shared<galay::async::AsyncTcpSocket>(IPType::IPV4);
    if (channel.socket().handle() == GHandle::invalid()) {
        std::cerr << "socket creation failed\n";
        return 1;
    }
    TestState state;
    auto result = runtime.block_on_io(check_close_order(&channel, &state));
    const bool reader_finished = state.reader && state.reader->join().has_value();
    runtime.stop();
    if (!result || !*result || !reader_finished) {
        std::cerr << "channel close released IOController before pending reader finished\n";
        return 1;
    }

    // RPC-004: cross-scheduler close transfers shared_ptr<SocketType> safely without double-close or UAF.
    Runtime dual_rt = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
    if (!dual_rt.start().has_value()) {
        std::cerr << "dual runtime start failed\n";
        return 1;
    }
    {
        RpcChannel cross_ch;
        cross_ch.m_socket = std::make_shared<galay::async::AsyncTcpSocket>(IPType::IPV4);
        cross_ch.m_io_scheduler.store(dual_rt.get_io_scheduler(0), std::memory_order_release);
        std::atomic<bool> ok{false};
        std::atomic<bool> done{false};
        if (!schedule_task(dual_rt.get_io_scheduler(1),
                           run_cross_scheduler_close(&cross_ch, &ok, &done))) {
            dual_rt.stop();
            std::cerr << "failed to schedule cross-scheduler close\n";
            return 1;
        }
        done.wait(false, std::memory_order_acquire);
        if (!ok.load(std::memory_order_acquire)) {
            dual_rt.stop();
            std::cerr << "cross-scheduler close failed\n";
            return 1;
        }
    }
    {
        auto early_ch = std::make_shared<RpcChannel>();
        early_ch->m_socket = std::make_shared<galay::async::AsyncTcpSocket>(IPType::IPV4);
        auto keep_sock = early_ch->m_socket;
        early_ch->m_io_scheduler.store(dual_rt.get_io_scheduler(0), std::memory_order_release);
        std::atomic<bool> done{false};
        if (!schedule_task(dual_rt.get_io_scheduler(1),
                           run_cross_scheduler_early_destroy_close(early_ch.get(), &done))) {
            dual_rt.stop();
            std::cerr << "failed to schedule early-destroy cross-scheduler close\n";
            return 1;
        }
        done.wait(false, std::memory_order_acquire);
        // Drop channel while owner scheduler finishes close_socket_on_owner using its shared_ptr copy.
        early_ch.reset();
        for (int i = 0; i < 200 && keep_sock->controller() != nullptr; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (keep_sock->controller() != nullptr) {
            dual_rt.stop();
            std::cerr << "owner scheduler did not complete deferred socket close\n";
            return 1;
        }
    }
    dual_rt.stop();
    return 0;
}
