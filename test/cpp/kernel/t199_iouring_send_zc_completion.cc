#include <galay/cpp/galay-kernel/core/awaitable.h>
#include <galay/cpp/galay-kernel/core/io_engine.h>

#include <atomic>
#include <cerrno>
#include <iostream>
#include <string_view>

#ifdef USE_IOURING
using namespace galay::kernel;

namespace galay::poller {
struct PollerTestAccess {
    static void* create_send_zc_slot(IoUringPoller& poller, int fd, void* user_data, PollReqToken& out_token) {
        auto* entry = poller.ensure_fd_entry(fd);
        poller.bind_fd_owner(entry, user_data);
        auto* slot = poller.acquire_req_slot(fd, 1, entry, PollOp::kSend, kPollSendZeroCopy, user_data);
        if (slot == nullptr) return nullptr;
        slot->set_state(IoUringPoller::kSlotNotifyExpected);
        entry->active_slot[1] = slot->slot_id;
        out_token = PollReqToken::make(slot->slot_id, slot->generation);
        return slot;
    }
    static bool slot_active(IoUringPoller& poller, PollReqToken token) {
        return poller.find_req_slot(token) != nullptr;
    }
    static void advance_write_gen(IoUringPoller& poller, int fd) {
        if (auto* entry = poller.find_fd_entry(fd)) {
            ++entry->slot_gen[1];
        }
    }
    template <typename Visitor>
    static void deliver_cqe(IoUringPoller& poller, const io_uring_cqe& cqe, Visitor&& on_event) {
        PollWaitResult dummy{};
        poller.dispatch_cqe_inline(cqe, std::forward<Visitor>(on_event), dummy);
    }
};
}  // namespace galay::poller

namespace galay::kernel {
struct IoEngineTestAccess {
    static void* create_send_zc_slot(IoEngine& engine, int fd, void* user_data, poller::PollReqToken& tok) {
        return poller::PollerTestAccess::create_send_zc_slot(engine.m_poller, fd, user_data, tok);
    }
    static bool slot_active(IoEngine& engine, poller::PollReqToken tok) {
        return poller::PollerTestAccess::slot_active(engine.m_poller, tok);
    }
    static void advance_write_gen(IoEngine& engine, int fd) {
        poller::PollerTestAccess::advance_write_gen(engine.m_poller, fd);
    }
    static void deliver(IoEngine& engine, void* slot_ptr, int result, unsigned flags) {
        io_uring_cqe cqe{};
        cqe.user_data = reinterpret_cast<uintptr_t>(slot_ptr);
        cqe.res = result;
        cqe.flags = flags;
        poller::PollerTestAccess::deliver_cqe(engine.m_poller, cqe, [&](const poller::PollEvent& ev) noexcept {
            engine.dispatch_uring_event(ev);
        });
    }
};
}  // namespace galay::kernel

namespace {
unsigned failures = 0;

void check(bool condition, std::string_view message) {
    if (!condition) {
        ++failures;
        std::cerr << "FAIL " << message << '\n';
    }
}

struct Probe {
    detail::ResumeTokenHeader header;
    unsigned wakes = 0;
};

const detail::ResumeTokenHooks kHooks{
    .owner_scheduler = [](void*) noexcept -> Scheduler* { return nullptr; },
    .request_resume = [](void* state) noexcept {
        ++static_cast<Probe*>(state)->wakes;
        return true;
    },
};

void completion_order(bool notification_first, bool invalidate) {
    std::atomic<uint64_t> error{0};
    IoEngine engine(32, error);
    check(engine.start().has_value(), "start engine");
    IOController controller(GHandle{.fd = 0});
    char buffer[4096]{};
    SendAwaitable awaitable(&controller, buffer, sizeof(buffer));
    awaitable.m_sqe_type = SEND;
    Probe probe{};
    probe.header.hooks = &kHooks;
    awaitable.m_waker = Waker(detail::ResumeToken::from_non_owning_c_coroutine(&probe));
    check(controller.fill_awaitable(SEND, &awaitable), "register send");
    galay::poller::PollReqToken token{};
    void* slot = IoEngineTestAccess::create_send_zc_slot(engine, 0, &controller, token);
    check(slot != nullptr && token.valid(), "allocate slot");
    if (!slot) { return; }
    if (notification_first) {
        IoEngineTestAccess::deliver(engine, slot, -1, IORING_CQE_F_NOTIF);
    } else {
        IoEngineTestAccess::deliver(engine, slot, 2048, IORING_CQE_F_MORE);
    }
    check(probe.wakes == 0, "borrowed buffer remains pinned until both CQEs");
    check(IoEngineTestAccess::slot_active(engine, token), "slot survives first CQE");
    if (invalidate) { IoEngineTestAccess::advance_write_gen(engine, 0); }
    if (notification_first) {
        IoEngineTestAccess::deliver(engine, slot, 2048, IORING_CQE_F_MORE);
    } else {
        // Notification res reports zero-copy usage, never the send byte count.
        IoEngineTestAccess::deliver(engine, slot, -1, IORING_CQE_F_NOTIF);
    }
    check(probe.wakes == (invalidate ? 0u : 1u), "deliver exactly once to current owner");
    if (!invalidate) {
        check(awaitable.m_result && *awaitable.m_result == 2048, "preserve partial send result");
    }
    check(!IoEngineTestAccess::slot_active(engine, token), "recycle after both CQEs");
}

void terminal_result(int result) {
    std::atomic<uint64_t> error{0};
    IoEngine engine(32, error);
    check(engine.start().has_value(), "start engine");
    IOController controller(GHandle{.fd = 0});
    char buffer[4096]{};
    SendAwaitable awaitable(&controller, buffer, sizeof(buffer));
    awaitable.m_sqe_type = SEND;
    Probe probe{};
    probe.header.hooks = &kHooks;
    awaitable.m_waker = Waker(detail::ResumeToken::from_non_owning_c_coroutine(&probe));
    check(controller.fill_awaitable(SEND, &awaitable), "register terminal send");
    galay::poller::PollReqToken token{};
    void* slot = IoEngineTestAccess::create_send_zc_slot(engine, 0, &controller, token);
    check(slot != nullptr && token.valid(), "allocate terminal slot");
    if (!slot) { return; }
    IoEngineTestAccess::deliver(engine, slot, result, 0);
    check(probe.wakes == 1, "terminal CQE without MORE completes immediately");
    check(!IoEngineTestAccess::slot_active(engine, token), "no notification means immediate slot recycle");
    if (result < 0) {
        check(!awaitable.m_result, "preserve send error");
    } else {
        check(awaitable.m_result && *awaitable.m_result == static_cast<size_t>(result),
              "preserve terminal byte count");
    }
}
}
#endif

int main() {
#ifdef USE_IOURING
    completion_order(false, false);
    completion_order(true, false);
    completion_order(false, true);
    completion_order(true, true);
    terminal_result(-EPIPE);
    terminal_result(2048);
    return failures == 0 ? 0 : 1;
#else
    std::cout << "SKIP: requires io_uring\n";
    return 0;
#endif
}
