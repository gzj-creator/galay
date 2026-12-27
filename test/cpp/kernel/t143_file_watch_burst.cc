/**
 * @file t143_file_watch_burst.cc
 * @brief 验证 epoll/inotify burst 文件事件不会因单次 read 只解析一个事件而丢失。
 */

#include <galay/cpp/galay-kernel/core/task.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

#ifdef USE_EPOLL

#include <galay/cpp/galay-kernel/async/async_file_watcher.h>
#include <galay/cpp/galay-kernel/core/epoll_scheduler.h>

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>
#include <unistd.h>

using namespace galay::kernel;

namespace {

constexpr int kEventCount = 100;
constexpr int kOrderedMultiReadCount = 200;

Task<void> watch_creates(const std::filesystem::path& dir,
                        std::atomic<int>* create_count,
                        std::atomic<bool>* done)
{
    galay::async::AsyncFileWatcher watcher;
    auto watch_result = watcher.add_watch(dir.string(), FileWatchEvent::Create);
    if (!watch_result) {
        done->store(true, std::memory_order_release);
        co_return;
    }

    std::unordered_set<std::string> names;
    while (static_cast<int>(names.size()) < kEventCount) {
        auto event = co_await watcher.watch();
        if (!event) {
            break;
        }
        if (event->has(FileWatchEvent::Create) && !event->name.empty()) {
            names.insert(event->name);
            create_count->store(static_cast<int>(names.size()), std::memory_order_release);
        }
    }
    done->store(true, std::memory_order_release);
    co_return;
}

Task<void> watch_prequeued_fifo_order(const std::filesystem::path& dir,
                                      std::atomic<bool>* order_ok,
                                      std::atomic<bool>* done)
{
    galay::async::AsyncFileWatcher watcher;
    auto watch_result = watcher.add_watch(dir.string(), FileWatchEvent::Create);
    if (!watch_result) {
        done->store(true, std::memory_order_release);
        co_return;
    }

    // Pre-populate > 8 KiB of inotify_event records before the first watch() so a single
    // EPOLLET wakeup drains 3+ read(..., 4096) batches and exercises causal FIFO ordering.
    for (int i = 0; i < kOrderedMultiReadCount; ++i) {
        const auto path = dir / ("ordered_inotify_burst_item_" + std::to_string(i));
        std::ofstream out(path);
        out << i << '\n';
    }

    bool ok = true;
    int seen = 0;
    while (seen < kOrderedMultiReadCount) {
        auto event = co_await watcher.watch();
        if (!event) {
            ok = false;
            break;
        }
        if (event->has(FileWatchEvent::Create) && !event->name.empty()) {
            const std::string expected = "ordered_inotify_burst_item_" + std::to_string(seen);
            if (event->name != expected) {
                std::cerr << "FIFO order mismatch at index " << seen
                          << ": expected " << expected << ", got " << event->name << "\n";
                ok = false;
                break;
            }
            ++seen;
        }
    }
    order_ok->store(ok && seen == kOrderedMultiReadCount, std::memory_order_release);
    done->store(true, std::memory_order_release);
    co_return;
}

void create_burst(const std::filesystem::path& dir)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    for (int i = 0; i < kEventCount; ++i) {
        const auto path = dir / ("file_" + std::to_string(i));
        std::ofstream out(path);
        out << i << '\n';
    }
}

}  // namespace

int main()
{
    const auto dir = std::filesystem::temp_directory_path() /
        ("galay_file_watch_burst_" + std::to_string(getpid()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    ec.clear();
    if (!std::filesystem::create_directories(dir, ec)) {
        std::cerr << "failed to create test directory: " << ec.message() << "\n";
        return 1;
    }

    EpollScheduler scheduler;
    scheduler.start();

    std::atomic<int> create_count{0};
    std::atomic<bool> done{false};
    if (!schedule_task(scheduler, watch_creates(dir, &create_count, &done))) {
        scheduler.stop();
        std::filesystem::remove_all(dir, ec);
        std::cerr << "failed to schedule watch task\n";
        return 1;
    }

    std::thread producer(create_burst, dir);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    producer.join();

    const auto fifo_dir = std::filesystem::temp_directory_path() /
        ("galay_file_watch_fifo_" + std::to_string(getpid()));
    std::filesystem::remove_all(fifo_dir, ec);
    ec.clear();
    if (!std::filesystem::create_directories(fifo_dir, ec)) {
        scheduler.stop();
        std::filesystem::remove_all(dir, ec);
        std::cerr << "failed to create fifo test directory: " << ec.message() << "\n";
        return 1;
    }
    std::atomic<bool> fifo_order_ok{false};
    std::atomic<bool> fifo_done{false};
    if (!schedule_task(scheduler, watch_prequeued_fifo_order(fifo_dir, &fifo_order_ok, &fifo_done))) {
        scheduler.stop();
        std::filesystem::remove_all(dir, ec);
        std::filesystem::remove_all(fifo_dir, ec);
        std::cerr << "failed to schedule fifo order watch task\n";
        return 1;
    }
    const auto fifo_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!fifo_done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < fifo_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    scheduler.stop();
    std::filesystem::remove_all(dir, ec);
    std::filesystem::remove_all(fifo_dir, ec);

    const int observed = create_count.load(std::memory_order_acquire);
    if (observed != kEventCount) {
        std::cerr << "expected " << kEventCount
                  << " create events, observed " << observed << "\n";
        return 1;
    }
    if (!fifo_order_ok.load(std::memory_order_acquire)) {
        std::cerr << "multi-read inotify EPOLLET FIFO order check failed\n";
        return 1;
    }

    return 0;
}

#elif defined(USE_KQUEUE)

#include <galay/cpp/galay-kernel/async/async_file_watcher.h>
#include <galay/cpp/galay-kernel/core/kqueue_scheduler.h>

#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>
#include <unistd.h>

using namespace galay::kernel;

namespace {

constexpr int kTotalFiles = 13;
constexpr int kExpectedBurstFiles = kTotalFiles - 1;

Task<void> watch_kqueue_burst(const std::vector<std::filesystem::path>& files,
                              std::atomic<bool>* ready,
                              std::atomic<int>* modify_count,
                              std::atomic<bool>* cloexec_ok,
                              std::atomic<bool>* remove_ok,
                              std::atomic<bool>* saw_removed,
                              std::atomic<bool>* done)
{
    galay::async::AsyncFileWatcher watcher;
    std::vector<int> wds;
    wds.reserve(files.size());
    bool all_cloexec = true;
    for (const auto& file : files) {
        auto watch_result = watcher.add_watch(file.string(), FileWatchEvent::Modify);
        if (!watch_result) {
            done->store(true, std::memory_order_release);
            co_return;
        }
        const int wd = watch_result.value();
        const int fd_flags = ::fcntl(wd, F_GETFD, 0);
        if (fd_flags < 0 || (fd_flags & FD_CLOEXEC) == 0) {
            all_cloexec = false;
        }
        wds.push_back(wd);
    }
    cloexec_ok->store(all_cloexec, std::memory_order_release);

    // 移除首个监控（主锚点 fd），验证剩余监控仍能正常重绑并接收突发事件
    const std::string removed_path = files.front().string();
    auto rm_res = watcher.remove_watch(wds.front());
    remove_ok->store(rm_res.has_value(), std::memory_order_release);
    if (!rm_res) {
        done->store(true, std::memory_order_release);
        co_return;
    }

    std::unordered_set<std::string> observed_paths;
    ready->store(true, std::memory_order_release);
    while (static_cast<int>(observed_paths.size()) < kExpectedBurstFiles) {
        auto event = co_await watcher.watch();
        if (!event) {
            break;
        }
        if (event->name == removed_path) {
            saw_removed->store(true, std::memory_order_release);
        } else if (event->has(FileWatchEvent::Modify) && !event->name.empty()) {
            observed_paths.insert(event->name);
            modify_count->store(static_cast<int>(observed_paths.size()),
                                std::memory_order_release);
        }
    }
    done->store(true, std::memory_order_release);
    co_return;
}

void modify_kqueue_burst(const std::vector<std::filesystem::path>& files,
                         const std::atomic<bool>* ready)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!ready->load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    for (size_t i = 0; i < files.size(); ++i) {
        std::ofstream out(files[i], std::ios::app);
        out << "burst_" << i << '\n';
    }
}

}  // namespace

int main()
{
    const auto dir = std::filesystem::temp_directory_path() /
        ("galay_kqueue_watch_burst_" + std::to_string(getpid()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    ec.clear();
    if (!std::filesystem::create_directories(dir, ec)) {
        std::cerr << "failed to create test directory: " << ec.message() << "\n";
        return 1;
    }

    std::vector<std::filesystem::path> files;
    files.reserve(kTotalFiles);
    for (int i = 0; i < kTotalFiles; ++i) {
        auto path = dir / ("file_" + std::to_string(i) + ".txt");
        std::ofstream init(path);
        init << "init\n";
        files.push_back(std::move(path));
    }

    KqueueScheduler scheduler;
    auto start_res = scheduler.start();
    if (!start_res) {
        std::filesystem::remove_all(dir, ec);
        std::cerr << "failed to start KqueueScheduler\n";
        return 1;
    }

    std::atomic<bool> ready{false};
    std::atomic<int> modify_count{0};
    std::atomic<bool> cloexec_ok{false};
    std::atomic<bool> remove_ok{false};
    std::atomic<bool> saw_removed{false};
    std::atomic<bool> done{false};
    if (!schedule_task(scheduler,
                       watch_kqueue_burst(files,
                                          &ready,
                                          &modify_count,
                                          &cloexec_ok,
                                          &remove_ok,
                                          &saw_removed,
                                          &done))) {
        (void)scheduler.stop();
        std::filesystem::remove_all(dir, ec);
        std::cerr << "failed to schedule kqueue watch task\n";
        return 1;
    }

    std::thread producer(modify_kqueue_burst, std::cref(files), &ready);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    producer.join();
    (void)scheduler.stop();
    std::filesystem::remove_all(dir, ec);

    const int observed = modify_count.load(std::memory_order_acquire);
    if (!cloexec_ok.load(std::memory_order_acquire) ||
        !remove_ok.load(std::memory_order_acquire) ||
        saw_removed.load(std::memory_order_acquire) ||
        observed != kExpectedBurstFiles) {
        std::cerr << "kqueue watch burst failed: cloexec=" << cloexec_ok.load()
                  << " remove_ok=" << remove_ok.load()
                  << " saw_removed=" << saw_removed.load()
                  << " observed=" << observed
                  << " expected=" << kExpectedBurstFiles << "\n";
        return 1;
    }

    return 0;
}

#else

int main()
{
    std::cout << "T143-FileWatchBurst SKIP (non-epoll/kqueue backend)\n";
    return 0;
}

#endif
