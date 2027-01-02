/**
 * @file b45_raw_poller_hotpath.cc
 * @brief 零开销抽象微基准（加固版）：直接对比 common/poller::poll_each 与裸 epoll_wait / 裸 liburing
 *        在单包 (batch=1)、64 路批量收割 (batch=64)、有限超时等待 (timed10ms 提前到达 & timed50us 空等到期,
 *        验证 Linux 6.13+ registered wait) 及可选超低延迟模式 (SQPOLL + BusySpin) 下的吞吐、延迟与零堆分配。
 *        支持 `--poller-first` 在同一后端内交替 raw / poller 测量顺序；任何阶段失败返回非零退出码。
 */

#include "../common/benchmark_environment.h"
#include <galay/cpp/galay-kernel/common/poller/poller.h>
#include <galay/cpp/galay-utils/system/cpu.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <new>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

#if POLLER_HAS_EPOLL
#include <sys/epoll.h>
#endif

#if POLLER_HAS_URING
#include <liburing.h>
#include <sys/eventfd.h>
#endif

namespace {

std::atomic<uint64_t> g_alloc_count{0};
thread_local bool g_track_allocs = false;

inline void* tracked_alloc(std::size_t size, std::size_t align, bool nothrow) noexcept {
    if (g_track_allocs) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    const std::size_t eff_size = size == 0 ? 1 : size;
    void* p = nullptr;
    if (align > alignof(std::max_align_t)) {
        if (::posix_memalign(&p, align, eff_size) != 0) p = nullptr;
    } else {
        p = std::malloc(eff_size);
    }
    if (!p && !nothrow) std::abort();
    return p;
}

}  // namespace

// 拦截测量线程常规、数组及对齐 operator new 分配（注：直接调用 libc malloc/posix_memalign 不经过 operator new）
void* operator new(std::size_t size) { return tracked_alloc(size, alignof(std::max_align_t), false); }
void* operator new[](std::size_t size) { return tracked_alloc(size, alignof(std::max_align_t), false); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return tracked_alloc(size, alignof(std::max_align_t), true); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return tracked_alloc(size, alignof(std::max_align_t), true); }
void* operator new(std::size_t size, std::align_val_t al) { return tracked_alloc(size, static_cast<std::size_t>(al), false); }
void* operator new[](std::size_t size, std::align_val_t al) { return tracked_alloc(size, static_cast<std::size_t>(al), false); }
void* operator new(std::size_t size, std::align_val_t al, const std::nothrow_t&) noexcept { return tracked_alloc(size, static_cast<std::size_t>(al), true); }
void* operator new[](std::size_t size, std::align_val_t al, const std::nothrow_t&) noexcept { return tracked_alloc(size, static_cast<std::size_t>(al), true); }

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }

namespace {

using Clock = std::chrono::steady_clock;

struct BenchResult {
    double ops_per_sec = 0.0;
    double ns_per_op = 0.0;
    uint64_t steady_allocs = 0;
    uint64_t checksum = 0;
    bool valid = false;
};

BenchResult fail_stage(const char* bench_name, const char* stage) {
    std::cerr << "[B45 FAIL] " << bench_name << " failed at stage: " << stage << '\n';
    return {};
}

template <typename RawFn, typename WrapFn>
void run_and_print_pair(const char* label, bool poller_first, RawFn&& raw_fn, WrapFn&& wrap_fn, bool& all_ok) {
    BenchResult raw{};
    BenchResult wrap{};
    if (poller_first) {
        wrap = wrap_fn();
        raw = raw_fn();
    } else {
        raw = raw_fn();
        wrap = wrap_fn();
    }
    const double overhead_pct =
        raw.ns_per_op > 0.0 ? ((wrap.ns_per_op - raw.ns_per_op) / raw.ns_per_op) * 100.0 : 0.0;
    std::cout << "B45 " << label
              << " order=" << (poller_first ? "poller_first" : "raw_first")
              << " raw_ops_s=" << raw.ops_per_sec
              << " raw_ns=" << raw.ns_per_op
              << " poller_ops_s=" << wrap.ops_per_sec
              << " poller_ns=" << wrap.ns_per_op
              << " overhead_pct=" << overhead_pct
              << " raw_allocs=" << raw.steady_allocs
              << " steady_allocs=" << wrap.steady_allocs
              << " checksum=" << wrap.checksum << '\n';
    if (!raw.valid || !wrap.valid || raw.steady_allocs != 0 || wrap.steady_allocs != 0 ||
        raw.checksum != wrap.checksum) {
        std::cerr << "[B45 FAIL] pair validation failed for " << label << '\n';
        all_ok = false;
    }
}

#if POLLER_HAS_EPOLL
BenchResult bench_raw_epoll(int iterations) {
    int epfd = ::epoll_create1(EPOLL_CLOEXEC);
    int sp[2]{-1, -1};
    if (epfd < 0 || ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) != 0) {
        if (epfd >= 0) ::close(epfd);
        return fail_stage("raw_epoll", "init");
    }
    epoll_event reg{};
    reg.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
    reg.data.fd = sp[0];
    if (::epoll_ctl(epfd, EPOLL_CTL_ADD, sp[0], &reg) != 0) {
        ::close(sp[0]); ::close(sp[1]); ::close(epfd);
        return fail_stage("raw_epoll", "epoll_ctl");
    }

    auto* events = new (std::nothrow) epoll_event[1024];
    if (!events) {
        ::close(sp[0]); ::close(sp[1]); ::close(epfd);
        return fail_stage("raw_epoll", "alloc_events");
    }

    const char b = 'x';
    for (int i = 0; i < 2000; ++i) {
        if (::send(sp[1], &b, 1, MSG_NOSIGNAL) != 1) { delete[] events; ::close(sp[0]); ::close(sp[1]); ::close(epfd); return fail_stage("raw_epoll", "warmup_send"); }
        const int n = ::epoll_wait(epfd, events, 1024, -1);
        char r = 0;
        if (n != 1 || ::recv(sp[0], &r, 1, MSG_DONTWAIT) != 1 || r != b) {
            delete[] events; ::close(sp[0]); ::close(sp[1]); ::close(epfd);
            return fail_stage("raw_epoll", "warmup_recv");
        }
    }

    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    uint64_t checksum = 0;
    uint64_t events_seen = 0;
    bool io_ok = true;
    for (int i = 0; i < iterations; ++i) {
        if (::send(sp[1], &b, 1, MSG_NOSIGNAL) != 1) { io_ok = false; break; }
        const int n = ::epoll_wait(epfd, events, 1024, -1);
        if (n != 1) { io_ok = false; break; }
        char r = 0;
        if (::recv(sp[0], &r, 1, MSG_DONTWAIT) != 1) { io_ok = false; break; }
        checksum += static_cast<uint8_t>(r);
        ++events_seen;
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);

    delete[] events;
    const bool close_ok = (::close(sp[0]) == 0 && ::close(sp[1]) == 0 && ::close(epfd) == 0);
    const uint64_t expected = static_cast<uint64_t>(iterations) * static_cast<uint8_t>('x');
    if (!io_ok || !close_ok || events_seen != static_cast<uint64_t>(iterations) || checksum != expected) {
        return fail_stage("raw_epoll", "measure_or_checksum");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {iterations / secs, secs * 1e9 / iterations, alloc_after - alloc_before, checksum, true};
}

BenchResult bench_epoll_poller(int iterations) {
    using namespace galay::poller;
    EpollPoller poller;
    if (!poller.open().ok()) return fail_stage("epoll_poller", "open");
    int sp[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) != 0) {
        return fail_stage("epoll_poller", "socketpair");
    }
    int tag = 1;
    if (!poller.watch(sp[0], kPollRead, kPollEdge | kPollImmediate, &tag).ok()) {
        ::close(sp[0]); ::close(sp[1]);
        return fail_stage("epoll_poller", "watch");
    }

    const char b = 'x';
    for (int i = 0; i < 2000; ++i) {
        if (::send(sp[1], &b, 1, MSG_NOSIGNAL) != 1) { ::close(sp[0]); ::close(sp[1]); return fail_stage("epoll_poller", "warmup_send"); }
        char r = 0;
        const auto wr = poller.poll_each(kPollWaitInfinite, [&](const PollEvent&) noexcept {
            (void)::recv(sp[0], &r, 1, MSG_DONTWAIT);
        });
        if (!wr.ok() || wr.count != 1 || r != b) { ::close(sp[0]); ::close(sp[1]); return fail_stage("epoll_poller", "warmup_poll"); }
    }

    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    uint64_t checksum = 0;
    uint64_t events_seen = 0;
    bool io_ok = true;
    for (int i = 0; i < iterations; ++i) {
        if (::send(sp[1], &b, 1, MSG_NOSIGNAL) != 1) { io_ok = false; break; }
        const auto wr = poller.poll_each(kPollWaitInfinite, [&](const PollEvent&) noexcept {
            char r = 0;
            if (::recv(sp[0], &r, 1, MSG_DONTWAIT) == 1) {
                checksum += static_cast<uint8_t>(r);
                ++events_seen;
            }
        });
        if (!wr.ok() || wr.count != 1) { io_ok = false; break; }
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);

    const bool close_ok = (::close(sp[0]) == 0 && ::close(sp[1]) == 0);
    poller.close();
    const uint64_t expected = static_cast<uint64_t>(iterations) * static_cast<uint8_t>('x');
    if (!io_ok || !close_ok || events_seen != static_cast<uint64_t>(iterations) || checksum != expected) {
        return fail_stage("epoll_poller", "measure_or_checksum");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {iterations / secs, secs * 1e9 / iterations, alloc_after - alloc_before, checksum, true};
}

BenchResult bench_raw_epoll_batch64(int rounds) {
    constexpr int kBatch = 64;
    int epfd = ::epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) return fail_stage("raw_epoll_batch64", "init");
    std::array<std::array<int, 2>, kBatch> sps{};
    for (auto& p : sps) p = {-1, -1};
    for (int i = 0; i < kBatch; ++i) {
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sps[i].data()) != 0) {
            for (auto& p : sps) { if (p[0] >= 0) ::close(p[0]); if (p[1] >= 0) ::close(p[1]); }
            ::close(epfd);
            return fail_stage("raw_epoll_batch64", "socketpair");
        }
        epoll_event reg{};
        reg.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
        reg.data.fd = sps[i][0];
        if (::epoll_ctl(epfd, EPOLL_CTL_ADD, sps[i][0], &reg) != 0) {
            for (auto& p : sps) { if (p[0] >= 0) ::close(p[0]); if (p[1] >= 0) ::close(p[1]); }
            ::close(epfd);
            return fail_stage("raw_epoll_batch64", "epoll_ctl");
        }
    }

    epoll_event events[128];
    const char b = 'x';
    for (int r = 0; r < 64; ++r) {
        for (int i = 0; i < kBatch; ++i) {
            if (::send(sps[i][1], &b, 1, MSG_NOSIGNAL) != 1) return fail_stage("raw_epoll_batch64", "warmup_send");
        }
        int got = 0;
        while (got < kBatch) {
            const int n = ::epoll_wait(epfd, events, 128, -1);
            if (n <= 0) return fail_stage("raw_epoll_batch64", "warmup_wait");
            for (int j = 0; j < n; ++j) {
                char ch = 0;
                if (::recv(events[j].data.fd, &ch, 1, MSG_DONTWAIT) == 1) ++got;
            }
        }
    }

    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    uint64_t checksum = 0;
    uint64_t total_got = 0;
    bool io_ok = true;
    for (int r = 0; r < rounds && io_ok; ++r) {
        for (int i = 0; i < kBatch; ++i) {
            if (::send(sps[i][1], &b, 1, MSG_NOSIGNAL) != 1) { io_ok = false; break; }
        }
        int got = 0;
        while (io_ok && got < kBatch) {
            const int n = ::epoll_wait(epfd, events, 128, -1);
            if (n <= 0) { io_ok = false; break; }
            for (int j = 0; j < n; ++j) {
                char ch = 0;
                if (::recv(events[j].data.fd, &ch, 1, MSG_DONTWAIT) == 1) {
                    checksum += static_cast<uint8_t>(ch);
                    ++got;
                    ++total_got;
                }
            }
        }
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);

    bool close_ok = true;
    for (auto& p : sps) { close_ok = (::close(p[0]) == 0) && close_ok; close_ok = (::close(p[1]) == 0) && close_ok; }
    close_ok = (::close(epfd) == 0) && close_ok;
    const uint64_t total_ops = static_cast<uint64_t>(rounds) * kBatch;
    if (!io_ok || !close_ok || total_got != total_ops || checksum != total_ops * static_cast<uint8_t>('x')) {
        return fail_stage("raw_epoll_batch64", "measure_or_checksum");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {total_ops / secs, secs * 1e9 / total_ops, alloc_after - alloc_before, checksum, true};
}

BenchResult bench_epoll_poller_batch64(int rounds) {
    using namespace galay::poller;
    constexpr int kBatch = 64;
    EpollPoller poller;
    if (!poller.open().ok()) return fail_stage("epoll_poller_batch64", "open");
    std::array<std::array<int, 2>, kBatch> sps{};
    for (auto& p : sps) p = {-1, -1};
    std::array<int, kBatch> tags{};
    for (int i = 0; i < kBatch; ++i) {
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sps[i].data()) != 0) {
            return fail_stage("epoll_poller_batch64", "socketpair");
        }
        tags[i] = i + 1;
        if (!poller.watch(sps[i][0], kPollRead, kPollEdge | kPollImmediate, &tags[i]).ok()) {
            return fail_stage("epoll_poller_batch64", "watch");
        }
    }

    const char b = 'x';
    for (int r = 0; r < 64; ++r) {
        for (int i = 0; i < kBatch; ++i) {
            if (::send(sps[i][1], &b, 1, MSG_NOSIGNAL) != 1) return fail_stage("epoll_poller_batch64", "warmup_send");
        }
        int got = 0;
        while (got < kBatch) {
            const auto wr = poller.poll_each(kPollWaitInfinite, [&](const PollEvent& ev) noexcept {
                char ch = 0;
                if (::recv(ev.fd, &ch, 1, MSG_DONTWAIT) == 1) ++got;
            });
            if (!wr.ok()) return fail_stage("epoll_poller_batch64", "warmup_poll");
        }
    }

    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    uint64_t checksum = 0;
    uint64_t total_got = 0;
    bool io_ok = true;
    for (int r = 0; r < rounds && io_ok; ++r) {
        for (int i = 0; i < kBatch; ++i) {
            if (::send(sps[i][1], &b, 1, MSG_NOSIGNAL) != 1) { io_ok = false; break; }
        }
        int got = 0;
        while (io_ok && got < kBatch) {
            const auto wr = poller.poll_each(kPollWaitInfinite, [&](const PollEvent& ev) noexcept {
                char ch = 0;
                if (::recv(ev.fd, &ch, 1, MSG_DONTWAIT) == 1) {
                    checksum += static_cast<uint8_t>(ch);
                    ++got;
                    ++total_got;
                }
            });
            if (!wr.ok() || wr.count == 0) { io_ok = false; break; }
        }
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);

    bool close_ok = true;
    for (auto& p : sps) { close_ok = (::close(p[0]) == 0) && close_ok; close_ok = (::close(p[1]) == 0) && close_ok; }
    poller.close();
    const uint64_t total_ops = static_cast<uint64_t>(rounds) * kBatch;
    if (!io_ok || !close_ok || total_got != total_ops || checksum != total_ops * static_cast<uint8_t>('x')) {
        return fail_stage("epoll_poller_batch64", "measure_or_checksum");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {total_ops / secs, secs * 1e9 / total_ops, alloc_after - alloc_before, checksum, true};
}
#endif

#if POLLER_HAS_URING
bool init_raw_uring_bench(io_uring& ring, bool& ring_fd_reg, unsigned depth = 256) {
    ring_fd_reg = false;
    io_uring_params params{};
    params.flags =
#ifdef IORING_SETUP_NO_SQARRAY
        IORING_SETUP_NO_SQARRAY |
#endif
        IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_COOP_TASKRUN |
        IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
    if (io_uring_queue_init_params(depth, &ring, &params) < 0) {
        std::memset(&params, 0, sizeof(params));
        params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_COOP_TASKRUN |
                       IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
        if (io_uring_queue_init_params(depth, &ring, &params) < 0) {
            std::memset(&params, 0, sizeof(params));
            if (io_uring_queue_init_params(depth, &ring, &params) < 0) return false;
        }
    }
    ring_fd_reg = (io_uring_register_ring_fd(&ring) == 1);
    return true;
}

void exit_raw_uring_bench(io_uring& ring, bool ring_fd_reg) {
    if (ring_fd_reg) (void)io_uring_unregister_ring_fd(&ring);
    io_uring_queue_exit(&ring);
}

BenchResult bench_raw_uring(int iterations) {
    io_uring ring{};
    bool reg_fd = false;
    if (!init_raw_uring_bench(ring, reg_fd, 256)) return fail_stage("raw_uring", "init");

    // 对齐 IoUringPoller 常驻 eventfd 唤醒读 SQE，保证相同内核监控条件
    int evfd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    uint64_t evbuf = 0;
    int sp[2]{-1, -1};
    if (evfd < 0 || ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) != 0) {
        if (evfd >= 0) ::close(evfd);
        exit_raw_uring_bench(ring, reg_fd);
        return fail_stage("raw_uring", "socketpair");
    }

    int err = 0;
    constexpr unsigned kBufCount = 64;
    constexpr unsigned kBufSize = 256;
    const int mask = io_uring_buf_ring_mask(kBufCount);
    auto* br = io_uring_setup_buf_ring(&ring, kBufCount, 0, 0, &err);
    uint8_t* storage = static_cast<uint8_t*>(std::aligned_alloc(4096, kBufCount * kBufSize));
    if (!br || !storage) {
        if (br) io_uring_free_buf_ring(&ring, br, kBufCount, 0);
        std::free(storage);
        ::close(sp[0]); ::close(sp[1]); ::close(evfd);
        exit_raw_uring_bench(ring, reg_fd);
        return fail_stage("raw_uring", "buf_ring");
    }
    io_uring_buf_ring_init(br);
    for (unsigned i = 0; i < kBufCount; ++i) {
        io_uring_buf_ring_add(br, storage + i * kBufSize, kBufSize, static_cast<uint16_t>(i),
                              mask, static_cast<int>(i));
    }
    io_uring_buf_ring_advance(br, kBufCount);

    io_uring_sqe* wsqe = io_uring_get_sqe(&ring);
    io_uring_prep_read(wsqe, evfd, &evbuf, sizeof(evbuf), 0);
    io_uring_sqe_set_data64(wsqe, ~uint64_t{0});

    io_uring_sqe* sqe = io_uring_get_sqe(&ring);
    io_uring_prep_recv_multishot(sqe, sp[0], nullptr, 0, 0);
    sqe->flags |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = 0;
    io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(1));
    if (io_uring_submit(&ring) < 0) {
        io_uring_free_buf_ring(&ring, br, kBufCount, 0);
        std::free(storage);
        ::close(sp[0]); ::close(sp[1]); ::close(evfd);
        exit_raw_uring_bench(ring, reg_fd);
        return fail_stage("raw_uring", "submit");
    }

    const char b = 'x';
    for (int i = 0; i < 2000; ++i) {
        if (::send(sp[1], &b, 1, MSG_NOSIGNAL) != 1) return fail_stage("raw_uring", "warmup_send");
        io_uring_cqe* cqe = nullptr;
        if (io_uring_wait_cqe(&ring, &cqe) < 0 || !cqe || cqe->res != 1 || !(cqe->flags & IORING_CQE_F_BUFFER)) {
            return fail_stage("raw_uring", "warmup_wait");
        }
        const uint16_t bid = static_cast<uint16_t>(cqe->flags >> IORING_CQE_BUFFER_SHIFT);
        io_uring_cqe_seen(&ring, cqe);
        io_uring_buf_ring_add(br, storage + bid * kBufSize, kBufSize, bid, mask, 0);
        io_uring_buf_ring_advance(br, 1);
    }

    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    uint64_t checksum = 0;
    uint64_t events_seen = 0;
    bool io_ok = true;
    for (int i = 0; i < iterations; ++i) {
        if (::send(sp[1], &b, 1, MSG_NOSIGNAL) != 1) { io_ok = false; break; }
        io_uring_cqe* cqe = nullptr;
        if (io_uring_wait_cqe(&ring, &cqe) < 0 || cqe == nullptr ||
            cqe->res != 1 || (cqe->flags & IORING_CQE_F_BUFFER) == 0) {
            io_ok = false;
            break;
        }
        const uint16_t bid = static_cast<uint16_t>(cqe->flags >> IORING_CQE_BUFFER_SHIFT);
        checksum += storage[bid * kBufSize];
        ++events_seen;
        io_uring_cqe_seen(&ring, cqe);
        io_uring_buf_ring_add(br, storage + bid * kBufSize, kBufSize, bid, mask, 0);
        io_uring_buf_ring_advance(br, 1);
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);

    io_uring_free_buf_ring(&ring, br, kBufCount, 0);
    std::free(storage);
    exit_raw_uring_bench(ring, reg_fd);
    const bool close_ok = (::close(sp[0]) == 0 && ::close(sp[1]) == 0 && ::close(evfd) == 0);
    const uint64_t expected = static_cast<uint64_t>(iterations) * static_cast<uint8_t>('x');
    if (!io_ok || !close_ok || events_seen != static_cast<uint64_t>(iterations) || checksum != expected) {
        return fail_stage("raw_uring", "measure_or_checksum");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {iterations / secs, secs * 1e9 / iterations, alloc_after - alloc_before, checksum, true};
}

BenchResult bench_uring_poller(int iterations) {
    using namespace galay::poller;
    IoUringPoller poller;
    PollerConfig cfg{};
    cfg.queue_depth = 256;
    cfg.recv_buf_count = 64;
    cfg.recv_buf_size = 256;
    if (!poller.open(cfg).ok()) return fail_stage("uring_poller", "open");

    int sp[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) != 0) {
        return fail_stage("uring_poller", "socketpair");
    }
    int tag = 1;
    if (!poller.submit_recv_multishot(sp[0], 0, kPollFlagNone, &tag).ok() || !poller.flush().ok()) {
        ::close(sp[0]); ::close(sp[1]);
        return fail_stage("uring_poller", "submit_recv_multishot");
    }

    const char b = 'x';
    for (int i = 0; i < 2000; ++i) {
        if (::send(sp[1], &b, 1, MSG_NOSIGNAL) != 1) return fail_stage("uring_poller", "warmup_send");
        const auto wr = poller.poll_each(kPollWaitInfinite, [&](const PollEvent& ev) noexcept {
            if ((ev.flags & kEventHasBuffer) != 0) poller.release_buffer(ev.buf_token);
        });
        if (!wr.ok() || wr.count != 1) return fail_stage("uring_poller", "warmup_poll");
    }

    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    uint64_t checksum = 0;
    uint64_t events_seen = 0;
    bool io_ok = true;
    for (int i = 0; i < iterations; ++i) {
        if (::send(sp[1], &b, 1, MSG_NOSIGNAL) != 1) { io_ok = false; break; }
        const auto wr = poller.poll_each(kPollWaitInfinite, [&](const PollEvent& ev) noexcept {
            if (ev.ok() && ev.value == 1 && ev.buffer != nullptr) {
                checksum += ev.buffer[0];
                ++events_seen;
            }
            if ((ev.flags & kEventHasBuffer) != 0) poller.release_buffer(ev.buf_token);
        });
        if (!wr.ok() || wr.count != 1) { io_ok = false; break; }
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);

    const bool close_ok = (::close(sp[0]) == 0 && ::close(sp[1]) == 0);
    poller.close();
    const uint64_t expected = static_cast<uint64_t>(iterations) * static_cast<uint8_t>('x');
    if (!io_ok || !close_ok || events_seen != static_cast<uint64_t>(iterations) || checksum != expected) {
        return fail_stage("uring_poller", "measure_or_checksum");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {iterations / secs, secs * 1e9 / iterations, alloc_after - alloc_before, checksum, true};
}

BenchResult bench_raw_uring_batch64(int rounds) {
    constexpr int kBatch = 64;
    io_uring ring{};
    bool reg_fd = false;
    if (!init_raw_uring_bench(ring, reg_fd, 256)) return fail_stage("raw_uring_batch64", "init");

    std::array<std::array<int, 2>, kBatch> sps{};
    for (auto& p : sps) p = {-1, -1};
    int err = 0;
    constexpr unsigned kBufCount = 256;
    constexpr unsigned kBufSize = 256;
    const int mask = io_uring_buf_ring_mask(kBufCount);
    auto* br = io_uring_setup_buf_ring(&ring, kBufCount, 0, 0, &err);
    uint8_t* storage = static_cast<uint8_t*>(std::aligned_alloc(4096, kBufCount * kBufSize));
    if (!br || !storage) {
        if (br) io_uring_free_buf_ring(&ring, br, kBufCount, 0);
        std::free(storage);
        exit_raw_uring_bench(ring, reg_fd);
        return fail_stage("raw_uring_batch64", "buf_ring");
    }
    io_uring_buf_ring_init(br);
    for (unsigned i = 0; i < kBufCount; ++i) {
        io_uring_buf_ring_add(br, storage + i * kBufSize, kBufSize, static_cast<uint16_t>(i),
                              mask, static_cast<int>(i));
    }
    io_uring_buf_ring_advance(br, kBufCount);

    for (int i = 0; i < kBatch; ++i) {
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sps[i].data()) != 0) {
            return fail_stage("raw_uring_batch64", "socketpair");
        }
        io_uring_sqe* sqe = io_uring_get_sqe(&ring);
        if (!sqe) return fail_stage("raw_uring_batch64", "get_sqe");
        io_uring_prep_recv_multishot(sqe, sps[i][0], nullptr, 0, 0);
        sqe->flags |= IOSQE_BUFFER_SELECT;
        sqe->buf_group = 0;
        io_uring_sqe_set_data64(sqe, static_cast<uint64_t>(i + 1));
    }
    if (io_uring_submit(&ring) < 0) return fail_stage("raw_uring_batch64", "submit");

    const char b = 'x';
    for (int r = 0; r < 64; ++r) {
        for (int i = 0; i < kBatch; ++i) {
            if (::send(sps[i][1], &b, 1, MSG_NOSIGNAL) != 1) return fail_stage("raw_uring_batch64", "warmup_send");
        }
        int got = 0;
        while (got < kBatch) {
            io_uring_cqe* cqe = nullptr;
            if (io_uring_wait_cqe(&ring, &cqe) < 0) return fail_stage("raw_uring_batch64", "warmup_wait");
            int adv = 0;
            while (io_uring_peek_cqe(&ring, &cqe) == 0 && cqe != nullptr) {
                if (cqe->res == 1 && (cqe->flags & IORING_CQE_F_BUFFER)) {
                    const uint16_t bid = static_cast<uint16_t>(cqe->flags >> IORING_CQE_BUFFER_SHIFT);
                    io_uring_buf_ring_add(br, storage + bid * kBufSize, kBufSize, bid, mask, adv++);
                    ++got;
                }
                io_uring_cqe_seen(&ring, cqe);
            }
            if (adv > 0) io_uring_buf_ring_advance(br, adv);
        }
    }

    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    uint64_t checksum = 0;
    uint64_t total_got = 0;
    bool io_ok = true;
    for (int r = 0; r < rounds && io_ok; ++r) {
        for (int i = 0; i < kBatch; ++i) {
            if (::send(sps[i][1], &b, 1, MSG_NOSIGNAL) != 1) { io_ok = false; break; }
        }
        int got = 0;
        while (io_ok && got < kBatch) {
            io_uring_cqe* cqe = nullptr;
            if (io_uring_wait_cqe(&ring, &cqe) < 0) { io_ok = false; break; }
            int adv = 0;
            while (io_uring_peek_cqe(&ring, &cqe) == 0 && cqe != nullptr) {
                if (cqe->res == 1 && (cqe->flags & IORING_CQE_F_BUFFER)) {
                    const uint16_t bid = static_cast<uint16_t>(cqe->flags >> IORING_CQE_BUFFER_SHIFT);
                    checksum += storage[bid * kBufSize];
                    io_uring_buf_ring_add(br, storage + bid * kBufSize, kBufSize, bid, mask, adv++);
                    ++got;
                    ++total_got;
                } else {
                    io_ok = false;
                }
                io_uring_cqe_seen(&ring, cqe);
            }
            if (adv > 0) io_uring_buf_ring_advance(br, adv);
        }
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);

    io_uring_free_buf_ring(&ring, br, kBufCount, 0);
    std::free(storage);
    exit_raw_uring_bench(ring, reg_fd);
    bool close_ok = true;
    for (auto& p : sps) { close_ok = (::close(p[0]) == 0) && close_ok; close_ok = (::close(p[1]) == 0) && close_ok; }
    const uint64_t total_ops = static_cast<uint64_t>(rounds) * kBatch;
    if (!io_ok || !close_ok || total_got != total_ops || checksum != total_ops * static_cast<uint8_t>('x')) {
        return fail_stage("raw_uring_batch64", "measure_or_checksum");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {total_ops / secs, secs * 1e9 / total_ops, alloc_after - alloc_before, checksum, true};
}

BenchResult bench_uring_poller_batch64(int rounds) {
    using namespace galay::poller;
    constexpr int kBatch = 64;
    IoUringPoller poller;
    PollerConfig cfg{};
    cfg.queue_depth = 256;
    cfg.recv_buf_count = 256;
    cfg.recv_buf_size = 256;
    if (!poller.open(cfg).ok()) return fail_stage("uring_poller_batch64", "open");

    std::array<std::array<int, 2>, kBatch> sps{};
    for (auto& p : sps) p = {-1, -1};
    std::array<int, kBatch> tags{};
    for (int i = 0; i < kBatch; ++i) {
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sps[i].data()) != 0) {
            return fail_stage("uring_poller_batch64", "socketpair");
        }
        tags[i] = i + 1;
        if (!poller.submit_recv_multishot(sps[i][0], 0, kPollFlagNone, &tags[i]).ok()) {
            return fail_stage("uring_poller_batch64", "submit_recv");
        }
    }
    if (!poller.flush().ok()) return fail_stage("uring_poller_batch64", "flush");

    const char b = 'x';
    for (int r = 0; r < 64; ++r) {
        for (int i = 0; i < kBatch; ++i) {
            if (::send(sps[i][1], &b, 1, MSG_NOSIGNAL) != 1) return fail_stage("uring_poller_batch64", "warmup_send");
        }
        int got = 0;
        while (got < kBatch) {
            const auto wr = poller.poll_each(kPollWaitInfinite, [&](const PollEvent& ev) noexcept {
                if (ev.ok() && ev.value == 1) ++got;
                if ((ev.flags & kEventHasBuffer) != 0) poller.release_buffer(ev.buf_token);
            });
            if (!wr.ok()) return fail_stage("uring_poller_batch64", "warmup_poll");
        }
    }

    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    uint64_t checksum = 0;
    uint64_t total_got = 0;
    bool io_ok = true;
    for (int r = 0; r < rounds && io_ok; ++r) {
        for (int i = 0; i < kBatch; ++i) {
            if (::send(sps[i][1], &b, 1, MSG_NOSIGNAL) != 1) { io_ok = false; break; }
        }
        int got = 0;
        while (io_ok && got < kBatch) {
            const auto wr = poller.poll_each(kPollWaitInfinite, [&](const PollEvent& ev) noexcept {
                if (ev.ok() && ev.value == 1 && ev.buffer != nullptr) {
                    checksum += ev.buffer[0];
                    ++got;
                    ++total_got;
                }
                if ((ev.flags & kEventHasBuffer) != 0) poller.release_buffer(ev.buf_token);
            });
            if (!wr.ok() || wr.count == 0) { io_ok = false; break; }
        }
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);

    bool close_ok = true;
    for (auto& p : sps) { close_ok = (::close(p[0]) == 0) && close_ok; close_ok = (::close(p[1]) == 0) && close_ok; }
    poller.close();
    const uint64_t total_ops = static_cast<uint64_t>(rounds) * kBatch;
    if (!io_ok || !close_ok || total_got != total_ops || checksum != total_ops * static_cast<uint8_t>('x')) {
        return fail_stage("uring_poller_batch64", "measure_or_checksum");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {total_ops / secs, secs * 1e9 / total_ops, alloc_after - alloc_before, checksum, true};
}

BenchResult bench_raw_uring_timed(int iterations) {
    io_uring ring{};
    bool reg_fd = false;
    if (!init_raw_uring_bench(ring, reg_fd, 256)) return fail_stage("raw_uring_timed", "init");

    int evfd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    uint64_t evbuf = 0;
    int sp[2]{-1, -1};
    if (evfd < 0 || ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) != 0) {
        if (evfd >= 0) ::close(evfd);
        exit_raw_uring_bench(ring, reg_fd);
        return fail_stage("raw_uring_timed", "socketpair");
    }

    int err = 0;
    constexpr unsigned kBufCount = 64;
    constexpr unsigned kBufSize = 256;
    const int mask = io_uring_buf_ring_mask(kBufCount);
    auto* br = io_uring_setup_buf_ring(&ring, kBufCount, 0, 0, &err);
    uint8_t* storage = static_cast<uint8_t*>(std::aligned_alloc(4096, kBufCount * kBufSize));
    if (!br || !storage) return fail_stage("raw_uring_timed", "buf_ring");
    io_uring_buf_ring_init(br);
    for (unsigned i = 0; i < kBufCount; ++i) {
        io_uring_buf_ring_add(br, storage + i * kBufSize, kBufSize, static_cast<uint16_t>(i),
                              mask, static_cast<int>(i));
    }
    io_uring_buf_ring_advance(br, kBufCount);

    io_uring_sqe* wsqe = io_uring_get_sqe(&ring);
    io_uring_prep_read(wsqe, evfd, &evbuf, sizeof(evbuf), 0);
    io_uring_sqe_set_data64(wsqe, ~uint64_t{0});

    io_uring_sqe* sqe = io_uring_get_sqe(&ring);
    io_uring_prep_recv_multishot(sqe, sp[0], nullptr, 0, 0);
    sqe->flags |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = 0;
    io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(1));
    if (io_uring_submit(&ring) < 0) return fail_stage("raw_uring_timed", "submit");

    __kernel_timespec ts{.tv_sec = 0, .tv_nsec = 10'000'000};
    const char b = 'x';
    for (int i = 0; i < 2000; ++i) {
        if (::send(sp[1], &b, 1, MSG_NOSIGNAL) != 1) return fail_stage("raw_uring_timed", "warmup_send");
        io_uring_cqe* cqe = nullptr;
        if (io_uring_wait_cqe_timeout(&ring, &cqe, &ts) < 0 || !cqe || cqe->res != 1) {
            return fail_stage("raw_uring_timed", "warmup_wait");
        }
        const uint16_t bid = static_cast<uint16_t>(cqe->flags >> IORING_CQE_BUFFER_SHIFT);
        io_uring_cqe_seen(&ring, cqe);
        io_uring_buf_ring_add(br, storage + bid * kBufSize, kBufSize, bid, mask, 0);
        io_uring_buf_ring_advance(br, 1);
    }

    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    uint64_t checksum = 0;
    uint64_t events_seen = 0;
    bool io_ok = true;
    for (int i = 0; i < iterations; ++i) {
        if (::send(sp[1], &b, 1, MSG_NOSIGNAL) != 1) { io_ok = false; break; }
        io_uring_cqe* cqe = nullptr;
        if (io_uring_wait_cqe_timeout(&ring, &cqe, &ts) < 0 || !cqe ||
            cqe->res != 1 || !(cqe->flags & IORING_CQE_F_BUFFER)) {
            io_ok = false;
            break;
        }
        const uint16_t bid = static_cast<uint16_t>(cqe->flags >> IORING_CQE_BUFFER_SHIFT);
        checksum += storage[bid * kBufSize];
        ++events_seen;
        io_uring_cqe_seen(&ring, cqe);
        io_uring_buf_ring_add(br, storage + bid * kBufSize, kBufSize, bid, mask, 0);
        io_uring_buf_ring_advance(br, 1);
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);

    io_uring_free_buf_ring(&ring, br, kBufCount, 0);
    std::free(storage);
    exit_raw_uring_bench(ring, reg_fd);
    const bool close_ok = (::close(sp[0]) == 0 && ::close(sp[1]) == 0 && ::close(evfd) == 0);
    const uint64_t expected = static_cast<uint64_t>(iterations) * static_cast<uint8_t>('x');
    if (!io_ok || !close_ok || events_seen != static_cast<uint64_t>(iterations) || checksum != expected) {
        return fail_stage("raw_uring_timed", "measure_or_checksum");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {iterations / secs, secs * 1e9 / iterations, alloc_after - alloc_before, checksum, true};
}

BenchResult bench_uring_poller_timed(int iterations) {
    using namespace galay::poller;
    IoUringPoller poller;
    PollerConfig cfg{};
    cfg.queue_depth = 256;
    cfg.recv_buf_count = 64;
    cfg.recv_buf_size = 256;
    if (!poller.open(cfg).ok()) return fail_stage("uring_poller_timed", "open");

    int sp[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) != 0) {
        return fail_stage("uring_poller_timed", "socketpair");
    }
    int tag = 1;
    if (!poller.submit_recv_multishot(sp[0], 0, kPollFlagNone, &tag).ok() || !poller.flush().ok()) {
        return fail_stage("uring_poller_timed", "submit");
    }

    const char b = 'x';
    for (int i = 0; i < 2000; ++i) {
        if (::send(sp[1], &b, 1, MSG_NOSIGNAL) != 1) return fail_stage("uring_poller_timed", "warmup_send");
        const auto wr = poller.poll_each(10'000'000ULL, [&](const PollEvent& ev) noexcept {
            if ((ev.flags & kEventHasBuffer) != 0) poller.release_buffer(ev.buf_token);
        });
        if (!wr.ok() || wr.count != 1) return fail_stage("uring_poller_timed", "warmup_poll");
    }

    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    uint64_t checksum = 0;
    uint64_t events_seen = 0;
    bool io_ok = true;
    for (int i = 0; i < iterations; ++i) {
        if (::send(sp[1], &b, 1, MSG_NOSIGNAL) != 1) { io_ok = false; break; }
        const auto wr = poller.poll_each(10'000'000ULL, [&](const PollEvent& ev) noexcept {
            if (ev.ok() && ev.value == 1 && ev.buffer != nullptr) {
                checksum += ev.buffer[0];
                ++events_seen;
            }
            if ((ev.flags & kEventHasBuffer) != 0) poller.release_buffer(ev.buf_token);
        });
        if (!wr.ok() || wr.count != 1) { io_ok = false; break; }
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);

    const bool close_ok = (::close(sp[0]) == 0 && ::close(sp[1]) == 0);
    poller.close();
    const uint64_t expected = static_cast<uint64_t>(iterations) * static_cast<uint8_t>('x');
    if (!io_ok || !close_ok || events_seen != static_cast<uint64_t>(iterations) || checksum != expected) {
        return fail_stage("uring_poller_timed", "measure_or_checksum");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {iterations / secs, secs * 1e9 / iterations, alloc_after - alloc_before, checksum, true};
}

BenchResult bench_uring_poller_timed_empty(int iterations) {
    using namespace galay::poller;
    IoUringPoller poller;
    PollerConfig cfg{};
    cfg.queue_depth = 256;
    cfg.recv_buf_count = 0;
    if (!poller.open(cfg).ok()) return fail_stage("uring_poller_timed_empty", "open");

    for (int i = 0; i < 32; ++i) {
        const auto wr = poller.poll_each(10'000ULL, [](const PollEvent&) noexcept {});
        if (!wr.ok() || wr.count != 0) return fail_stage("uring_poller_timed_empty", "warmup");
    }

    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    bool io_ok = true;
    uint64_t expired_count = 0;
    for (int i = 0; i < iterations; ++i) {
        const auto wr = poller.poll_each(10'000ULL, [](const PollEvent&) noexcept {});
        if (!wr.ok() || wr.count != 0) { io_ok = false; break; }
        ++expired_count;
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);
    poller.close();
    if (!io_ok || expired_count != static_cast<uint64_t>(iterations)) {
        return fail_stage("uring_poller_timed_empty", "measure");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {iterations / secs, secs * 1e9 / iterations, alloc_after - alloc_before, expired_count, true};
}

BenchResult bench_raw_uring_timed_empty(int iterations) {
    io_uring ring{};
    bool reg_fd = false;
    if (!init_raw_uring_bench(ring, reg_fd, 256)) return fail_stage("raw_uring_timed_empty", "init");
    __kernel_timespec ts{.tv_sec = 0, .tv_nsec = 10'000};
    for (int i = 0; i < 32; ++i) {
        io_uring_cqe* cqe = nullptr;
        const int r = io_uring_wait_cqe_timeout(&ring, &cqe, &ts);
        if (r != -ETIME) { exit_raw_uring_bench(ring, reg_fd); return fail_stage("raw_uring_timed_empty", "warmup"); }
    }
    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    bool io_ok = true;
    uint64_t expired_count = 0;
    for (int i = 0; i < iterations; ++i) {
        io_uring_cqe* cqe = nullptr;
        const int r = io_uring_wait_cqe_timeout(&ring, &cqe, &ts);
        if (r != -ETIME) { io_ok = false; break; }
        ++expired_count;
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);
    exit_raw_uring_bench(ring, reg_fd);
    if (!io_ok || expired_count != static_cast<uint64_t>(iterations)) {
        return fail_stage("raw_uring_timed_empty", "measure");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {iterations / secs, secs * 1e9 / iterations, alloc_after - alloc_before, expired_count, true};
}

BenchResult bench_uring_poller_timed_notify(int iterations) {
    using namespace galay::poller;
    IoUringPoller poller;
    PollerConfig cfg{};
    cfg.queue_depth = 256;
    cfg.recv_buf_count = 0;
    if (!poller.open(cfg).ok()) return fail_stage("uring_poller_timed_notify", "open");
    for (int i = 0; i < 256; ++i) {
        if (!poller.notify().ok()) return fail_stage("uring_poller_timed_notify", "warmup_notify");
        const auto wr = poller.poll_each(10'000'000ULL, [](const PollEvent&) noexcept {});
        if (!wr.ok() || !wr.woke_up()) return fail_stage("uring_poller_timed_notify", "warmup_poll");
    }
    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    bool io_ok = true;
    uint64_t wakes = 0;
    for (int i = 0; i < iterations; ++i) {
        if (!poller.notify().ok()) { io_ok = false; break; }
        const auto wr = poller.poll_each(10'000'000ULL, [](const PollEvent&) noexcept {});
        if (!wr.ok() || !wr.woke_up()) { io_ok = false; break; }
        ++wakes;
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);
    poller.close();
    if (!io_ok || wakes != static_cast<uint64_t>(iterations)) {
        return fail_stage("uring_poller_timed_notify", "measure");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {iterations / secs, secs * 1e9 / iterations, alloc_after - alloc_before, wakes, true};
}

BenchResult bench_uring_poller_wait_mode(galay::poller::PollWaitMode mode,
                                         int iterations, bool& skipped_eperm, int32_t& bound_cpu) {
    using namespace galay::poller;
    skipped_eperm = false;
    bound_cpu = -1;

    IoUringPoller poller;
    PollerConfig cfg{};
    cfg.queue_depth = 256;
    cfg.recv_buf_count = 64;
    cfg.recv_buf_size = 256;
    cfg.wait_mode = mode;
    cfg.busy_spin_ns = 50'000;
    cfg.sqpoll_idle_ms = 2000;
    if (detail::wait_mode_uses_sqpoll(mode)) {
        if (auto avail = galay::utils::CPU::available_cpus({}, false); avail && !avail->empty()) {
            cfg.sqpoll_cpus = std::move(*avail);
        }
    }

    const PollError open_err = poller.open(cfg);
    if (open_err.code == PollErrorCode::kPermission) {
        skipped_eperm = true;
        return {0.0, 0.0, 0, 0, true};
    }
    if (!open_err.ok()) {
        return fail_stage("uring_poller_sqpoll_spin", "open");
    }
    bound_cpu = poller.sqpoll_cpu();

    int sp[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) != 0) {
        return fail_stage("uring_poller_sqpoll_spin", "socketpair");
    }
    int rtag = 1;
    int stag = 2;
    if (!poller.submit_recv_multishot(sp[0], 0, kPollFlagNone, &rtag).ok() || !poller.flush().ok()) {
        return fail_stage("uring_poller_sqpoll_spin", "submit_recv");
    }

    const char b = 'x';
    for (int i = 0; i < 2000; ++i) {
        if (!poller.submit_send(sp[1], &b, 1, 0, kPollFlagNone, &stag).ok()) {
            return fail_stage("uring_poller_sqpoll_spin", "warmup_send");
        }
        int done = 0;
        while (done < 2) {
            const auto wr = poller.poll_each(kPollWaitInfinite, [&](const PollEvent& ev) noexcept {
                if (ev.op == PollOp::kSend && ev.ok() && ev.value == 1) ++done;
                else if (ev.op == PollOp::kRecv && ev.ok() && ev.value == 1) ++done;
                if ((ev.flags & kEventHasBuffer) != 0) poller.release_buffer(ev.buf_token);
            });
            if (!wr.ok()) return fail_stage("uring_poller_sqpoll_spin", "warmup_poll");
        }
    }

    const uint64_t alloc_before = g_alloc_count.load(std::memory_order_relaxed);
    g_track_allocs = true;
    const auto t0 = Clock::now();
    uint64_t checksum = 0;
    uint64_t recv_seen = 0;
    bool io_ok = true;
    for (int i = 0; i < iterations; ++i) {
        if (!poller.submit_send(sp[1], &b, 1, 0, kPollFlagNone, &stag).ok()) { io_ok = false; break; }
        int done = 0;
        while (done < 2) {
            const auto wr = poller.poll_each(kPollWaitInfinite, [&](const PollEvent& ev) noexcept {
                if (ev.op == PollOp::kSend && ev.ok() && ev.value == 1) {
                    ++done;
                } else if (ev.op == PollOp::kRecv && ev.ok() && ev.value == 1 && ev.buffer != nullptr) {
                    checksum += ev.buffer[0];
                    ++recv_seen;
                    ++done;
                }
                if ((ev.flags & kEventHasBuffer) != 0) poller.release_buffer(ev.buf_token);
            });
            if (!wr.ok()) { io_ok = false; break; }
        }
        if (!io_ok) break;
    }
    const auto t1 = Clock::now();
    g_track_allocs = false;
    const uint64_t alloc_after = g_alloc_count.load(std::memory_order_relaxed);

    const bool close_ok = (::close(sp[0]) == 0 && ::close(sp[1]) == 0);
    poller.close();
    const uint64_t expected = static_cast<uint64_t>(iterations) * static_cast<uint8_t>('x');
    if (!io_ok || !close_ok || recv_seen != static_cast<uint64_t>(iterations) || checksum != expected) {
        return fail_stage("uring_poller_sqpoll_spin", "measure_or_checksum");
    }
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return {iterations / secs, secs * 1e9 / iterations, alloc_after - alloc_before, checksum, true};
}
#endif

}  // namespace

int main(int argc, char** argv) {
    if (!galay::benchmark::initialize_benchmark_environment()) {
        return 1;
    }
    int iterations = 100000;
    bool poller_first = false;
    bool verify_fault_injection = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--poller-first") {
            poller_first = true;
        } else if (arg == "--verify-failure-injection") {
            verify_fault_injection = true;
        } else if (const int v = std::atoi(argv[i]); v > 0) {
            iterations = v;
        }
    }
    if (verify_fault_injection) {
        bool ok_checksum = true;
        run_and_print_pair("fault_checksum", false,
                           [] { return BenchResult{100.0, 10.0, 0, 111, true}; },
                           [] { return BenchResult{100.0, 10.0, 0, 222, true}; }, ok_checksum);
        bool ok_alloc = true;
        run_and_print_pair("fault_alloc", false,
                           [] { return BenchResult{100.0, 10.0, 0, 111, true}; },
                           [] { return BenchResult{100.0, 10.0, 1, 111, true}; }, ok_alloc);
        bool ok_invalid = true;
        run_and_print_pair("fault_stage", false,
                           [] { return BenchResult{0.0, 0.0, 0, 0, false}; },
                           [] { return BenchResult{100.0, 10.0, 0, 111, true}; }, ok_invalid);
        g_track_allocs = true;
        const uint64_t a0 = g_alloc_count.load(std::memory_order_relaxed);
        auto* volatile vp1 = new char[16];
        struct alignas(64) OverAligned { char buf[64]; };
        auto* volatile vp2 = new (std::nothrow) OverAligned{};
        char* p1 = vp1;
        OverAligned* p2 = vp2;
        const uint64_t a1 = g_alloc_count.load(std::memory_order_relaxed);
        g_track_allocs = false;
        delete[] p1;
        delete p2;
        const bool alloc_hook_ok = (a1 - a0) == 2;
        const bool pass = !ok_checksum && !ok_alloc && !ok_invalid && alloc_hook_ok;
        std::cout << "B45 failure_injection_check=" << (pass ? "PASS" : "FAIL") << '\n';
        return pass ? 0 : 1;
    }
    const int batch_rounds = std::max(iterations / 64, 500);
    std::cout << std::fixed << std::setprecision(2);

    bool ok = true;
#if POLLER_HAS_EPOLL
    run_and_print_pair("epoll", poller_first,
                       [&] { return bench_raw_epoll(iterations); },
                       [&] { return bench_epoll_poller(iterations); }, ok);
    run_and_print_pair("epoll_batch64", poller_first,
                       [&] { return bench_raw_epoll_batch64(batch_rounds); },
                       [&] { return bench_epoll_poller_batch64(batch_rounds); }, ok);
#endif

#if POLLER_HAS_URING
    run_and_print_pair("io_uring", poller_first,
                       [&] { return bench_raw_uring(iterations); },
                       [&] { return bench_uring_poller(iterations); }, ok);
    run_and_print_pair("io_uring_batch64", poller_first,
                       [&] { return bench_raw_uring_batch64(batch_rounds); },
                       [&] { return bench_uring_poller_batch64(batch_rounds); }, ok);
    run_and_print_pair("io_uring_timed10ms", poller_first,
                       [&] { return bench_raw_uring_timed(iterations); },
                       [&] { return bench_uring_poller_timed(iterations); }, ok);
    run_and_print_pair("io_uring_timed_empty", poller_first,
                       [&] { return bench_raw_uring_timed_empty(400); },
                       [&] { return bench_uring_poller_timed_empty(400); }, ok);

    const auto notify_res = bench_uring_poller_timed_notify(std::min(iterations, 20000));
    std::cout << "B45 io_uring_timed_notify poller_ops_s=" << notify_res.ops_per_sec
              << " poller_ns=" << notify_res.ns_per_op
              << " steady_allocs=" << notify_res.steady_allocs
              << " checksum=" << notify_res.checksum << '\n';
    if (!notify_res.valid || notify_res.steady_allocs != 0) ok = false;

    const struct {
        const char* name;
        galay::poller::PollWaitMode mode;
    } wait_modes[] = {
        {"io_uring_busyspin", galay::poller::PollWaitMode::kBusySpin},
        {"io_uring_sqpoll", galay::poller::PollWaitMode::kSqPoll},
        {"io_uring_sqpoll_spin", galay::poller::PollWaitMode::kSqPollBusySpin},
    };
    for (const auto& wm : wait_modes) {
        bool skipped_eperm = false;
        int32_t sqpoll_cpu = -1;
        const auto res = bench_uring_poller_wait_mode(wm.mode, std::min(iterations, 50000), skipped_eperm, sqpoll_cpu);
        if (skipped_eperm) {
            std::cout << "B45 " << wm.name << " skipped_eperm=1\n";
        } else {
            std::cout << "B45 " << wm.name << " sqpoll_cpu=" << sqpoll_cpu
                      << " poller_ops_s=" << res.ops_per_sec
                      << " poller_ns=" << res.ns_per_op
                      << " steady_allocs=" << res.steady_allocs
                      << " checksum=" << res.checksum << '\n';
            if (!res.valid || res.steady_allocs != 0) {
                ok = false;
            }
        }
    }
#endif

    return ok ? 0 : 1;
}
