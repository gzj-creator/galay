/**
 * @file t149_epoll_persistent_read_source.cc
 * @brief 锁定 epoll RECV/READV 持久 READ 兴趣与关闭清理的源码边界（IoEngine）。
 */

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

std::string read_all(const std::filesystem::path& path) {
    std::ifstream input(path);
    if (!input.is_open()) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(input)),
                       std::istreambuf_iterator<char>());
}

std::string extract_section(const std::string& content,
                            const std::string& begin,
                            const std::string& end) {
    const auto begin_pos = content.find(begin);
    if (begin_pos == std::string::npos) {
        return {};
    }
    const auto end_pos = content.find(end, begin_pos);
    if (end_pos == std::string::npos || end_pos <= begin_pos) {
        return content.substr(begin_pos);
    }
    return content.substr(begin_pos, end_pos - begin_pos);
}

bool contains(const std::string& content, const std::string& token) {
    return content.find(token) != std::string::npos;
}

bool expect_token(const std::string& content, const std::string& token, const char* label) {
    if (contains(content, token)) {
        return true;
    }
    std::cerr << "[T149] " << label << " missing token: " << token << '\n';
    return false;
}

}  // namespace

int main() {
    const auto root = std::filesystem::path(GALAY_SOURCE_ROOT) / "galay-kernel" / "core";
    const std::string controller = read_all(root / "io_controller.hpp");
    const std::string engine = read_all(root / "io_engine.cc");
    if (controller.empty() || engine.empty()) {
        std::cerr << "[T149] failed to read epoll/engine sources\n";
        return 1;
    }

    bool passed = true;
    passed = expect_token(controller,
                          "uint8_t m_persistent_poll_mask = 0;",
                          "IOController") && passed;

    const std::string build_mask = extract_section(
        engine,
        "uint8_t IoEngine::build_readiness_mask",
        "int IoEngine::apply_readiness_watch");
    passed = expect_token(build_mask,
                          "controller->m_persistent_poll_mask",
                          "build_readiness_mask") && passed;

    const std::string add_recv = extract_section(
        engine,
        "int IoEngine::add_recv(IOController* controller)",
        "int IoEngine::add_send(IOController* controller)");
    passed = expect_token(add_recv, "arm_persistent_read(controller)", "add_recv") && passed;

    const std::string add_readv = extract_section(
        engine,
        "int IoEngine::add_readv(IOController* controller)",
        "int IoEngine::add_writev(IOController* controller)");
    passed = expect_token(add_readv, "arm_persistent_read(controller)", "add_readv") && passed;

    const std::string add_sequence = extract_section(
        engine,
        "int IoEngine::add_sequence(IOController* controller)",
        "int IoEngine::remove(IOController* controller, IOController::Index slot)");
    passed = expect_token(add_sequence,
                          "controller->m_persistent_poll_mask |= poller::kPollRead;",
                          "add_sequence") && passed;

    const std::string completion = extract_section(
        engine,
        "const auto complete_one_shot",
        "if (read_ready)");
    passed = expect_token(completion,
                          "controller->remove_awaitable(event_type);",
                          "completion") && passed;
    if (contains(completion, "controller->m_persistent_poll_mask = 0")) {
        std::cerr << "[T149] completion path must not disarm persistent READ\n";
        passed = false;
    }

    const std::string remove = extract_section(
        engine,
        "int IoEngine::remove(IOController* controller, IOController::Index slot)",
        "int IoEngine::add_close(IOController* controller)");
    passed = expect_token(remove,
                          "controller->m_persistent_poll_mask & dir",
                          "remove") && passed;
    if (contains(remove, "controller->m_persistent_poll_mask &= ~dir;") ||
        contains(remove, "controller->m_persistent_poll_mask = 0;")) {
        std::cerr << "[T149] remove path must keep m_persistent_poll_mask armed across timeouts\n";
        passed = false;
    }

    const std::string close = extract_section(
        engine,
        "int IoEngine::add_close(IOController* controller)",
        "#ifdef USE_EPOLL\nint IoEngine::add_aio");
    passed = expect_token(close,
                          "controller->m_persistent_poll_mask = 0;",
                          "add_close") && passed;

    if (!passed) {
        return 1;
    }
    std::cout << "T149-EpollPersistentReadSource PASS\n";
    return 0;
}
