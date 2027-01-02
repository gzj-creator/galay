/**
 * @file t107_iouacceptsrc.cc
 * @brief 用途：锁定 io_uring multishot accept 的源码边界（IoEngine + IoUringPoller）。
 * 关键覆盖点：multishot accept 提交、CQE `IORING_CQE_F_MORE`、过期 accept fd 清理、controller 侧 ready queue。
 * 通过条件：源码包含 multishot accept token，且不再依赖 awaitable host 缓冲作为长期 accept 地址存储。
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
    const auto iocontroller = root / "galay-kernel" / "core" / "io_controller.hpp";
    const auto io_engine = root / "galay-kernel" / "core" / "io_engine.cc";
    const auto uring_poller = root / "galay-kernel" / "common" / "poller" / "uring_poller.cc";

    const std::string iocontroller_text = read_all(iocontroller);
    const std::string engine_text = read_all(io_engine);
    const std::string poller_text = read_all(uring_poller);
    if (iocontroller_text.empty() || engine_text.empty() || poller_text.empty()) {
        std::cerr << "[T107] failed to read source files\n";
        return 1;
    }

    if (!contains_text(iocontroller_text, "m_ready_accepts")) {
        std::cerr << "[T107] expected IOController to keep queued accepted handles\n";
        return 1;
    }
    if (!contains_text(iocontroller_text, "bool m_accept_multishot_armed")) {
        std::cerr << "[T107] expected IOController to track multishot accept armed state\n";
        return 1;
    }
    if (contains_text(iocontroller_text, "m_accept_result_assigned") ||
        !contains_text(engine_text, "IoEngine::detach_accept") ||
        !contains_text(engine_text, "awaitable->select_ready(*result)")) {
        std::cerr << "[T107] expected unique typed completion and detached frame entry\n";
        return 1;
    }

    if (!contains_text(poller_text, "io_uring_prep_multishot_accept(")) {
        std::cerr << "[T107] expected IoUringPoller to use multishot accept submission\n";
        return 1;
    }
    if (!contains_text(poller_text, "slot->op == PollOp::kAccept && eff_res >= 0") ||
        !contains_text(poller_text, "(void)::close(eff_res);")) {
        std::cerr << "[T107] expected stale accept fd cleanup on late CQEs\n";
        return 1;
    }
    if (!contains_text(poller_text, "IORING_CQE_F_MORE")) {
        std::cerr << "[T107] expected IoUringPoller completion path to inspect IORING_CQE_F_MORE\n";
        return 1;
    }
    const auto awaitable_text = read_all(root / "galay-kernel" / "core" / "awaitable.cc");
    const auto select_ready = extract_function(awaitable_text, "bool AcceptAwaitable::select_ready(GHandle handle)");
    if (!contains_text(select_ready, "getpeername(") ||
        !contains_text(select_ready, "AcceptedConnection(handle, std::move(peer))")) {
        std::cerr << "[T107] expected multishot accept delivery to resolve peer host lazily\n";
        return 1;
    }
    if (!contains_text(engine_text, "void IoEngine::stop_accepts()") ||
        !contains_text(engine_text, "m_poller.for_each_active_user_data(")) {
        std::cerr << "[T107] expected owner stop to retain and teardown accept registrations\n";
        return 1;
    }

    const std::string add_accept = extract_function(
        engine_text,
        "int IoEngine::submit_multishot_accept(IOController* controller) {");
    if (add_accept.empty()) {
        std::cerr << "[T107] failed to isolate IoEngine::submit_multishot_accept\n";
        return 1;
    }
    if (contains_text(add_accept, "awaitable->m_host->sock_addr()")) {
        std::cerr << "[T107] expected submit_multishot_accept to stop borrowing awaitable host buffer\n";
        return 1;
    }

    std::cout << "T107-IOUringMultishotAcceptSourceCase PASS\n";
    return 0;
}
