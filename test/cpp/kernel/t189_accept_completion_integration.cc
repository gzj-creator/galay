/**
 * @file t189_accept_completion_integration.cc
 * @brief accept ready/close/timeout 的 owner-thread 确定性集成门禁。
 *
 * 手动驱动真实 EpollScheduler，注册完成后才注入候选事件；不启动 worker，
 * 不用 sleep 推测挂起。默认保留 controller 到恢复后，以便一次报告全部合约
 * 失败；--release-controller 则在完成派发后立即释放它，供 ASan 验证 UAF。
 * 同一测试在旧路径失败，迁移后必须通过，不能用 WILL_FAIL 掩盖门禁。
 */
#include <galay/cpp/galay-kernel/core/awaitable.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <iostream>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

#ifdef USE_EPOLL
#include <galay/cpp/galay-kernel/core/epoll_scheduler.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

using namespace galay::kernel;
using namespace std::chrono_literals;

static_assert(!std::is_move_constructible_v<IOController>);
static_assert(!std::is_move_assignable_v<IOController>);

namespace galay::poller {
struct PollerTestAccess {
    static epoll_event event(EpollPoller& poller, int fd) {
        epoll_event result{};
        result.events = EPOLLIN;
        auto* entry = poller.find_entry(fd);
        result.data.u64 = entry != nullptr
            ? EpollPoller::encode_event_token(fd, entry->generation)
            : 0;
        return result;
    }
    static uint32_t registered_epoll_events(const EpollPoller& poller, int fd) {
        const auto* entry = poller.find_entry(fd);
        if (entry == nullptr || (entry->reg_bits & EpollPoller::kRegBitRegistered) == 0) {
            return 0;
        }
        uint32_t ev = 0;
        if (entry->reg_bits & EpollPoller::kRegBitRead) ev |= EPOLLIN;
        if (entry->reg_bits & EpollPoller::kRegBitWrite) ev |= EPOLLOUT;
        if (entry->reg_bits & EpollPoller::kRegBitEdge) ev |= EPOLLET;
        return ev;
    }
    template <typename Visitor>
    static void deliver(EpollPoller& poller, epoll_event ev, Visitor&& on_event) {
        PollWaitResult res{};
        poller.dispatch_raw_event(ev, std::forward<Visitor>(on_event), res);
    }
};
}  // namespace galay::poller

namespace galay::kernel {
struct IoEngineTestAccess {
    static epoll_event event(IoEngine& engine, int fd) {
        return poller::PollerTestAccess::event(engine.m_poller, fd);
    }
    static void deliver(IoEngine& engine, epoll_event ev) {
        poller::PollerTestAccess::deliver(engine.m_poller, ev, [&](const poller::PollEvent& pev) noexcept {
            engine.dispatch_readiness_event(pev);
        });
    }
    static uint32_t registered_epoll_events(const IoEngine& engine, int fd) {
        return poller::PollerTestAccess::registered_epoll_events(engine.m_poller, fd);
    }
    static void generation(IoEngine& engine, uint32_t value) {
        engine.m_next_accept_generation = value;
    }
};
}

namespace {

using AcceptResult = std::expected<GHandle, IOError>;

/** Synchronous test owner; the production queue and reactor remain unchanged. */
class ManualScheduler final : public EpollScheduler {
public:
    bool initialize() {
        const auto started = m_io_engine.start();
        if (!started || !m_worker.reopen_resume_admission()) {
            return false;
        }
        m_threadId = std::this_thread::get_id();
        return true;
    }

    bool flush() { return m_io_engine.flush_pending_changes() == 0; }
    void stop_accepts() { m_io_engine.stop_accepts(); }

    bool poll_once() {
        m_io_engine.poll(0, m_wake_coordinator);
        return !last_error();
    }
    GHandle poll_handle() const { return m_io_engine.get_poll_handle(); }
    epoll_event event(int fd) { return IoEngineTestAccess::event(m_io_engine, fd); }
    void deliver(epoll_event event) { IoEngineTestAccess::deliver(m_io_engine, event); }
    uint32_t registered_events(int fd) const {
        return IoEngineTestAccess::registered_epoll_events(m_io_engine, fd);
    }
    void generation(uint32_t value) { IoEngineTestAccess::generation(m_io_engine, value); }
    size_t timers() const { return m_timer_manager.size(); }
    void tick() { m_timer_manager.tick(); }

    size_t dispatch() {
        size_t count = 0;
        // Bounded so a broken completion loop reports failure instead of hanging.
        for (unsigned pass = 0; pass != 8 && m_core.has_pending_work(); ++pass) {
            const auto ran = m_core.run_ready_pass(
                [this, &count](TaskRef& task) { ++count; resume(task); },
                [this](size_t drained) { m_wake_coordinator.on_remote_collected(drained); });
            if (ran == 0) {
                break;
            }
        }
        return count;
    }
};

/** Owns only descriptors created by the synchronous test driver. */
class TestFd final {
public:
    explicit TestFd(int fd = -1) noexcept : m_fd(fd) {}
    TestFd(TestFd&& other) noexcept : m_fd(std::exchange(other.m_fd, -1)) {}
    TestFd& operator=(TestFd&&) = delete;
    ~TestFd() {
        if (!close()) {
            std::cerr << "[T189] descriptor cleanup failed, errno=" << errno << '\n';
        }
    }
    int get() const noexcept { return m_fd; }
    int release() noexcept { return std::exchange(m_fd, -1); }
    bool close() noexcept {
        const int fd = release();
        return fd < 0 || ::close(fd) == 0;
    }
private:
    TestFd(const TestFd&) = delete;
    TestFd& operator=(const TestFd&) = delete;
    int m_fd;
};

struct Trace {
    AcceptAwaitable* awaitable = nullptr; // Valid only while the task is suspended.
    std::shared_ptr<AcceptTimeoutTimer> timer; // Pins the detached timer through a late callback.
    Host peer;
    std::optional<AcceptResult> result;
    unsigned resumes = 0;
    unsigned scope_destroys = 0;
    bool null_peer = false;
};

/** Combined with TaskState::m_handle == nullptr to observe frame completion. */
class FrameProbe final {
public:
    explicit FrameProbe(Trace& trace) noexcept : m_trace(trace) {}
    ~FrameProbe() { ++m_trace.scope_destroys; }
    FrameProbe(FrameProbe&&) = delete;
    FrameProbe& operator=(FrameProbe&&) = delete;
private:
    FrameProbe(const FrameProbe&) = delete;
    FrameProbe& operator=(const FrameProbe&) = delete;
    Trace& m_trace;
};

Task<void> accept_once(IOController* controller, Trace* trace, bool timed) {
    FrameProbe frame(*trace);
    if (timed) {
        auto awaitable = AcceptAwaitable(controller, trace->null_peer ? nullptr : &trace->peer).timeout(1h);
        awaitable.ensure_timer();
        trace->awaitable = &awaitable;
        trace->timer = awaitable.m_timer;
        trace->result.emplace(co_await awaitable);
    } else {
        AcceptAwaitable awaitable(controller, trace->null_peer ? nullptr : &trace->peer);
        trace->awaitable = &awaitable;
        trace->result.emplace(co_await awaitable);
    }
    trace->awaitable = nullptr;
    ++trace->resumes;
}

enum class Event { kReady, kClose, kTimeout };
struct Scenario {
    std::string_view name;
    Event first;
    Event second;
    bool success;
    IOErrorCode error;
};

constexpr std::array kScenarios{
    Scenario{"ready-close", Event::kReady, Event::kClose, true, kNotReady},
    Scenario{"close-ready", Event::kClose, Event::kReady, false, kClosed},
    Scenario{"timeout-close", Event::kTimeout, Event::kClose, false, kTimeout},
    Scenario{"close-timeout", Event::kClose, Event::kTimeout, false, kClosed},
    Scenario{"timeout-ready", Event::kTimeout, Event::kReady, false, kTimeout},
    Scenario{"ready-timeout", Event::kReady, Event::kTimeout, true, kNotReady},
};

bool connect_client(int fd, const sockaddr_in& address) {
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
        return true;
    }
    if (errno != EINPROGRESS) {
        return false;
    }
    // This is a bounded synchronous setup barrier, outside any Task call chain.
    pollfd event{fd, POLLOUT, 0};
    int ready;
    do { ready = ::poll(&event, 1, 1000); } while (ready < 0 && errno == EINTR);
    int error = 0;
    socklen_t size = sizeof(error);
    return ready == 1 && (event.revents & POLLOUT) != 0 &&
           ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0;
}

bool run_scenario(const Scenario& scenario, bool release_controller) {
    bool ok = true;
    const auto check = [&](bool value, std::string_view contract) {
        if (!value) {
            std::cerr << "[T189] " << scenario.name << ": " << contract << '\n';
            ok = false;
        }
        return value;
    };

    TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    if (!check(listener.get() >= 0 &&
               ::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
               ::listen(listener.get(), 16) == 0 &&
               ::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &length) == 0,
               "listener setup")) {
        return false;
    }

    ManualScheduler scheduler;
    if (!check(scheduler.initialize(), "manual owner initialization")) {
        return false;
    }
    auto controller = std::make_unique<IOController>(GHandle{.fd = listener.get()});
    Trace trace;
    const bool timed = scenario.first == Event::kTimeout || scenario.second == Event::kTimeout;
    auto task = accept_once(controller.get(), &trace, timed);
    TaskRef keeper = detail::TaskAccess::task_ref(task);
    if (!check(schedule_task(scheduler, std::move(task)), "task submission") ||
        !check(scheduler.dispatch() == 1 && trace.resumes == 0, "one initial suspension") ||
        !check(scheduler.flush(), "register accept in epoll") ||
        !check(trace.awaitable && controller->m_awaitable[IOController::READ] == trace.awaitable &&
               controller->m_registration_owner_slot && scheduler.registered_events(listener.get()) != 0,
               "accept registration barrier")) {
        return false;
    }

    // The reactor owns this stable slot even after controller is freed. It is
    // intentionally observed, not modified or used as a fake operation counter.
    void** registration = controller->m_registration_owner_slot;
    bool attached = true;
    unsigned observed_detaches = 0;
    const auto observe_detach = [&] {
        const bool now_attached = *registration != nullptr;
        if (attached && !now_attached) {
            ++observed_detaches;
        }
        attached = now_attached;
    };

    TestFd client(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    // For close->ready, queue real TCP readiness before close, but dispatch the
    // reactor only afterwards. This covers kernel-queued readiness, not replay
    // of an already copied epoll batch (that needs an adapter-level key test).
    if (scenario.first == Event::kReady || scenario.second == Event::kReady) {
        if (!check(client.get() >= 0 && connect_client(client.get(), address), "client connect barrier")) {
            return false;
        }
    }

    const auto deliver = [&](Event event) {
        switch (event) {
        case Event::kReady:
            check(scheduler.poll_once(), "ready dispatch");
            break;
        case Event::kClose:
            if (check(scheduler.add_close(controller.get()) == 0, "listener close")) {
                const int transferred = listener.release();
                check(transferred >= 0, "listener fd closed once");
            }
            break;
        case Event::kTimeout:
            trace.timer->handle_timeout(); // Deterministic owner-thread delivery.
            break;
        }
        observe_detach();
    };

    deliver(scenario.first);
    check(trace.resumes == 0 && trace.scope_destroys == 0, "completion must queue, not resume inline");
    check(controller->m_awaitable[IOController::READ] == nullptr && !attached,
          "winner must detach registration before resume admission");
    check(trace.awaitable->m_controller == nullptr, "winner must end the awaiter's controller borrow");
    check(trace.awaitable->m_operation->state().physical_reference_count() == 0 &&
          trace.awaitable->m_operation->state().phase() == OperationPhase::kResumeIssued,
          "physical drain precedes resume admission");
    const auto key = trace.awaitable->m_operation->state().key();
    check(key.is_valid(), "submitted operation has a valid key");
    deliver(scenario.second);
    check(observed_detaches == 1 && !attached, "one observed registration detach; loser cannot reattach");

    if (release_controller) {
        controller.reset(); // ASan must permit the following await_resume.
    }
    const size_t resume_dispatches = scheduler.dispatch();
    check(resume_dispatches == 1 && trace.resumes == 1 && trace.scope_destroys == 1 &&
          keeper.state()->m_handle == nullptr, "exactly one resume and completed frame destruction");
    if (check(trace.result.has_value(), "accept result delivered")) {
        check(scenario.success ? trace.result->has_value()
                               : !*trace.result && IOError::contains(trace.result->error().code(), scenario.error),
              "first completion candidate fixes the result");
        if (*trace.result) {
            TestFd accepted(trace.result->value().fd);
            check(accepted.close(), "accepted fd cleanup");
        }
    }
    if (trace.timer) {
        trace.timer->handle_timeout(); // Late callback after frame destruction.
        trace.timer.reset();
    }
    check(scheduler.poll_once() && scheduler.dispatch() == 0, "late events cannot resume the task again");
    check(trace.resumes == 1 && trace.scope_destroys == 1, "late events cannot destroy the frame again");
    check(client.close() && listener.close(), "driver descriptor cleanup");
    std::cout << "T189 " << scenario.name << (ok ? " PASS" : " FAIL")
              << " resumes=" << trace.resumes << " frame_scopes=" << trace.scope_destroys
              << " observed_detaches=" << observed_detaches << '\n';
    return ok;
}

bool run_boundaries() {
    ManualScheduler scheduler;
    if (!scheduler.initialize()) { return false; }
    TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    if (listener.get() < 0 ||
        ::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listener.get(), 16) != 0 ||
        ::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return false;
    }
    auto controller = std::make_unique<IOController>(GHandle{.fd = listener.get()});
    Trace first;
    auto first_task = accept_once(controller.get(), &first, true);
    if (!schedule_task(scheduler, std::move(first_task)) || scheduler.dispatch() != 1 || !scheduler.flush()) {
        return false;
    }
    const auto first_key = first.awaitable->m_operation->state().key();
    const auto old_event = scheduler.event(listener.get());
    Trace duplicate;
    if (!schedule_task(scheduler, accept_once(controller.get(), &duplicate, false)) ||
        scheduler.dispatch() != 1 || !duplicate.result || *duplicate.result ||
        !IOError::contains(duplicate.result->error().code(), kNotReady) ||
        controller->m_awaitable[IOController::READ] != first.awaitable) {
        return false;
    }
    first.timer->handle_timeout();
    if (scheduler.dispatch() != 1 || first.resumes != 1) { return false; }
    Trace next;
    if (!schedule_task(scheduler, accept_once(controller.get(), &next, false)) ||
        scheduler.dispatch() != 1 || !scheduler.flush()) { return false; }
    const auto next_key = next.awaitable->m_operation->state().key();
    TestFd next_client(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!connect_client(next_client.get(), address)) { return false; }
    first.timer->handle_timeout(); // 旧 timer 不能取消同资源上的新 operation。
    scheduler.deliver(old_event); // 已拷贝的旧 event 不能访问新 operation。
    if (first_key == next_key || next.resumes != 0 || scheduler.dispatch() != 0) { return false; }
    // 只转移拥有者，controller 地址及 pending accept 的注册入口必须保持稳定。
    auto* const stable_controller = controller.get();
    auto* const registration_slot = controller->m_registration_owner_slot;
    auto transferred = std::move(controller);
    if (controller || transferred.get() != stable_controller || registration_slot == nullptr ||
        transferred->m_registration_owner_slot != registration_slot ||
        *registration_slot != transferred.get() ||
        transferred->m_awaitable[IOController::READ] != next.awaitable) {
        return false;
    }
    if (scheduler.add_close(transferred.get()) != 0) { return false; }
    const int closed_fd = listener.release();
    if (closed_fd < 0) { return false; }
    transferred.reset();
    if (scheduler.dispatch() != 1 || next.resumes != 1 || next.scope_destroys != 1) { return false; }
    scheduler.deliver(old_event); // controller/frame 释放后同一 event 仍可安全丢弃。
    Trace invalid;
    if (!schedule_task(scheduler, accept_once(nullptr, &invalid, false)) || scheduler.dispatch() != 1 ||
        !invalid.result || *invalid.result || !IOError::contains(invalid.result->error().code(), kClosed)) {
        return false;
    }

    // 已排队的连接在 await_suspend 中同步完成；nullptr Host 是公开允许值。
    TestFd immediate_listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    // Force the old numeric fd to refer to a different listener, then replay a
    // copied event while that replacement has a real connection ready.
    if (immediate_listener.get() < 0) { return false; }
    if (immediate_listener.get() != closed_fd) {
        if (::dup3(immediate_listener.get(), closed_fd, O_CLOEXEC) != closed_fd ||
            !immediate_listener.close()) { return false; }
    } else if (immediate_listener.release() != closed_fd) { return false; }
    TestFd reused_listener(closed_fd);
    address.sin_port = 0;
    if (::bind(reused_listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(reused_listener.get(), 16) != 0 ||
        ::getsockname(reused_listener.get(), reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return false;
    }
    TestFd client(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    IOController immediate_controller(GHandle{.fd = reused_listener.get()});
    Trace reused;
    if (!schedule_task(scheduler, accept_once(&immediate_controller, &reused, false)) ||
        scheduler.dispatch() != 1 || !scheduler.flush() || !connect_client(client.get(), address)) { return false; }
    scheduler.deliver(old_event);
    if (scheduler.dispatch() != 0 || reused.resumes != 0) { return false; }
    scheduler.deliver(scheduler.event(closed_fd));
    if (scheduler.dispatch() != 1 || !reused.result || !*reused.result) { return false; }
    TestFd reused_accepted(reused.result->value().fd);
    if (!reused_accepted.close() || !client.close()) { return false; }
    TestFd immediate_client(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    Trace immediate;
    immediate.null_peer = true;
    if (!connect_client(immediate_client.get(), address) ||
        !schedule_task(scheduler, accept_once(&immediate_controller, &immediate, true)) ||
        scheduler.dispatch() != 1 || !immediate.result || !*immediate.result) { return false; }
    TestFd accepted(immediate.result->value().fd);
    immediate.timer->handle_timeout();
    const bool ok = scheduler.dispatch() == 0 && immediate.resumes == 1 &&
        immediate.scope_destroys == 1 && accepted.close();
    std::cout << "T189 duplicate/key-reuse/owner-transfer/fd-reuse/late-timer/invalid/synchronous/null-peer "
              << (ok ? "PASS" : "FAIL") << '\n';
    return ok;
}

bool run_registration_failure() {
    TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (listener.get() < 0 ||
        ::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listener.get(), 16) != 0) { return false; }
    ManualScheduler scheduler;
    if (!scheduler.initialize()) { return false; }
    auto controller = std::make_unique<IOController>(GHandle{.fd = listener.get()});
    Trace trace;
    if (!schedule_task(scheduler, accept_once(controller.get(), &trace, true)) ||
        scheduler.dispatch() != 1 || !trace.awaitable) { return false; }
    // 故意使 deferred EPOLL_CTL_ADD 在 flush 时失败；不能留下永久 pending。
    if (!listener.close() || scheduler.flush()) { return false; }
    controller.reset();
    const bool resumed = scheduler.dispatch() == 1 && trace.resumes == 1 && trace.scope_destroys == 1;
    const bool error = trace.result && !*trace.result &&
        IOError::contains(trace.result->error().code(), kAcceptFailed) &&
        (trace.result->error().code() >> 32) == EBADF;
    if (trace.timer) { trace.timer->handle_timeout(); }
    std::cout << "T189 deferred-registration-failure " << (resumed && error ? "PASS" : "FAIL") << '\n';
    return resumed && error;
}

bool run_mixed_registration_failure() {
    ManualScheduler scheduler;
    if (!scheduler.initialize()) { return false; }
    TestFd failed_fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    TestFd valid_fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    for (const auto* fd : {&failed_fd, &valid_fd}) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (fd->get() < 0 ||
            ::bind(fd->get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(fd->get(), 16) != 0) { return false; }
    }
    IOController failed(GHandle{.fd = failed_fd.get()});
    IOController valid(GHandle{.fd = valid_fd.get()});
    Trace failure;
    Trace pending;
    if (!schedule_task(scheduler, accept_once(&failed, &failure, false)) ||
        scheduler.dispatch() != 1 ||
        !schedule_task(scheduler, accept_once(&valid, &pending, false)) ||
        scheduler.dispatch() != 1 || !failed_fd.close()) { return false; }

    // 删除失败 ADD 后，swap-and-pop 换入同一索引的有效 ADD 仍必须提交。
    // 成功恢复失败 operation 不能把整个 flush 的失败返回值覆盖为成功。
    const bool flush_failed = !scheduler.flush();
    const bool registered = (scheduler.registered_events(valid.m_handle.fd) & EPOLLIN) != 0;
    const bool failed_once = scheduler.dispatch() == 1 && failure.resumes == 1 &&
        failure.scope_destroys == 1 && failure.result && !*failure.result &&
        IOError::contains(failure.result->error().code(), kAcceptFailed) &&
        (failure.result->error().code() >> 32) == EBADF && pending.resumes == 0;

    const bool closed = scheduler.add_close(&valid) == 0;
    const int closed_fd = valid_fd.release();
    const bool drained = scheduler.dispatch() == 1 && pending.resumes == 1 &&
        pending.scope_destroys == 1 && pending.result && !*pending.result &&
        IOError::contains(pending.result->error().code(), kClosed);
    const bool ok = flush_failed && registered && failed_once && closed && closed_fd >= 0 && drained;
    std::cout << "T189 mixed-registration-failure " << (ok ? "PASS" : "FAIL")
              << " flush_failed=" << flush_failed << " registered=" << registered << '\n';
    return ok;
}

bool run_expired_timer_during_submit() {
    ManualScheduler scheduler;
    if (!scheduler.initialize()) { return false; }
    TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (listener.get() < 0 ||
        ::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listener.get(), 16) != 0) { return false; }
    IOController controller(GHandle{.fd = listener.get()});
    struct Probe {
        detail::ResumeTokenHeader header;
        Scheduler* scheduler;
        unsigned resumes = 0;
    } probe{{}, &scheduler};
    static const detail::ResumeTokenHooks hooks{
        .owner_scheduler = [](void* state) noexcept { return static_cast<Probe*>(state)->scheduler; },
        .request_resume = [](void* state) noexcept {
            ++static_cast<Probe*>(state)->resumes;
            return true;
        },
    };
    probe.header.hooks = &hooks;
    auto operation = AcceptAwaitable(&controller, nullptr).timeout(0ms);
    // The real wheel calls an expired timer inline from push(). Publishing a
    // resume while suspend() still owns the operation would permit frame UAF.
    const bool suspended = operation.suspend(
        Waker(detail::ResumeToken::from_non_owning_c_coroutine(&probe)));
    const auto result = operation.await_resume();
    const bool ok = !suspended && probe.resumes == 0 && !result &&
        IOError::contains(result.error().code(), kTimeout) &&
        controller.m_awaitable[IOController::READ] == nullptr &&
        operation.m_operation->state().physical_reference_count() == 0;
    std::cout << "T189 expired-timer-during-submit " << (ok ? "PASS" : "FAIL")
              << " suspended=" << suspended << " resumes=" << probe.resumes << '\n';
    return ok;
}

bool run_reentrant_registration_failure() {
    ManualScheduler scheduler;
    if (!scheduler.initialize()) { return false; }
    auto listener = [] {
        TestFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (fd.get() < 0 || ::bind(fd.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(fd.get(), 16) != 0) { return TestFd{}; }
        return fd;
    };
    auto first_fd = listener();
    auto failed_fd = listener();
    if (first_fd.get() < 0 || failed_fd.get() < 0) { return false; }
    auto first = std::make_unique<IOController>(GHandle{.fd = first_fd.get()});
    IOController failed(GHandle{.fd = failed_fd.get()});
    Trace trace;
    if (!schedule_task(scheduler, accept_once(first.get(), &trace, true)) ||
        scheduler.dispatch() != 1 || !scheduler.flush()) { return false; }
    struct Probe {
        detail::ResumeTokenHeader header;
        ManualScheduler* scheduler;
        std::unique_ptr<IOController>* other;
        unsigned resumes = 0;
        bool closed = false;
    } probe{{}, &scheduler, &first};
    static const detail::ResumeTokenHooks hooks{
        .owner_scheduler = [](void* state) noexcept -> Scheduler* {
            return static_cast<Probe*>(state)->scheduler;
        },
        .request_resume = [](void* state) noexcept {
            auto& probe = *static_cast<Probe*>(state);
            ++probe.resumes;
            probe.closed = probe.scheduler->add_close(probe.other->get()) == 0;
            probe.other->reset(); // Another completion may destroy the resource inline.
            return true;
        },
    };
    probe.header.hooks = &hooks;
    AcceptAwaitable operation(&failed, nullptr);
    if (!operation.suspend(Waker(detail::ResumeToken::from_non_owning_c_coroutine(&probe))) ||
        !failed_fd.close()) { return false; }
    // Detaching the first operation flushes the second operation's failed ADD.
    // Its inline recovery closes and frees the first controller during flush.
    trace.timer->handle_timeout();
    // A non-reentrant detach may leave the unrelated ADD for the next flush.
    if (probe.resumes == 0 && scheduler.flush()) { return false; }
    if (!probe.closed || first || probe.resumes != 1) { return false; }
    const int closed = first_fd.release();
    if (closed < 0) { return false; }
    const auto failure = operation.await_resume();
    const bool ok = scheduler.dispatch() == 1 && trace.resumes == 1 &&
        trace.result && !*trace.result &&
        IOError::contains(trace.result->error().code(), kTimeout) &&
        !failure && (failure.error().code() >> 32) == EBADF;
    std::cout << "T189 reentrant-registration-failure " << (ok ? "PASS" : "FAIL") << '\n';
    return ok;
}

bool run_inline_recovery_and_result_ownership() {
    for (bool consume : {false, true}) {
        ManualScheduler scheduler;
        if (!scheduler.initialize()) { return false; }
        TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof(address);
        if (listener.get() < 0 ||
            ::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(listener.get(), 16) != 0 ||
            ::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &length) != 0) { return false; }
        auto controller = std::make_unique<IOController>(GHandle{.fd = listener.get()});
        auto operation = std::make_unique<AcceptAwaitable>(controller.get(), nullptr);
        struct Probe {
            detail::ResumeTokenHeader header;
            ManualScheduler* scheduler;
            std::unique_ptr<AcceptAwaitable>* operation;
            std::unique_ptr<IOController>* controller;
            int accepted = -1;
            unsigned resumes = 0;
            bool consume;
            bool closed = false;
        } probe{{}, &scheduler, &operation, &controller, -1, 0, consume};
        static const detail::ResumeTokenHooks hooks{
            .owner_scheduler = [](void* state) noexcept -> Scheduler* { return static_cast<Probe*>(state)->scheduler; },
            .request_resume = [](void* state) noexcept {
                auto& probe = *static_cast<Probe*>(state);
                ++probe.resumes;
                if (probe.consume) {
                    auto result = (*probe.operation)->await_resume();
                    if (result) { probe.accepted = result->fd; }
                }
                probe.operation->reset(); // Unconsumed success must close its fd.
                probe.closed = probe.scheduler->add_close(probe.controller->get()) == 0;
                probe.controller->reset();
                return true;
            },
        };
        probe.header.hooks = &hooks;
        if (!operation->suspend(Waker(detail::ResumeToken::from_non_owning_c_coroutine(&probe))) ||
            !scheduler.flush()) { return false; }
        const auto stale = scheduler.event(listener.get());
        TestFd client(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        if (!connect_client(client.get(), address)) { return false; }
        scheduler.deliver(stale);
        if (!probe.closed || operation || controller || probe.resumes != 1) { return false; }
        const int closed = listener.release();
        if (closed < 0) { return false; }
        scheduler.deliver(stale);
        if (consume) {
            TestFd accepted(probe.accepted);
            if (accepted.get() < 0 || !accepted.close()) { return false; }
        }
        // Both consumed and discarded results must leave the peer at EOF.
        pollfd event{client.get(), POLLIN, 0};
        char byte = 0;
        if (::poll(&event, 1, 1000) != 1 || ::recv(client.get(), &byte, 1, 0) != 0) { return false; }
    }
    std::cout << "T189 inline-recovery/result-fd-ownership PASS\n";
    return true;
}

bool run_generation_exhaustion_and_wheel() {
    ManualScheduler scheduler;
    if (!scheduler.initialize()) { return false; }
    TestFd listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (listener.get() < 0 ||
        ::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listener.get(), 16) != 0) { return false; }
    IOController controller(GHandle{.fd = listener.get()});
    scheduler.generation(UINT32_MAX);
    Trace last;
    // Exercise the real wheel with a positive delay; bounded synchronous driver
    // progress is a watchdog, never a scheduling assumption in the coroutine.
    struct TimedAcceptHelper {
        static Task<void> run(IOController* controller, Trace* trace) {
            auto operation = AcceptAwaitable(controller, nullptr).timeout(1ms);
            trace->awaitable = &operation;
            trace->result.emplace(co_await operation);
            trace->awaitable = nullptr;
            ++trace->resumes;
        }
    };
    if (!schedule_task(scheduler, TimedAcceptHelper::run(&controller, &last)) || scheduler.dispatch() != 1 ||
        !scheduler.flush() || !last.awaitable ||
        last.awaitable->m_operation->state().key().generation != UINT32_MAX || scheduler.timers() != 1) { return false; }
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (scheduler.timers() != 0 && std::chrono::steady_clock::now() < deadline) {
        scheduler.tick();
        std::this_thread::yield();
    }
    if (scheduler.timers() != 0 || scheduler.dispatch() != 1 || last.resumes != 1 ||
        !last.result || *last.result || !IOError::contains(last.result->error().code(), kTimeout)) { return false; }
    Trace exhausted;
    if (!schedule_task(scheduler, accept_once(&controller, &exhausted, false)) || scheduler.dispatch() != 1 ||
        !exhausted.result || *exhausted.result ||
        (exhausted.result->error().code() >> 32) != EOVERFLOW || controller.m_registration_owner_slot) { return false; }
    std::cout << "T189 generation-exhaustion/real-wheel PASS\n";
    return true;
}

bool run_submit_does_not_dispatch_other_operations() {
    ManualScheduler scheduler;
    if (!scheduler.initialize()) { return false; }
    std::array<std::unique_ptr<IOController>, 32> controllers;
    std::array<std::unique_ptr<AcceptAwaitable>, 32> operations;
    for (unsigned i = 0; i != controllers.size(); ++i) {
        TestFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (fd.get() < 0 || ::bind(fd.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(fd.get(), 16) != 0) { return false; }
        controllers[i] = std::make_unique<IOController>(GHandle{.fd = fd.release()});
        operations[i] = std::make_unique<AcceptAwaitable>(controllers[i].get(), nullptr);
    }
    struct Probe {
        detail::ResumeTokenHeader header;
        ManualScheduler* scheduler;
        std::unique_ptr<IOController>* target;
        unsigned resumes = 0;
        bool closed = false;
    } probe{{}, &scheduler, &controllers.back()};
    static const detail::ResumeTokenHooks hooks{
        .owner_scheduler = [](void* state) noexcept -> Scheduler* { return static_cast<Probe*>(state)->scheduler; },
        .request_resume = [](void* state) noexcept {
            auto& probe = *static_cast<Probe*>(state);
            ++probe.resumes;
            probe.closed = probe.scheduler->add_close(probe.target->get()) == 0;
            probe.target->reset();
            return true;
        },
    };
    probe.header.hooks = &hooks;
    if (!operations[0]->suspend(Waker(detail::ResumeToken::from_non_owning_c_coroutine(&probe)))) { return false; }
    // Invalidate the first pending ADD. The 32nd accept must not flush it while
    // still submitting: its recovery can close/free the currently used resource.
    if (::close(controllers[0]->m_handle.fd) != 0) { return false; }
    bool all_suspended = true;
    for (unsigned i = 1; i != controllers.size(); ++i) {
        all_suspended = scheduler.submit_accept(*operations[i], Waker{}) && all_suspended;
    }
    const bool deferred = probe.resumes == 0;
    if (deferred && scheduler.flush()) { return false; }
    const auto result = operations.back()->await_resume();
    bool ok = all_suspended && deferred && probe.closed && probe.resumes == 1 && !result &&
        IOError::contains(result.error().code(), kClosed);
    controllers[0]->m_handle = GHandle::invalid();
    for (unsigned i = 1; i + 1 != controllers.size(); ++i) {
        ok = scheduler.add_close(controllers[i].get()) == 0 && ok;
    }
    std::cout << "T189 submit-does-not-dispatch-other-operations " << (ok ? "PASS" : "FAIL")
              << " all_suspended=" << all_suspended << " deferred=" << deferred << '\n';
    return ok;
}

bool run_stop_accepts_detaches_all_before_inline_resume() {
    ManualScheduler scheduler;
    if (!scheduler.initialize()) { return false; }

    auto make_listener = []() -> TestFd {
        TestFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (fd.get() < 0 ||
            ::bind(fd.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(fd.get(), 16) != 0) {
            return TestFd{-1};
        }
        return fd;
    };

    TestFd fd0 = make_listener();
    TestFd fd1 = make_listener();
    if (fd0.get() < 0 || fd1.get() < 0) { return false; }
    // Ensure first_fd < second_fd so stop_accepts() visits op0 before op1 when scanning m_fd_chunks.
    const int first_fd = fd0.get() < fd1.get() ? fd0.get() : fd1.get();
    const int second_fd = fd0.get() < fd1.get() ? fd1.get() : fd0.get();

    auto ctrl0 = std::make_unique<IOController>(GHandle{.fd = first_fd});
    auto ctrl1 = std::make_unique<IOController>(GHandle{.fd = second_fd});
    auto op0 = std::make_unique<AcceptAwaitable>(ctrl0.get(), nullptr);
    auto op1 = std::make_unique<AcceptAwaitable>(ctrl1.get(), nullptr);

    struct Probe {
        detail::ResumeTokenHeader header;
        ManualScheduler* scheduler;
        std::unique_ptr<AcceptAwaitable>* target_op;
        std::unique_ptr<IOController>* target_ctrl;
        unsigned resumes = 0;
    };
    static const detail::ResumeTokenHooks hooks{
        .owner_scheduler = [](void* state) noexcept -> Scheduler* {
            return static_cast<Probe*>(state)->scheduler;
        },
        .request_resume = [](void* state) noexcept {
            auto& probe = *static_cast<Probe*>(state);
            ++probe.resumes;
            if (probe.target_op) {
                probe.target_op->reset();
            }
            if (probe.target_ctrl) {
                probe.target_ctrl->reset();
            }
            return true;
        },
    };

    Probe probe0{{&hooks}, &scheduler, &op1, &ctrl1};
    Probe probe1{{&hooks}, &scheduler, nullptr, nullptr};

    if (!op0->suspend(Waker(detail::ResumeToken::from_non_owning_c_coroutine(&probe0))) ||
        !op1->suspend(Waker(detail::ResumeToken::from_non_owning_c_coroutine(&probe1))) ||
        !scheduler.flush()) {
        return false;
    }

    scheduler.stop_accepts();

    const auto res0 = op0->await_resume();
    const bool ok = probe0.resumes == 1 && probe1.resumes == 1 &&
        op1 == nullptr && ctrl1 == nullptr &&
        !res0 && IOError::contains(res0.error().code(), kClosed) &&
        !scheduler.last_error();
    std::cout << "T189 stop-accepts-detaches-all-before-inline-resume " << (ok ? "PASS" : "FAIL")
              << " probe0=" << probe0.resumes << " probe1=" << probe1.resumes << '\n';
    return ok;
}

} // namespace
#endif

int main(int argc, char** argv) {
#ifndef USE_EPOLL
    std::cout << "T189-AcceptCompletionIntegration SKIP (requires epoll)\n";
    return 0;
#else
    std::string_view selected;
    bool release_controller = false;
    for (int index = 1; index < argc; ++index) {
        if (std::string_view(argv[index]) == "--release-controller") {
            release_controller = true;
        } else {
            selected = argv[index];
        }
    }
    bool ok = true;
    unsigned ran = 0;
    for (const auto& scenario : kScenarios) {
        if (selected.empty() || selected == scenario.name) {
            ok = run_scenario(scenario, release_controller) && ok;
            ++ran;
        }
    }
    if (ran == 0) {
        std::cerr << "[T189] unknown scenario\n";
        return 2;
    }
    if (selected.empty()) {
        ok = run_boundaries() && ok;
        ok = run_registration_failure() && ok;
        ok = run_mixed_registration_failure() && ok;
        ok = run_expired_timer_during_submit() && ok;
        ok = run_reentrant_registration_failure() && ok;
        ok = run_inline_recovery_and_result_ownership() && ok;
        ok = run_generation_exhaustion_and_wheel() && ok;
        ok = run_submit_does_not_dispatch_other_operations() && ok;
        ok = run_stop_accepts_detaches_all_before_inline_resume() && ok;
    }
    return ok ? 0 : 1;
#endif
}
