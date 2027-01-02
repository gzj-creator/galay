/**
 * @file t55_reactorsrc.cc
 * @brief 用途：验证 scheduler、统一 IoEngine 与底层 common/poller 的源码边界拆分是否到位。
 * 关键覆盖点：IoEngine 与 Poller 文件存在性、旧 Reactor 文件已删除、零虚继承、
 * common/poller 与 Galay 完全解耦、后端边界禁用 token、slot-aware sequence 提交。
 * 通过条件：源码结构满足边界约束且测试返回 0。
 */

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

std::filesystem::path project_root() {
    return std::filesystem::path(GALAY_SOURCE_ROOT);
}

bool contains_text(const std::filesystem::path& path, const std::string& needle) {
    std::ifstream input(path);
    if (!input.is_open()) {
        return false;
    }
    std::string content((std::istreambuf_iterator<char>(input)),
                        std::istreambuf_iterator<char>());
    return content.find(needle) != std::string::npos;
}

bool contains_any_text(const std::filesystem::path& path,
                       const std::vector<std::string>& needles,
                       std::string* matched = nullptr) {
    for (const auto& needle : needles) {
        if (contains_text(path, needle)) {
            if (matched != nullptr) {
                *matched = needle;
            }
            return true;
        }
    }
    return false;
}

}  // namespace

int main() {
    const auto root = project_root();
    const auto kernel_dir = root / "galay-kernel" / "core";
    const auto poller_dir = root / "galay-kernel" / "common" / "poller";

    const std::vector<std::filesystem::path> required_files = {
        kernel_dir / "io_engine.h",
        kernel_dir / "io_engine.cc",
        kernel_dir / "io_scheduler_adapter.hpp",
        poller_dir / "poller.h",
        poller_dir / "poller_defs.h",
        poller_dir / "poller_error.h",
        poller_dir / "epoll_poller.h",
        poller_dir / "epoll_poller.cc",
        poller_dir / "kqueue_poller.h",
        poller_dir / "kqueue_poller.cc",
        poller_dir / "uring_poller.h",
        poller_dir / "uring_poller.cc",
    };

    for (const auto& path : required_files) {
        if (!std::filesystem::exists(path)) {
            std::cerr << "[T55] missing engine/poller file: " << path << '\n';
            return 1;
        }
    }

    const std::vector<std::filesystem::path> removed_legacy_files = {
        kernel_dir / "backend_reactor.h",
        kernel_dir / "epoll_reactor.h",
        kernel_dir / "epoll_reactor.cc",
        kernel_dir / "kqueue_reactor.h",
        kernel_dir / "kqueue_reactor.cc",
        kernel_dir / "uring_reactor.h",
        kernel_dir / "uring_reactor.cc",
    };
    for (const auto& path : removed_legacy_files) {
        if (std::filesystem::exists(path)) {
            std::cerr << "[T55] legacy reactor file must be removed: " << path << '\n';
            return 1;
        }
    }

    // 验证 common/poller 与 Galay 完全解耦（无任何 Galay 宏或头文件引用）
    const std::vector<std::string> forbidden_poller_tokens = {
        "USE_EPOLL",
        "USE_IOURING",
        "USE_KQUEUE",
        "GALAY_KERNEL_",
        "galay-kernel/",
        "io_controller.hpp",
        "io_engine.h",
    };
    for (const auto& entry : std::filesystem::directory_iterator(poller_dir)) {
        if (!entry.is_regular_file()) continue;
        std::string matched;
        if (contains_any_text(entry.path(), forbidden_poller_tokens, &matched)) {
            std::cerr << "[T55] common/poller must stay Galay-agnostic, found "
                      << matched << " in " << entry.path() << '\n';
            return 1;
        }
    }

    if (!contains_text(poller_dir / "poller_defs.h", "concept PollerConcept")) {
        std::cerr << "[T55] expected PollerConcept contract in poller_defs.h\n";
        return 1;
    }

    if (!contains_text(kernel_dir / "io_scheduler_base.hpp", "IoEngine m_io_engine")) {
        std::cerr << "[T55] expected IOSchedulerBase to embed unified IoEngine m_io_engine\n";
        return 1;
    }

    const auto io_engine_h = kernel_dir / "io_engine.h";
    if (contains_text(io_engine_h, "BackendReactor") ||
        contains_text(io_engine_h, "virtual ~") ||
        contains_text(io_engine_h, "virtual void notify()") ||
        contains_text(io_engine_h, "virtual GHandle get_handle()")) {
        std::cerr << "[T55] expected IoEngine to avoid virtual inheritance\n";
        return 1;
    }

    struct BackendBoundaryExpectation {
        std::filesystem::path scheduler_header;
        std::filesystem::path scheduler_source;
        std::vector<std::string> forbidden_header_tokens;
        std::vector<std::string> forbidden_source_tokens;
    };

    const std::vector<BackendBoundaryExpectation> boundary_expectations = {
        {
            kernel_dir / "epoll_scheduler.h",
            kernel_dir / "io_scheduler_adapter.hpp",
            {
                "m_epoll_fd",
                "m_event_fd",
                "m_events",
                "process_event(",
                "buildEpollEvents(",
                "applyEpollEvents(",
            },
            {
                "epoll_wait(",
                "epoll_pwait2(",
                "epoll_ctl(",
                "eventfd(",
                "process_event(",
                "buildEpollEvents(",
                "applyEpollEvents(",
            },
        },
        {
            kernel_dir / "uring_scheduler.h",
            kernel_dir / "io_scheduler_adapter.hpp",
            {
                "m_ring",
                "m_event_fd",
                "m_eventfd_buf",
                "process_completion(",
                "submit_sequence_sqe(",
            },
            {
                "io_uring_queue_init_params(",
                "io_uring_get_sqe(",
                "io_uring_wait_cqe_timeout(",
                "io_uring_submit_and_wait_timeout(",
                "process_completion(",
                "submit_sequence_sqe(",
            },
        },
    };

    for (const auto& expectation : boundary_expectations) {
        std::string matched;
        if (contains_any_text(expectation.scheduler_header,
                              expectation.forbidden_header_tokens,
                              &matched)) {
            std::cerr << "[T55] expected " << expectation.scheduler_header
                      << " to delegate backend state to IoEngine, found token "
                      << matched << '\n';
            return 1;
        }

        matched.clear();
        if (contains_any_text(expectation.scheduler_source,
                              expectation.forbidden_source_tokens,
                              &matched)) {
            std::cerr << "[T55] expected " << expectation.scheduler_source
                      << " to delegate backend operations to IoEngine, found token "
                      << matched << '\n';
            return 1;
        }
    }

    const auto io_engine_cc = kernel_dir / "io_engine.cc";
    if (contains_text(io_engine_cc, "auto* sequence = controller->get_awaitable<SequenceAwaitableBase>();")) {
        std::cerr << "[T55] expected IoEngine sequence path to avoid single-owner lookup\n";
        return 1;
    }
    if (!contains_text(io_engine_cc, "int IoEngine::submit_sequence_step(IOController::Index slot,")) {
        std::cerr << "[T55] expected IoEngine::submit_sequence_step to accept slot parameter\n";
        return 1;
    }
    if (!contains_text(io_engine_cc, "controller->m_awaitable[slot] == owner")) {
        std::cerr << "[T55] expected IoEngine sequence path to skip already-armed slots\n";
        return 1;
    }
    if (!contains_text(io_engine_cc, "controller->m_awaitable[slot] = owner;")) {
        std::cerr << "[T55] expected IoEngine sequence submission to bind slot owner\n";
        return 1;
    }

    std::cout << "T55-SchedulerReactorSourceCase PASS\n";
    return 0;
}
