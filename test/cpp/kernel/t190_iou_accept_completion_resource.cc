/** @file t190_iou_accept_completion_resource.cc
 *  @brief 确定性 accept CQE 资源测试：有效交付、过期结果、terminal 与槽位回收。
 *  确定性用例只准备 SQE 并注入 CQE；real_kernel_close 另外收集真实内核 CQE，
 *  再重排交付顺序。单次操作经 submit_accept/await_resume 接入 typed completion；
 *  完成竞争/frame 边界见 T191；本测试不证明 Runtime 全量 drain。
 */
#include <galay/cpp/galay-kernel/core/awaitable.h>
#include <galay/cpp/galay-kernel/core/io_engine.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <iostream>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#ifdef USE_IOURING
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace galay::kernel;

namespace galay::poller {
struct PollerTestAccess {
    struct Completion {
        void* slot_ptr;
        int result;
        unsigned flags;
    };
    static void* slot_ptr(IoUringPoller& poller, PollReqToken token) {
        return poller.find_req_slot(token);
    }
    static bool slot_active(IoUringPoller& poller, PollReqToken token) {
        return poller.find_req_slot(token) != nullptr;
    }
    static bool slot_persistent(IoUringPoller& poller, PollReqToken token) {
        auto* s = poller.find_req_slot(token);
        return s != nullptr && s->has_state(IoUringPoller::kSlotPersistent);
    }
    static PollOp slot_op(IoUringPoller& poller, PollReqToken token) {
        auto* s = poller.find_req_slot(token);
        return s != nullptr ? s->op : PollOp::kNone;
    }
    static void advance_read_gen(IoUringPoller& poller, int fd) {
        if (auto* entry = poller.find_fd_entry(fd)) {
            ++entry->slot_gen[0];
        }
    }
    static void clear_owner(IoUringPoller& poller, int fd) {
        if (auto* entry = poller.find_fd_entry(fd)) {
            entry->user_data = nullptr;
        }
    }
    template <typename Visitor>
    static void deliver_cqe(IoUringPoller& poller, void* slot_ptr, int result, unsigned flags,
                            Visitor&& on_event) {
        io_uring_cqe cqe{};
        cqe.user_data = reinterpret_cast<uintptr_t>(slot_ptr);
        cqe.res = result;
        cqe.flags = flags;
        PollWaitResult dummy{};
        poller.dispatch_cqe_inline(cqe, std::forward<Visitor>(on_event), dummy);
    }
    static bool leave_one_submission_slot(IoUringPoller& poller) {
        while (io_uring_sq_space_left(&poller.m_ring) > 1) {
            auto* sqe = io_uring_get_sqe(&poller.m_ring);
            if (sqe == nullptr) { return false; }
            io_uring_prep_nop(sqe);
            sqe->flags |= IOSQE_CQE_SKIP_SUCCESS;
            io_uring_sqe_set_data(sqe, nullptr);
        }
        return io_uring_sq_space_left(&poller.m_ring) == 1;
    }
    static std::expected<Completion, int> take_kernel_completion(IoUringPoller& poller) {
        io_uring_cqe* cqe = nullptr;
        __kernel_timespec deadline{.tv_sec = 1, .tv_nsec = 0};
        const int ret = io_uring_submit_and_wait_timeout(&poller.m_ring, &cqe, 1, &deadline, nullptr);
        if (ret < 0) { return std::unexpected(ret); }
        if (cqe == nullptr) { return std::unexpected(-EIO); }
        Completion result{io_uring_cqe_get_data(cqe), cqe->res, cqe->flags};
        io_uring_cqe_seen(&poller.m_ring, cqe);
        return result;
    }
    static void* alloc_test_slot(IoUringPoller& poller, int fd, void* user_data, PollReqToken& out) {
        auto* entry = poller.ensure_fd_entry(fd);
        auto* s = poller.acquire_req_slot(fd, 0, entry, PollOp::kNone, 0, user_data);
        if (s != nullptr) {
            out = PollReqToken::make(s->slot_id, s->generation);
        }
        return s;
    }
    static void recycle_test_slot(IoUringPoller& poller, PollReqToken token) {
        if (auto* s = poller.find_req_slot(token)) {
            poller.recycle_req_slot(s);
        }
    }
};
}  // namespace galay::poller

namespace galay::kernel {
struct IoEngineTestAccess {
    using Completion = poller::PollerTestAccess::Completion;
    static void* slot_ptr(IoEngine& engine, poller::PollReqToken tok) {
        return poller::PollerTestAccess::slot_ptr(engine.m_poller, tok);
    }
    static bool slot_active(IoEngine& engine, poller::PollReqToken tok) {
        return poller::PollerTestAccess::slot_active(engine.m_poller, tok);
    }
    static bool slot_persistent(IoEngine& engine, poller::PollReqToken tok) {
        return poller::PollerTestAccess::slot_persistent(engine.m_poller, tok);
    }
    static poller::PollOp slot_op(IoEngine& engine, poller::PollReqToken tok) {
        return poller::PollerTestAccess::slot_op(engine.m_poller, tok);
    }
    static void advance_read_gen(IoEngine& engine, int fd) {
        poller::PollerTestAccess::advance_read_gen(engine.m_poller, fd);
    }
    static void clear_owner(IoEngine& engine, int fd) {
        poller::PollerTestAccess::clear_owner(engine.m_poller, fd);
    }
    static void deliver(IoEngine& engine, void* slot_ptr, int result, unsigned flags) {
        poller::PollerTestAccess::deliver_cqe(
            engine.m_poller, slot_ptr, result, flags,
            [&](const poller::PollEvent& ev) noexcept { engine.dispatch_uring_event(ev); });
    }
    static bool leave_one_submission_slot(IoEngine& engine) {
        return poller::PollerTestAccess::leave_one_submission_slot(engine.m_poller);
    }
    static std::expected<Completion, int> take_kernel_completion(IoEngine& engine) {
        return poller::PollerTestAccess::take_kernel_completion(engine.m_poller);
    }
    static void* alloc_test_slot(IoEngine& engine, int fd, void* ud, poller::PollReqToken& out) {
        return poller::PollerTestAccess::alloc_test_slot(engine.m_poller, fd, ud, out);
    }
    static void recycle_test_slot(IoEngine& engine, poller::PollReqToken tok) {
        poller::PollerTestAccess::recycle_test_slot(engine.m_poller, tok);
    }
};
}  // namespace galay::kernel

namespace {
unsigned failures = 0;

bool check(bool condition, std::string_view message) {
    if (!condition) {
        ++failures;
        std::cerr << "[T190] FAIL " << message << '\n';
    }
    return condition;
}

class TestFd final {
public:
    explicit TestFd(int fd = -1) noexcept : m_fd(fd) {}
    TestFd(TestFd&& other) noexcept : m_fd(std::exchange(other.m_fd, -1)) {}
    TestFd& operator=(TestFd&&) = delete;
    ~TestFd() {
        if (m_fd >= 0) {
            check(::close(m_fd) == 0, "test descriptor cleanup");
        }
    }
    int get() const noexcept { return m_fd; }
    int release() noexcept { return std::exchange(m_fd, -1); }
private:
    TestFd(const TestFd&) = delete;
    TestFd& operator=(const TestFd&) = delete;
    int m_fd;
};

struct Probe {
    detail::ResumeTokenHeader header;
    void* context = nullptr;
    void (*on_wake)(void*) noexcept = nullptr;
    unsigned wakes = 0;
};

const detail::ResumeTokenHooks kHooks{
    .owner_scheduler = [](void*) noexcept -> Scheduler* { return nullptr; },
    .request_resume = [](void* state) noexcept {
        auto& probe = *static_cast<Probe*>(state);
        ++probe.wakes;
        if (probe.on_wake != nullptr) { probe.on_wake(probe.context); }
        return true;
    },
};

bool bind(IoEngine& reactor, AcceptAwaitable& awaitable, Probe& probe) {
    probe.header.hooks = &kHooks;
    return reactor.submit_accept(awaitable,
        Waker(detail::ResumeToken::from_non_owning_c_coroutine(&probe)));
}

bool is_closed(int fd) {
    errno = 0;
    return ::fcntl(fd, F_GETFD) == -1 && errno == EBADF;
}

void expect_closed(int fd) {
    if (!check(is_closed(fd), "late accept fd must be closed")) {
        check(::close(fd) == 0, "red-run leaked fd cleanup");
    }
}

void logical_completion_boundary(bool release_controller) {
    std::atomic<uint64_t> error{0};
    TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    IoEngine reactor(32, error);
    if (!check(listener.get() >= 0 && reactor.start().has_value(), "boundary setup")) { return; }
    auto controller = std::make_unique<IOController>(GHandle{listener.get()});
    Probe probe{};
    auto awaitable = std::make_unique<AcceptAwaitable>(controller.get(), nullptr);
    if (!check(bind(reactor, *awaitable, probe), "boundary prepare")) { return; }
    const auto token = controller->m_accept_multishot_token;
    void* slot = IoEngineTestAccess::slot_ptr(reactor, token);
    const int accepted = ::dup(listener.get());
    if (!check(accepted >= 0 && slot != nullptr, "boundary fd")) { return; }
    IoEngineTestAccess::deliver(reactor, slot, accepted, IORING_CQE_F_MORE);
    check(probe.wakes == 1, "logical success resumes before original terminal");
    check(controller->m_awaitable[IOController::READ] == nullptr,
          "logical success detaches controller slot before resume");
    check(awaitable->m_controller == nullptr, "logical success ends controller borrow");
    check(IoEngineTestAccess::slot_active(reactor, token) &&
          IoEngineTestAccess::slot_persistent(reactor, token),
          "logical success retains persistent SQE");
    if (release_controller) {
        controller.reset();
        auto result = awaitable->await_resume();
        check(result && result->fd == accepted, "await_resume after controller destruction");
        if (result) { check(::close(result->fd) == 0, "consumed result cleanup"); }
    } else {
        awaitable.reset();
        expect_closed(accepted);
        controller.reset();
    }
    IoEngineTestAccess::deliver(reactor, slot, -ECANCELED, 0);
    check(!IoEngineTestAccess::slot_active(reactor, token), "boundary original terminal reclaims request");
}

void live_delivery() {
    std::atomic<uint64_t> error{0};
    TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    IoEngine reactor(32, error);
    if (!check(listener.get() >= 0 && reactor.start().has_value(), "live setup")) { return; }
    IOController controller(GHandle{listener.get()});
    Probe probe{};
    AcceptAwaitable awaitable(&controller, nullptr);
    if (!check(bind(reactor, awaitable, probe), "prepare accept SQE")) { return; }
    const auto token = controller.m_accept_multishot_token;
    void* slot = IoEngineTestAccess::slot_ptr(reactor, token);
    TestFd first(::dup(listener.get()));
    TestFd second(::dup(listener.get()));
    if (!check(first.get() >= 0 && second.get() >= 0 && slot != nullptr, "live fd setup")) { return; }
    IoEngineTestAccess::deliver(reactor, slot, first.get(), IORING_CQE_F_MORE);
    check(probe.wakes == 1, "first success wakes once");
    check(awaitable.m_operation->state().completion_reason() == CompletionReason::kReady, "first success delivered");
    check(IoEngineTestAccess::slot_active(reactor, token) &&
          IoEngineTestAccess::slot_persistent(reactor, token), "MORE retains request");
    const int queued = second.release();
    IoEngineTestAccess::deliver(reactor, slot, queued, IORING_CQE_F_MORE);
    const auto result = awaitable.await_resume();
    check(probe.wakes == 1 && result && result->fd == first.get(),
          "second success preserves first result and wake count");
    Probe next_probe{};
    AcceptAwaitable next(&controller, nullptr);
    check(!bind(reactor, next, next_probe), "cached accept completes synchronously");
    const auto cached = next.await_resume();
    check(cached && cached->fd == queued && next_probe.wakes == 0,
          "second success is consumed by next typed operation");
    TestFd consumed(queued);
    // Invalidate before terminal so the synthetic stream does not auto-rearm.
    IoEngineTestAccess::advance_read_gen(reactor, listener.get());
    IoEngineTestAccess::deliver(reactor, slot, -ECANCELED, 0);
    check(!IoEngineTestAccess::slot_active(reactor, token), "terminal recycles request");
    check(probe.wakes == 1 && error.load() == 0, "terminal does not wake again");
}

enum class Invalidation { Generation, OwnerNull, Destroyed };

void late_success(Invalidation invalidation, bool terminal_success) {
    const auto before = failures;
    {
        std::atomic<uint64_t> error{0};
        TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        IoEngine reactor(32, error);
        if (!check(listener.get() >= 0 && reactor.start().has_value(), "late setup")) { return; }
        auto controller = std::make_unique<IOController>(GHandle{listener.get()});
        Probe probe{};
        AcceptAwaitable awaitable(controller.get(), nullptr);
        if (!check(bind(reactor, awaitable, probe), "prepare late request")) { return; }
        const auto token = controller->m_accept_multishot_token;
        void* slot = IoEngineTestAccess::slot_ptr(reactor, token);
        if (invalidation == Invalidation::Generation) {
            IoEngineTestAccess::advance_read_gen(reactor, listener.get());
        } else if (invalidation == Invalidation::OwnerNull) {
            IoEngineTestAccess::clear_owner(reactor, listener.get());
        } else {
            controller.reset();
        }
        for (unsigned i = 0; i != 3; ++i) {
            const int accepted = ::dup(listener.get());
            if (!check(accepted >= 0, "late fd setup")) { break; }
            IoEngineTestAccess::deliver(reactor, slot, accepted, IORING_CQE_F_MORE);
            expect_closed(accepted);
            check(IoEngineTestAccess::slot_active(reactor, token) &&
                  IoEngineTestAccess::slot_persistent(reactor, token),
                  "late MORE retains physical request");
        }
        const int terminal = terminal_success ? ::dup(listener.get()) : -ECANCELED;
        if (terminal_success && !check(terminal >= 0, "terminal fd setup")) { return; }
        IoEngineTestAccess::deliver(reactor, slot, terminal, 0);
        if (terminal_success) { expect_closed(terminal); }
        check(!IoEngineTestAccess::slot_active(reactor, token), "late terminal recycles once");
        check(probe.wakes == 0 && !awaitable.m_operation->state().completion_reason(),
              "stale CQEs do not touch awaitable");
        check(error.load() == 0, "late cleanup has no backend error");
    }
    std::cout << "T190 late invalidation=" << static_cast<unsigned>(invalidation)
              << " terminal_success=" << terminal_success
              << " failures=" << failures - before << '\n';
}

void stale_recv_is_not_descriptor() {
    std::atomic<uint64_t> error{0};
    IoEngine reactor(32, error);
    TestFd socket(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!check(socket.get() >= 0 && reactor.start().has_value(), "recv setup")) { return; }
    IOController controller(GHandle{socket.get()});
    char buffer[64]{};
    RecvAwaitable awaitable(&controller, buffer, sizeof(buffer));
    if (!check(controller.fill_awaitable(RECV, &awaitable) && reactor.add_recv(&controller) == 0,
               "prepare persistent recv")) { return; }
    const auto token = controller.m_buffer_recv_token;
    void* slot = IoEngineTestAccess::slot_ptr(reactor, token);
    check(IoEngineTestAccess::slot_op(reactor, token) == galay::poller::PollOp::kRecv,
          "recv identity survives owner invalidation");
    IoEngineTestAccess::advance_read_gen(reactor, socket.get());
    IoEngineTestAccess::deliver(reactor, slot, socket.get(), IORING_CQE_F_MORE);
    check(::fcntl(socket.get(), F_GETFD) >= 0, "recv byte count must not close matching fd");
    IoEngineTestAccess::deliver(reactor, slot, -ECANCELED, 0);
    check(!IoEngineTestAccess::slot_active(reactor, token), "recv terminal clears slot");
    galay::poller::PollReqToken reused_tok{};
    void* reused = IoEngineTestAccess::alloc_test_slot(reactor, socket.get(), &controller, reused_tok);
    if (check(reused != nullptr, "reacquire recycled request")) {
        check(reused == slot && reused_tok.generation() != token.generation(),
              "recycled slot advances generation and clears stale identity");
        IoEngineTestAccess::recycle_test_slot(reactor, reused_tok);
    }
    check(error.load() == 0, "stale recv leaves backend error unchanged");
}

void close_ordering(bool ready_first) {
    std::atomic<uint64_t> error{0};
    TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    IoEngine reactor(32, error);
    if (!check(listener.get() >= 0 && reactor.start().has_value(), "close setup")) { return; }
    IOController controller(GHandle{listener.get()});
    Probe probe{};
    AcceptAwaitable awaitable(&controller, nullptr);
    if (!check(bind(reactor, awaitable, probe), "prepare close request")) { return; }
    const auto token = controller.m_accept_multishot_token;
    void* slot = IoEngineTestAccess::slot_ptr(reactor, token);
    TestFd first(::dup(listener.get()));
    if (!check(first.get() >= 0, "close first fd setup")) { return; }
    if (ready_first) {
        IoEngineTestAccess::deliver(reactor, slot, first.get(), IORING_CQE_F_MORE);
    }
    check(reactor.add_close(&controller) == 0, "logical close");
    check(reactor.add_close(&controller) == 0, "duplicate close");
    const int late = ::dup(listener.get());
    if (!check(late >= 0, "close late fd setup")) { return; }
    IoEngineTestAccess::deliver(reactor, slot, late, IORING_CQE_F_MORE);
    expect_closed(late);
    IoEngineTestAccess::deliver(reactor, nullptr, 0, 0);
    check(IoEngineTestAccess::slot_active(reactor, token) &&
          IoEngineTestAccess::slot_persistent(reactor, token),
          "cancel ack does not release original request");
    IoEngineTestAccess::deliver(reactor, slot, -ECANCELED, 0);
    IoEngineTestAccess::deliver(reactor, nullptr, -ENOENT, 0);
    check(probe.wakes == 1, "ready/close selects exactly one wake");
    const auto result = awaitable.await_resume();
    if (ready_first) {
        check(result && result->fd == first.get(),
              "close cannot overwrite selected success");
    } else {
        check(!result && IOError::contains(result.error().code(), kClosed),
              "late success cannot overwrite selected close");
    }
    check(!IoEngineTestAccess::slot_active(reactor, token) && error.load() == 0,
          "close terminal recycles request without error");
}

void inline_owner_destruction(bool more) {
    std::atomic<uint64_t> error{0};
    TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    IoEngine reactor(32, error);
    if (!check(listener.get() >= 0 && reactor.start().has_value(), "inline setup")) { return; }
    auto controller = std::make_unique<IOController>(GHandle{listener.get()});
    Probe probe{};
    auto awaitable = std::make_unique<AcceptAwaitable>(controller.get(), nullptr);
    if (!check(bind(reactor, *awaitable, probe), "prepare inline request")) { return; }
    const auto token = controller->m_accept_multishot_token;
    void* slot = IoEngineTestAccess::slot_ptr(reactor, token);
    TestFd accepted(::dup(listener.get()));
    if (!check(accepted.get() >= 0, "inline fd setup")) { return; }
    struct Owners {
        std::unique_ptr<IOController>& controller;
        std::unique_ptr<AcceptAwaitable>& awaitable;
        int delivered = -1;
    } owners{controller, awaitable};
    probe.context = &owners;
    probe.on_wake = [](void* context) noexcept {
        auto& owners = *static_cast<Owners*>(context);
        const auto result = owners.awaitable->await_resume();
        if (result) { owners.delivered = result->fd; }
        owners.awaitable.reset();
        owners.controller.reset();
    };
    IoEngineTestAccess::deliver(reactor, slot, accepted.get(), more ? IORING_CQE_F_MORE : 0);
    check(!controller && !awaitable && probe.wakes == 1, "inline wake releases both owners once");
    check(owners.delivered == accepted.get(), "inline release preserves transferred fd");
    if (more) {
        check(IoEngineTestAccess::slot_active(reactor, token) &&
              IoEngineTestAccess::slot_persistent(reactor, token),
              "inline MORE preserves physical lifetime");
        IoEngineTestAccess::deliver(reactor, slot, -ECANCELED, 0);
    }
    check(!IoEngineTestAccess::slot_active(reactor, token) && error.load() == 0,
          "inline terminal recycles old request");
}

void nonblocking_accept_progress() {
    std::atomic<uint64_t> error{0};
    std::atomic<bool> sleeping{false};
    std::atomic<bool> wake_pending{false};
    WakeCoordinator wake(sleeping, wake_pending);
    TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    TestFd client(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    if (!check(listener.get() >= 0 && client.get() >= 0 &&
               ::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), length) == 0 &&
               ::listen(listener.get(), 8) == 0 &&
               ::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &length) == 0,
               "nonblocking poll listener setup")) { return; }
    IOController controller(GHandle{listener.get()});
    Probe probe{};
    AcceptAwaitable awaitable(&controller, nullptr);
    IoEngine reactor(32, error);
    if (!check(reactor.start().has_value() && bind(reactor, awaitable, probe),
               "prepare parked accept")) { return; }
    reactor.poll(0, wake);
    const int connected = ::connect(client.get(), reinterpret_cast<sockaddr*>(&address), length);
    if (check(connected == 0, "connect after submit")) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (!probe.wakes && !error.load() && std::chrono::steady_clock::now() < deadline) {
            reactor.poll(0, wake);
        }
        check(probe.wakes == 1 && error.load() == 0, "poll(0) delivers a deferred accept");
    }
    if (check(reactor.add_close(&controller) == 0, "close parked listener")) {
        check(listener.release() >= 0, "transfer close ownership");
        reactor.poll(0, wake);
    }
    const auto result = awaitable.await_resume();
    if (check(result.has_value(), "nonblocking poll delivered a socket")) {
        TestFd accepted(result->fd);
    }
}

void real_kernel_close(bool acknowledgements_first) {
    const auto before = failures;
    {
        std::atomic<uint64_t> error{0};
        TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        TestFd client(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        IoEngine reactor(acknowledgements_first ? 1 : 32, error);
        if (!check(listener.get() >= 0 && client.get() >= 0 && reactor.start().has_value(),
                   "real kernel setup")) { return; }
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof(address);
        if (!check(::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), length) == 0 &&
                   ::listen(listener.get(), 8) == 0 &&
                   ::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &length) == 0,
                   "real listener setup")) { return; }
        auto controller = std::make_unique<IOController>(GHandle{listener.get()});
        Probe probe{};
        auto awaitable = std::make_unique<AcceptAwaitable>(controller.get(), nullptr);
        if (!check(bind(reactor, *awaitable, probe), "real prepare accept")) { return; }
        const auto token = controller->m_accept_multishot_token;
        void* slot = IoEngineTestAccess::slot_ptr(reactor, token);
        const int connected = ::connect(client.get(), reinterpret_cast<sockaddr*>(&address), length);
        if (!check(connected == 0 || errno == EINPROGRESS, "real connect")) { return; }
        auto ready = IoEngineTestAccess::take_kernel_completion(reactor);
        if (!check(ready && ready->slot_ptr == slot && ready->result >= 0 &&
                   (ready->flags & IORING_CQE_F_MORE) != 0, "real success CQE with MORE")) {
            if (ready && ready->slot_ptr == slot && ready->result >= 0) {
                check(::close(ready->result) == 0, "unexpected ready cleanup");
            }
            return;
        }
        TestFd accepted(ready->result);
        if (!acknowledgements_first &&
            !check(IoEngineTestAccess::leave_one_submission_slot(reactor),
                   "real close with one SQE left")) { return; }
        check(reactor.add_close(controller.get()) == 0, "real owner close");
        const int listener_fd = listener.release();
        check(controller->m_handle == GHandle::invalid(), "real close clears descriptor ownership");
        const auto result = awaitable->await_resume();
        check(probe.wakes == 1 && !result &&
              IOError::contains(result.error().code(), kClosed), "real close selects result once");
        awaitable.reset();
        controller.reset();

        std::vector<IoEngineTestAccess::Completion> acknowledgements;
        IoEngineTestAccess::Completion terminal{};
        bool original_done = false;
        for (unsigned i = 0; i != 8 && (!original_done || acknowledgements.size() != 2); ++i) {
            const auto cqe = IoEngineTestAccess::take_kernel_completion(reactor);
            if (!check(cqe.has_value(), "real cancel/close CQE within deadline")) { return; }
            if (cqe->slot_ptr == slot) {
                if (!check(!original_done && cqe->result == -ECANCELED &&
                           (cqe->flags & IORING_CQE_F_MORE) == 0, "real original terminal")) { return; }
                terminal = *cqe;
                original_done = true;
            } else {
                if (!check(cqe->slot_ptr == nullptr && (cqe->result == 1 || cqe->result == 0),
                           "real cancel/close acknowledgement")) {
                    std::cerr << "[T190] unexpected cancel/close result " << cqe->result << '\n';
                    return;
                }
                acknowledgements.push_back(*cqe);
            }
        }
        if (!check(original_done && acknowledgements.size() == 2 &&
                   acknowledgements[0].result != acknowledgements[1].result,
                   "real drain has one canceled request and a successful close")) { return; }
        const auto deliver_acks = [&] {
            for (const auto& cqe : acknowledgements) {
                IoEngineTestAccess::deliver(reactor, cqe.slot_ptr, cqe.result, cqe.flags);
            }
        };
        if (acknowledgements_first) { deliver_acks(); }
        check(IoEngineTestAccess::slot_active(reactor, token) &&
              IoEngineTestAccess::slot_persistent(reactor, token), "real ack retains original request");
        const int late_fd = accepted.release();
        IoEngineTestAccess::deliver(reactor, slot, late_fd, ready->flags);
        expect_closed(late_fd);
        check(IoEngineTestAccess::slot_active(reactor, token) &&
              IoEngineTestAccess::slot_persistent(reactor, token), "real late MORE retains original request");
        IoEngineTestAccess::deliver(reactor, terminal.slot_ptr, terminal.result, terminal.flags);
        if (!acknowledgements_first) { deliver_acks(); }
        check(!IoEngineTestAccess::slot_active(reactor, token) && probe.wakes == 1,
              "real terminal releases exactly once");
        check(is_closed(listener_fd) && error.load() == 0, "real listener close observed");
    }
    std::cout << "T190 real_kernel acknowledgements_first=" << acknowledgements_first
              << " failures=" << failures - before << '\n';
}

void stop_accepts_detaches_all_before_inline_resume() {
    std::atomic<uint64_t> error{0};
    TestFd listener0(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    TestFd listener1(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    IoEngine reactor(32, error);
    if (!check(listener0.get() >= 0 && listener1.get() >= 0 && reactor.start().has_value(),
               "stop_accepts multi-listener setup")) { return; }

    auto ctrl0 = std::make_unique<IOController>(GHandle{listener0.get()});
    auto ctrl1 = std::make_unique<IOController>(GHandle{listener1.get()});
    auto op0 = std::make_unique<AcceptAwaitable>(ctrl0.get(), nullptr);
    auto op1 = std::make_unique<AcceptAwaitable>(ctrl1.get(), nullptr);
    Probe probe0{};
    Probe probe1{};

    struct SiblingDestroyContext {
        std::unique_ptr<AcceptAwaitable>& other_op;
        std::unique_ptr<IOController>& other_ctrl;
        bool& destroyed;
    };
    bool destroyed = false;
    SiblingDestroyContext ctx0{op1, ctrl1, destroyed};
    SiblingDestroyContext ctx1{op0, ctrl0, destroyed};
    const auto destroy_other = [](void* raw) noexcept {
        auto& ctx = *static_cast<SiblingDestroyContext*>(raw);
        if (!ctx.destroyed) {
            ctx.destroyed = true;
            ctx.other_op.reset();
            ctx.other_ctrl.reset();
        }
    };
    probe0.context = &ctx0;
    probe0.on_wake = destroy_other;
    probe1.context = &ctx1;
    probe1.on_wake = destroy_other;

    if (!check(bind(reactor, *op0, probe0) && bind(reactor, *op1, probe1),
               "stop_accepts bind two listeners")) { return; }

    reactor.stop_accepts();

    check(destroyed, "stop_accepts inline callback destroyed sibling listener");
    check(probe0.wakes == 1 && probe1.wakes == 1,
          "stop_accepts wakes all detached listeners once");
    auto* surviving = op0 ? op0.get() : op1.get();
    if (check(surviving != nullptr, "stop_accepts keeps first resumed awaitable alive")) {
        const auto res = surviving->await_resume();
        check(!res && IOError::contains(res.error().code(), kClosed),
              "stop_accepts reports kClosed on surviving awaitable");
    }
    check(error.load() == 0, "stop_accepts multi-listener has no backend error");
}
}
#endif

int main(int argc, char** argv) {
#ifdef USE_IOURING
    if (argc == 2) {
        logical_completion_boundary(std::string_view(argv[1]) == "--release-controller");
        return failures == 0 ? 0 : 1;
    }
    logical_completion_boundary(false);
    logical_completion_boundary(true);
    live_delivery();
    stale_recv_is_not_descriptor();
    close_ordering(false);
    close_ordering(true);
    inline_owner_destruction(false);
    inline_owner_destruction(true);
    stop_accepts_detaches_all_before_inline_resume();
    nonblocking_accept_progress();
    real_kernel_close(false);
    real_kernel_close(true);
    for (const auto mode : {Invalidation::Generation, Invalidation::OwnerNull, Invalidation::Destroyed}) {
        late_success(mode, false);
        late_success(mode, true);
    }
    std::cout << "T190 backend=io_uring failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
#else
    std::cout << "T190 SKIP (requires io_uring)\n";
    return 77;
#endif
}
