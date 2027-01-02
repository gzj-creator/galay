#include "../common/test_socket.h"
/**
 * @file t250_exception_and_oom_boundaries.cc
 * @brief 验证内核运行期与公开接口的 OOM / 异常边界与资源回滚（KRN-01~05, KRN-08~10）。
 */

#include <galay/cpp/galay-kernel/async/async_file.h>
#include <galay/cpp/galay-kernel/async/async_file_watcher.h>
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/async/async_udp.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/blocking_executor.h>
#include <galay/cpp/galay-kernel/core/io_ready_queue.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/timer_scheduler.h>

#ifdef USE_EPOLL
#include <galay/cpp/galay-kernel/async/async_aio.h>
#endif

#if defined(USE_IOURING) || defined(USE_EPOLL)
#include <sys/inotify.h>
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace galay::kernel;
using namespace galay::async;
using namespace std::chrono_literals;

namespace
{

thread_local int g_oom_fail_after = -1;

bool should_fail_alloc() noexcept
{
    if (g_oom_fail_after < 0) {
        return false;
    }
    if (g_oom_fail_after == 0) {
        g_oom_fail_after = -1;
        return true;
    }
    --g_oom_fail_after;
    return false;
}

class ScopedOomGuard
{
public:
    explicit ScopedOomGuard(int fail_after = 0) noexcept
        : m_prev(g_oom_fail_after)
    {
        g_oom_fail_after = fail_after;
    }

    ~ScopedOomGuard() noexcept
    {
        g_oom_fail_after = m_prev;
    }

    void disarm() noexcept
    {
        g_oom_fail_after = -1;
    }

    ScopedOomGuard(const ScopedOomGuard&) = delete;
    ScopedOomGuard& operator=(const ScopedOomGuard&) = delete;

private:
    int m_prev;
};

void* alloc_aligned_impl(std::size_t size, std::size_t alignment) noexcept
{
    const std::size_t eff_align = alignment < sizeof(void*) ? sizeof(void*) : alignment;
    const std::size_t eff_size = size == 0 ? 1 : size;
    const std::size_t rounded = (eff_size + eff_align - 1) & ~(eff_align - 1);
    return std::aligned_alloc(eff_align, rounded);
}

int count_open_fds()
{
#if defined(__linux__)
    const char* fd_dir = "/proc/self/fd";
#elif defined(__APPLE__)
    const char* fd_dir = "/dev/fd";
#else
    return -1;
#endif
    DIR* dir = ::opendir(fd_dir);
    if (dir == nullptr) {
        return -1;
    }
    int count = 0;
    while (struct dirent* ent = ::readdir(dir)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        ++count;
    }
    ::closedir(dir);
    return count;
}

Task<void> noop_coro()
{
    co_return;
}

Task<bool> parked_recv_coro(int fd, std::atomic<bool>* parked)
{
    AsyncTcpSocket sock(GHandle{.fd = fd});
    char buf[32]{};
    parked->store(true, std::memory_order_release);
    auto r = co_await sock.recv(buf, sizeof(buf));
    co_return !r.has_value() && IOError::contains(r.error().code(), kClosed);
}

#if defined(USE_IOURING) || defined(USE_EPOLL)
Task<void> delayed_touch_file_coro(std::string path)
{
    co_await sleep(10ms);
    std::ofstream ofs(path, std::ios::app);
    ofs << "modified";
    ofs.flush();
}

Task<bool> watch_modify_coro(Runtime* runtime, AsyncFileWatcher* watcher, std::string path)
{
    auto writer = runtime->spawn_io(delayed_touch_file_coro(std::move(path)));
    if (!writer) {
        co_return false;
    }
    auto ev = co_await watcher->watch().timeout(1000ms);
    (void)co_await *writer;
    co_return ev.has_value() && ev->has(FileWatchEvent::Modify);
}
#endif

#ifdef USE_EPOLL
Task<bool> aio_commit_oom_coro()
{
    AsyncAio aio;
    alignas(4096) char buf[4096]{};
    aio.pre_read(buf, sizeof(buf), 0);

    std::optional<AioCommitAwaitable> aw;
    {
        ScopedOomGuard guard(0);
        aw.emplace(aio.commit());
    }
    auto res = co_await std::move(*aw);
    co_return !res.has_value() &&
              IOError::contains(res.error().code(), kNotReady) &&
              (res.error().code() >> 32) == ENOMEM;
}
#endif

bool test_krn01_blocking_executor_start_oom()
{
    BlockingExecutor exec(0, 1, 100ms);
    exec.stop();

    std::expected<void, BlockingExecutorError> failed;
    {
        ScopedOomGuard guard(0);
        failed = exec.start();
    }
    if (failed.has_value() || failed.error().code() != BlockingExecutorErrorCode::kSpawnFailed) {
        std::cerr << "[T250][KRN-01] expected kSpawnFailed on OOM start()\n";
        return false;
    }

    auto restarted = exec.start();
    if (!restarted.has_value()) {
        std::cerr << "[T250][KRN-01] expected start() to succeed after OOM cleared\n";
        return false;
    }

    std::atomic<bool> ran{false};
    auto submitted = exec.submit([&ran]() { ran.store(true, std::memory_order_release); });
    if (!submitted.has_value()) {
        exec.stop();
        std::cerr << "[T250][KRN-01] submit() failed after restart\n";
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!ran.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(2ms);
    }
    exec.stop();
    if (!ran.load(std::memory_order_acquire)) {
        std::cerr << "[T250][KRN-01] submitted task did not execute\n";
        return false;
    }
    return true;
}

#if defined(USE_KQUEUE) || defined(USE_IOURING)
bool test_krn02_async_file_open_and_adopt_oom()
{
    AsyncFile src;
    AsyncFile moved_dst = std::move(src);
    (void)moved_dst;

    const int before_open = count_open_fds();
    std::expected<void, IOError> open_res;
    {
        ScopedOomGuard guard(0);
        open_res = src.open("/dev/null", FileOpenMode::Read);
    }
    if (open_res.has_value() ||
        !IOError::contains(open_res.error().code(), kOpenFailed) ||
        (open_res.error().code() >> 32) != ENOMEM) {
        std::cerr << "[T250][KRN-02] AsyncFile::open() OOM did not return kOpenFailed/ENOMEM\n";
        return false;
    }
    if (before_open >= 0 && count_open_fds() != before_open) {
        std::cerr << "[T250][KRN-02] AsyncFile::open() OOM leaked fd\n";
        return false;
    }

    int raw_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (raw_fd < 0) {
        std::cerr << "[T250][KRN-02] failed to open /dev/null\n";
        return false;
    }
    const int before_adopt = count_open_fds();
    {
        ScopedOomGuard guard(0);
        src.adopt(raw_fd);
    }
    if (before_adopt >= 0 && count_open_fds() != before_adopt - 1) {
        std::cerr << "[T250][KRN-02] AsyncFile::adopt() OOM leaked adopted fd\n";
        return false;
    }
    if (src.handle() != GHandle::invalid()) {
        std::cerr << "[T250][KRN-02] AsyncFile::adopt() OOM left valid handle\n";
        return false;
    }
    return true;
}
#endif

bool test_krn03_abort_and_stop_oom()
{
    {
        IOController controller(GHandle::invalid());
        char byte{};
        RecvAwaitable reader(&controller, &byte, 1);
        if (!controller.fill_awaitable(RECV, &reader)) {
            std::cerr << "[T250][KRN-03] fill_awaitable failed\n";
            return false;
        }
        std::vector<Waker> wakers;
        {
            ScopedOomGuard guard(0);
            galay::kernel::detail::fail_parked_controller_awaitables(&controller, wakers);
        }
        if (reader.m_controller != nullptr) {
            std::cerr << "[T250][KRN-03] reader retained controller pointer on OOM abort\n";
            return false;
        }
        auto res = reader.await_resume();
        if (res.has_value() || !IOError::contains(res.error().code(), kClosed)) {
            std::cerr << "[T250][KRN-03] reader did not receive kClosed on OOM abort\n";
            return false;
        }
    }

    int fds[2]{-1, -1};
    if (test_socket_pair(fds) != 0) {
        std::cerr << "[T250][KRN-03] socketpair failed\n";
        return false;
    }
    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        ::close(fds[0]);
        ::close(fds[1]);
        return false;
    }
    std::atomic<bool> parked{false};
    auto handle = rt.spawn_io(parked_recv_coro(fds[0], &parked));
    if (!handle) {
        rt.stop();
        ::close(fds[1]);
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!parked.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(2ms);
    }
    std::this_thread::sleep_for(10ms);
    rt.stop();
    auto join_res = handle->join();
    ::close(fds[1]);
    if (!join_res.has_value() || !*join_res) {
        std::cerr << "[T250][KRN-03] Runtime::stop() failed to wake parked recv\n";
        return false;
    }
    return true;
}

bool test_krn04_tcp_udp_create_oom()
{
    const int before_tcp = count_open_fds();
    std::expected<AsyncTcpSocket, IOError> tcp_res = std::unexpected(IOError(kNotReady, 0));
    {
        ScopedOomGuard guard(0);
        tcp_res = AsyncTcpSocket::create(IPType::IPV4);
    }
    if (tcp_res.has_value() ||
        !IOError::contains(tcp_res.error().code(), kOpenFailed) ||
        (tcp_res.error().code() >> 32) != ENOMEM) {
        std::cerr << "[T250][KRN-04] AsyncTcpSocket::create OOM did not return kOpenFailed/ENOMEM\n";
        return false;
    }
    if (before_tcp >= 0 && count_open_fds() != before_tcp) {
        std::cerr << "[T250][KRN-04] AsyncTcpSocket::create OOM leaked socket fd\n";
        return false;
    }

    const int before_udp = count_open_fds();
    std::expected<AsyncUdpSocket, IOError> udp_res = std::unexpected(IOError(kNotReady, 0));
    {
        ScopedOomGuard guard(0);
        udp_res = AsyncUdpSocket::create(IPType::IPV4);
    }
    if (udp_res.has_value() ||
        !IOError::contains(udp_res.error().code(), kOpenFailed) ||
        (udp_res.error().code() >> 32) != ENOMEM) {
        std::cerr << "[T250][KRN-04] AsyncUdpSocket::create OOM did not return kOpenFailed/ENOMEM\n";
        return false;
    }
    if (before_udp >= 0 && count_open_fds() != before_udp) {
        std::cerr << "[T250][KRN-04] AsyncUdpSocket::create OOM leaked socket fd\n";
        return false;
    }
    return true;
}

#if defined(USE_IOURING) || defined(USE_EPOLL) || defined(USE_KQUEUE)
bool test_krn05_file_watcher_add_watch_oom()
{
    const std::string tmp_path = "/tmp/galay_t250_watch_" + std::to_string(::getpid()) + ".txt";
    {
        std::ofstream ofs(tmp_path);
        ofs << "init";
    }

    AsyncFileWatcher watcher;
    if (!watcher.is_valid()) {
        ::unlink(tmp_path.c_str());
        std::cerr << "[T250][KRN-05] AsyncFileWatcher init failed\n";
        return false;
    }

    const int before_fds = count_open_fds();
    (void)before_fds;
    std::expected<int, IOError> add_res = std::unexpected(IOError(kNotReady, 0));
    {
        ScopedOomGuard guard(0);
        add_res = watcher.add_watch(tmp_path, FileWatchEvent::Modify);
    }
    if (add_res.has_value() ||
        !IOError::contains(add_res.error().code(), kOpenFailed) ||
        (add_res.error().code() >> 32) != ENOMEM) {
        ::unlink(tmp_path.c_str());
        std::cerr << "[T250][KRN-05] add_watch OOM did not return kOpenFailed/ENOMEM\n";
        return false;
    }

#if defined(USE_IOURING) || defined(USE_EPOLL)
    if (!watcher.get_path(1).empty()) {
        ::unlink(tmp_path.c_str());
        std::cerr << "[T250][KRN-05] watcher retained stale map entry after OOM\n";
        return false;
    }
    errno = 0;
    const int rm_rc = ::inotify_rm_watch(watcher.fd(), 1);
    if (rm_rc != -1 || errno != EINVAL) {
        ::unlink(tmp_path.c_str());
        std::cerr << "[T250][KRN-05] kernel inotify wd=1 was not rolled back (rc="
                  << rm_rc << " errno=" << errno << ")\n";
        return false;
    }

    auto ok_wd = watcher.add_watch(tmp_path, FileWatchEvent::Modify);
    if (!ok_wd.has_value()) {
        ::unlink(tmp_path.c_str());
        std::cerr << "[T250][KRN-05] add_watch failed after OOM cleared\n";
        return false;
    }

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        ::unlink(tmp_path.c_str());
        return false;
    }
    auto watch_ok = rt.block_on_io(watch_modify_coro(&rt, &watcher, tmp_path));
    rt.stop();
    ::unlink(tmp_path.c_str());
    if (!watch_ok.has_value() || !*watch_ok) {
        std::cerr << "[T250][KRN-05] watcher did not deliver Modify event after recovery\n";
        return false;
    }
#else
    ::unlink(tmp_path.c_str());
    if (before_fds >= 0 && count_open_fds() != before_fds) {
        std::cerr << "[T250][KRN-05] macOS add_watch OOM leaked fd\n";
        return false;
    }
#endif
    return true;
}
#endif

bool test_krn08_local_ready_ring_and_queue_oom()
{
    IOReadyQueue q(/*inject_batch_size=*/4, /*lifo_limit=*/2, /*inject_interval=*/8, /*local_ring_capacity=*/2);

    if (q.schedule_local(TaskRef{}) || q.schedule_local_deferred(TaskRef{})) {
        std::cerr << "[T250][KRN-08] invalid TaskRef should return false\n";
        return false;
    }

    Task<void> t1 = noop_coro();
    Task<void> t2 = noop_coro();
    Task<void> t3 = noop_coro();
    Task<void> t_extra1 = noop_coro();
    Task<void> t_extra2 = noop_coro();

    if (!q.schedule_local_deferred(galay::kernel::detail::TaskAccess::task_ref(t1)) ||
        !q.schedule_local_deferred(galay::kernel::detail::TaskAccess::task_ref(t2)) ||
        !q.schedule_local(galay::kernel::detail::TaskAccess::task_ref(t3))) {
        std::cerr << "[T250][KRN-08] initial schedule_local fills failed\n";
        return false;
    }

    bool deferred_ok = true;
    bool lifo_ok = true;
    {
        ScopedOomGuard guard(0);
        deferred_ok = q.schedule_local_deferred(galay::kernel::detail::TaskAccess::task_ref(t_extra1));
    }
    if (deferred_ok) {
        std::cerr << "[T250][KRN-08] schedule_local_deferred unexpectedly succeeded under OOM\n";
        return false;
    }

    {
        ScopedOomGuard guard(0);
        lifo_ok = q.schedule_local(galay::kernel::detail::TaskAccess::task_ref(t_extra2));
    }
    if (lifo_ok || !q.ready_lifo_slot.has_value()) {
        std::cerr << "[T250][KRN-08] schedule_local OOM should return false and preserve LIFO slot\n";
        return false;
    }

    q.consecutive_lifo_polls = q.lifo_poll_limit;
    {
        ScopedOomGuard guard(0);
        q.prepare_for_run();
    }
    if (!q.ready_lifo_slot.has_value() || !q.lifo_enabled) {
        std::cerr << "[T250][KRN-08] prepare_for_run OOM dropped LIFO slot or disabled LIFO\n";
        return false;
    }

    size_t popped = 0;
    galay::kernel::detail::ReadyEntry out;
    while (q.pop_next(out)) {
        galay::kernel::detail::release_ready_entry(out);
        ++popped;
    }
    if (popped != 3) {
        std::cerr << "[T250][KRN-08] expected 3 preserved tasks, popped " << popped << "\n";
        return false;
    }
    (void)q.drain_injected();
    return true;
}

bool test_krn09_timer_scheduler_start_oom()
{
    auto* ts = TimerScheduler::get_instance();
    std::expected<void, TimerSchedulerError> oom_res;
    {
        ScopedOomGuard guard(0);
        oom_res = ts->start();
    }
    if (oom_res.has_value() || oom_res.error().system_code() != ENOMEM) {
        std::cerr << "[T250][KRN-09] TimerScheduler::start() OOM did not return ENOMEM\n";
        return false;
    }

    auto ok_res = TimerScheduler::get_instance()->start();
    if (!ok_res.has_value()) {
        std::cerr << "[T250][KRN-09] TimerScheduler::start() failed after OOM cleared\n";
        return false;
    }
    TimerScheduler::get_instance()->stop();
    return true;
}

#ifdef USE_EPOLL
bool test_krn10_async_aio_oom()
{
    AsyncAio aio;
    std::expected<void, IOError> open_res;
    {
        ScopedOomGuard guard(0);
        open_res = aio.open("/dev/null", AioOpenMode::Read);
    }
    if (open_res.has_value() ||
        !IOError::contains(open_res.error().code(), kOpenFailed) ||
        (open_res.error().code() >> 32) != ENOMEM) {
        std::cerr << "[T250][KRN-10] AsyncAio::open() OOM did not return kOpenFailed/ENOMEM\n";
        return false;
    }

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start()) {
        return false;
    }
    auto commit_ok = rt.block_on_io(aio_commit_oom_coro());
    rt.stop();
    if (!commit_ok.has_value() || !*commit_ok) {
        std::cerr << "[T250][KRN-10] AioCommitAwaitable OOM did not return kNotReady/ENOMEM\n";
        return false;
    }
    return true;
}
#endif

} // namespace

void* operator new(std::size_t size)
{
    if (should_fail_alloc()) {
        throw std::bad_alloc();
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t size)
{
    return ::operator new(size);
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
    if (should_fail_alloc()) {
        throw std::bad_alloc();
    }
    if (void* ptr = alloc_aligned_impl(size, static_cast<std::size_t>(alignment))) {
        return ptr;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
    return ::operator new(size, alignment);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    if (should_fail_alloc()) {
        return nullptr;
    }
    return std::malloc(size == 0 ? 1 : size);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
    return ::operator new(size, std::nothrow);
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    if (should_fail_alloc()) {
        return nullptr;
    }
    return alloc_aligned_impl(size, static_cast<std::size_t>(alignment));
}

void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return ::operator new(size, alignment, std::nothrow);
}

void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }

int main()
{
    if (!test_krn09_timer_scheduler_start_oom()) {
        return 1;
    }
    if (!test_krn01_blocking_executor_start_oom()) {
        return 1;
    }
#if defined(USE_KQUEUE) || defined(USE_IOURING)
    if (!test_krn02_async_file_open_and_adopt_oom()) {
        return 1;
    }
#endif
    if (!test_krn03_abort_and_stop_oom()) {
        return 1;
    }
    if (!test_krn04_tcp_udp_create_oom()) {
        return 1;
    }
#if defined(USE_IOURING) || defined(USE_EPOLL) || defined(USE_KQUEUE)
    if (!test_krn05_file_watcher_add_watch_oom()) {
        return 1;
    }
#endif
    if (!test_krn08_local_ready_ring_and_queue_oom()) {
        return 1;
    }
#ifdef USE_EPOLL
    if (!test_krn10_async_aio_oom()) {
        return 1;
    }
#endif

    std::cout << "t250_exception_and_oom_boundaries PASSED\n";
    return 0;
}
