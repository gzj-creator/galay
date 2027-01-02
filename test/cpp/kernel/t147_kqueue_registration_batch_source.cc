/**
 * @file t147_kqueue_registration_batch_source.cc
 * @brief 锁定 kqueue poller pending batch 提交与 IoEngine 持久兴趣实现。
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

bool expect_section(const std::string& content,
                    const std::string& begin,
                    const std::string& end,
                    const std::string& expected,
                    const char* label) {
    const std::string section = extract_section(content, begin, end);
    if (section.empty() || !contains(section, expected)) {
        std::cerr << "[T147] " << label << " missing token: " << expected << '\n';
        return false;
    }
    if (contains(section, "return kevent(m_kqueue_fd, &ev, 1, nullptr, 0, nullptr);")) {
        std::cerr << "[T147] " << label << " still submits a direct kevent\n";
        return false;
    }
    return true;
}

}  // namespace

int main() {
    const auto root = std::filesystem::path(GALAY_SOURCE_ROOT) / "galay-kernel";
    const std::string controller = read_all(root / "core" / "io_controller.hpp");
    const std::string engine = read_all(root / "core" / "io_engine.cc");
    const std::string kq_poller = read_all(root / "common" / "poller" / "kqueue_poller.cc");
    if (controller.empty() || engine.empty() || kq_poller.empty()) {
        std::cerr << "[T147] failed to read kqueue/engine sources\n";
        return 1;
    }

    bool passed = true;
    if (!contains(controller, "uint8_t m_persistent_poll_mask = 0;")) {
        std::cerr << "[T147] IOController lacks persistent poll mask\n";
        passed = false;
    }
    passed = expect_section(
                 engine,
                 "int IoEngine::add_recv(IOController* controller) {",
                 "int IoEngine::add_send(IOController* controller) {",
                 "arm_persistent_read(controller)",
                 "add_recv") && passed;
    passed = expect_section(
                 engine,
                 "int IoEngine::add_send(IOController* controller) {",
                 "int IoEngine::add_readv(IOController* controller) {",
                 "arm_persistent_write(controller)",
                 "add_send") && passed;
    passed = expect_section(
                 engine,
                 "int IoEngine::add_readv(IOController* controller) {",
                 "int IoEngine::add_writev(IOController* controller) {",
                 "arm_persistent_read(controller)",
                 "add_readv") && passed;
    passed = expect_section(
                 engine,
                 "int IoEngine::add_writev(IOController* controller) {",
                 "int IoEngine::add_send_file(IOController* controller) {",
                 "arm_persistent_write(controller)",
                 "add_writev") && passed;

    const std::string watch_fn = extract_section(
        kq_poller,
        "PollError KqueuePoller::watch(",
        "PollError KqueuePoller::unwatch(");
    if (!contains(watch_fn, "push_pending_change(") ||
        !contains(watch_fn, "batch_threshold")) {
        std::cerr << "[T147] KqueuePoller::watch changes are not buffered with threshold flush\n";
        passed = false;
    }

    const std::string completion = extract_section(
        engine,
        "const auto complete_one_shot",
        "if (read_ready)");
    if (!contains(completion, "sync_readiness_events(controller)")) {
        std::cerr << "[T147] completion path does not sync readiness events while keeping persistent mask\n";
        passed = false;
    }

    if (!passed) {
        return 1;
    }
    std::cout << "T147-KqueueRegistrationBatchSource PASS\n";
    return 0;
}
