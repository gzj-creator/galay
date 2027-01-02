/**
 * @file t106_epolllazysrc.cc
 * @brief 用途：锁定 epoll lazy registration 的源码边界（EpollPoller + IoEngine）。
 * 关键覆盖点：pending queue、flush 接口、`watch(...)` 延迟批提交、event loop 稳定时机 flush。
 * 通过条件：源码包含延迟注册 token，且 event loop 会在稳定时机 flush。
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

std::string extract_function(const std::string& content,
                             const std::string& signature) {
    const auto begin_pos = content.find(signature);
    if (begin_pos == std::string::npos) {
        return {};
    }
    const auto body_begin = content.find('{', begin_pos);
    if (body_begin == std::string::npos) {
        return {};
    }

    int depth = 0;
    for (size_t index = body_begin; index < content.size(); ++index) {
        if (content[index] == '{') {
            ++depth;
        } else if (content[index] == '}') {
            --depth;
            if (depth == 0) {
                return content.substr(begin_pos, index - begin_pos + 1);
            }
        }
    }
    return {};
}

}  // namespace

int main() {
    const auto root = project_root();
    const auto epoll_header = root / "galay-kernel" / "common" / "poller" / "epoll_poller.h";
    const auto epoll_source = root / "galay-kernel" / "common" / "poller" / "epoll_poller.cc";
    const auto engine_header = root / "galay-kernel" / "core" / "io_engine.h";
    const auto engine_source = root / "galay-kernel" / "core" / "io_engine.cc";
    const auto scheduler_adapter = root / "galay-kernel" / "core" / "io_scheduler_adapter.hpp";

    const std::string epoll_header_text = read_all(epoll_header);
    const std::string epoll_source_text = read_all(epoll_source);
    const std::string engine_header_text = read_all(engine_header);
    const std::string engine_source_text = read_all(engine_source);
    const std::string scheduler_adapter_text = read_all(scheduler_adapter);
    if (epoll_header_text.empty() || epoll_source_text.empty() ||
        engine_header_text.empty() || engine_source_text.empty() ||
        scheduler_adapter_text.empty()) {
        std::cerr << "[T106] failed to read epoll/engine source files\n";
        return 1;
    }

    if (!contains_text(epoll_header_text, "struct PendingChange")) {
        std::cerr << "[T106] expected EpollPoller to define PendingChange\n";
        return 1;
    }
    if (!contains_text(epoll_header_text, "PollError flush() noexcept")) {
        std::cerr << "[T106] expected EpollPoller to expose flush()\n";
        return 1;
    }
    if (!contains_text(epoll_header_text, "m_pending_changes")) {
        std::cerr << "[T106] expected EpollPoller to keep pending change queue\n";
        return 1;
    }
    if (!contains_text(epoll_source_text, "batch_threshold")) {
        std::cerr << "[T106] expected EpollPoller to keep a batch threshold\n";
        return 1;
    }

    const std::string watch_fn = extract_function(
        epoll_source_text,
        "PollError EpollPoller::watch(");
    if (watch_fn.empty()) {
        std::cerr << "[T106] failed to isolate EpollPoller::watch\n";
        return 1;
    }
    if (contains_text(watch_fn, "::epoll_ctl(")) {
        std::cerr << "[T106] expected EpollPoller::watch to batch via pending queue instead of direct epoll_ctl\n";
        return 1;
    }
    if (!contains_text(watch_fn, "queue_or_apply_change(")) {
        std::cerr << "[T106] expected EpollPoller::watch to route through queue_or_apply_change\n";
        return 1;
    }

    if (!contains_text(epoll_source_text, "PollError EpollPoller::flush() noexcept")) {
        std::cerr << "[T106] expected EpollPoller to implement flush()\n";
        return 1;
    }
    if (!contains_text(epoll_source_text, "erase_pending_change(")) {
        std::cerr << "[T106] expected flush path to erase completed pending changes\n";
        return 1;
    }
    if (!contains_text(epoll_header_text, "(void)flush();")) {
        std::cerr << "[T106] expected poll_each() to flush pending changes before epoll_wait\n";
        return 1;
    }

    if (!contains_text(engine_header_text, "int flush_pending_changes()") ||
        !contains_text(engine_source_text, "int IoEngine::flush_pending_changes()")) {
        std::cerr << "[T106] expected IoEngine to expose flush_pending_changes()\n";
        return 1;
    }

    if (!contains_text(scheduler_adapter_text, "void flush_backend()") ||
        !contains_text(scheduler_adapter_text, "Kind != IOSchedulerBackendKind::kIOUring") ||
        !contains_text(scheduler_adapter_text, "(void)m_io_engine.flush_pending_changes();")) {
        std::cerr << "[T106] expected shared scheduler adapter to flush pending changes post-pass\n";
        return 1;
    }

    std::cout << "T106-EpollLazyRegistrationSourceCase PASS\n";
    return 0;
}
