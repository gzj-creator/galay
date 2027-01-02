/**
 * @file t248_poller_cancel_close_wakeup_stress.cc
 * @brief 验证 Poller 取消（未提交原位 NOP 不误关 fd 0、两个在途 borrowed_dma 先后取消与暂存队列排空、
 *        SQPOLL 安全取消）、SQ-full close_fd、单次阻塞中跨线程唤醒、8 线程 200k 唤醒风暴
 *        以及跨线程 open -> IO -> close -> open 重建。
 */

#include <galay/cpp/galay-kernel/common/poller/poller.h>
#include <galay/cpp/galay-kernel/core/wake_coordinator.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace galay::poller;

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        ++g_failures;
        std::cerr << "[T248] FAIL: " << msg << '\n';
    }
}

template <typename Poller = DefaultPoller>
void test_cancel_unsubmitted_and_borrowed_dma() {
    if constexpr (CompletionPollerConcept<Poller>) {
        Poller poller;
        check(poller.open().ok(), "cancel open");

        // 1. 同提交纪元未入核取消（原位改写 NOP）：
        //    (a) 发送请求不得发往对端
        //    (b) 单次 accept 原位 NOP (res==0) 绝不能把 fd 0 当成过期连接关闭！
        int sp[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) == 0, "sp");
        const char payload[] = "should-be-cancelled";
        int tag = 1;
        PollReqToken tok{};
        check(poller.submit_send(sp[0], payload, sizeof(payload), MSG_DONTWAIT,
                                 kPollSendOwnedCopy, &tag, &tok).ok(),
              "submit_send before cancel");
        check(tok.valid() && poller.cancel_request(tok).ok(), "cancel_request unsubmitted send");

        const bool stdin_was_open = (::fcntl(0, F_GETFD) != -1);
        int lfd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        sockaddr_in laddr{};
        laddr.sin_family = AF_INET;
        laddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t llen = sizeof(laddr);
        check(lfd >= 0 && ::bind(lfd, reinterpret_cast<sockaddr*>(&laddr), llen) == 0 &&
              ::listen(lfd, 4) == 0, "oneshot accept nop listener");
        PollReqToken acc_tok{};
        check(poller.submit_accept(lfd, nullptr, nullptr, kPollFlagNone, &tag, &acc_tok).ok(),
              "submit_accept oneshot before unsubmitted cancel");
        check(acc_tok.valid() && poller.cancel_request(acc_tok).ok(),
              "cancel_request unsubmitted oneshot accept");
        check(poller.flush().ok(), "flush after unsubmitted cancels");
        (void)poller.poll_each(5'000'000ULL, [](const PollEvent&) noexcept {});
        if (stdin_was_open) {
            check(::fcntl(0, F_GETFD) != -1, "unsubmitted accept NOP must NOT close fd 0");
        }
        char probe = 0;
        const ssize_t r = ::recv(sp[1], &probe, 1, MSG_DONTWAIT);
        check(r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK),
              "native io_uring unsubmitted NOP cancel prevented send");
        ::close(lfd);
        ::close(sp[0]);
        ::close(sp[1]);

        // 2. 两个真实阻塞空管道的 borrowed_dma (offset=0) 先后入核挂起，确认取消前零完成，
        //    再先后取消（覆盖目标 CQE 已进入 m_deferred_cqes 的排空路径）并验证零栈污染！
        int pA[2]{-1, -1};
        int pB[2]{-1, -1};
        check(::pipe2(pA, O_CLOEXEC) == 0 && ::pipe2(pB, O_CLOEXEC) == 0, "blocking pipes A & B");
        char stack_a[64];
        char stack_b[64];
        std::memset(stack_a, 0xAA, sizeof(stack_a));
        std::memset(stack_b, 0xBB, sizeof(stack_b));
        PollReqToken tok_a{}, tok_b{};
        check(poller.submit_file_read(pA[0], stack_a, sizeof(stack_a), 0, &tag, &tok_a).ok(),
              "submit_file_read blocking pipe A");
        check(poller.submit_file_read(pB[0], stack_b, sizeof(stack_b), 0, &tag, &tok_b).ok(),
              "submit_file_read blocking pipe B");
        check(poller.flush().ok(), "flush borrowed_dma A & B");

        int pre_cancel_events = 0;
        const auto pre_wr = poller.poll_each(10'000'000ULL, [&](const PollEvent&) noexcept {
            ++pre_cancel_events;
        });
        check(pre_wr.ok() && pre_cancel_events == 0,
              "blocking pipe file_read genuinely remained in-flight before cancel");

        // 让 B 先完成进入 CQ，再取消 A（这会把 B 的 CQE 暂存进 m_deferred_cqes），紧接着取消/关闭 B！
        check(::write(pB[1], "READY_B", 7) == 7, "complete pipe B while cancelling A");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        check(poller.cancel_request(tok_a).ok(), "cancel in-flight borrowed_dma A");
        // 此时 B 的 CQE 若已被 A 的排空循环收入 m_deferred_cqes，cancel_request(tok_b) 或 close_fd(pB[0]) 不得死等！
        const PollError cb_err = poller.cancel_request(tok_b);
        check(cb_err.ok() || cb_err.code == PollErrorCode::kNotFound,
              "second borrowed_dma cancel drained from deferred_cqes without hanging");

        std::memset(stack_a, 0x55, sizeof(stack_a));
        const char poison[] = "CORRUPT_IF_DMA_STILL_ACTIVE";
        check(::write(pA[1], poison, sizeof(poison)) == static_cast<ssize_t>(sizeof(poison)),
              "write pipe A after cancel");
        (void)poller.poll_each(10'000'000ULL, [](const PollEvent&) noexcept {});
        bool intact = true;
        for (char c : stack_a) {
            if (static_cast<unsigned char>(c) != 0x55u) { intact = false; break; }
        }
        check(intact, "cancelled borrowed_dma A did not corrupt stack buffer");
        ::close(pA[0]);
        ::close(pA[1]);
        ::close(pB[0]);
        ::close(pB[1]);
        poller.close();

        // 3. SQPOLL 模式下阻塞管道 borrowed_dma 异步取消安全
        PollerConfig sq_cfg{};
        sq_cfg.wait_mode = PollWaitMode::kSqPoll;
        sq_cfg.sqpoll_idle_ms = 100;
        if (poller.open(sq_cfg).ok()) {
            int p2[2]{-1, -1};
            check(::pipe2(p2, O_CLOEXEC) == 0, "sqpoll blocking pipe");
            char sq_stack[64];
            std::memset(sq_stack, 0xCC, sizeof(sq_stack));
            PollReqToken sq_tok{};
            check(poller.submit_file_read(p2[0], sq_stack, sizeof(sq_stack), 0, &tag, &sq_tok).ok(),
                  "sqpoll submit_file_read offset 0");
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            check(poller.cancel_request(sq_tok).ok(), "sqpoll cancel_request");
            std::memset(sq_stack, 0x33, sizeof(sq_stack));
            check(::write(p2[1], poison, sizeof(poison)) == static_cast<ssize_t>(sizeof(poison)),
                  "sqpoll write after cancel");
            (void)poller.poll_each(10'000'000ULL, [](const PollEvent&) noexcept {});
            bool sq_intact = true;
            for (char c : sq_stack) {
                if (static_cast<unsigned char>(c) != 0x33u) { sq_intact = false; break; }
            }
            check(sq_intact, "SQPOLL cancelled borrowed_dma did not corrupt stack buffer");
            ::close(p2[0]);
            ::close(p2[1]);
            poller.close();
        }
    }
}

void test_single_wakeup_from_deep_sleep() {
    DefaultPoller poller;
    check(poller.open().ok(), "deep sleep wake open");

    std::atomic<bool> entering_wait{false};
    const auto t0 = std::chrono::steady_clock::now();
    std::thread waker([&]() {
        while (!entering_wait.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        check(poller.notify().ok(), "single notify");
    });

    entering_wait.store(true, std::memory_order_release);
    const auto wr = poller.poll_each(2'000'000'000ULL, [](const PollEvent&) noexcept {});
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    waker.join();
    check(wr.ok() && wr.woke_up() && elapsed_ms < 500,
          "single notify woke blocking waiter well before 2s timeout");
    poller.close();
}

void test_sq_full_close_fd() {
    DefaultPoller poller;
    PollerConfig cfg{};
    cfg.queue_depth = 2;
    check(poller.open(cfg).ok(), "sq_full open");

    int sp[2]{-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) == 0, "sq sp");
    int tag = 2;
    check(poller.watch(sp[0], kPollRead, kPollEdge, &tag).ok(), "watch 1");
    check(poller.watch(sp[1], kPollRead, kPollEdge, &tag).ok(), "watch 2");
    check(poller.close_fd(sp[0]).ok(), "close_fd under tiny queue_depth");
    check(poller.flush().ok(), "flush close_fd");
    for (int i = 0; i < 4; ++i) {
        (void)poller.poll_each(5'000'000ULL, [](const PollEvent&) noexcept {});
    }
    errno = 0;
    check(::fcntl(sp[0], F_GETFD) == -1 && errno == EBADF, "sp[0] closed under SQ pressure");
    ::close(sp[1]);
    poller.close();
}

void test_multithread_wakeup_storm_and_coordinator() {
    DefaultPoller poller;
    check(poller.open().ok(), "storm open");

    std::atomic<bool> sleeping{false};
    std::atomic<bool> wake_pending{false};
    galay::kernel::WakeCoordinator coord(sleeping, wake_pending);

    constexpr int kProducers = 8;
    constexpr int kMsgsPerProducer = 25000;
    constexpr int64_t kTotal = int64_t{kProducers} * kMsgsPerProducer;

    std::atomic<int64_t> published{0};
    std::atomic<int64_t> consumed{0};

    std::vector<std::thread> producers;
    producers.reserve(kProducers);
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&]() {
            for (int i = 0; i < kMsgsPerProducer; ++i) {
                const int64_t prev = published.fetch_add(1, std::memory_order_acq_rel);
                if ((i & 7) == 0) {
                    (void)poller.notify();
                } else {
                    (void)coord.request_wake(prev == consumed.load(std::memory_order_acquire),
                                             [&]() noexcept { (void)poller.force_notify(); });
                }
            }
        });
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (consumed.load(std::memory_order_acquire) < kTotal &&
           std::chrono::steady_clock::now() < deadline) {
        int64_t cur = published.load(std::memory_order_acquire);
        if (cur > consumed.load(std::memory_order_acquire)) {
            consumed.store(cur, std::memory_order_release);
            continue;
        }
        coord.mark_sleeping();
        if (published.load(std::memory_order_acquire) == consumed.load(std::memory_order_acquire)) {
            (void)poller.poll_each(5'000'000ULL, [](const PollEvent&) noexcept {});
        }
        coord.mark_awake();
        coord.cancel_pending_wake();
    }
    for (auto& t : producers) t.join();

    check(consumed.load(std::memory_order_acquire) == kTotal,
          "8-thread wakeup storm delivered all items with zero lost wakeups");
    poller.close();
}

void test_cross_thread_reopen_lifecycle() {
    DefaultPoller poller;
    for (int round = 0; round < 4; ++round) {
        std::thread worker([&]() {
            check(poller.open().ok(), "reopen on new thread");
            int sp[2]{-1, -1};
            check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) == 0, "reopen sp");
            int tag = round + 1;
            check(poller.watch(sp[0], kPollRead, kPollOneShot | kPollImmediate, &tag).ok(), "reopen watch");
            check(::send(sp[1], "R", 1, MSG_NOSIGNAL) == 1, "reopen send");
            bool got = false;
            auto wr = poller.poll_each(100'000'000ULL, [&](const PollEvent& ev) noexcept {
                if (ev.fd == sp[0] && ev.user_data == &tag) got = true;
            });
            check(wr.ok() && got, "reopen IO succeeded on new SINGLE_ISSUER thread");
            ::close(sp[0]);
            ::close(sp[1]);
            poller.close();
        });
        worker.join();
    }
}

}  // namespace

int main() {
    test_cancel_unsubmitted_and_borrowed_dma();
    test_single_wakeup_from_deep_sleep();
    test_sq_full_close_fd();
    test_multithread_wakeup_storm_and_coordinator();
    test_cross_thread_reopen_lifecycle();
    if (g_failures != 0) {
        std::cerr << "T248 FAIL count=" << g_failures << '\n';
        return 1;
    }
    std::cout << "T248-PollerCancelCloseWakeupStress PASS\n";
    return 0;
}
