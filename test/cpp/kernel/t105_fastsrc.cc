/**
 * @file t105_fastsrc.cc
 * @brief 用途：锁定运行时 fast path 优化的源码边界。
 * 关键覆盖点：`accept4` + socket flags、kqueue `EVFILT_USER` 唤醒、
 * io_uring 非原子 Slab 请求槽池（消除每请求 shared_ptr 原子计数）。
 * 通过条件：源码包含目标优化，且不再保留旧的堆分配/pipe 唤醒/shared_ptr arena 路径。
 */

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

std::filesystem::path project_root() {
    return std::filesystem::path(GALAY_SOURCE_ROOT);
}

std::string read_all(const std::filesystem::path& path) {
    std::ifstream input(path);
    if (!input.is_open()) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(input)),
                       std::istreambuf_iterator<char>());
}

bool contains_text(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

}  // namespace

int main() {
    const auto root = project_root();
    const auto iohandlers = root / "galay-kernel" / "core" / "io_handlers.hpp";
    const auto iocontroller = root / "galay-kernel" / "core" / "io_controller.hpp";
    const auto uring_poller_h = root / "galay-kernel" / "common" / "poller" / "uring_poller.h";
    const auto uring_poller_cc = root / "galay-kernel" / "common" / "poller" / "uring_poller.cc";
    const auto kqueue_poller_cc = root / "galay-kernel" / "common" / "poller" / "kqueue_poller.cc";

    const std::string iohandlers_text = read_all(iohandlers);
    const std::string iocontroller_text = read_all(iocontroller);
    const std::string uring_h_text = read_all(uring_poller_h);
    const std::string uring_cc_text = read_all(uring_poller_cc);
    const std::string kqueue_text = read_all(kqueue_poller_cc);

    if (iohandlers_text.empty() || iocontroller_text.empty() ||
        uring_h_text.empty() || uring_cc_text.empty() || kqueue_text.empty()) {
        std::cerr << "[T105] failed to read source files\n";
        return 1;
    }

    if (!contains_text(iohandlers_text, "accept4(")) {
        std::cerr << "[T105] expected IOHandlers accept path to use accept4\n";
        return 1;
    }
    if (!contains_text(iohandlers_text, "SOCK_NONBLOCK | SOCK_CLOEXEC")) {
        std::cerr << "[T105] expected IOHandlers accept path to request nonblock + cloexec\n";
        return 1;
    }
    if ((!contains_text(uring_cc_text, "io_uring_prep_accept(") &&
         !contains_text(uring_cc_text, "io_uring_prep_multishot_accept(")) ||
        !contains_text(uring_cc_text, "SOCK_NONBLOCK | SOCK_CLOEXEC")) {
        std::cerr << "[T105] expected io_uring accept path to request nonblock + cloexec\n";
        return 1;
    }

    if (!contains_text(kqueue_text, "EVFILT_USER")) {
        std::cerr << "[T105] expected kqueue wakeup path to use EVFILT_USER\n";
        return 1;
    }
    if (contains_text(kqueue_text, "pipe(m_notify_pipe)")) {
        std::cerr << "[T105] expected kqueue wakeup path to stop creating a notify pipe\n";
        return 1;
    }
    if (!contains_text(kqueue_text, "NOTE_TRIGGER")) {
        std::cerr << "[T105] expected kqueue notify path to trigger NOTE_TRIGGER\n";
        return 1;
    }

    if (contains_text(iocontroller_text, "new (std::nothrow) SqeRequestHandle") ||
        contains_text(iocontroller_text, "SqeHandleArena")) {
        std::cerr << "[T105] expected IOController to drop per-slot shared_ptr SqeHandleArena\n";
        return 1;
    }
    if (!contains_text(iocontroller_text, "poller::PollReqToken")) {
        std::cerr << "[T105] expected IOController to track io_uring requests via PollReqToken\n";
        return 1;
    }
    if (!contains_text(uring_h_text, "struct UringReqSlot") ||
        !contains_text(uring_h_text, "m_inline_slots")) {
        std::cerr << "[T105] expected IoUringPoller to own non-atomic inline UringReqSlot slab pool\n";
        return 1;
    }
    if (contains_text(uring_cc_text, "std::unique_ptr<SqeRequestHandle>") ||
        contains_text(uring_cc_text, "std::shared_ptr<")) {
        std::cerr << "[T105] expected IoUringPoller completion path to avoid smart-pointer atomic refcounts\n";
        return 1;
    }

    std::cout << "T105-RuntimeFastpathSourceCase PASS\n";
    return 0;
}
