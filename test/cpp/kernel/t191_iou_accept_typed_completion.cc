/** @file t191_iou_accept_typed_completion.cc
 * @brief 单次 accept typed completion 的 owner 顺序、frame 与资源生命周期边界。
 * 同步 driver 准备 SQE/注入 CQE；不启动 worker，不依赖 sleep 或运行时 drain。
 */
#include <galay/cpp/galay-kernel/core/awaitable.h>
#include <array>
#include <iostream>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>
#ifdef USE_IOURING
#include <galay/cpp/galay-kernel/core/uring_scheduler.h>
#include <fcntl.h>
#include <unistd.h>
using namespace galay::kernel;
using namespace std::chrono_literals;
static_assert(!std::is_move_constructible_v<IOController>);
static_assert(!std::is_move_assignable_v<IOController>);

namespace galay::poller {
struct PollerTestAccess {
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
    static void advance_read_gen(IoUringPoller& poller, int fd) {
        if (auto* entry = poller.find_fd_entry(fd)) {
            ++entry->slot_gen[0];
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
    static unsigned fill_submission_queue(IoUringPoller& poller) {
        unsigned count = 0;
        while (auto* sqe = io_uring_get_sqe(&poller.m_ring)) {
            io_uring_prep_nop(sqe);
            io_uring_sqe_set_data(sqe, nullptr);
            ++count;
        }
        return count;
    }
};
}  // namespace galay::poller

namespace galay::kernel {
struct IoEngineTestAccess {
    static void* slot_ptr(IoEngine& engine, poller::PollReqToken tok) {
        return poller::PollerTestAccess::slot_ptr(engine.m_poller, tok);
    }
    static bool slot_active(IoEngine& engine, poller::PollReqToken tok) {
        return poller::PollerTestAccess::slot_active(engine.m_poller, tok);
    }
    static bool slot_persistent(IoEngine& engine, poller::PollReqToken tok) {
        return poller::PollerTestAccess::slot_persistent(engine.m_poller, tok);
    }
    static void advance_read_gen(IoEngine& engine, int fd) {
        poller::PollerTestAccess::advance_read_gen(engine.m_poller, fd);
    }
    static void deliver(IoEngine& engine, void* slot_ptr, int result, unsigned flags) {
        poller::PollerTestAccess::deliver_cqe(
            engine.m_poller, slot_ptr, result, flags,
            [&](const poller::PollEvent& ev) noexcept { engine.dispatch_uring_event(ev); });
    }
    static unsigned fill_submission_queue(IoEngine& engine) {
        return poller::PollerTestAccess::fill_submission_queue(engine.m_poller);
    }
    static void generation(IoEngine& engine, uint32_t generation) {
        engine.m_next_accept_generation = generation;
    }
};
}  // namespace galay::kernel

namespace {
unsigned failures = 0;
bool check(bool value, const char* contract) {
    if (!value) { ++failures; std::cerr << "[T191] FAIL " << contract << '\n'; }
    return value;
}
class Fd final {
public:
    explicit Fd(int fd = -1) noexcept : m_fd(fd) {}
    Fd(Fd&& other) noexcept : m_fd(other.release()) {}
    Fd& operator=(Fd&&) = delete;
    ~Fd() { if (m_fd >= 0) { check(::close(m_fd) == 0, "driver fd cleanup"); } }
    int get() const noexcept { return m_fd; }
    int release() noexcept { return std::exchange(m_fd, -1); }
private:
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int m_fd;
};
bool closed(int fd) { errno = 0; return ::fcntl(fd, F_GETFD) == -1 && errno == EBADF; }
using OwnerScheduler = IOUringSchedulerT<IOSchedulerConfig<
    GALAY_SCHEDULER_MAX_EVENTS, GALAY_SCHEDULER_BATCH_SIZE, 32>>;
class Owner final : public OwnerScheduler {
public:
    bool initialize() {
        if (!m_io_engine.start() || !m_worker.reopen_resume_admission()) { return false; }
        m_threadId = std::this_thread::get_id();
        return true;
    }
    IoEngine& engine() { return m_io_engine; }
    void tick() { m_timer_manager.tick(); }
    void poll_once() { m_io_engine.poll(1'000'000, m_wake_coordinator); }
    size_t dispatch() {
        size_t count = 0;
        for (unsigned pass = 0; pass != 8 && m_core.has_pending_work(); ++pass) {
            const auto ran = m_core.run_ready_pass(
                [this, &count](TaskRef& task) { ++count; resume(task); },
                [this](size_t n) { m_wake_coordinator.on_remote_collected(n); });
            if (ran == 0) { break; }
        }
        return count;
    }
};
struct Probe {
    detail::ResumeTokenHeader header;
    Owner* owner;
    void* context = nullptr;
    void (*callback)(void*) noexcept = nullptr;
    unsigned wakes = 0;
};
Waker waker(Probe& probe) {
    static const detail::ResumeTokenHooks hooks{
        .owner_scheduler = [](void* p) noexcept -> Scheduler* { return static_cast<Probe*>(p)->owner; },
        .request_resume = [](void* p) noexcept {
            auto& probe = *static_cast<Probe*>(p);
            ++probe.wakes;
            if (probe.callback) { probe.callback(probe.context); }
            return true;
        },
    };
    probe.header.hooks = &hooks;
    return Waker(detail::ResumeToken::from_non_owning_c_coroutine(&probe));
}
void drained(const AcceptAwaitable& op, const IOController& controller) {
    check(controller.m_awaitable[IOController::READ] == nullptr && op.m_controller == nullptr &&
          op.m_registration_owner == nullptr, "slot and controller borrow detached");
    check(op.m_operation->state().physical_reference_count() == 0 &&
          op.m_operation->state().phase() == OperationPhase::kResumeIssued,
          "frame refs drained before resume issued");
    check(!op.m_timer || op.m_timer->cancelled(), "timer detached before resume");
}
enum class Event { Ready, Timeout, Close };
void ordering(Event first, Event second) {
    const auto before = failures;
    Fd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    Owner owner;
    if (!check(listener.get() >= 0 && owner.initialize(), "ordering setup")) { return; }
    auto controller = std::make_unique<IOController>(GHandle{listener.get()});
    auto op = AcceptAwaitable(controller.get(), nullptr).timeout(1h);
    Probe probe{{}, &owner};
    if (!check(op.suspend(waker(probe)), "ordering parked")) { return; }
    auto timer = op.m_timer;
    const auto token = controller->m_accept_multishot_token;
    void* slot = IoEngineTestAccess::slot_ptr(owner.engine(), token);
    int accepted = -1;
    const auto deliver = [&](Event event) {
        if (event == Event::Ready) {
            accepted = ::dup(listener.get());
            if (check(accepted >= 0, "ordering accepted fd")) {
                IoEngineTestAccess::deliver(owner.engine(), slot, accepted, IORING_CQE_F_MORE);
            }
        } else if (event == Event::Timeout) { timer->handle_timeout(); }
        else { check(owner.add_close(controller.get()) == 0, "ordering close"); }
    };
    deliver(first);
    drained(op, *controller);
    check(probe.wakes == 1 && IoEngineTestAccess::slot_active(owner.engine(), token) &&
          IoEngineTestAccess::slot_persistent(owner.engine(), token),
          "one logical wake precedes original terminal");
    deliver(second);
    check(probe.wakes == 1, "loser cannot issue second resume");
    controller.reset();
    const auto result = op.await_resume();
    if (first == Event::Ready) {
        check(result && result->fd == accepted && !closed(accepted), "ready result survives controller destruction");
        if (result) { check(::close(result->fd) == 0, "consumed result cleanup"); }
    } else {
        check(!result && IOError::contains(result.error().code(),
              first == Event::Timeout ? kTimeout : kClosed), "first error remains selected");
        if (accepted >= 0) { check(closed(accepted), "losing success cached or stale fd reclaimed"); }
    }
    timer->handle_timeout();
    IoEngineTestAccess::deliver(owner.engine(), nullptr, 0, 0);
    check(IoEngineTestAccess::slot_active(owner.engine(), token) &&
          IoEngineTestAccess::slot_persistent(owner.engine(), token),
          "cancel ack is not original terminal");
    IoEngineTestAccess::deliver(owner.engine(), slot, -ECANCELED, 0);
    check(!IoEngineTestAccess::slot_active(owner.engine(), token) && probe.wakes == 1,
          "terminal recycle independent of logical resume");
    std::cout << "T191 ordering=" << static_cast<int>(first) << ',' << static_cast<int>(second)
              << " failures=" << failures-before << '\n';
}
void stale_entrypoints() {
    Fd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    Owner owner;
    if (!check(listener.get() >= 0 && owner.initialize(), "stale setup")) { return; }
    IOController controller(GHandle{listener.get()});
    auto first = AcceptAwaitable(&controller, nullptr).timeout(1h);
    Probe first_probe{{}, &owner};
    if (!check(first.suspend(waker(first_probe)), "stale first parked")) { return; }
    const auto old_key = first.m_operation->state().key();
    auto timer = first.m_timer;
    const auto old_tok = controller.m_accept_multishot_token;
    void* old_slot = IoEngineTestAccess::slot_ptr(owner.engine(), old_tok);
    timer->handle_timeout();
    check(first_probe.wakes == 1 && IoEngineTestAccess::slot_persistent(owner.engine(), old_tok),
          "timeout retains stream");
    const int cached = ::dup(listener.get());
    if (!check(cached >= 0, "timeout cache fd")) { return; }
    IoEngineTestAccess::deliver(owner.engine(), old_slot, cached, IORING_CQE_F_MORE);
    Probe cached_probe{{}, &owner};
    AcceptAwaitable consume(&controller, nullptr);
    check(!consume.suspend(waker(cached_probe)), "post-timeout cache consumed synchronously");
    const auto cached_result = consume.await_resume();
    check(cached_result && cached_result->fd == cached && cached_probe.wakes == 0,
          "resource cache ownership transferred");
    if (cached_result) { check(::close(cached_result->fd) == 0, "cache cleanup"); }
    controller.invalidate_sqe_requests();
    IoEngineTestAccess::advance_read_gen(owner.engine(), listener.get());
    auto next = AcceptAwaitable(&controller, nullptr).timeout(1h);
    Probe next_probe{{}, &owner};
    if (!check(next.suspend(waker(next_probe)), "new epoch parked")) { return; }
    const auto cur_tok = controller.m_accept_multishot_token;
    void* cur_slot = IoEngineTestAccess::slot_ptr(owner.engine(), cur_tok);
    check(cur_slot != old_slot && next.m_operation->state().key() != old_key,
          "new request and operation identities");
    timer->handle_timeout();
    const int late = ::dup(listener.get());
    if (!check(late >= 0, "stale fd")) { return; }
    IoEngineTestAccess::deliver(owner.engine(), old_slot, late, IORING_CQE_F_MORE);
    check(closed(late) && next_probe.wakes == 0 && !next.m_operation->state().completion_reason(),
          "old timer and request cannot touch new operation");
    IoEngineTestAccess::deliver(owner.engine(), old_slot, -ECANCELED, 0);
    check(!IoEngineTestAccess::slot_active(owner.engine(), old_tok) &&
          IoEngineTestAccess::slot_active(owner.engine(), cur_tok) &&
          IoEngineTestAccess::slot_persistent(owner.engine(), cur_tok),
          "old terminal leaves current request alive");
    next.m_timer->handle_timeout();
    drained(next, controller);
    controller.invalidate_sqe_requests();
    IoEngineTestAccess::advance_read_gen(owner.engine(), listener.get());
    IoEngineTestAccess::deliver(owner.engine(), cur_slot, -ECANCELED, 0);
    check(next_probe.wakes == 1, "new operation finishes once");
}
void submission_boundaries() {
    Fd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    Owner owner;
    if (!check(listener.get() >= 0 && owner.initialize(), "submission setup")) { return; }
    IOController controller(GHandle{listener.get()});
    Probe probe{{}, &owner};
    auto expired = AcceptAwaitable(&controller, nullptr).timeout(0ms);
    check(!expired.suspend(waker(probe)) && probe.wakes == 0, "expired push never resumes during suspend");
    const auto expired_result = expired.await_resume();
    check(!expired_result && IOError::contains(expired_result.error().code(), kTimeout), "expired push selects timeout");
    drained(expired, controller);
    const auto tok = controller.m_accept_multishot_token;
    void* slot = IoEngineTestAccess::slot_ptr(owner.engine(), tok);
    controller.invalidate_sqe_requests();
    IoEngineTestAccess::advance_read_gen(owner.engine(), listener.get());
    IoEngineTestAccess::deliver(owner.engine(), slot, -ECANCELED, 0);
    check(IoEngineTestAccess::fill_submission_queue(owner.engine()) > 0, "fill SQ deterministically");
    auto rejected = AcceptAwaitable(&controller, nullptr).timeout(1h);
    check(!rejected.suspend(waker(probe)) && probe.wakes == 0, "SQ exhaustion completes synchronously");
    drained(rejected, controller);
    rejected.m_timer->handle_timeout();
    check(owner.add_close(&controller) == 0, "close after failed submission");
    const int closed_listener = listener.release();
    const auto close_deadline = std::chrono::steady_clock::now() + 1s;
    while (!closed(closed_listener) && std::chrono::steady_clock::now() < close_deadline) {
        owner.poll_once();
    }
    check(closed(closed_listener), "submission failure close ownership");
    const auto rejected_result = rejected.await_resume();
    check(!rejected_result && IOError::contains(rejected_result.error().code(), kAcceptFailed) &&
          (rejected_result.error().code() >> 32) == EAGAIN, "SQ error preserved across timeout and close");
}
void real_timer() {
    Fd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    Owner owner;
    if (!check(listener.get() >= 0 && owner.initialize(), "real timer setup")) { return; }
    IOController controller(GHandle{listener.get()});
    Probe probe{{}, &owner};
    auto op = AcceptAwaitable(&controller, nullptr).timeout(1ms);
    if (!check(op.suspend(waker(probe)), "positive timer parked")) { return; }
    const auto tok = controller.m_accept_multishot_token;
    void* slot = IoEngineTestAccess::slot_ptr(owner.engine(), tok);
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (probe.wakes == 0 && std::chrono::steady_clock::now() < deadline) {
        owner.tick();
        std::this_thread::yield();
    }
    check(probe.wakes == 1, "real wheel dispatches positive timeout");
    drained(op, controller);
    const auto result = op.await_resume();
    check(!result && IOError::contains(result.error().code(), kTimeout), "real wheel typed timeout");
    controller.invalidate_sqe_requests();
    IoEngineTestAccess::advance_read_gen(owner.engine(), listener.get());
    IoEngineTestAccess::deliver(owner.engine(), slot, -ECANCELED, 0);
}
void stop_admission() {
    Fd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    Fd next_listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    Owner owner;
    if (!check(listener.get() >= 0 && next_listener.get() >= 0 && owner.initialize(), "stop setup")) { return; }
    IOController controller(GHandle{listener.get()});
    IOController next_controller(GHandle{next_listener.get()});
    Probe probe{{}, &owner};
    auto op = AcceptAwaitable(&controller, nullptr).timeout(1h);
    if (!check(op.suspend(waker(probe)), "stop parked")) { return; }
    const auto old_tok = controller.m_accept_multishot_token;
    void* old_slot = IoEngineTestAccess::slot_ptr(owner.engine(), old_tok);
    owner.engine().stop_accepts();
    drained(op, controller);
    check(probe.wakes == 1 && op.m_operation->state().completion_reason() == CompletionReason::kRuntimeStopped,
          "owner stop selects typed runtime result");
    Probe next_probe{{}, &owner};
    AcceptAwaitable rejected(&next_controller, nullptr);
    check(!rejected.suspend(waker(next_probe)), "stopped owner rejects new frame");
    const auto rejected_result = rejected.await_resume();
    check(!rejected_result && IOError::contains(rejected_result.error().code(), kClosed), "stopped owner returns closed");
    IoEngineTestAccess::deliver(owner.engine(), old_slot, -ECANCELED, 0);
    check(owner.engine().start().has_value(), "explicit owner restart");
    auto restarted = AcceptAwaitable(&next_controller, nullptr).timeout(1h);
    if (!check(restarted.suspend(waker(next_probe)), "restart reopens accept admission")) { return; }
    const auto next_tok = next_controller.m_accept_multishot_token;
    void* next_slot = IoEngineTestAccess::slot_ptr(owner.engine(), next_tok);
    restarted.m_timer->handle_timeout();
    drained(restarted, next_controller);
    next_controller.invalidate_sqe_requests();
    IoEngineTestAccess::advance_read_gen(owner.engine(), next_listener.get());
    IoEngineTestAccess::deliver(owner.engine(), next_slot, -ECANCELED, 0);
}
void terminal_submission_failure(int completion) {
    Fd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    Owner owner;
    if (!check(listener.get() >= 0 && owner.initialize(), "terminal submission setup")) { return; }
    auto controller = std::make_unique<IOController>(GHandle{listener.get()});
    Probe probe{{}, &owner};
    auto op = AcceptAwaitable(controller.get(), nullptr).timeout(1h);
    if (!check(op.suspend(waker(probe)), "terminal submission parked")) { return; }
    const auto tok = controller->m_accept_multishot_token;
    void* slot = IoEngineTestAccess::slot_ptr(owner.engine(), tok);
    check(IoEngineTestAccess::fill_submission_queue(owner.engine()) > 0, "fill SQ before terminal");
    const int ready = completion == 0 ? ::dup(listener.get()) : completion;
    if (completion == 0 && !check(ready >= 0, "terminal ready fd")) { return; }
    IoEngineTestAccess::deliver(owner.engine(), slot, ready, 0);
    drained(op, *controller);
    check(!IoEngineTestAccess::slot_active(owner.engine(), tok) &&
          !controller->m_accept_multishot_armed && probe.wakes == 1,
          "terminal rearm failure still completes once");
    op.m_timer->handle_timeout();
    controller.reset();
    const auto result = op.await_resume();
    if (completion == 0) {
        check(result && result->fd == ready, "rearm failure cannot overwrite terminal success");
        if (result) { check(::close(result->fd) == 0, "terminal result cleanup"); }
    } else {
        check(!result && IOError::contains(result.error().code(), kAcceptFailed) &&
              (result.error().code() >> 32) == static_cast<unsigned>(completion == -EINTR ? EAGAIN : -completion),
              "original error or rearm failure keeps original errno");
    }
}
void peer_failure() {
    Fd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    Owner owner;
    if (!check(listener.get() >= 0 && owner.initialize(), "peer failure setup")) { return; }
    IOController controller(GHandle{listener.get()});
    Host peer;
    Probe probe{{}, &owner};
    AcceptAwaitable op(&controller, &peer);
    if (!check(op.suspend(waker(probe)), "peer failure parked")) { return; }
    const auto tok = controller.m_accept_multishot_token;
    void* slot = IoEngineTestAccess::slot_ptr(owner.engine(), tok);
    const int unconnected = ::dup(listener.get());
    if (!check(unconnected >= 0, "unconnected accepted fd")) { return; }
    IoEngineTestAccess::deliver(owner.engine(), slot, unconnected, IORING_CQE_F_MORE);
    const auto result = op.await_resume();
    check(!result && (result.error().code() >> 32) == ENOTCONN && closed(unconnected),
          "peer lookup failure retains errno and reclaims owned fd");
    controller.invalidate_sqe_requests();
    IoEngineTestAccess::advance_read_gen(owner.engine(), listener.get());
    IoEngineTestAccess::deliver(owner.engine(), slot, -ECANCELED, 0);
}
void admission_boundaries() {
    Fd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    Owner owner;
    if (!check(listener.get() >= 0 && owner.initialize(), "admission setup")) { return; }
    auto controller = std::make_unique<IOController>(GHandle{listener.get()});
    Probe probe{{}, &owner};
    auto op = AcceptAwaitable(controller.get(), nullptr).timeout(1h);
    if (!check(op.suspend(waker(probe)), "original parked")) { return; }
    Probe other_probe{{}, &owner};
    AcceptAwaitable duplicate(controller.get(), nullptr);
    check(!duplicate.suspend(waker(other_probe)), "duplicate rejected");
    const auto rejected = duplicate.await_resume();
    check(!rejected && (rejected.error().code() >> 32) == EBUSY && other_probe.wakes == 0 &&
          controller->m_awaitable[IOController::READ] == &op, "duplicate does not detach original");
    auto* stable_controller = controller.get();
    const auto tok = controller->m_accept_multishot_token;
    void* slot = IoEngineTestAccess::slot_ptr(owner.engine(), tok);
    void** owner_slot = controller->m_registration_owner_slot;
    const auto key = op.m_operation->state().key();
    auto moved = std::move(controller);
    check(!controller && moved.get() == stable_controller && op.m_controller == stable_controller &&
          op.m_registration_owner == owner_slot && owner_slot != nullptr &&
          *owner_slot == stable_controller &&
          moved->m_accept_multishot_token == tok && op.m_operation->state().key() == key,
          "parked owner transfer preserves controller, request and operation identities");
    op.m_timer->handle_timeout();
    drained(op, *moved);
    moved.reset();
    IoEngineTestAccess::deliver(owner.engine(), slot, -ECANCELED, 0);
    const auto result = op.await_resume();
    check(!result && IOError::contains(result.error().code(), kTimeout) && probe.wakes == 1,
          "transferred then freed controller is not borrowed by resume");
    AcceptAwaitable null_controller(nullptr, nullptr);
    check(!null_controller.suspend(waker(other_probe)), "null controller completes synchronously");
    const auto null_result = null_controller.await_resume();
    check(!null_result && IOError::contains(null_result.error().code(), kClosed), "null controller typed error");
    IOController valid(GHandle{listener.get()});
    IoEngineTestAccess::generation(owner.engine(), UINT32_MAX);
    auto last = AcceptAwaitable(&valid, nullptr).timeout(0ms);
    check(!last.suspend(waker(other_probe)), "last key consumed synchronously");
    AcceptAwaitable overflow(&valid, nullptr);
    check(!overflow.suspend(waker(other_probe)), "key overflow rejected");
    const auto overflow_result = overflow.await_resume();
    check(!overflow_result && (overflow_result.error().code() >> 32) == EOVERFLOW,
          "key overflow does not publish duplicate identity");
}
struct FrameTrace {
    AcceptAwaitable* op = nullptr;
    std::shared_ptr<AcceptTimeoutTimer> timer;
    std::optional<std::expected<GHandle, IOError>> result;
    unsigned resumes = 0;
    unsigned destroys = 0;
};
Task<void> accept_frame(IOController* controller, FrameTrace& trace) {
    struct Scope { FrameTrace& trace; ~Scope() { ++trace.destroys; } } scope{trace};
    auto op = AcceptAwaitable(controller, nullptr).timeout(1h);
    op.ensure_timer();
    trace.op = &op;
    trace.timer = op.m_timer;
    trace.result.emplace(co_await op);
    trace.op = nullptr;
    ++trace.resumes;
}
void frame_boundary(Event event) {
    Fd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    Owner owner;
    if (!check(listener.get() >= 0 && owner.initialize(), "frame setup")) { return; }
    auto controller = std::make_unique<IOController>(GHandle{listener.get()});
    FrameTrace trace;
    auto task = accept_frame(controller.get(), trace);
    TaskRef keeper = detail::TaskAccess::task_ref(task);
    if (!check(schedule_task(owner, std::move(task)) && owner.dispatch() == 1 && trace.op,
               "real coroutine registered")) { return; }
    const auto tok = controller->m_accept_multishot_token;
    void* slot = IoEngineTestAccess::slot_ptr(owner.engine(), tok);
    if (event == Event::Ready) {
        const int accepted = ::dup(listener.get());
        if (!check(accepted >= 0, "frame fd")) { return; }
        IoEngineTestAccess::deliver(owner.engine(), slot, accepted, IORING_CQE_F_MORE);
    } else if (event == Event::Timeout) { trace.timer->handle_timeout(); }
    else { check(owner.add_close(controller.get()) == 0, "frame close"); }
    drained(*trace.op, *controller);
    controller.reset();
    check(owner.dispatch() == 1 && trace.resumes == 1 && trace.destroys == 1 &&
          keeper.state()->m_handle == nullptr, "one resume and completed coroutine frame destruction");
    if (check(trace.result.has_value(), "real coroutine result")) {
        if (event == Event::Ready) {
            check(trace.result->has_value(), "frame success survives destroyed controller");
            if (*trace.result) { check(::close(trace.result->value().fd) == 0, "frame result cleanup"); }
        } else {
            check(!*trace.result && IOError::contains(trace.result->error().code(),
                  event == Event::Timeout ? kTimeout : kClosed), "frame typed error");
        }
    }
    trace.timer->handle_timeout();
    IoEngineTestAccess::deliver(owner.engine(), slot, -ECANCELED, 0);
    check(owner.dispatch() == 0 && !IoEngineTestAccess::slot_active(owner.engine(), tok),
          "late sources cannot resume destroyed frame");
}
void inline_destruction(Event event, bool more, bool consume) {
    Fd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    Owner owner;
    if (!check(listener.get() >= 0 && owner.initialize(), "inline setup")) { return; }
    auto controller = std::make_unique<IOController>(GHandle{listener.get()});
    auto op = std::make_unique<AcceptAwaitable>(AcceptAwaitable(controller.get(), nullptr).timeout(1h));
    Probe probe{{}, &owner};
    struct Context {
        std::unique_ptr<IOController>& controller;
        std::unique_ptr<AcceptAwaitable>& op;
        bool consume;
    } context{controller, op, consume};
    probe.context = &context;
    probe.callback = [](void* p) noexcept {
        auto& ctx = *static_cast<Context*>(p);
        drained(*ctx.op, *ctx.controller);
        auto* stable_controller = ctx.controller.get();
        auto* stable_op = ctx.op.get();
        auto* stable_completion = &*ctx.op->m_operation;
        auto owned_op = std::move(ctx.op);
        auto owned_controller = std::move(ctx.controller);
        check(!ctx.controller && !ctx.op && owned_controller.get() == stable_controller &&
              owned_op.get() == stable_op && &*owned_op->m_operation == stable_completion,
              "inline owner transfers preserve published addresses");
        if (ctx.consume) {
            const auto result = owned_op->await_resume();
            if (result) { check(::close(result->fd) == 0, "inline consumed fd"); }
        }
        owned_op.reset();
    };
    if (!check(op->suspend(waker(probe)), "inline parked")) { return; }
    auto timer = op->m_timer;
    const auto tok = controller->m_accept_multishot_token;
    void* slot = IoEngineTestAccess::slot_ptr(owner.engine(), tok);
    int accepted = -1;
    if (event == Event::Ready) {
        accepted = ::dup(listener.get());
        if (!check(accepted >= 0, "inline fd")) { return; }
        IoEngineTestAccess::deliver(owner.engine(), slot, accepted, more ? IORING_CQE_F_MORE : 0);
    } else if (event == Event::Timeout) { timer->handle_timeout(); }
    else { check(owner.add_close(controller.get()) == 0, "inline close"); }
    check(!controller && !op && probe.wakes == 1, "inline callback releases both owners");
    if (accepted >= 0) { check(closed(accepted), "inline consumed or abandoned success reclaimed"); }
    timer->handle_timeout();
    if (event != Event::Ready || more) {
        check(IoEngineTestAccess::slot_active(owner.engine(), tok) &&
              IoEngineTestAccess::slot_persistent(owner.engine(), tok),
              "inline callback preserves original MORE request");
        IoEngineTestAccess::deliver(owner.engine(), slot, -ECANCELED, 0);
    }
    check(!IoEngineTestAccess::slot_active(owner.engine(), tok) && probe.wakes == 1,
          "inline original terminal reclaim");
}
}
#endif
int main() {
#ifdef USE_IOURING
    for (auto first : {Event::Ready, Event::Timeout, Event::Close}) {
        for (auto second : {Event::Ready, Event::Timeout, Event::Close}) {
            if (first != second) { ordering(first, second); }
        }
        frame_boundary(first);
        inline_destruction(first, true, false);
    }
    inline_destruction(Event::Ready, false, false);
    inline_destruction(Event::Ready, true, true);
    stale_entrypoints();
    submission_boundaries();
    stop_admission();
    real_timer();
    terminal_submission_failure(0);
    terminal_submission_failure(-EBADF);
    terminal_submission_failure(-EINTR);
    peer_failure();
    admission_boundaries();
    std::cout << "T191 backend=io_uring failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
#else
    std::cout << "T191 SKIP (requires io_uring)\n";
    return 77;
#endif
}
