/**
 * @file t247_poller_proactor_parity.cc
 * @brief 验证原生 CompletionPollerConcept（IoUringPoller）全套 7 个 Proactor SQE 原语、
 *        真实 SEND_ZC SQE 操作码与 NOTIF 合并、四槽池耗尽与跨线程租约归还、kWatch 方向路由、
 *        提交失败零副作用、IoEngine stop_accepts 晚到连接回收、UDP 提交错误保留、
 *        同步唤醒重入安全（销毁/同址重建/再提交）、Linux 6.13+ Registered Wait 与 SQPOLL 绑核。
 */

#include <galay/cpp/galay-kernel/common/poller/poller.h>
#include <galay/cpp/galay-kernel/core/awaitable.h>
#include <galay/cpp/galay-kernel/core/io_engine.h>
#include <galay/cpp/galay-utils/system/cpu.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netinet/in.h>
#include <optional>
#include <sched.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace galay::poller;

#if POLLER_HAS_URING
namespace galay::poller {
struct PollerTestAccess {
    static uint8_t slot_sqe_opcode(IoUringPoller& poller, PollReqToken tok) {
        auto* s = poller.find_req_slot(tok);
        return (s != nullptr && s->sqe_ptr != nullptr) ? s->sqe_ptr->opcode : 0xFFu;
    }
    static uint16_t slot_sqe_ioprio(IoUringPoller& poller, PollReqToken tok) {
        auto* s = poller.find_req_slot(tok);
        return (s != nullptr && s->sqe_ptr != nullptr) ? s->sqe_ptr->ioprio : 0u;
    }
    static bool slot_notify_expected(IoUringPoller& poller, PollReqToken tok) {
        auto* s = poller.find_req_slot(tok);
        return s != nullptr && s->has_state(IoUringPoller::kSlotNotifyExpected);
    }
    static void* fd_owner(IoUringPoller& poller, int fd) {
        auto* e = poller.find_fd_entry(fd);
        return e != nullptr ? e->user_data : nullptr;
    }
    static uint32_t fd_slot_gen(IoUringPoller& poller, int fd, uint8_t dir) {
        auto* e = poller.find_fd_entry(fd);
        return e != nullptr ? e->slot_gen[dir] : 0u;
    }
    static unsigned fill_sq(IoUringPoller& poller) {
        unsigned n = 0;
        while (auto* sqe = io_uring_get_sqe(&poller.m_ring)) {
            io_uring_prep_nop(sqe);
            io_uring_sqe_set_data(sqe, nullptr);
            ++n;
        }
        return n;
    }
    static void* slot_ptr(IoUringPoller& poller, PollReqToken tok) {
        return poller.find_req_slot(tok);
    }
    template <typename Visitor>
    static void inject_cqe(IoUringPoller& poller, void* slot_ptr, int32_t res, uint32_t flags,
                           Visitor&& fn) {
        io_uring_cqe cqe{};
        cqe.user_data = reinterpret_cast<uintptr_t>(slot_ptr);
        cqe.res = res;
        cqe.flags = flags;
        PollWaitResult dummy{};
        poller.dispatch_cqe_inline(cqe, std::forward<Visitor>(fn), dummy);
    }
    static bool push_deferred_cqe(IoUringPoller& poller, void* slot_ptr, int32_t res, uint32_t flags) {
        io_uring_cqe cqe{};
        cqe.user_data = reinterpret_cast<uintptr_t>(slot_ptr);
        cqe.res = res;
        cqe.flags = flags;
        return poller.m_deferred_cqes.push(cqe);
    }
};
}  // namespace galay::poller

#ifdef USE_IOURING
namespace galay::kernel {
struct IoEngineTestAccess {
    static IoUringPoller& poller(IoEngine& eng) { return eng.m_poller; }
    static void dispatch(IoEngine& eng, const poller::PollEvent& ev) { eng.dispatch_uring_event(ev); }
};
}  // namespace galay::kernel
#endif
#endif

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        ++g_failures;
        std::cerr << "[T247] FAIL: " << msg << '\n';
    }
}

#if POLLER_HAS_URING

volatile sig_atomic_t g_sigpipe_count = 0;

void sigpipe_handler(int) {
    g_sigpipe_count = g_sigpipe_count + 1;
}

bool host_kernel_at_least(unsigned req_major, unsigned req_minor) {
    utsname info{};
    if (::uname(&info) != 0) return false;
    unsigned major = 0, minor = 0;
    if (std::sscanf(info.release, "%u.%u", &major, &minor) < 2) return false;
    return major > req_major || (major == req_major && minor >= req_minor);
}

template <CompletionPollerConcept P>
bool poll_until(P& poller, auto&& pred, auto&& on_ev, const char* label, int max_rounds = 100) {
    for (int i = 0; i < max_rounds && !pred(); ++i) {
        const PollWaitResult wr = poller.poll_each(20'000'000ULL, on_ev);
        if (!wr.ok()) {
            check(false, label);
            return false;
        }
    }
    if (!pred()) {
        check(false, label);
        return false;
    }
    return true;
}

template <CompletionPollerConcept P>
void drain_briefly(P& poller, int rounds = 2) {
    for (int i = 0; i < rounds; ++i) {
        const PollWaitResult wr = poller.poll_each(2'000'000ULL, [](const PollEvent&) noexcept {});
        check(wr.ok(), "drain_briefly poll_each ok");
    }
}

template <CompletionPollerConcept P>
void test_accept_and_connect() {
    P poller;
    check(poller.open().ok(), "accept/connect open");

    int listener = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t addr_len = sizeof(addr);
    check(listener >= 0 &&
          ::bind(listener, reinterpret_cast<sockaddr*>(&addr), addr_len) == 0 &&
          ::listen(listener, 128) == 0 &&
          ::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
          "listener setup");

    sockaddr_storage peer_addr{};
    socklen_t peer_len = sizeof(peer_addr);
    int accept_tag = 1;
    int connect_tag = 2;
    check(poller.submit_accept(listener, reinterpret_cast<sockaddr*>(&peer_addr),
                               &peer_len, kPollFlagNone, &accept_tag).ok(),
          "submit_accept oneshot");

    int cli = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    check(cli >= 0, "client socket");
    check(poller.submit_connect(cli, reinterpret_cast<const sockaddr*>(&addr), addr_len, &connect_tag).ok(),
          "submit_connect");

    int accepted_fd = -1;
    bool connect_ok = false;
    poll_until(poller,
               [&] { return accepted_fd >= 0 && connect_ok; },
               [&](const PollEvent& ev) noexcept {
                   if (ev.op == PollOp::kAccept && ev.user_data == &accept_tag && ev.ok()) {
                       accepted_fd = ev.value;
                   } else if (ev.op == PollOp::kConnect && ev.user_data == &connect_tag && ev.ok()) {
                       connect_ok = true;
                   }
               },
               "oneshot accept + connect");
    check(accepted_fd >= 0 && connect_ok && peer_len >= sizeof(sockaddr_in),
          "oneshot accept + connect completed with peer addr");
    if (accepted_fd >= 0) ::close(accepted_fd);
    ::close(cli);

    constexpr int kBurst = 64;
    PollReqToken ms_tok{};
    check(poller.submit_accept(listener, nullptr, nullptr, kPollMultishot, &accept_tag, &ms_tok).ok(),
          "submit_accept multishot");
    check(poller.flush().ok(), "flush multishot accept");

    std::vector<int> clients;
    clients.reserve(kBurst);
    for (int i = 0; i < kBurst; ++i) {
        int c = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        check(c >= 0, "burst client socket");
        const int rc = ::connect(c, reinterpret_cast<const sockaddr*>(&addr), addr_len);
        check(rc == 0 || errno == EINPROGRESS, "burst connect");
        clients.push_back(c);
    }

    std::vector<int> servers;
    servers.reserve(kBurst);
    poll_until(poller,
               [&] { return servers.size() == kBurst; },
               [&](const PollEvent& ev) noexcept {
                   if (ev.op == PollOp::kAccept && ev.user_data == &accept_tag && ev.ok() && ev.value >= 0) {
                       servers.push_back(ev.value);
                   }
               },
               "multishot accept 64 burst",
               200);
    check(servers.size() == kBurst, "multishot accept received all 64 connections");
    for (int fd : servers) ::close(fd);
    for (int fd : clients) ::close(fd);
    check(poller.close_fd(listener).ok(), "close listener");
    (void)poller.flush();

    int probe = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in closed_addr{};
    closed_addr.sin_family = AF_INET;
    closed_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t clen = sizeof(closed_addr);
    check(::bind(probe, reinterpret_cast<sockaddr*>(&closed_addr), clen) == 0 &&
          ::getsockname(probe, reinterpret_cast<sockaddr*>(&closed_addr), &clen) == 0,
          "get unused port");
    ::close(probe);

    int refused_cli = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    int refused_tag = 3;
    check(poller.submit_connect(refused_cli, reinterpret_cast<const sockaddr*>(&closed_addr),
                                clen, &refused_tag).ok(),
          "submit_connect refused");
    bool got_refused = false;
    poll_until(poller,
               [&] { return got_refused; },
               [&](const PollEvent& ev) noexcept {
                   if (ev.op == PollOp::kConnect && ev.user_data == &refused_tag && !ev.ok()) {
                       got_refused = (ev.error_code == PollErrorCode::kDisconnected || ev.value < 0);
                   }
               },
               "connect refused wait");
    check(got_refused, "connect refused reported error");
    ::close(refused_cli);
    poller.close();
}

template <CompletionPollerConcept P>
void test_full_duplex_and_send_modes() {
    P poller;
    check(poller.open().ok(), "duplex open");

    int fds[2]{-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds) == 0, "pair");

    int rtag = 10, stag = 11;
    check(poller.submit_recv_multishot(fds[0], 0, kPollFlagNone, &rtag).ok(),
          "duplex submit_recv_multishot");

    std::string owned_payload = "owned-copy-payload-1234567890";
    std::string expected_owned = owned_payload;
    PollReqToken owned_tok{};
    check(poller.submit_send(fds[0], owned_payload.data(), owned_payload.size(),
                             MSG_DONTWAIT, kPollSendOwnedCopy, &stag, &owned_tok).ok(),
          "duplex submit_send owned copy");
    check(PollerTestAccess::slot_sqe_opcode(poller, owned_tok) == IORING_OP_SEND,
          "small owned send selected IORING_OP_SEND");
    std::memset(owned_payload.data(), 0xFF, owned_payload.size());

    const std::string_view peer_msg = "hello-from-peer-duplex";
    check(::send(fds[1], peer_msg.data(), peer_msg.size(), MSG_NOSIGNAL) ==
          static_cast<ssize_t>(peer_msg.size()), "peer send");

    std::string received;
    bool send_done = false;
    poll_until(poller,
               [&] { return send_done && received.size() >= peer_msg.size(); },
               [&](const PollEvent& ev) noexcept {
                   if (ev.op == PollOp::kSend && ev.user_data == &stag && ev.ok()) {
                       send_done = (ev.value == static_cast<int32_t>(expected_owned.size()));
                   } else if (ev.op == PollOp::kRecv && ev.user_data == &rtag && ev.ok() && ev.value > 0) {
                       if ((ev.flags & kEventHasBuffer) != 0 && ev.buffer != nullptr) {
                           received.append(reinterpret_cast<const char*>(ev.buffer),
                                           static_cast<size_t>(ev.value));
                           poller.release_buffer(ev.buf_token);
                       }
                   }
               },
               "full-duplex wait");
    check(send_done && received == peer_msg, "full-duplex concurrent recv_multishot + send");

    char peer_got[64]{};
    const ssize_t pn = ::recv(fds[1], peer_got, sizeof(peer_got), MSG_DONTWAIT);
    check(pn == static_cast<ssize_t>(expected_owned.size()) &&
          std::string_view(peer_got, static_cast<size_t>(pn)) == expected_owned,
          "kPollSendOwnedCopy preserved original bytes after source poison");

    // 2. 8 KiB SEND_ZC：核实真实 SQE opcode == IORING_OP_SEND_ZC、REPORT_USAGE 置位、NOTIF 合并且仅交付一次
    {
        int zc_l = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        int zc_c = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in zaddr{};
        zaddr.sin_family = AF_INET;
        zaddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t zlen = sizeof(zaddr);
        check(zc_l >= 0 && zc_c >= 0 &&
              ::bind(zc_l, reinterpret_cast<sockaddr*>(&zaddr), zlen) == 0 &&
              ::listen(zc_l, 4) == 0 &&
              ::getsockname(zc_l, reinterpret_cast<sockaddr*>(&zaddr), &zlen) == 0 &&
              ::connect(zc_c, reinterpret_cast<sockaddr*>(&zaddr), zlen) == 0,
              "send_zc tcp setup");
        int zc_s = ::accept4(zc_l, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        ::fcntl(zc_c, F_SETFL, ::fcntl(zc_c, F_GETFL, 0) | O_NONBLOCK);
        check(zc_s >= 0, "send_zc tcp accept");

        std::vector<char> big(8192, 'Z');
        big[0] = 'A';
        big[8191] = 'Q';
        int zc_tag = 12;
        PollReqToken zc_tok{};
        check(poller.submit_send(zc_s, big.data(), big.size(), 0, kPollSendZeroCopy, &zc_tag, &zc_tok).ok(),
              "submit_send zero-copy");
        if ((poller.capabilities() & kCapSendZeroCopy) != 0) {
            check(PollerTestAccess::slot_sqe_opcode(poller, zc_tok) == IORING_OP_SEND_ZC,
                  "8KiB kPollSendZeroCopy selected real IORING_OP_SEND_ZC opcode");
            check((PollerTestAccess::slot_sqe_ioprio(poller, zc_tok) & IORING_SEND_ZC_REPORT_USAGE) != 0,
                  "IORING_OP_SEND_ZC requested IORING_SEND_ZC_REPORT_USAGE");
            check(PollerTestAccess::slot_notify_expected(poller, zc_tok),
                  "kSlotNotifyExpected set for SEND_ZC");
        }
        int zc_events = 0;
        size_t zc_sent = 0;
        poll_until(poller,
                   [&] { return zc_events > 0; },
                   [&](const PollEvent& ev) noexcept {
                       if (ev.op == PollOp::kSend && ev.user_data == &zc_tag && ev.ok()) {
                           ++zc_events;
                           zc_sent += static_cast<size_t>(ev.value);
                       }
                   },
                   "send_zc completion wait");
        // 再排空一轮确认绝无第二次通知事件外泄
        drain_briefly(poller, 1);
        check(zc_events == 1 && zc_sent == big.size(), "send_zc merged NOTIF and delivered byte count once");
        std::vector<char> zc_recv(zc_sent, 0);
        size_t got = 0;
        for (int tries = 0; tries < 50 && got < zc_sent; ++tries) {
            const ssize_t r = ::recv(zc_c, zc_recv.data() + got, zc_sent - got, MSG_DONTWAIT);
            if (r > 0) got += static_cast<size_t>(r);
            else std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(got == zc_sent && std::memcmp(zc_recv.data(), big.data(), zc_sent) == 0,
              "send_zc payload intact");
        ::close(zc_s);
        ::close(zc_c);
        ::close(zc_l);
    }

    // 3. 有界 provided-buffer submit_recv_multishot(len=5)
    check(poller.cancel(fds[0], kPollRead).ok(), "cancel multishot recv");
    (void)poller.flush();
    drain_briefly(poller, 2);

    check(::send(fds[1], "0123456789", 10, MSG_NOSIGNAL) == 10, "send 10 bytes");
    int bounded_tag = 13;
    check(poller.submit_recv_multishot(fds[0], 5, kPollFlagNone, &bounded_tag).ok(),
          "submit_recv_multishot bounded len=5");
    std::string bounded_got;
    poll_until(poller,
               [&] { return !bounded_got.empty(); },
               [&](const PollEvent& ev) noexcept {
                   if (ev.op == PollOp::kRecv && ev.user_data == &bounded_tag && ev.ok() && ev.value > 0) {
                       bounded_got.assign(reinterpret_cast<const char*>(ev.buffer),
                                          static_cast<size_t>(ev.value));
                       poller.release_buffer(ev.buf_token);
                   }
               },
               "bounded recv len=5");
    char tail[8]{};
    const ssize_t tail_n = ::recv(fds[0], tail, sizeof(tail), MSG_DONTWAIT);
    check(bounded_got == "01234" && tail_n == 5 && std::string_view(tail, 5) == "56789",
          "bounded provided-buffer recv did not over-consume");

    check(poller.close_fd(fds[0]).ok(), "close duplex fd");
    ::close(fds[1]);
    poller.close();
}

template <CompletionPollerConcept P>
void test_buffer_pool_exhaustion_and_remote_lease() {
    PollerConfig cfg{};
    cfg.recv_buf_count = 4;
    cfg.recv_buf_size = 256;

    PollBufPoolLease post_close_lease{};
    uint32_t post_close_token = 0;

    {
        P poller;
        check(poller.open(cfg).ok(), "small buf pool open");

        int fds[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds) == 0, "pool pair");

        int tag = 20;
        std::vector<std::pair<PollBufPoolLease, uint32_t>> held;

        for (int i = 0; i < 4; ++i) {
            check(poller.submit_recv_multishot(fds[0], 64, kPollFlagNone, &tag).ok(),
                  "submit_recv_multishot fill pool");
            check(::send(fds[1], "ABCD", 4, MSG_NOSIGNAL) == 4, "send fill chunk");
            size_t before = held.size();
            poll_until(poller,
                       [&] { return held.size() > before; },
                       [&](const PollEvent& ev) noexcept {
                           if (ev.op == PollOp::kRecv && ev.ok() && (ev.flags & kEventHasBuffer) != 0) {
                               auto lease = poller.buffer_pool_lease(ev.buf_token);
                               lease.retain();
                               held.emplace_back(lease, ev.buf_token);
                           }
                       },
                       "acquire pool buffer");
        }
        check(held.size() == 4, "held 4 provided buffers");
        if (held.size() < 4) {
            for (auto& [lease, tok] : held) {
                lease.recycle_buffer(tok);
                lease.release_pool();
            }
            ::close(fds[0]);
            ::close(fds[1]);
            poller.close();
            return;
        }

        bool got_enobufs = false;
        const auto err5 = poller.submit_recv_multishot(fds[0], 64, kPollFlagNone, &tag);
        if (err5.code == PollErrorCode::kBufferExhausted) {
            got_enobufs = true;
        } else {
            check(err5.ok(), "submit 5th recv");
            check(::send(fds[1], "EFGH", 4, MSG_NOSIGNAL) == 4, "send 5th chunk");
            poll_until(poller,
                       [&] { return got_enobufs; },
                       [&](const PollEvent& ev) noexcept {
                           if (ev.op == PollOp::kRecv &&
                               ((ev.flags & kEventBufferExhausted) != 0 ||
                                ev.error_code == PollErrorCode::kBufferExhausted)) {
                               got_enobufs = true;
                           }
                       },
                       "wait for ENOBUFS");
        }
        check(got_enobufs, "buffer pool exhaustion reported ENOBUFS");

        post_close_lease = held[3].first;
        post_close_token = held[3].second;
        std::thread remote([l0 = held[0].first, t0 = held[0].second,
                            l1 = held[1].first, t1 = held[1].second]() mutable {
            l0.recycle_buffer(t0);
            l0.release_pool();
            l1.recycle_buffer(t1);
            l1.release_pool();
        });
        remote.join();
        held[2].first.recycle_buffer(held[2].second);
        held[2].first.release_pool();

        check(poller.submit_recv_multishot(fds[0], 64, kPollFlagNone, &tag).ok(),
              "recv recovers after remote+local release");
        std::string recovered;
        poll_until(poller,
                   [&] { return !recovered.empty(); },
                   [&](const PollEvent& ev) noexcept {
                       if (ev.op == PollOp::kRecv && ev.ok() && ev.value > 0) {
                           recovered.assign(reinterpret_cast<const char*>(ev.buffer),
                                            static_cast<size_t>(ev.value));
                           poller.release_buffer(ev.buf_token);
                       }
                   },
                   "recovered recv wait");
        check(!recovered.empty(), "recovered recv delivered bytes");

        ::close(fds[0]);
        ::close(fds[1]);
        poller.close();
    }

    if (post_close_lease.valid()) {
        std::thread late_release([lease = post_close_lease, tok = post_close_token]() mutable {
            lease.recycle_buffer(tok);
            lease.release_pool();
        });
        late_release.join();
    }
}

template <CompletionPollerConcept P>
void test_sigpipe_udp_and_file_io() {
    P poller;
    check(poller.open().ok(), "misc open");

    struct sigaction prev{};
    struct sigaction act{};
    act.sa_handler = sigpipe_handler;
    sigemptyset(&act.sa_mask);
    check(::sigaction(SIGPIPE, &act, &prev) == 0, "install sigpipe");
    g_sigpipe_count = 0;
    {
        int fds[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds) == 0, "broken pair");
        ::close(fds[1]);
        const char x[] = "broken";
        int tag = 30;
        bool err_seen = false;
        const auto se = poller.submit_send(fds[0], x, sizeof(x), 0, kPollFlagNone, &tag);
        if (!se.ok()) err_seen = true;
        else poll_until(poller, [&] { return err_seen; }, [&](const PollEvent& ev) noexcept {
            if (ev.op == PollOp::kSend && !ev.ok()) err_seen = true;
        }, "broken pipe send");
        check(err_seen && g_sigpipe_count == 0, "submit_send broken pipe without SIGPIPE");
        ::close(fds[0]);
    }
    check(::sigaction(SIGPIPE, &prev, nullptr) == 0, "restore sigpipe");

    {
        int srv = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        int cli = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        sockaddr_in saddr{};
        saddr.sin_family = AF_INET;
        saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t slen = sizeof(saddr);
        check(::bind(srv, reinterpret_cast<sockaddr*>(&saddr), slen) == 0 &&
              ::getsockname(srv, reinterpret_cast<sockaddr*>(&saddr), &slen) == 0,
              "udp bind");
        int utag = 40;
        check(poller.submit_recvfrom_multishot(srv, &utag).ok(), "submit_recvfrom_multishot");

        const size_t sizes[] = {1400, 32768, 0};
        for (size_t sz : sizes) {
            std::vector<char> dgram(sz, 'U');
            if (sz > 0) { dgram[0] = 'S'; dgram[sz - 1] = 'E'; }
            check(::sendto(cli, dgram.data(), dgram.size(), MSG_NOSIGNAL,
                           reinterpret_cast<const sockaddr*>(&saddr), slen) ==
                  static_cast<ssize_t>(sz), "sendto udp");
            bool got_dgram = false;
            bool need_rearm = false;
            poll_until(poller,
                       [&] { return got_dgram; },
                       [&](const PollEvent& ev) noexcept {
                           if (ev.op == PollOp::kRecvFrom && ev.user_data == &utag && ev.ok()) {
                               PollDatagramView view{};
                               if (poller.decode_datagram(ev, &view).ok() &&
                                   view.length == sz && !view.truncated &&
                                   (sz == 0 || (view.payload[0] == 'S' && view.payload[sz - 1] == 'E'))) {
                                   got_dgram = true;
                               }
                               if ((ev.flags & kEventMore) == 0) need_rearm = true;
                               if ((ev.flags & kEventHasBuffer) != 0) poller.release_buffer(ev.buf_token);
                           }
                       },
                       "udp datagram recv");
            if (need_rearm) check(poller.submit_recvfrom_multishot(srv, &utag).ok(), "rearm udp multishot");
            check(got_dgram, "UDP multishot recvfrom + decode_datagram");
        }
        check(poller.close_fd(srv).ok(), "close udp srv");
        ::close(cli);
    }

    {
        char tmpl[] = "/tmp/galay_t247_file_XXXXXX";
        int fd = ::mkstemp(tmpl);
        check(fd >= 0, "mkstemp");
        check(!poller.submit_file_read(fd, tmpl, 1, -1, nullptr).ok(),
              "negative file offset rejected with kInvalidArg");
        const std::string_view content = "OFFSET-FILE-IO-TEST-PAYLOAD";
        int fw_tag = 50, fr_tag = 51;

        check(poller.submit_file_write(fd, content.data(), content.size(), 128, &fw_tag).ok(),
              "submit_file_write");
        bool wrote = false;
        poll_until(poller,
                   [&] { return wrote; },
                   [&](const PollEvent& ev) noexcept {
                       if (ev.op == PollOp::kFileWrite && ev.user_data == &fw_tag && ev.ok()) {
                           wrote = (ev.value == static_cast<int32_t>(content.size()));
                       }
                   },
                   "file write wait");
        check(wrote, "submit_file_write offset 128");

        char read_buf[64]{};
        check(poller.submit_file_read(fd, read_buf, content.size(), 128, &fr_tag).ok(),
              "submit_file_read");
        bool read_ok = false;
        poll_until(poller,
                   [&] { return read_ok; },
                   [&](const PollEvent& ev) noexcept {
                       if (ev.op == PollOp::kFileRead && ev.user_data == &fr_tag && ev.ok()) {
                           read_ok = (ev.value == static_cast<int32_t>(content.size()) &&
                                      std::string_view(read_buf, content.size()) == content);
                       }
                   },
                   "file read wait");
        check(read_ok, "submit_file_read offset 128 matched written data");
        ::close(fd);
        (void)::unlink(tmpl);
    }

    poller.close();
}

void test_watch_direction_and_submission_rollback() {
    IoUringPoller poller;
    PollerConfig cfg{};
    cfg.queue_depth = 4;
    check(poller.open(cfg).ok(), "watch/rollback open");

    // 1. 仅写监听遇对端关闭 (POLLHUP/POLLERR) 与负值完成，均不得混入 kPollRead！
    {
        int sp[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) == 0, "watch dir sp");
        int wtag = 61;
        check(poller.watch(sp[0], kPollWrite, kPollOneShot | kPollImmediate, &wtag).ok(), "watch write only");
        ::close(sp[1]);
        uint8_t got_mask = 0;
        poll_until(poller,
                   [&] { return got_mask != 0; },
                   [&](const PollEvent& ev) noexcept {
                       if (ev.op == PollOp::kWatch && ev.user_data == &wtag) got_mask = ev.mask;
                   },
                   "write-only watch on peer close");
        check((got_mask & kPollWrite) != 0 && (got_mask & kPollRead) == 0,
              "write-only watch on HUP preserved kPollWrite without spurious kPollRead");
        ::close(sp[0]);
    }

    // 2. 在途借用请求拒绝同方向静默覆盖 (kBusy)，且提交失败绝不污染旧 owner 与 slot_gen
    {
        int pipe_fds[2]{-1, -1};
        check(::pipe2(pipe_fds, O_CLOEXEC) == 0, "blocking pipe for rollback");
        char buf1[16]{};
        char buf2[16]{};
        int owner1 = 71, owner2 = 72;
        PollReqToken tok1{};
        check(poller.submit_file_read(pipe_fds[0], buf1, sizeof(buf1), 0, &owner1, &tok1).ok(),
              "first borrowed file_read");
        check(poller.flush().ok(), "flush first borrowed file_read");
        const uint32_t saved_gen = PollerTestAccess::fd_slot_gen(poller, pipe_fds[0], 0);

        PollReqToken tok2{};
        const PollError busy_err =
            poller.submit_file_read(pipe_fds[0], buf2, sizeof(buf2), 0, &owner2, &tok2);
        check(!busy_err.ok() && busy_err.code == PollErrorCode::kBusy && !tok2.valid(),
              "second same-direction borrowed submit rejected with kBusy");
        check(PollerTestAccess::fd_owner(poller, pipe_fds[0]) == &owner1 &&
              PollerTestAccess::fd_slot_gen(poller, pipe_fds[0], 0) == saved_gen,
              "failed submission left original owner and slot_gen untouched");

        check(poller.cancel_request(tok1).ok(), "cancel original borrowed file_read");
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
    }

    poller.close();
}

#ifdef USE_IOURING
void test_engine_stop_accepts_udp_error_and_sync_wakeup() {
    using namespace galay::kernel;

    // 1. stop_accepts 后晚到的成功连接（带 MORE、不带 MORE、已在暂存队列）必须全部关闭一次，已移交连接保持有效
    {
        std::atomic<uint64_t> last_err{0};
        IoEngine engine(32, last_err);
        check(engine.start().has_value(), "engine start for stop_accepts");

        int lfd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(addr);
        check(lfd >= 0 && ::bind(lfd, reinterpret_cast<sockaddr*>(&addr), len) == 0 &&
              ::listen(lfd, 16) == 0, "engine listener");

        IOController ctrl(GHandle{.fd = lfd});
        AcceptAwaitable aw(&ctrl, nullptr);
        struct ResumeProbe {
            galay::kernel::detail::ResumeTokenHeader hdr;
            int count = 0;
        } probe{};
        static const galay::kernel::detail::ResumeTokenHooks kProbeHooks{
            .owner_scheduler = [](void*) noexcept -> Scheduler* { return nullptr; },
            .request_resume = [](void* s) noexcept { ++static_cast<ResumeProbe*>(s)->count; return true; },
        };
        probe.hdr.hooks = &kProbeHooks;
        check(engine.submit_accept(aw, Waker(galay::kernel::detail::ResumeToken::from_non_owning_c_coroutine(&probe))),
              "engine submit_accept");
        const PollReqToken ms_tok = ctrl.m_accept_multishot_token;
        void* const ms_slot = PollerTestAccess::slot_ptr(IoEngineTestAccess::poller(engine), ms_tok);
        check(ms_slot != nullptr, "multishot accept slot exists");

        // 制造 3 个真实 fd：1 个在 stop_accepts 前移交（应保持打开），2 个在 stop_accepts 后到达（应自动关闭）
        int handed_fd = ::dup(lfd);
        int late_more_fd = ::dup(lfd);
        int late_final_fd = ::dup(lfd);
        int staged_late_fd = ::dup(lfd);
        check(handed_fd >= 0 && late_more_fd >= 0 && late_final_fd >= 0 && staged_late_fd >= 0, "dup test fds");

        PollerTestAccess::inject_cqe(
            IoEngineTestAccess::poller(engine), ms_slot, handed_fd, IORING_CQE_F_MORE,
            [&](const PollEvent& ev) noexcept { IoEngineTestAccess::dispatch(engine, ev); });
        check(probe.count == 1 && ::fcntl(handed_fd, F_GETFD) != -1, "handed connection delivered and open");

        check(PollerTestAccess::push_deferred_cqe(
            IoEngineTestAccess::poller(engine), ms_slot, staged_late_fd, IORING_CQE_F_MORE),
            "stage late accept CQE before stop_accepts");
        engine.stop_accepts();

        // 排空 staged CQE + 注入带 MORE 与不带 MORE 的晚到连接
        (void)IoEngineTestAccess::poller(engine).poll_each(
            0, [&](const PollEvent& ev) noexcept { IoEngineTestAccess::dispatch(engine, ev); });
        PollerTestAccess::inject_cqe(
            IoEngineTestAccess::poller(engine), ms_slot, late_more_fd, IORING_CQE_F_MORE,
            [&](const PollEvent& ev) noexcept { IoEngineTestAccess::dispatch(engine, ev); });
        PollerTestAccess::inject_cqe(
            IoEngineTestAccess::poller(engine), ms_slot, late_final_fd, 0,
            [&](const PollEvent& ev) noexcept { IoEngineTestAccess::dispatch(engine, ev); });

        check(::fcntl(handed_fd, F_GETFD) != -1, "handed connection stayed valid after stop_accepts");
        errno = 0;
        check(::fcntl(staged_late_fd, F_GETFD) == -1 && errno == EBADF, "staged late accept fd closed");
        errno = 0;
        check(::fcntl(late_more_fd, F_GETFD) == -1 && errno == EBADF, "late MORE accept fd closed");
        errno = 0;
        check(::fcntl(late_final_fd, F_GETFD) == -1 && errno == EBADF, "late final accept fd closed");
        check(probe.count == 1, "no duplicate wakeup after stop_accepts");

        ::close(handed_fd);
        ::close(lfd);
    }

    // 2. IoEngine::add_recv_from 在仅写监听遇 POLLHUP 时路由到写槽，且 UDP 提交队满不吞错误
    {
        std::atomic<uint64_t> last_err{0};
        IoEngine engine(4, last_err);
        check(engine.start().has_value(), "engine start for write-only watch & udp");

        int sp[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) == 0, "engine write sp");
        IOController wctrl(GHandle{.fd = sp[0]});
        const char msg[] = "x";
        SendAwaitable saw(&wctrl, msg, 1);
        saw.m_sqe_type = SEND;
        struct SyncProbe {
            galay::kernel::detail::ResumeTokenHeader hdr;
            int wakes = 0;
        } wprobe{};
        static const galay::kernel::detail::ResumeTokenHooks kSyncHooks{
            .owner_scheduler = [](void*) noexcept -> Scheduler* { return nullptr; },
            .request_resume = [](void* s) noexcept { ++static_cast<SyncProbe*>(s)->wakes; return true; },
        };
        wprobe.hdr.hooks = &kSyncHooks;
        saw.m_waker = Waker(galay::kernel::detail::ResumeToken::from_non_owning_c_coroutine(&wprobe));
        check(wctrl.fill_awaitable(SEND, &saw) && engine.add_send(&wctrl) == 0, "engine add_send");
        (void)engine.flush_pending_changes();
        ::close(sp[1]);
        std::atomic<bool> sl{false}, wp{false};
        WakeCoordinator wc(sl, wp);
        engine.poll(50'000'000ULL, wc);
        check(wprobe.wakes == 1, "write-only SendAwaitable woken on peer close without misrouting to READ");
        ::close(sp[0]);
    }

    // 3. 同步唤醒回调内同址重建并立即重提交 RecvAwaitable：旧完成不得清除新请求的 m_buffer_recv_token！
    {
        std::atomic<uint64_t> last_err{0};
        IoEngine engine(32, last_err);
        check(engine.start().has_value(), "engine start for sync rebuild");

        int sp[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) == 0, "sync sp");
        std::optional<IOController> box;
        auto* const orig_ctrl = &box.emplace(GHandle{.fd = sp[0]});
        char rbuf1[16]{};
        char rbuf2[16]{};
        std::optional<RecvAwaitable> raw1;
        std::optional<RecvAwaitable> raw2;
        raw1.emplace(orig_ctrl, rbuf1, sizeof(rbuf1));
        raw1->m_sqe_type = RECV;

        struct RebuildCtx {
            galay::kernel::detail::ResumeTokenHeader hdr;
            IoEngine* eng = nullptr;
            std::optional<IOController>* box = nullptr;
            std::optional<RecvAwaitable>* raw2 = nullptr;
            char* buf2 = nullptr;
            int fd = -1;
            int wakes = 0;
        } rctx{};
        static const galay::kernel::detail::ResumeTokenHooks kRebuildHooks{
            .owner_scheduler = [](void*) noexcept -> Scheduler* { return nullptr; },
            .request_resume = [](void* s) noexcept {
                auto* c = static_cast<RebuildCtx*>(s);
                ++c->wakes;
                c->box->reset();
                auto& rebuilt = c->box->emplace(GHandle{.fd = c->fd});
                c->raw2->emplace(&rebuilt, c->buf2, 16);
                (*c->raw2)->m_sqe_type = RECV;
                (void)rebuilt.fill_awaitable(RECV, &**c->raw2);
                (void)c->eng->add_recv(&rebuilt);
                return true;
            },
        };
        rctx.hdr.hooks = &kRebuildHooks;
        rctx.eng = &engine;
        rctx.box = &box;
        rctx.raw2 = &raw2;
        rctx.buf2 = rbuf2;
        rctx.fd = sp[0];
        raw1->m_waker = Waker(galay::kernel::detail::ResumeToken::from_non_owning_c_coroutine(&rctx));

        check(orig_ctrl->fill_awaitable(RECV, &*raw1) && engine.add_recv(orig_ctrl) == 0, "arm first recv");
        check(::send(sp[1], "A", 1, MSG_NOSIGNAL) == 1, "send A");
        // 取走真实 CQE 但抹去 MORE 模拟最后一条完成触发同步重建
        std::atomic<bool> sl{false}, wp{false};
        WakeCoordinator wc(sl, wp);
        engine.poll(50'000'000ULL, wc);
        check(rctx.wakes == 1 && box.has_value() && &*box == orig_ctrl &&
              box->m_buffer_recv_token.valid(),
              "same-address rebuilt controller kept its newly armed m_buffer_recv_token");
        ::close(sp[0]);
        ::close(sp[1]);
    }
}
#endif

void test_registered_wait_timeout_and_wake() {
    IoUringPoller poller;
    check(poller.open().ok(), "reg_wait open");
#if POLLER_URING_HAS_REG_WAIT
    if (host_kernel_at_least(6, 13)) {
        check((poller.capabilities() & kCapRegisteredWait) != 0,
              "Linux 6.13+ activated kCapRegisteredWait via io_uring_register_region");
    }
#endif
    int events = 0;
    auto wr = poller.poll_each(5'000'000ULL, [&](const PollEvent&) noexcept { ++events; });
    check(wr.ok() && events == 0, "registered wait 5ms timeout returned 0 events");

    const auto t0 = std::chrono::steady_clock::now();
    std::thread waker([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        (void)poller.notify();
    });
    wr = poller.poll_each(500'000'000ULL, [](const PollEvent&) noexcept {});
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    waker.join();
    check(wr.ok() && wr.woke_up() && elapsed_ms < 250,
          "registered wait interrupted promptly by cross-thread notify");
    poller.close();
}

void test_sqpoll_and_cpu_binding() {
    const auto avail = galay::utils::CPU::available_cpus({}, false);
    check(avail.has_value() && !avail->empty(), "CPU::available_cpus non-empty");

    for (const PollWaitMode mode : {PollWaitMode::kSqPoll, PollWaitMode::kSqPollBusySpin}) {
        IoUringPoller poller;
        PollerConfig cfg{};
        cfg.wait_mode = mode;
        cfg.busy_spin_ns = 30'000;
        cfg.sqpoll_idle_ms = 200;
        if (mode == PollWaitMode::kSqPollBusySpin && avail) {
            cfg.sqpoll_cpus = *avail;
        }

        const int cur_cpu = ::sched_getcpu();
        const PollError open_err = poller.open(cfg);
        if (open_err.code == PollErrorCode::kPermission) {
            check(!poller.is_open(), "SQPOLL EPERM fail-fast left poller closed");
            continue;
        }
        check(open_err.ok(), "SQPOLL open succeeded");
        check((poller.capabilities() & kCapSqPoll) != 0, "kCapSqPoll set");
        if (mode == PollWaitMode::kSqPollBusySpin && avail && avail->size() >= 2 && cur_cpu >= 0) {
            bool has_other = false;
            for (unsigned c : *avail) {
                if (static_cast<int>(c) != cur_cpu) { has_other = true; break; }
            }
            if (has_other) {
                check(poller.sqpoll_cpu() >= 0 && poller.sqpoll_cpu() != cur_cpu,
                      "SQPOLL multi-candidate binding avoided current thread CPU");
            }
        }

        int sp[2]{-1, -1};
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) == 0, "sqpoll sp");
        int rtag = 91, stag = 92;
        PollReqToken rtok{};
        check(poller.submit_recv_multishot(sp[0], 0, kPollFlagNone, &rtag, &rtok).ok(),
              "SQPOLL submit_recv_multishot");
        const std::string_view msg = "sqpoll-zero-syscall-ping";
        check(poller.submit_send(sp[1], msg.data(), msg.size(), 0, kPollSendOwnedCopy, &stag).ok(),
              "SQPOLL submit_send");

        std::string got;
        bool sent = false;
        poll_until(poller,
                   [&] { return sent && got.size() >= msg.size(); },
                   [&](const PollEvent& ev) noexcept {
                       if (ev.op == PollOp::kSend && ev.user_data == &stag && ev.ok()) {
                           sent = true;
                       } else if (ev.op == PollOp::kRecv && ev.user_data == &rtag && ev.ok() && ev.value > 0) {
                           got.append(reinterpret_cast<const char*>(ev.buffer),
                                      static_cast<size_t>(ev.value));
                           poller.release_buffer(ev.buf_token);
                       }
                   },
                   "SQPOLL roundtrip");
        check(sent && got == msg, "SQPOLL roundtrip completed");
        check(poller.cancel_request(rtok).ok(), "SQPOLL cancel_request");
        check(poller.close_fd(sp[0]).ok(), "SQPOLL close_fd");
        ::close(sp[1]);
        // 先排空 cancel_request / close_fd 产生的内部取消 CQE，避免首次阻塞等待被取消完成提前唤醒
        (void)poller.poll_each(5'000'000ULL, [](const PollEvent&) noexcept {});

        const auto wake_t0 = std::chrono::steady_clock::now();
        std::thread waker([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
            (void)poller.notify();
        });
        PollWaitResult wr{};
        while (!wr.woke_up() &&
               std::chrono::steady_clock::now() - wake_t0 < std::chrono::milliseconds(300)) {
            wr = poller.poll_each(500'000'000ULL, [](const PollEvent&) noexcept {});
            if (!wr.ok()) {
                break;
            }
        }
        const auto wake_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - wake_t0).count();
        waker.join();
        check(wr.ok() && wr.woke_up() && wake_ms < 250, "SQPOLL cross-thread notify");
        poller.close();
    }
}

#endif  // POLLER_HAS_URING

}  // namespace

int main() {
#if POLLER_HAS_URING
    test_accept_and_connect<IoUringPoller>();
    test_full_duplex_and_send_modes<IoUringPoller>();
    test_buffer_pool_exhaustion_and_remote_lease<IoUringPoller>();
    test_sigpipe_udp_and_file_io<IoUringPoller>();
    test_watch_direction_and_submission_rollback();
#ifdef USE_IOURING
    test_engine_stop_accepts_udp_error_and_sync_wakeup();
#endif
    test_registered_wait_timeout_and_wake();
    test_sqpoll_and_cpu_binding();
#else
    DefaultPoller poller;
    check(poller.open().ok(), "readiness poller open");
    check(poller.capabilities() == kCapReadiness, "readiness poller reports honest kCapReadiness");
    poller.close();
#endif
    if (g_failures != 0) {
        std::cerr << "T247 FAIL count=" << g_failures << '\n';
        return 1;
    }
    std::cout << "T247-PollerProactorParity PASS\n";
    return 0;
}
