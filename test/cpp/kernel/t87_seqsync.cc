/**
 * @file t87_seqsync.cc
 * @brief 用途：验证 sequence interest 会按当前 active task 和 split owner 正确收敛到 controller cache。
 * 关键覆盖点：controller 级 sequence interest helper、read/write slot mask、split owner 合并。
 * 通过条件：interest 收集与同步结果都符合预期，测试返回 0。
 */

#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/awaitable.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <expected>
#include <fcntl.h>
#include <iostream>
#include <sys/socket.h>
#include <unistd.h>

using namespace galay::kernel;

namespace {

struct StubSequenceOwner final : SequenceAwaitableBase {
    explicit StubSequenceOwner(IOController* controller,
                               SequenceOwnerDomain domain = SequenceOwnerDomain::ReadWrite)
        : SequenceAwaitableBase(controller, domain) {}

    void set_active(IOEventType type) {
        m_active = type;
        m_task.type = type;
        m_task.task = nullptr;
        m_task.context = nullptr;
    }

    IOTask* front() override {
        return m_active == IOEventType::INVALID ? nullptr : &m_task;
    }

    const IOTask* front() const override {
        return m_active == IOEventType::INVALID ? nullptr : &m_task;
    }

    void pop_front() override {
        m_active = IOEventType::INVALID;
    }

    bool empty() const override {
        return m_active == IOEventType::INVALID;
    }

#ifdef USE_IOURING
    SequenceProgress prepare_for_submit() override {
        return SequenceProgress::kNeedWait;
    }

    SequenceProgress on_active_event(struct io_uring_cqe*, GHandle) override {
        return SequenceProgress::kNeedWait;
    }
#else
    SequenceProgress prepare_for_submit(GHandle) override {
        return SequenceProgress::kNeedWait;
    }

    SequenceProgress on_active_event(GHandle) override {
        return SequenceProgress::kNeedWait;
    }
#endif

    IOEventType m_active = IOEventType::INVALID;
    IOTask m_task{};
};

bool verify_single_owner_interest_follows_active_task() {
    IOController controller(GHandle::invalid());
    StubSequenceOwner owner(&controller, SequenceOwnerDomain::ReadWrite);
    controller.m_sequence_owner[IOController::READ] = &owner;
    controller.m_sequence_owner[IOController::WRITE] = &owner;

    owner.set_active(RECV);
    const auto read_mask = detail::sync_sequence_interest_mask(&controller);
    if (read_mask != detail::sequence_slot_mask(IOController::READ) ||
        controller.m_sequence_interest_mask != read_mask) {
        std::cerr << "[T87] read active task should produce read interest only\n";
        return false;
    }

    owner.set_active(SEND);
    const auto write_mask = detail::sync_sequence_interest_mask(&controller);
    if (write_mask != detail::sequence_slot_mask(IOController::WRITE) ||
        controller.m_sequence_interest_mask != write_mask) {
        std::cerr << "[T87] write active task should produce write interest only\n";
        return false;
    }

    owner.set_active(IOEventType::INVALID);
    const auto empty_mask = detail::sync_sequence_interest_mask(&controller);
    if (empty_mask != 0 || controller.m_sequence_interest_mask != 0) {
        std::cerr << "[T87] invalid active task should clear controller interest\n";
        return false;
    }

    return true;
}

bool verify_split_owners_merge_read_and_write_interest() {
    IOController controller(GHandle::invalid());
    StubSequenceOwner read_owner(&controller, SequenceOwnerDomain::Read);
    StubSequenceOwner write_owner(&controller, SequenceOwnerDomain::Write);

    read_owner.set_active(RECV);
    write_owner.set_active(WRITEV);
    controller.m_sequence_owner[IOController::READ] = &read_owner;
    controller.m_sequence_owner[IOController::WRITE] = &write_owner;

    const auto mask = detail::collect_sequence_interest_mask(&controller);
    const auto expected = static_cast<uint8_t>(
        detail::sequence_slot_mask(IOController::READ) |
        detail::sequence_slot_mask(IOController::WRITE));
    if (mask != expected) {
        std::cerr << "[T87] split owners should merge read and write interest\n";
        return false;
    }

    if (detail::sync_sequence_interest_mask(&controller) != expected ||
        controller.m_sequence_interest_mask != expected) {
        std::cerr << "[T87] sync should persist merged split-owner interest\n";
        return false;
    }

    detail::clear_sequence_interest_mask(&controller);
    if (controller.m_sequence_interest_mask != 0 || controller.m_sequence_armed_mask != 0) {
        std::cerr << "[T87] clear helper should reset cached sequence state\n";
        return false;
    }

    return true;
}

struct RearmFailSequence final : SequenceAwaitableBase {
    explicit RearmFailSequence(IOController* controller, std::atomic<bool>* woke_flag)
        : SequenceAwaitableBase(controller, SequenceOwnerDomain::Read)
        , m_woke(woke_flag)
    {
        m_task.type = RECV;
        m_task.task = nullptr;
        m_task.context = &m_recv_ctx;
    }

    IOTask* front() override { return &m_task; }
    const IOTask* front() const override { return &m_task; }
    void pop_front() override {}
    bool empty() const override { return false; }

#ifdef USE_IOURING
    SequenceProgress prepare_for_submit() override {
        return SequenceProgress::kNeedWait;
    }

    SequenceProgress on_active_event(struct io_uring_cqe*, GHandle) override {
        // Invalidate both handle and task context so reactor's follow-up add_sequence() fails with < 0.
        m_controller->m_handle = GHandle::invalid();
        m_task.context = nullptr;
        errno = 0;
        return SequenceProgress::kNeedWait;
    }
#else
    SequenceProgress prepare_for_submit(GHandle) override {
        return SequenceProgress::kNeedWait;
    }

    SequenceProgress on_active_event(GHandle) override {
        // Invalidate both handle and task context so reactor's follow-up add_sequence() fails with < 0.
        m_controller->m_handle = GHandle::invalid();
        m_task.context = nullptr;
        errno = 0;
        return SequenceProgress::kNeedWait;
    }
#endif

    bool await_ready() const noexcept { return false; }

    void await_resume() noexcept {
        if (m_woke != nullptr) {
            m_woke->store(true, std::memory_order_release);
        }
    }

    char m_buf[16]{};
    RecvIOContext m_recv_ctx{m_buf, sizeof(m_buf)};
    IOTask m_task{};
    std::atomic<bool>* m_woke = nullptr;
};

bool verify_sequence_rearm_failure_populates_error() {
    int fds[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        std::cerr << "[T87] socketpair failed\n";
        return false;
    }
    const int flags = ::fcntl(fds[0], F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
    }

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        (void)::close(fds[0]);
        (void)::close(fds[1]);
        std::cerr << "[T87] failed to start runtime for R2-04 test\n";
        return false;
    }

    auto* sched = rt.get_next_io_scheduler();
    std::atomic<bool> woke{false};
    struct SequenceRearmHelper {
        static Task<void> send_one_byte(int peer_fd) {
            co_await sleep(std::chrono::milliseconds(5));
            const char ch = 'x';
            const ssize_t wr = ::send(peer_fd, &ch, 1, 0);
            (void)wr;
        }

        static Task<bool> run(IOScheduler* sched, std::atomic<bool>* woke, int fd, int peer_fd) {
            IOController controller(GHandle{.fd = fd});
            RearmFailSequence seq(&controller, woke);
            // Send 1 byte after a short delay so co_await seq suspends first on all backends
            // (including io_uring's optimistic immediate-recv fast path).
            if (!schedule_task(sched, send_one_byte(peer_fd))) {
                co_return false;
            }
            co_await seq;
            co_return seq.m_error.has_value() && IOError::contains(seq.m_error->code(), kNotReady);
        }
    };

    auto res = rt.block_on_io(SequenceRearmHelper::run(sched, &woke, fds[0], fds[1]));
    rt.stop();
    (void)::close(fds[0]);
    (void)::close(fds[1]);

    if (!res || !*res || !woke.load(std::memory_order_acquire)) {
        std::cerr << "[T87] R2-04 sequence re-arm failure did not populate owner->m_error\n";
        return false;
    }
    return true;
}

#ifdef USE_KQUEUE
bool verify_kqueue_flush_error_does_not_stall() {
    // Open and immediately close an fd so kevent(EV_ADD) fails with EBADF in flush_pending_changes().
    int bad_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (bad_fd < 0) {
        std::cerr << "[T87] socket() failed for R2-05 test\n";
        return false;
    }
    (void)::close(bad_fd);

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        std::cerr << "[T87] failed to start runtime for R2-05 test\n";
        return false;
    }

    const auto start = std::chrono::steady_clock::now();
    struct KqueueBadFdHelper {
        static Task<bool> run(int fd) {
            IOController controller(GHandle{.fd = fd});
            char buf[8]{};
            RecvAwaitable recv_aw(&controller, buf, sizeof(buf));
            auto r = co_await recv_aw;
            co_return !r.has_value();
        }
    };

    auto res = rt.block_on_io(KqueueBadFdHelper::run(bad_fd));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    rt.stop();

    if (!res || !*res) {
        std::cerr << "[T87] R2-05 kqueue flush error did not fail recv as expected\n";
        return false;
    }
    if (elapsed.count() > 200) {
        std::cerr << "[T87] R2-05 kqueue flush error stalled for " << elapsed.count() << "ms\n";
        return false;
    }
    return true;
}
#endif

}  // namespace

int main() {
    if (!verify_single_owner_interest_follows_active_task()) {
        return 1;
    }

    if (!verify_split_owners_merge_read_and_write_interest()) {
        return 1;
    }

    if (!verify_sequence_rearm_failure_populates_error()) {
        return 1;
    }

#ifdef USE_KQUEUE
    if (!verify_kqueue_flush_error_does_not_stall()) {
        return 1;
    }
#endif

    std::cout << "T87-SequenceInterestSync PASS\n";
    return 0;
}
