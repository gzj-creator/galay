/**
 * @file t124_runtime_expected_src.cc
 * @brief 用途：锁定 kernel、IoEngine 与 common/poller 公开边界严禁抛出异常，统一通过错误值返回。
 * 关键覆盖点：runtime、scheduler、socket、IoEngine、common/poller 全部源头文件不包含显式异常源码；
 * `Runtime::spawn_blocking` 只允许在阻塞线程池 callable 边界隔离第三方异常并映射为任务错误。
 * 通过条件：kernel 与 poller 源码满足零 throw 约束且测试返回 0。
 */

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <cctype>
#include <string>
#include <vector>

namespace {

std::filesystem::path cpp_root()
{
    return std::filesystem::path(GALAY_SOURCE_ROOT);
}

std::string read_all(const std::filesystem::path& path)
{
    std::ifstream input(path);
    if (!input.is_open()) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

bool contains(const std::string& text, const std::string& needle)
{
    return text.find(needle) != std::string::npos;
}

bool contains_word(const std::string& text, const std::string& word)
{
    size_t pos = text.find(word);
    while (pos != std::string::npos) {
        const bool left_ok = pos == 0 ||
            (!std::isalnum(static_cast<unsigned char>(text[pos - 1])) && text[pos - 1] != '_');
        const size_t after = pos + word.size();
        const bool right_ok = after >= text.size() ||
            (!std::isalnum(static_cast<unsigned char>(text[after])) && text[after] != '_');
        if (left_ok && right_ok) {
            return true;
        }
        pos = text.find(word, pos + word.size());
    }
    return false;
}

std::string erase_allowed_runtime_exception_boundary(const std::filesystem::path& path, const std::string& text)
{
    if (path.filename() != "runtime.h") {
        return text;
    }

    const std::string start_marker = "auto submitted = m_blockingExecutor.submit(";
    const std::string error_marker =
        "completion->set_error(detail::TaskResultError(detail::TaskResultErrorCode::kTaskException));";
    const std::string end_marker = "        });";

    const size_t start = text.find(start_marker);
    const size_t error = text.find(error_marker, start);
    const size_t end = text.find(end_marker, error);
    if (start == std::string::npos || error == std::string::npos || end == std::string::npos) {
        return text;
    }

    std::string filtered = text;
    filtered.replace(start, end + end_marker.size() - start, "spawnBlocking_exception_boundary_maps_to_kTaskException");
    return filtered;
}

void check_runtime_source(const std::filesystem::path& path,
                          const std::string& text,
                          std::vector<std::string>& failures)
{
    if (text.empty()) {
        failures.push_back(path.string() + ": failed to read source");
        return;
    }
    const std::string checked_text = erase_allowed_runtime_exception_boundary(path, text);
    if (contains_word(checked_text, "throw")) {
        failures.push_back(path.string() + ": runtime API boundary must not throw");
    }
    if (contains(checked_text, "@throws")) {
        failures.push_back(path.string() + ": runtime API docs must not advertise throwing");
    }
    if (contains(checked_text, "std::runtime_error")) {
        failures.push_back(path.string() + ": runtime API boundary must not depend on runtime_error");
    }
}

void require_contains(const std::filesystem::path& path,
                      const std::string& text,
                      const std::string& needle,
                      const std::string& message,
                      std::vector<std::string>& failures)
{
    if (!contains(text, needle)) {
        failures.push_back(path.string() + ": " + message);
    }
}

}  // namespace

int main()
{
    const auto root = cpp_root();
    const std::vector<std::filesystem::path> source_paths = {
        root / "galay-kernel" / "async" / "async_tcp.h",
        root / "galay-kernel" / "async" / "async_tcp.cc",
        root / "galay-kernel" / "async" / "async_udp.h",
        root / "galay-kernel" / "async" / "async_udp.cc",
        root / "galay-kernel" / "core" / "scheduler.hpp",
        root / "galay-kernel" / "core" / "runtime.h",
        root / "galay-kernel" / "core" / "runtime.cc",
        root / "galay-kernel" / "parallel" / "parallel_scheduler.h",
        root / "galay-kernel" / "parallel" / "parallel_scheduler.cc",
        root / "galay-kernel" / "core" / "io_scheduler_adapter.hpp",
        root / "galay-kernel" / "core" / "epoll_scheduler.h",
        root / "galay-kernel" / "core" / "kqueue_scheduler.h",
        root / "galay-kernel" / "core" / "uring_scheduler.h",
        root / "galay-kernel" / "core" / "io_engine.h",
        root / "galay-kernel" / "core" / "io_engine.cc",
        root / "galay-kernel" / "core" / "task.h",
        root / "galay-kernel" / "core" / "task.cc",
        root / "galay-kernel" / "core" / "blocking_executor.h",
        root / "galay-kernel" / "core" / "blocking_executor.cc",
        root / "galay-kernel" / "common" / "poller" / "poller.h",
        root / "galay-kernel" / "common" / "poller" / "poller_defs.h",
        root / "galay-kernel" / "common" / "poller" / "poller_error.h",
        root / "galay-kernel" / "common" / "poller" / "epoll_poller.h",
        root / "galay-kernel" / "common" / "poller" / "epoll_poller.cc",
        root / "galay-kernel" / "common" / "poller" / "kqueue_poller.h",
        root / "galay-kernel" / "common" / "poller" / "kqueue_poller.cc",
        root / "galay-kernel" / "common" / "poller" / "uring_poller.h",
        root / "galay-kernel" / "common" / "poller" / "uring_poller.cc",
    };

    std::vector<std::string> failures;
    for (const auto& source_path : source_paths) {
        check_runtime_source(source_path, read_all(source_path), failures);
    }

    const auto scheduler_h = read_all(root / "galay-kernel" / "core" / "scheduler.hpp");
    require_contains(root / "galay-kernel" / "core" / "scheduler.hpp",
                     scheduler_h,
                     "std::expected<void, IOError> start();",
                     "Scheduler::start() must return std::expected<void, IOError>",
                     failures);

    const auto runtime_h = read_all(root / "galay-kernel" / "core" / "runtime.h");
    require_contains(root / "galay-kernel" / "core" / "runtime.h",
                     runtime_h,
                     "std::expected<void, RuntimeError> start();",
                     "Runtime::start() must return std::expected<void, RuntimeError>",
                     failures);

    const auto tcp_h = read_all(root / "galay-kernel" / "async" / "async_tcp.h");
    require_contains(root / "galay-kernel" / "async" / "async_tcp.h",
                     tcp_h,
                     "static std::expected<AsyncTcpSocket, galay::kernel::IOError> create(",
                     "AsyncTcpSocket must expose an expected-based create factory",
                     failures);

    const auto udp_h = read_all(root / "galay-kernel" / "async" / "async_udp.h");
    require_contains(root / "galay-kernel" / "async" / "async_udp.h",
                     udp_h,
                     "static std::expected<AsyncUdpSocket, galay::kernel::IOError> create(",
                     "AsyncUdpSocket must expose an expected-based create factory",
                     failures);

    const auto engine_h_path = root / "galay-kernel" / "core" / "io_engine.h";
    const auto engine_h = read_all(engine_h_path);
    require_contains(engine_h_path,
                     engine_h,
                     "std::expected<void, IOError> start();",
                     "IoEngine must expose an expected-based explicit start()",
                     failures);
    if (contains(engine_h, "std::expected<void, IOError> initialize();")) {
        failures.push_back(engine_h_path.string() + ": IoEngine must not expose initialize(); use start()");
    }

    const auto engine_cc_path = root / "galay-kernel" / "core" / "io_engine.cc";
    const auto engine_cc = read_all(engine_cc_path);
    if (contains(engine_cc, "(void)initialize();")) {
        failures.push_back(engine_cc_path.string() + ": IoEngine constructor must not discard initialization errors");
    }
    require_contains(engine_cc_path,
                     engine_cc,
                     "IoEngine::start()",
                     "IoEngine must implement explicit start()",
                     failures);
    if (contains(engine_cc, "IoEngine::initialize()")) {
        failures.push_back(engine_cc_path.string() + ": IoEngine must rename initialize() to start()");
    }

    if (!failures.empty()) {
        for (const auto& failure : failures) {
            std::cerr << "[T124] " << failure << '\n';
        }
        return 1;
    }

    std::cout << "T124-RuntimeExpectedSourceBoundary PASS\n";
    return 0;
}
