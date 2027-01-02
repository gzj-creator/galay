#include <galay/cpp/galay-kernel/core/awaitable.h>
#include <galay/cpp/galay-kernel/core/io_engine.h>

#include <atomic>
#include <cassert>
#include <cstring>
#include <memory>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#ifdef USE_IOURING
using namespace galay::kernel;

namespace galay::poller {
struct PollerTestAccess {
    static io_uring& ring(IoUringPoller& poller) { return poller.m_ring; }
    template <typename Visitor>
    static void deliver_cqe(IoUringPoller& poller, const io_uring_cqe& cqe, Visitor&& on_event) {
        PollWaitResult dummy{};
        poller.dispatch_cqe_inline(cqe, std::forward<Visitor>(on_event), dummy);
    }
};
}  // namespace galay::poller

namespace galay::kernel {
struct IoEngineTestAccess {
    static io_uring& ring(IoEngine& engine) { return poller::PollerTestAccess::ring(engine.m_poller); }
    static void deliver(IoEngine& engine, io_uring_cqe* cqe) {
        poller::PollerTestAccess::deliver_cqe(engine.m_poller, *cqe, [&](const poller::PollEvent& ev) noexcept {
            engine.dispatch_uring_event(ev);
        });
    }
};
}

struct RecvProbe final : SequenceAwaitableBase {
    RecvProbe(IOController* controller, char* buffer, size_t length)
        : SequenceAwaitableBase(controller, SequenceOwnerDomain::Read)
        , context(buffer, length)
        , task{nullptr, &context, RECV} {}
    IOTask* front() override { return &task; }
    const IOTask* front() const override { return &task; }
    void pop_front() override {}
    bool empty() const override { return false; }
    SequenceProgress prepare_for_submit() override { return SequenceProgress::kNeedWait; }
    SequenceProgress on_active_event(io_uring_cqe*, GHandle) override {
        assert(false && "expired sequence must not receive a completion");
        return SequenceProgress::kCompleted;
    }
    RecvIOContext context;
    IOTask task;
};
#endif

int main()
{
#ifdef USE_IOURING
    int sockets[2];
    assert(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sockets) == 0);
    std::atomic<uint64_t> error{0};
    IoEngine reactor(32, error);
    assert(reactor.start());
    IOController controller(GHandle{sockets[0]});
    char buffer[32]{};
    RecvProbe probe(&controller, buffer, sizeof(buffer));
    assert(probe.claim_requested_domain());
    assert(reactor.add_sequence(&controller) == 0);
    auto& ring = IoEngineTestAccess::ring(reactor);
    assert(io_uring_submit(&ring) > 0);
    constexpr char payload[] = "timeout must not consume TLS ciphertext";
    assert(::send(sockets[1], payload, sizeof(payload), 0) == sizeof(payload));
    io_uring_cqe* cqe = nullptr;
    __kernel_timespec timeout{1, 0};
    assert(io_uring_wait_cqe_timeout(&ring, &cqe, &timeout) == 0);
    // The deadline wins before the owner dispatches an already queued CQE.
    probe.on_completed();
    IoEngineTestAccess::deliver(reactor, cqe);
    io_uring_cqe_seen(&ring, cqe);
    char received[sizeof(payload)]{};
    const auto count = ::recv(sockets[0], received, sizeof(received), MSG_DONTWAIT);
    assert(count == sizeof(payload));
    assert(std::memcmp(received, payload, sizeof(payload)) == 0);
    assert(::close(sockets[0]) == 0);
    assert(::close(sockets[1]) == 0);
    reactor.stop_accepts();
    reactor.stop_non_accepts();
    assert(ring.enter_ring_fd == ring.ring_fd);
    assert(error.load() == 0);
    int setup_error = 0;
    auto* replacement = io_uring_setup_buf_ring(&ring, 8, 0, 0, &setup_error);
    assert(replacement != nullptr && setup_error == 0);
    assert(io_uring_free_buf_ring(&ring, replacement, 8, 0) == 0);

    // Cross-thread ~IOController() recycling provided buffers while engine polls/tears down.
    {
        int pair_a[2];
        int pair_b[2];
        assert(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair_a) == 0);
        assert(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair_b) == 0);

        std::atomic<uint64_t> pool_err{0};
        std::unique_ptr<IOController> post_teardown_ctrl;
        {
            IoEngine pool_reactor(64, pool_err);
            assert(pool_reactor.start());
            auto& pring = IoEngineTestAccess::ring(pool_reactor);

            auto ctrl_a = std::make_unique<IOController>(GHandle{pair_a[0]});
            char user_buf_a[4]{};
            RecvAwaitable recv_a(ctrl_a.get(), user_buf_a, sizeof(user_buf_a));
            assert(ctrl_a->fill_awaitable(RECV, &recv_a));
            assert(pool_reactor.add_recv(ctrl_a.get()) == 0);
            assert(io_uring_submit(&pring) > 0);
            ctrl_a->remove_awaitable(RECV);

            constexpr char msg_a[] = "cross-thread-recycle-payload-a";
            assert(::send(pair_a[1], msg_a, sizeof(msg_a), 0) == sizeof(msg_a));
            io_uring_cqe* rcqe = nullptr;
            __kernel_timespec rto{1, 0};
            assert(io_uring_wait_cqe_timeout(&pring, &rcqe, &rto) == 0);
            IoEngineTestAccess::deliver(pool_reactor, rcqe);
            io_uring_cqe_seen(&pring, rcqe);
            assert(!ctrl_a->m_ready_recvs.empty());

            // Cancel the persistent multishot recv SQE and drain its terminal CQE while keeping ready_recvs queued.
            assert(pool_reactor.remove(ctrl_a.get(), IOController::READ) == 0);
            assert(io_uring_submit(&pring) > 0);
            for (int c = 0; c < 2; ++c) {
                io_uring_cqe* cancel_cqe = nullptr;
                __kernel_timespec cto{1, 0};
                assert(io_uring_wait_cqe_timeout(&pring, &cancel_cqe, &cto) == 0);
                IoEngineTestAccess::deliver(pool_reactor, cancel_cqe);
                io_uring_cqe_seen(&pring, cancel_cqe);
            }
            assert(!ctrl_a->m_ready_recvs.empty());

            // Destroy ctrl_a on a non-owner thread so UringBufPool::recycle uses the lock-free remote list.
            std::thread remote_destroyer([moved_ctrl = std::move(ctrl_a)]() mutable {
                moved_ctrl.reset();
            });
            remote_destroyer.join();

            // Trigger poll(0) on the owner thread to flush and drain remote recycles cleanly.
            std::atomic<bool> sleeping{false};
            std::atomic<bool> wakeup_pending{false};
            WakeCoordinator wake_coord(sleeping, wakeup_pending);
            pool_reactor.poll(0, wake_coord);

            // Also capture a buffered controller that outlives pool_reactor teardown.
            post_teardown_ctrl = std::make_unique<IOController>(GHandle{pair_b[0]});
            char user_buf_b[4]{};
            RecvAwaitable recv_b(post_teardown_ctrl.get(), user_buf_b, sizeof(user_buf_b));
            assert(post_teardown_ctrl->fill_awaitable(RECV, &recv_b));
            assert(pool_reactor.add_recv(post_teardown_ctrl.get()) == 0);
            assert(io_uring_submit(&pring) > 0);
            post_teardown_ctrl->remove_awaitable(RECV);

            constexpr char msg_b[] = "post-teardown-recycle-payload-b";
            assert(::send(pair_b[1], msg_b, sizeof(msg_b), 0) == sizeof(msg_b));
            io_uring_cqe* rcqe_b = nullptr;
            __kernel_timespec rto_b{1, 0};
            assert(io_uring_wait_cqe_timeout(&pring, &rcqe_b, &rto_b) == 0);
            IoEngineTestAccess::deliver(pool_reactor, rcqe_b);
            io_uring_cqe_seen(&pring, rcqe_b);
            assert(pool_reactor.remove(post_teardown_ctrl.get(), IOController::READ) == 0);
            assert(io_uring_submit(&pring) > 0);
            for (int c = 0; c < 2; ++c) {
                io_uring_cqe* cancel_cqe = nullptr;
                __kernel_timespec cto{1, 0};
                assert(io_uring_wait_cqe_timeout(&pring, &cancel_cqe, &cto) == 0);
                IoEngineTestAccess::deliver(pool_reactor, cancel_cqe);
                io_uring_cqe_seen(&pring, cancel_cqe);
            }
            assert(!post_teardown_ctrl->m_ready_recvs.empty());
        }
        std::thread post_teardown_destroyer([moved_ctrl = std::move(post_teardown_ctrl)]() mutable {
            moved_ctrl.reset();
        });
        post_teardown_destroyer.join();

        assert(::close(pair_a[0]) == 0);
        assert(::close(pair_a[1]) == 0);
        assert(::close(pair_b[0]) == 0);
        assert(::close(pair_b[1]) == 0);
    }
#endif
    return 0;
}
