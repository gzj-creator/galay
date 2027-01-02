/**
 * @file t195_epoll_pending_registration.cc
 * @brief 确定性复现 epoll 注销/销毁 controller 后的 pending 索引残留。
 * 不启动 scheduler，不依赖时序；后续注册必须保留每个 fd 的读兴趣。
 */
#include <galay/cpp/galay-kernel/core/io_engine.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <optional>

#ifdef USE_EPOLL
#include <galay/cpp/galay-kernel/core/awaitable.h>
#include <galay/cpp/galay-kernel/core/epoll_scheduler.h>
#include <galay/cpp/galay-kernel/core/task.h>
#include <chrono>
#include <fcntl.h>
#include <memory>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace galay::kernel;

namespace galay::poller {
struct PollerTestAccess {
    static size_t pending_count(const EpollPoller& poller) {
        return poller.m_pending_count;
    }
    static size_t pending_index_count(const EpollPoller& poller) {
        size_t count = 0;
        for (size_t c = 0; c < poller.m_fd_table.count; ++c) {
            const auto* chunk = poller.m_fd_table.chunks[c];
            if (!chunk) continue;
            for (const auto& entry : chunk->entries) {
                if (entry.pending_index != EpollPoller::kNoPending16) {
                    ++count;
                }
            }
        }
        return count;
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
        if (entry->reg_bits & EpollPoller::kRegBitOneShot) ev |= EPOLLONESHOT;
        return ev;
    }
};
}  // namespace galay::poller

namespace galay::kernel {
struct IoEngineTestAccess {
    static size_t pending_count(const IoEngine& engine) {
        return poller::PollerTestAccess::pending_count(engine.m_poller);
    }
    static size_t pending_index_count(const IoEngine& engine) {
        return poller::PollerTestAccess::pending_index_count(engine.m_poller);
    }
    static uint32_t registered_epoll_events(const IoEngine& engine, int fd) {
        return poller::PollerTestAccess::registered_epoll_events(engine.m_poller, fd);
    }
};
}

namespace {

void require(bool condition, const char* message)
{
    if (!condition) {
        // 已判定失败，诊断输出不改变退出码。
        (void)std::fprintf(stderr, "epoll pending registration: %s\n", message);
        std::exit(1);
    }
}

struct SocketPair {
    int fds[2];

    explicit SocketPair(int type = SOCK_STREAM)
    {
        require(::socketpair(AF_UNIX, type | SOCK_NONBLOCK, 0, fds) == 0,
                "create socket pair");
    }
    ~SocketPair()
    {
        require(::close(fds[0]) == 0, "close local fd");
        require(::close(fds[1]) == 0, "close peer fd");
    }
    SocketPair(const SocketPair&) = delete;
    SocketPair& operator=(const SocketPair&) = delete;
};

void udp_rotation_preserves_pending_interests(IoEngine& reactor)
{
    SocketPair pair(SOCK_DGRAM);
    IOController controller(GHandle{.fd = pair.fds[0]});
    char byte = 0;
    RecvFromAwaitable read(&controller, &byte, 1, nullptr);
    require(::send(pair.fds[1], "a", 1, 0) == 1, "queue one datagram");
    for (int round = 0; round < 2; ++round) {
        controller.m_inline_udp_receives = IOController::kInlineUdpReceiveLimit;
        require(controller.fill_awaitable(RECVFROM, &read) &&
                    reactor.add_recv_from(&controller) == 0 &&
                    reactor.flush_pending_changes() == 0, "rotate a ready UDP reader");
        require(IoEngineTestAccess::registered_epoll_events(reactor, pair.fds[0]) == EPOLLIN,
                "rotate a read-only socket without requiring another edge");
        epoll_event event{};
        require(::epoll_wait(reactor.get_poll_handle().fd, &event, 1, 0) == 1 &&
                    (event.events & EPOLLIN) != 0, "unread datagram remains ready");
        controller.remove_awaitable(RECVFROM);
    }
    controller.m_persistent_poll_mask |= galay::poller::kPollWrite;
    controller.m_inline_udp_receives = IOController::kInlineUdpReceiveLimit;
    require(controller.fill_awaitable(RECVFROM, &read) &&
                reactor.add_recv_from(&controller) == 0 &&
                reactor.flush_pending_changes() == 0, "rotate a duplex UDP reader");
    require(IoEngineTestAccess::registered_epoll_events(reactor, pair.fds[0]) == (EPOLLIN | EPOLLOUT | EPOLLET),
            "a persistent writable socket must retain edge triggering");
    controller.remove_awaitable(RECVFROM);
    controller.m_persistent_poll_mask = 0;
    require(reactor.remove(&controller, IOController::READ) == 0 &&
                reactor.flush_pending_changes() == 0, "retire UDP registration");
}

void check_read_registration(IoEngine& reactor, IOController& controller, const SocketPair& pair)
{
    require(IoEngineTestAccess::registered_epoll_events(reactor, controller.m_handle.fd) == (EPOLLIN | EPOLLET),
            "each controller retains its own read registration");
    require(::send(pair.fds[1], "x", 1, 0) == 1, "send readiness probe");
    epoll_event event{};
    require(::epoll_wait(reactor.get_poll_handle().fd, &event, 1, 0) == 1 &&
                (event.events & EPOLLIN) != 0,
            "new read interest reaches epoll");
    char byte = 0;
    require(::recv(pair.fds[0], &byte, 1, 0) == 1 && byte == 'x',
            "read readiness probe");
}

void retired_registration_can_be_queued_again(IoEngine& reactor)
{
    SocketPair first_pair;
    SocketPair second_pair;
    IOController first(GHandle{.fd = first_pair.fds[0]});
    IOController second(GHandle{.fd = second_pair.fds[0]});

    require(reactor.add_file_write(&first) == 0 && reactor.flush_pending_changes() == 0,
            "register initial write interest");
    require(reactor.remove(&first, IOController::WRITE) == 0 && reactor.flush_pending_changes() == 0,
            "retire initial registration");
    require(first.m_registration_owner_slot == nullptr &&
                IoEngineTestAccess::registered_epoll_events(reactor, first.m_handle.fd) == 0,
            "initial registration is retired");

    // Reuse the old queue index for another fd before rearming the first fd.
    require(reactor.add_file_read(&second) == 0, "queue second fd");
    require(reactor.add_file_read(&first) == 0, "requeue first fd");
    require(reactor.flush_pending_changes() == 0, "flush both read interests");
    check_read_registration(reactor, first, first_pair);
    check_read_registration(reactor, second, second_pair);
    require(reactor.remove(&first, IOController::READ) == 0 &&
                reactor.remove(&second, IOController::READ) == 0 &&
                reactor.flush_pending_changes() == 0, "remove read interests");
}

void destroyed_pending_controller_leaves_no_index(IoEngine& reactor)
{
    SocketPair first_pair;
    SocketPair second_pair;
    std::optional<IOController> first;
    auto* const first_address = &first.emplace(GHandle{.fd = first_pair.fds[0]});
    IOController second(GHandle{.fd = second_pair.fds[0]});
    require(reactor.add_file_read(&*first) == 0, "queue controller before destruction");
    first.reset();
    require(reactor.flush_pending_changes() == 0, "discard destroyed controller's change");

    // optional reuses the exact controller address, without allocator timing.
    auto& recreated = first.emplace(GHandle{.fd = first_pair.fds[0]});
    require(&recreated == first_address, "reuse controller storage");
    require(reactor.add_file_read(&second) == 0 && reactor.add_file_read(&*first) == 0 &&
                reactor.flush_pending_changes() == 0, "register after controller address reuse");
    check_read_registration(reactor, *first, first_pair);
    check_read_registration(reactor, second, second_pair);
    require(reactor.remove(&*first, IOController::READ) == 0 &&
                reactor.remove(&second, IOController::READ) == 0 &&
                reactor.flush_pending_changes() == 0, "remove recreated read interests");
}

void cancelled_middle_change_keeps_swapped_index(IoEngine& reactor)
{
    SocketPair pairs[3];
    IOController first(GHandle{.fd = pairs[0].fds[0]});
    IOController middle(GHandle{.fd = pairs[1].fds[0]});
    IOController last(GHandle{.fd = pairs[2].fds[0]});
    require(reactor.add_file_read(&first) == 0 && reactor.add_file_read(&middle) == 0 &&
                reactor.add_file_read(&last) == 0, "queue three changes");
    require(reactor.remove(&middle, IOController::READ) == 0 &&
                reactor.remove(&last, IOController::READ) == 0,
            "cancel middle and swapped changes");
    require(reactor.flush_pending_changes() == 0, "flush surviving change");
    require(IoEngineTestAccess::registered_epoll_events(reactor, middle.m_handle.fd) == 0 &&
                IoEngineTestAccess::registered_epoll_events(reactor, last.m_handle.fd) == 0,
            "cancelled changes stay unregistered");
    check_read_registration(reactor, first, pairs[0]);
    require(reactor.remove(&first, IOController::READ) == 0 && reactor.flush_pending_changes() == 0,
            "remove surviving read interest");
}

void existing_entry_survives_merged_and_cancelled_changes(IoEngine& reactor)
{
    SocketPair pair;
    IOController controller(GHandle{.fd = pair.fds[0]});
    require(reactor.add_file_write(&controller) == 0 &&
                reactor.flush_pending_changes() == 0, "register reusable entry");
    auto* const owner_slot = controller.m_registration_owner_slot;
    require(owner_slot != nullptr && *owner_slot == &controller,
            "initial registration owns its stable slot");

    for (int round = 0; round < 64; ++round) {
        require(reactor.add_file_read(&controller) == 0 &&
                    reactor.add_file_read(&controller) == 0,
                "merge repeated read registration");
        require(IoEngineTestAccess::pending_count(reactor) == 1 &&
                    IoEngineTestAccess::pending_index_count(reactor) == 1,
                "repeated event has exactly one pending index");
        require(reactor.add_file_write(&controller) == 0,
                "return to registered events cancels pending change");
        require(IoEngineTestAccess::pending_count(reactor) == 0 &&
                    IoEngineTestAccess::pending_index_count(reactor) == 0,
                "cancelled change removes both pending records");
        require(controller.m_registration_owner_slot == owner_slot &&
                    *owner_slot == &controller,
                "cancellation retains registration ownership");
    }

    require(reactor.add_file_read(&controller) == 0 &&
                reactor.flush_pending_changes() == 0, "flush reused registration entry");
    require(controller.m_registration_owner_slot == owner_slot &&
                *owner_slot == &controller,
            "requeued registration uses the same owner slot");
    check_read_registration(reactor, controller, pair);
    require(reactor.remove(&controller, IOController::READ) == 0 && reactor.flush_pending_changes() == 0,
            "remove reused registration");
    require(controller.m_registration_owner_slot == nullptr &&
                IoEngineTestAccess::pending_count(reactor) == 0 &&
                IoEngineTestAccess::pending_index_count(reactor) == 0,
            "retired registration leaves no pending entry");
}

void failed_epollet_pending_change_is_erased_and_does_not_block_following_fds(IoEngine& reactor)
{
    // P0-02 regression: regular file fd fails epoll_ctl(EPOLL_CTL_ADD) with EPERM even with EPOLLET.
    // flush_pending_changes() must erase it, retire its slot, and still flush subsequent valid fds!
    char tmpl[] = "/tmp/galay_epoll_p0_XXXXXX";
    const int reg_fd = ::mkstemp(tmpl);
    require(reg_fd >= 0, "mkstemp regular file");
    (void)::unlink(tmpl);

    SocketPair valid_pair;
    IOController bad_ctrl(GHandle{.fd = reg_fd});
    IOController good_ctrl(GHandle{.fd = valid_pair.fds[0]});

    require(reactor.add_file_read(&bad_ctrl) == 0 &&
                reactor.add_file_read(&good_ctrl) == 0,
            "queue failing regular-file fd followed by valid socket fd");
    require(reactor.flush_pending_changes() < 0, "flush reports epoll_ctl failure");
    require(IoEngineTestAccess::pending_count(reactor) == 0 &&
                IoEngineTestAccess::pending_index_count(reactor) == 0 &&
                bad_ctrl.m_registration_owner_slot == nullptr,
            "failed EPOLLET pending change is erased and retired without poisoning queue");
    check_read_registration(reactor, good_ctrl, valid_pair);
    require(reactor.remove(&good_ctrl, IOController::READ) == 0 &&
                reactor.flush_pending_changes() == 0,
            "remove surviving good registration");
    require(::close(reg_fd) == 0, "close regular file fd");
}

void engine_rebind_repeated_watch_and_unwatch_kernel_del(IoEngine& reactor)
{
    // 1. 新 IOController 同批订阅 1 次与 2 次均能保留 rearm 并收到事件
    for (int repeat : {1, 2}) {
        SocketPair pair;
        {
            IOController old_ctrl(GHandle{.fd = pair.fds[0]});
            require(reactor.add_file_read(&old_ctrl) == 0 &&
                        reactor.flush_pending_changes() == 0,
                    "old controller registered");
        }
        IOController new_ctrl(GHandle{.fd = pair.fds[0]});
        for (int r = 0; r < repeat; ++r) {
            require(reactor.add_file_read(&new_ctrl) == 0, "new controller repeated add_file_read");
        }
        require(reactor.flush_pending_changes() == 0, "flush rebound controller");
        check_read_registration(reactor, new_ctrl, pair);

        // 2. remove() -> release_registration_owner_slot() -> flush_pending_changes() 必须真正从内核删除
        require(reactor.remove(&new_ctrl, IOController::READ) == 0, "remove read");
        require(new_ctrl.m_registration_owner_slot == nullptr, "owner slot released before flush");
        require(reactor.flush_pending_changes() == 0, "flush pending DEL after detach");
        require(IoEngineTestAccess::registered_epoll_events(reactor, pair.fds[0]) == 0,
                "user-space reg_bits cleared");
        require(::send(pair.fds[1], "z", 1, 0) == 1, "write probe after DEL");
        epoll_event ev{};
        require(::epoll_wait(reactor.get_poll_handle().fd, &ev, 1, 0) == 0,
                "kernel epoll has zero residual registration after remove + detach + flush");
    }
}

struct BatchRecvSlot {
    explicit BatchRecvSlot(int fd)
        : controller(GHandle{.fd = fd}) {}

    IOController controller;
    std::atomic<int> resume_count{0};
    std::atomic<bool> done{false};
    std::atomic<bool> is_error{false};
    std::atomic<int> value{0};
    std::atomic<char> received_byte{0};
};

Task<void> batch_recv_task(BatchRecvSlot* slot, bool skip_optimistic)
{
    char byte = 0;
    RecvAwaitable awaitable(&slot->controller, &byte, 1);
    if (skip_optimistic) {
        awaitable.m_optimistic_tried = true;
    }
    auto result = co_await awaitable;
    slot->resume_count.fetch_add(1, std::memory_order_acq_rel);
    if (result) {
        slot->received_byte.store(byte, std::memory_order_release);
        slot->value.store(static_cast<int>(result.value()), std::memory_order_release);
    } else {
        slot->is_error.store(true, std::memory_order_release);
    }
    slot->done.store(true, std::memory_order_release);
}

Task<void> launch_batch_recvs(EpollScheduler* scheduler,
                              std::vector<std::unique_ptr<BatchRecvSlot>>* slots,
                              size_t bad_index,
                              std::atomic<bool>* launched)
{
    for (size_t i = 0; i < slots->size(); ++i) {
        require(schedule_task(*scheduler, batch_recv_task((*slots)[i].get(), i == bad_index)),
                "schedule batch recv task");
    }
    launched->store(true, std::memory_order_release);
    co_return;
}

bool wait_until_predicate(auto&& predicate,
                          std::chrono::milliseconds timeout = std::chrono::milliseconds(1000))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return predicate();
}

void batch_threshold_flush_error_is_isolated(size_t bad_index)
{
    // R5-01 回归：单轮内连续挂起 32 个 recv 触发 BATCH_THRESHOLD 内联 flush，
    // 第 32 条自身失败（EBADF）时不得空指针解引用或双重恢复；
    // 第 1 条失败时不得连带误杀健康的第 32 条。
    constexpr size_t kBatchCount = 32;
    struct Pair {
        int fds[2] = {-1, -1};
        bool closed = false;
    };
    std::vector<Pair> pairs(kBatchCount);
    for (size_t i = 0; i < kBatchCount; ++i) {
        require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pairs[i].fds) == 0,
                "create batch socket pair");
    }

    EpollScheduler scheduler;
    require(scheduler.start().has_value(), "start epoll scheduler for batch threshold test");

    // 在 scheduler.start() 分配完内部 epoll/eventfd 且创建完所有 socketpair 后再关闭目标槽位，
    // 防止内核把刚释放的 bad_fd 复用给 epoll/eventfd。
    const int bad_fd = pairs[bad_index].fds[0];
    require(::close(pairs[bad_index].fds[0]) == 0 && ::close(pairs[bad_index].fds[1]) == 0,
            "close bad slot socket pair");
    pairs[bad_index].closed = true;

    std::vector<std::unique_ptr<BatchRecvSlot>> slots;
    slots.reserve(kBatchCount);
    for (size_t i = 0; i < kBatchCount; ++i) {
        slots.push_back(std::make_unique<BatchRecvSlot>(i == bad_index ? bad_fd : pairs[i].fds[0]));
    }

    std::atomic<bool> launched{false};
    require(schedule_task(scheduler, launch_batch_recvs(&scheduler, &slots, bad_index, &launched)),
            "schedule batch launcher");
    require(wait_until_predicate([&]() {
                return launched.load(std::memory_order_acquire) &&
                       slots[bad_index]->done.load(std::memory_order_acquire);
            }),
            "bad slot converges after batch threshold flush");
    require(slots[bad_index]->is_error.load(std::memory_order_acquire) &&
                slots[bad_index]->resume_count.load(std::memory_order_acquire) == 1,
            "bad slot receives IOError and resumes exactly once");

    for (size_t i = 0; i < kBatchCount; ++i) {
        if (i == bad_index) {
            continue;
        }
        require(!slots[i]->done.load(std::memory_order_acquire),
                "healthy slot stays parked after batch flush");
        const char marker = static_cast<char>('a' + (i % 26));
        require(::send(pairs[i].fds[1], &marker, 1, 0) == 1, "send marker to healthy slot");
    }

    for (size_t i = 0; i < kBatchCount; ++i) {
        if (i == bad_index) {
            continue;
        }
        require(wait_until_predicate([&]() {
                    return slots[i]->done.load(std::memory_order_acquire);
                }),
                "healthy slot completes recv after peer send");
        const char expected = static_cast<char>('a' + (i % 26));
        require(!slots[i]->is_error.load(std::memory_order_acquire) &&
                    slots[i]->resume_count.load(std::memory_order_acquire) == 1 &&
                    slots[i]->value.load(std::memory_order_acquire) == 1 &&
                    slots[i]->received_byte.load(std::memory_order_acquire) == expected,
                "healthy slot receives expected peer data");
    }

    scheduler.stop();
    for (auto& pair : pairs) {
        if (!pair.closed) {
            require(::close(pair.fds[0]) == 0 && ::close(pair.fds[1]) == 0,
                    "close healthy batch socket pair");
            pair.closed = true;
        }
    }
}

} // namespace
#endif

int main()
{
#ifdef USE_EPOLL
    std::atomic<uint64_t> last_error{0};
    IoEngine reactor(16, last_error);
    require(reactor.start().has_value(), "start reactor");
    retired_registration_can_be_queued_again(reactor);
    destroyed_pending_controller_leaves_no_index(reactor);
    cancelled_middle_change_keeps_swapped_index(reactor);
    existing_entry_survives_merged_and_cancelled_changes(reactor);
    udp_rotation_preserves_pending_interests(reactor);
    engine_rebind_repeated_watch_and_unwatch_kernel_del(reactor);
    require(last_error.load() == 0, "reactor reports no backend errors");
    failed_epollet_pending_change_is_erased_and_does_not_block_following_fds(reactor);
    require(last_error.load() != 0, "failed epoll_ctl records backend error");
    batch_threshold_flush_error_is_isolated(31);
    batch_threshold_flush_error_is_isolated(0);
    require(std::puts("epoll pending registration PASS") >= 0, "print test result");
#else
    if (std::puts("epoll pending registration SKIP (requires epoll)") < 0) {
        return 1;
    }
#endif
    return 0;
}
