/**
 * @file t141_file_watch_ready_queue.cc
 * @brief 验证 FileWatchAwaitable 能逐个消费已 drain 的文件事件队列。
 */

#include <galay/cpp/galay-kernel/core/awaitable.h>

#if defined(USE_EPOLL) || defined(USE_IOURING)
#include <galay/cpp/galay-kernel/core/io_handlers.hpp>
#include <cstring>
#include <vector>
#elif defined(USE_KQUEUE)
#include <galay/cpp/galay-kernel/async/async_file_watcher.h>
#include <galay/cpp/galay-kernel/core/kqueue_reactor.h>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <unistd.h>
#endif

#include <deque>
#include <iostream>

using galay::kernel::FileWatchAwaitable;
using galay::kernel::FileWatchEvent;
using galay::kernel::FileWatchResult;
using galay::kernel::IOController;

namespace {

bool expect_ready_event(FileWatchAwaitable& awaitable,
                      const char* expected_name,
                      FileWatchEvent expected_event)
{
    if (!awaitable.await_ready()) {
        std::cerr << "queued file-watch event was not ready\n";
        return false;
    }
    auto result = awaitable.await_resume();
    if (!result) {
        std::cerr << "queued file-watch event returned error\n";
        return false;
    }
    if (result->name != expected_name) {
        std::cerr << "unexpected event name: " << result->name << "\n";
        return false;
    }
    if (!result->has(expected_event)) {
        std::cerr << "unexpected event mask\n";
        return false;
    }
    return true;
}

#if defined(USE_EPOLL) || defined(USE_IOURING)
void append_raw_inotify_record(std::vector<char>& buf, uint32_t mask, const char* name)
{
    const size_t name_bytes = std::strlen(name) + 1;
    const size_t padded_name_len = (name_bytes + alignof(struct inotify_event) - 1) &
        ~(alignof(struct inotify_event) - 1);
    const size_t old_size = buf.size();
    buf.resize(old_size + sizeof(struct inotify_event) + padded_name_len, '\0');
    auto* ev = reinterpret_cast<struct inotify_event*>(buf.data() + old_size);
    ev->wd = 1;
    ev->mask = mask;
    ev->cookie = 0;
    ev->len = static_cast<uint32_t>(padded_name_len);
    std::memcpy(ev->name, name, name_bytes);
}

bool test_multi_batch_inotify_fifo_order()
{
    std::vector<char> batch1;
    append_raw_inotify_record(batch1, IN_CREATE, "e1.txt");
    append_raw_inotify_record(batch1, IN_MODIFY, "e2.txt");

    std::vector<char> batch2;
    append_raw_inotify_record(batch2, IN_ATTRIB, "e3.txt");
    append_raw_inotify_record(batch2, IN_DELETE, "e4.txt");

    std::deque<FileWatchResult> ready;
    auto first = galay::kernel::io::parse_inotify_events(batch1.data(), batch1.size(), &ready);
    if (!first || first->name != "e1.txt" || !first->has(FileWatchEvent::Create)) {
        std::cerr << "first inotify event mismatch\n";
        return false;
    }
    const size_t count2 =
        galay::kernel::io::append_inotify_events(batch2.data(), batch2.size(), &ready);
    if (count2 != 2 || ready.size() != 3) {
        std::cerr << "second inotify batch append count mismatch\n";
        return false;
    }
    if (ready[0].name != "e2.txt" || !ready[0].has(FileWatchEvent::Modify) ||
        ready[1].name != "e3.txt" || !ready[1].has(FileWatchEvent::Attrib) ||
        ready[2].name != "e4.txt" || !ready[2].has(FileWatchEvent::Delete)) {
        std::cerr << "inotify multi-read FIFO order inverted: ["
                  << ready[0].name << ", " << ready[1].name << ", " << ready[2].name << "]\n";
        return false;
    }

    std::vector<char> ignored_only;
    append_raw_inotify_record(ignored_only, IN_IGNORED, "");
    std::deque<FileWatchResult> ignored_ready;
    auto ignored_res =
        galay::kernel::io::parse_inotify_events(ignored_only.data(), ignored_only.size(), &ignored_ready);
    if (ignored_res || !galay::kernel::IOError::contains(ignored_res.error().code(), galay::kernel::kNotReady) ||
        !ignored_ready.empty()) {
        std::cerr << "IN_IGNORED-only batch must report kNotReady without enqueuing empty event\n";
        return false;
    }

    std::vector<char> ignored_then_modify;
    append_raw_inotify_record(ignored_then_modify, IN_IGNORED, "");
    append_raw_inotify_record(ignored_then_modify, IN_MODIFY, "e_after_remove.txt");
    auto after_remove = galay::kernel::io::parse_inotify_events(
        ignored_then_modify.data(), ignored_then_modify.size(), &ignored_ready);
    if (!after_remove || after_remove->name != "e_after_remove.txt" ||
        !after_remove->has(FileWatchEvent::Modify) || !ignored_ready.empty()) {
        std::cerr << "IN_IGNORED followed by IN_MODIFY failed to skip ignored bookkeeping record\n";
        return false;
    }
    return true;
}
#endif

#ifdef USE_KQUEUE
bool test_kqueue_anchor_remove_rebind()
{
    const auto dir = std::filesystem::temp_directory_path() /
        ("galay_t141_kqueue_rebind_" + std::to_string(::getpid()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    ec.clear();
    if (!std::filesystem::create_directories(dir, ec)) {
        std::cerr << "failed to create kqueue rebind temp dir\n";
        return false;
    }

    const auto cleanup = [&]() {
        std::error_code rm_ec;
        std::filesystem::remove_all(dir, rm_ec);
    };

    const auto f1 = dir / "anchor_1.txt";
    const auto f2 = dir / "remain_2.txt";
    const auto f3 = dir / "remain_3.txt";
    for (const auto& p : {f1, f2, f3}) {
        std::ofstream out(p);
        out << "init\n";
    }

    std::atomic<uint64_t> last_error{0};
    galay::kernel::KqueueReactor reactor(16, last_error);
    if (!reactor.start()) {
        std::cerr << "failed to start KqueueReactor\n";
        cleanup();
        return false;
    }
    std::atomic<bool> sleeping{false};
    std::atomic<bool> wakeup_pending{false};
    galay::kernel::WakeCoordinator wake_coordinator(sleeping, wakeup_pending);

    galay::async::AsyncFileWatcher watcher;
    const auto wd1 = watcher.add_watch(f1.string(), FileWatchEvent::Modify);
    const auto wd2 = watcher.add_watch(f2.string(), FileWatchEvent::Modify);
    const auto wd3 = watcher.add_watch(f3.string(), FileWatchEvent::Modify);
    if (!wd1 || !wd2 || !wd3 || watcher.fd() != *wd1) {
        std::cerr << "failed to register initial kqueue watches\n";
        cleanup();
        return false;
    }

    // Case 1: Remove primary anchor wd1 while FileWatchAwaitable is already parked.
    auto aw1 = watcher.watch();
    if (!watcher.get_controller()->fill_awaitable(FILEWATCH, &aw1) ||
        reactor.add_file_watch(watcher.get_controller()) != 0) {
        std::cerr << "failed to arm initial kqueue file watch\n";
        cleanup();
        return false;
    }
    if (!watcher.remove_watch(*wd1)) {
        std::cerr << "remove_watch(anchor wd1) failed\n";
        cleanup();
        return false;
    }
    {
        std::ofstream out(f2, std::ios::app);
        out << "after_anchor_1_removed\n";
    }
    reactor.poll(timespec{0, 100'000'000}, wake_coordinator);
    const auto res1 = aw1.await_resume();
    if (!res1 || res1->name != f2.string() || !res1->has(FileWatchEvent::Modify)) {
        std::cerr << "parked watch missed event on f2 after primary anchor removal\n";
        cleanup();
        return false;
    }

    // Case 2: Remove current primary anchor between watch() calls, then trigger event
    // before constructing the next FileWatchAwaitable.
    const int second_anchor = watcher.fd();
    const auto remaining_file = (second_anchor == *wd2) ? f3 : f2;
    if (!watcher.remove_watch(second_anchor)) {
        std::cerr << "remove_watch(second_anchor) failed\n";
        cleanup();
        return false;
    }
    {
        std::ofstream out(remaining_file, std::ios::app);
        out << "between_watches_after_rebind\n";
    }
    reactor.poll(timespec{0, 100'000'000}, wake_coordinator);
    auto aw2 = watcher.watch();
    if (!expect_ready_event(aw2, remaining_file.string().c_str(), FileWatchEvent::Modify)) {
        std::cerr << "persistent vnode watch dropped event after anchor rebind\n";
        cleanup();
        return false;
    }

    cleanup();
    return last_error.load() == 0;
}
#endif

}  // namespace

int main()
{
    IOController controller(GHandle::invalid());
    char buffer[1] = {};
    std::deque<FileWatchResult> ready_events;
    ready_events.push_back(FileWatchResult{"first.txt", FileWatchEvent::Create, false});
    ready_events.push_back(FileWatchResult{"second.txt", FileWatchEvent::Delete, false});

#ifdef USE_KQUEUE
    FileWatchAwaitable first(&controller,
                             buffer,
                             sizeof(buffer),
                             FileWatchEvent::All,
                             &ready_events);
#else
    FileWatchAwaitable first(&controller, buffer, sizeof(buffer), &ready_events);
#endif
    if (!expect_ready_event(first, "first.txt", FileWatchEvent::Create)) {
        return 1;
    }
    if (ready_events.size() != 1) {
        std::cerr << "first awaitable did not consume exactly one event\n";
        return 1;
    }

#ifdef USE_KQUEUE
    FileWatchAwaitable second(&controller,
                              buffer,
                              sizeof(buffer),
                              FileWatchEvent::All,
                              &ready_events);
#else
    FileWatchAwaitable second(&controller, buffer, sizeof(buffer), &ready_events);
#endif
    if (!expect_ready_event(second, "second.txt", FileWatchEvent::Delete)) {
        return 1;
    }
    if (!ready_events.empty()) {
        std::cerr << "ready event queue was not drained\n";
        return 1;
    }

#if defined(USE_EPOLL) || defined(USE_IOURING)
    if (!test_multi_batch_inotify_fifo_order()) {
        return 1;
    }
#elif defined(USE_KQUEUE)
    if (!test_kqueue_anchor_remove_rebind()) {
        return 1;
    }
#endif

    return 0;
}
