/**
 * @file t246_poller_readiness_and_batch.cc
 * @brief 验证 Poller Readiness 监听语义：同轮变更合并、重复订阅保留 rearm、
 *        unwatch 后解绑到达内核 DEL、立即/延迟失败回滚与精确交付、32-fd 批提交失败隔离、
 *        fd 复用与同址重建 generation 过滤、SHUT_WR/RST 一致性及等待模式。
 */

#include <galay/cpp/galay-kernel/common/poller/poller.h>

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <memory>
#include <netinet/in.h>
#include <optional>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>
#if defined(__linux__)
#include <sys/epoll.h>
#endif

using namespace galay::poller;

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        ++g_failures;
        std::cerr << "[T246] FAIL: " << msg << '\n';
    }
}

struct SockPair {
    int fds[2]{-1, -1};
    SockPair() {
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds) == 0,
              "socketpair");
    }
    ~SockPair() {
        if (fds[0] >= 0) ::close(fds[0]);
        if (fds[1] >= 0) ::close(fds[1]);
    }
};

void test_coalescing_and_trigger_modes() {
    DefaultPoller poller;
    PollerConfig cfg{};
    cfg.batch_threshold = 32;
    check(poller.open(cfg).ok(), "open poller");

    SockPair p;
    int tag = 101;
    // 1. 未曾提交到内核的本地 ADD + DEL 互相抵消
    check(poller.watch(p.fds[0], kPollRead, kPollEdge, &tag).ok(), "watch R");
    check(poller.watch(p.fds[0], kPollRead | kPollWrite, kPollEdge, &tag).ok(), "watch RW");
    check(poller.watch(p.fds[0], kPollNone, kPollEdge, &tag).ok(), "watch NONE");
    check(poller.flush().ok(), "flush coalesced");

    // 2. kPollOneShot：触发一次后不再二次触发
    check(::send(p.fds[1], "ab", 2, MSG_NOSIGNAL) == 2, "send 2 bytes");
    check(poller.watch(p.fds[0], kPollRead, kPollOneShot | kPollImmediate, &tag).ok(),
          "watch oneshot immediate");
    int hits = 0;
    auto wr = poller.poll_each(100'000'000ULL, [&](const PollEvent& ev) noexcept {
        if (ev.fd == p.fds[0] && ev.user_data == &tag && (ev.mask & kPollRead) != 0) ++hits;
    });
    check(wr.ok() && hits == 1, "oneshot fired once");
    char ch = 0;
    check(::recv(p.fds[0], &ch, 1, MSG_DONTWAIT) == 1 && ch == 'a', "recv first byte");
    hits = 0;
    wr = poller.poll_each(0, [&](const PollEvent& ev) noexcept {
        if (ev.fd == p.fds[0]) ++hits;
    });
    check(wr.ok() && hits == 0, "oneshot did not fire second time");

    // 3. 水平触发与 kPollRearm
    if ((poller.capabilities() & kCapNativeCompletion) == 0) {
        check(poller.watch(p.fds[0], kPollRead, kPollFlagNone, &tag).ok(), "watch level");
        for (int round = 0; round < 2; ++round) {
            hits = 0;
            wr = poller.poll_each(100'000'000ULL, [&](const PollEvent& ev) noexcept {
                if (ev.fd == p.fds[0] && (ev.mask & kPollRead) != 0) ++hits;
            });
            check(wr.ok() && hits == 1, "level-triggered fires while readable");
        }
        check(poller.watch(p.fds[0], kPollRead, kPollEdge | kPollRearm | kPollImmediate, &tag).ok(),
              "watch rearm edge");
        hits = 0;
        wr = poller.poll_each(100'000'000ULL, [&](const PollEvent& ev) noexcept {
            if (ev.fd == p.fds[0] && (ev.mask & kPollRead) != 0) ++hits;
        });
        check(wr.ok() && hits == 1, "rearm edge triggered on unread data");
    }

    check(::recv(p.fds[0], &ch, 1, MSG_DONTWAIT) == 1 && ch == 'b', "drain remaining byte");
    check(poller.unwatch(p.fds[0], kPollRead | kPollWrite).ok(), "unwatch");
    poller.close();
}

void test_rebind_repeated_watch_and_unwatch_detach() {
#if POLLER_HAS_EPOLL
    // 1. 新 owner 在同一批中订阅 1 次 vs 重复订阅 2 次，均必须保留 rearm 并准确交付 1 次
    for (int repeat : {1, 2}) {
        EpollPoller poller;
        check(poller.open().ok(), "rebind repeat open");
        SockPair p;
        int owner1 = 1, owner2 = 2;
        check(poller.watch(p.fds[0], kPollRead, kPollEdge | kPollImmediate, &owner1).ok(),
              "owner1 immediate watch");
        void** slot = poller.user_data_slot(p.fds[0]);
        check(slot != nullptr && *slot == &owner1, "owner1 bound");
        *slot = nullptr;

        for (int r = 0; r < repeat; ++r) {
            check(poller.watch(p.fds[0], kPollRead, kPollEdge, &owner2).ok(),
                  "owner2 delayed watch");
        }
        check(poller.flush().ok(), "flush owner2");
        check(::send(p.fds[1], "R", 1, MSG_NOSIGNAL) == 1, "send 1 byte to owner2");

        int owner2_hits = 0;
        int other_hits = 0;
        const auto wr = poller.poll_each(100'000'000ULL, [&](const PollEvent& ev) noexcept {
            if (ev.user_data == &owner2 && ev.fd == p.fds[0] && (ev.mask & kPollRead) != 0) {
                ++owner2_hits;
            } else {
                ++other_hits;
            }
        });
        check(wr.ok() && owner2_hits == 1 && other_hits == 0,
              "new owner received exactly 1 event for both single and repeated delayed watch");
        poller.close();
    }

    // 2. unwatch -> 清空 owner_slot -> flush：内核 epoll 实例中必须真正移除注册（LT 与 ET 均零残留）
    for (uint32_t mode_flag : {uint32_t{kPollFlagNone}, uint32_t{kPollEdge}}) {
        EpollPoller poller;
        check(poller.open().ok(), "unwatch detach open");
        SockPair p;
        int owner = 9;
        check(poller.watch(p.fds[0], kPollRead, mode_flag | kPollImmediate, &owner).ok(),
              "watch before unwatch+detach");
        void** slot = poller.user_data_slot(p.fds[0]);
        check(poller.unwatch(p.fds[0], kPollRead).ok(), "delayed unwatch");
        *slot = nullptr;
        check(poller.flush().ok(), "flush unwatch after detach");

        check(::send(p.fds[1], "X", 1, MSG_NOSIGNAL) == 1, "write after unwatch+detach");
        int user_cb = 0;
        (void)poller.poll_each(0, [&](const PollEvent&) noexcept { ++user_cb; });
        epoll_event raw_ev{};
        const int raw_n = ::epoll_wait(poller.native_handle(), &raw_ev, 1, 0);
        check(user_cb == 0 && raw_n == 0,
              "kernel epoll_wait must report 0 stale events after unwatch + owner detach + flush");
        poller.close();
    }
#endif
}

void test_immediate_and_deferred_error_ownership() {
#if POLLER_HAS_EPOLL
    // 1. 立即注册失败回滚：对已关闭 fd 调 watch(..., kPollImmediate) 返回 EBADF，遍历 active user_data 应为 0
    {
        EpollPoller poller;
        check(poller.open().ok(), "imm fail open");
        SockPair tmp;
        const int closed_fd = tmp.fds[0];
        ::close(tmp.fds[0]);
        tmp.fds[0] = -1;

        int bad_owner = 42;
        const PollError err = poller.watch(closed_fd, kPollRead, kPollEdge | kPollImmediate, &bad_owner);
        check(!err.ok() && err.code == PollErrorCode::kBadFd, "immediate watch on closed fd returns kBadFd");
        int active_owners = 0;
        poller.for_each_active_user_data([&](void*) noexcept { ++active_owners; });
        check(active_owners == 0, "immediate watch failure rolled back owner binding");
        poller.close();
    }

    // 2. batch_threshold=1 自动刷出失败后，若 owner 仍存活应精确交付 1 次；交付后零残留
    {
        EpollPoller poller;
        PollerConfig cfg{};
        cfg.batch_threshold = 1;
        check(poller.open(cfg).ok(), "thresh=1 alive open");
        SockPair tmp;
        const int closed_fd = tmp.fds[0];
        ::close(tmp.fds[0]);
        tmp.fds[0] = -1;

        int owner = 55;
        check(poller.watch(closed_fd, kPollRead, kPollEdge, &owner).ok(), "queued thresh=1 watch");
        int err_hits = 0;
        auto wr = poller.poll_each(0, [&](const PollEvent& ev) noexcept {
            if (ev.user_data == &owner && ev.fd == closed_fd && !ev.ok() &&
                ev.error_code == PollErrorCode::kBadFd) {
                ++err_hits;
            }
        });
        check(wr.ok() && err_hits == 1, "alive owner received deferred error exactly once");
        int second_hits = 0;
        (void)poller.poll_each(0, [&](const PollEvent&) noexcept { ++second_hits; });
        check(second_hits == 0, "deferred error not delivered twice");
        poller.close();
    }

    // 3. batch_threshold=1 自动刷出失败后，在 poll_each 前解绑、复用 fd 及同址重建：旧错误必须 0 回调！
    {
        EpollPoller poller;
        PollerConfig cfg{};
        cfg.batch_threshold = 1;
        check(poller.open(cfg).ok(), "thresh=1 detach open");
        SockPair tmp;
        const int closed_fd = tmp.fds[0];
        ::close(tmp.fds[0]);
        tmp.fds[0] = -1;

        std::optional<int> box;
        box.emplace(111);
        int* const orig_addr = &*box;
        check(poller.watch(closed_fd, kPollRead, kPollEdge, orig_addr).ok(), "thresh=1 auto-flush fail");
        void** slot = poller.user_data_slot(closed_fd);
        check(slot != nullptr, "slot exists");
        *slot = nullptr;
        box.reset();

        // 同址重建 + 复用同一 fd 数值（dup 到 closed_fd）
        box.emplace(222);
        check(&*box == orig_addr, "same owner pointer address");
        SockPair fresh;
        const int reused_fd = ::dup2(fresh.fds[0], closed_fd);
        check(reused_fd == closed_fd, "dup2 reused closed_fd");
        check(poller.watch(reused_fd, kPollRead, kPollEdge, &*box).ok(), "rewatch reused fd at same address");

        int stale_err_hits = 0;
        int valid_read_hits = 0;
        (void)poller.poll_each(0, [&](const PollEvent& ev) noexcept {
            if (!ev.ok()) ++stale_err_hits;
            if (ev.ok() && (ev.mask & kPollRead) != 0) ++valid_read_hits;
        });
        check(stale_err_hits == 0 && valid_read_hits == 0,
              "detached & same-address-rebuilt owner received 0 stale error callbacks");

        check(::send(fresh.fds[1], "K", 1, MSG_NOSIGNAL) == 1, "send to reused fd");
        (void)poller.poll_each(100'000'000ULL, [&](const PollEvent& ev) noexcept {
            if (ev.ok() && ev.fd == reused_fd && ev.user_data == &*box && (ev.mask & kPollRead) != 0) {
                ++valid_read_hits;
            } else if (!ev.ok()) {
                ++stale_err_hits;
            }
        });
        check(stale_err_hits == 0 && valid_read_hits == 1, "reused fd works normally after failed generation");
        ::close(reused_fd);
        poller.close();
    }
#endif
}

void test_batch_failure_isolation() {
    for (const size_t bad_idx : {size_t{0}, size_t{15}, size_t{31}}) {
        DefaultPoller poller;
        PollerConfig cfg{};
        cfg.batch_threshold = 32;
        check(poller.open(cfg).ok(), "batch open");

        constexpr size_t kN = 32;
        std::vector<std::unique_ptr<SockPair>> pairs;
        pairs.reserve(kN);
        for (size_t i = 0; i < kN; ++i) pairs.push_back(std::make_unique<SockPair>());

        const int bad_fd = pairs[bad_idx]->fds[0];
        ::close(pairs[bad_idx]->fds[0]);
        pairs[bad_idx]->fds[0] = -1;

        std::array<int, kN> tags{};
        int sync_bad_err = 0;
        for (size_t i = 0; i < kN; ++i) {
            tags[i] = static_cast<int>(i + 1);
            const int fd = (i == bad_idx) ? bad_fd : pairs[i]->fds[0];
            const PollError werr = poller.watch(fd, kPollRead, kPollEdge, &tags[i]);
            if (i == bad_idx && !werr.ok()) {
                check(werr.code == PollErrorCode::kBadFd, "sync bad_fd error code");
                ++sync_bad_err;
            }
        }
        (void)poller.flush();

        for (size_t i = 0; i < kN; ++i) {
            if (i == bad_idx) continue;
            const char b = static_cast<char>('A' + (i % 26));
            check(::send(pairs[i]->fds[1], &b, 1, MSG_NOSIGNAL) == 1, "batch send");
        }

        std::array<bool, kN> seen{};
        size_t healthy_seen = 0;
        int async_bad_err = 0;
        for (int iter = 0; iter < 16 && (healthy_seen < kN - 1 || (sync_bad_err + async_bad_err) == 0); ++iter) {
            (void)poller.poll_each(50'000'000ULL, [&](const PollEvent& ev) noexcept {
                if (!ev.ok() && ev.user_data == &tags[bad_idx]) {
                    if (ev.error_code == PollErrorCode::kBadFd) ++async_bad_err;
                    return;
                }
                if (ev.ok() && ev.user_data != nullptr && (ev.mask & kPollRead) != 0) {
                    const int idx = *static_cast<int*>(ev.user_data) - 1;
                    if (idx >= 0 && static_cast<size_t>(idx) < kN &&
                        static_cast<size_t>(idx) != bad_idx && !seen[static_cast<size_t>(idx)]) {
                        seen[static_cast<size_t>(idx)] = true;
                        ++healthy_seen;
                    }
                }
            });
        }
        check((sync_bad_err + async_bad_err) == 1,
              "bad fd reported kBadFd exactly once across sync/deferred path");
        check(healthy_seen == kN - 1, "all 31 healthy fds received events despite bad fd in batch");
        poller.close();
    }
}

void test_user_data_slot_detach_and_reuse() {
    DefaultPoller poller;
    check(poller.open().ok(), "detach open");

    SockPair p;
    std::optional<int> owner;
    owner.emplace(777);
    int* const addr = &*owner;
    check(poller.watch(p.fds[0], kPollRead, kPollEdge, addr).ok(), "watch owner");
    void** slot = poller.user_data_slot(p.fds[0]);
    check(slot != nullptr && *slot == addr, "user_data_slot bound");
    check(poller.flush().ok(), "flush owner");

    *slot = nullptr;
    owner.reset();
    check(::send(p.fds[1], "z", 1, MSG_NOSIGNAL) == 1, "send after detach");
    int leaked_events = 0;
    auto wr = poller.poll_each(20'000'000ULL, [&](const PollEvent& ev) noexcept {
        if (ev.fd == p.fds[0]) ++leaked_events;
    });
    check(wr.ok() && leaked_events == 0, "detached owner received zero stale events");

    owner.emplace(888);
    check(&*owner == addr, "same address reused");
    check(poller.watch(p.fds[0], kPollRead, kPollEdge | kPollRearm | kPollImmediate, &*owner).ok(),
          "rewatch same address");
    check(::send(p.fds[1], "w", 1, MSG_NOSIGNAL) == 1, "send after rebind");
    int new_events = 0;
    wr = poller.poll_each(100'000'000ULL, [&](const PollEvent& ev) noexcept {
        if (ev.fd == p.fds[0] && ev.user_data == &*owner) ++new_events;
    });
    check(wr.ok() && new_events == 1, "rebound owner receives event normally");
    poller.close();
}

void test_shutdown_and_rst_parity() {
    DefaultPoller poller;
    check(poller.open().ok(), "shut/rst open");

    {
        SockPair p;
        int tag = 1;
        check(poller.watch(p.fds[0], kPollRead, kPollOneShot | kPollImmediate, &tag).ok(),
              "watch shut_wr");
        check(::shutdown(p.fds[1], SHUT_WR) == 0, "shutdown SHUT_WR");
        bool got_eof = false;
        auto wr = poller.poll_each(200'000'000ULL, [&](const PollEvent& ev) noexcept {
            if (ev.fd == p.fds[0] && (ev.mask & (kPollRead | kPollHangup)) != 0) got_eof = true;
        });
        check(wr.ok() && got_eof, "SHUT_WR delivered kPollRead or kPollHangup");
    }

    {
        int listener = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        int client = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(addr);
        check(listener >= 0 && client >= 0 &&
              ::bind(listener, reinterpret_cast<sockaddr*>(&addr), len) == 0 &&
              ::listen(listener, 8) == 0 &&
              ::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) == 0 &&
              ::connect(client, reinterpret_cast<sockaddr*>(&addr), len) == 0,
              "tcp rst setup");
        int server = ::accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        check(server >= 0, "tcp rst accept");
        int tag = 2;
        check(poller.watch(server, kPollRead, kPollOneShot | kPollImmediate, &tag).ok(),
              "watch rst server");
        linger lg{1, 0};
        check(::setsockopt(client, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)) == 0, "set SO_LINGER");
        ::close(client);
        bool got_rst = false;
        auto wr = poller.poll_each(200'000'000ULL, [&](const PollEvent& ev) noexcept {
            if (ev.fd == server && (ev.mask & (kPollError | kPollHangup | kPollRead)) != 0) got_rst = true;
        });
        check(wr.ok() && got_rst, "TCP RST woke watcher");
        ::close(server);
        ::close(listener);
    }

    poller.close();
}

void test_wait_modes_and_busy_spin() {
    if constexpr (!CompletionPollerConcept<DefaultPoller>) {
        for (const PollWaitMode m : {PollWaitMode::kSqPoll, PollWaitMode::kSqPollBusySpin}) {
            DefaultPoller p;
            PollerConfig cfg{};
            cfg.wait_mode = m;
            const auto err = p.open(cfg);
            check(!err.ok() && err.code == PollErrorCode::kUnsupported,
                  "non-uring backend must reject kSqPoll* with kUnsupported");
        }
    }

    DefaultPoller poller;
    PollerConfig cfg{};
    cfg.wait_mode = PollWaitMode::kBusySpin;
    cfg.busy_spin_ns = 50'000;
    check(poller.open(cfg).ok(), "open kBusySpin poller");

    SockPair p;
    int tag = 303;
    check(poller.watch(p.fds[0], kPollRead, kPollOneShot | kPollImmediate, &tag).ok(),
          "watch kBusySpin");

    int empty_hits = 0;
    auto wr = poller.poll_each(2'000'000ULL, [&](const PollEvent&) noexcept { ++empty_hits; });
    check(wr.ok() && empty_hits == 0, "kBusySpin finite timeout returned 0 events");

    check(::send(p.fds[1], "S", 1, MSG_NOSIGNAL) == 1, "send kBusySpin");
    int ready_hits = 0;
    wr = poller.poll_each(50'000'000ULL, [&](const PollEvent& ev) noexcept {
        if (ev.fd == p.fds[0] && ev.user_data == &tag && (ev.mask & kPollRead) != 0) ++ready_hits;
    });
    check(wr.ok() && ready_hits == 1, "kBusySpin delivered ready event");

    std::thread waker([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        (void)poller.notify();
    });
    wr = poller.poll_each(200'000'000ULL, [](const PollEvent&) noexcept {});
    waker.join();
    check(wr.ok() && wr.woke_up(), "kBusySpin woken by cross-thread notify");

    poller.close();
}

}  // namespace

int main() {
    test_coalescing_and_trigger_modes();
    test_rebind_repeated_watch_and_unwatch_detach();
    test_immediate_and_deferred_error_ownership();
    test_batch_failure_isolation();
    test_user_data_slot_detach_and_reuse();
    test_shutdown_and_rst_parity();
    test_wait_modes_and_busy_spin();
    if (g_failures != 0) {
        std::cerr << "T246 FAIL count=" << g_failures << '\n';
        return 1;
    }
    std::cout << "T246-PollerReadinessAndBatch PASS\n";
    return 0;
}
