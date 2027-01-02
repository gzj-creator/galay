/**
 * @file t93_kqseqregsrc.cc
 * @brief 用途：锁定 kqueue poller 与 IoEngine sequence 路径的持久注册实现，避免退回事件后重挂。
 * 关键覆盖点：KqueuePoller 使用 `EV_ADD | EV_CLEAR` 持久订阅；IoEngine `add_accept`/`add_sequence`
 * 通过 `m_persistent_poll_mask` 保持持久兴趣，完成或超时后不清除持久位。
 * 通过条件：源码包含持久注册 token，且不包含旧的命中后清 arm 逻辑。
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

}  // namespace

int main() {
    const auto root = project_root();
    const auto kq_poller = root / "galay-kernel" / "common" / "poller" / "kqueue_poller.cc";
    const auto io_engine = root / "galay-kernel" / "core" / "io_engine.cc";
    const std::string kq_text = read_all(kq_poller);
    const std::string engine_text = read_all(io_engine);
    if (kq_text.empty() || engine_text.empty()) {
        std::cerr << "[T93] failed to read kqueue_poller.cc or io_engine.cc\n";
        return 1;
    }

    if (!contains_text(kq_text, "EV_ADD | EV_CLEAR")) {
        std::cerr << "[T93] expected KqueuePoller edge registration to use EV_ADD | EV_CLEAR\n";
        return 1;
    }

    const std::string add_accept = extract_section(
        engine_text,
        "int IoEngine::add_accept(IOController* controller) {",
        "int IoEngine::add_connect(IOController* controller) {");
    if (add_accept.empty()) {
        std::cerr << "[T93] failed to isolate IoEngine::add_accept implementation\n";
        return 1;
    }
    if (!contains_text(add_accept, "arm_persistent_read(controller)") &&
        !contains_text(add_accept, "m_persistent_poll_mask |= poller::kPollRead")) {
        std::cerr << "[T93] expected add_accept to arm persistent READ interest\n";
        return 1;
    }

    const std::string add_seq = extract_section(
        engine_text,
        "int IoEngine::add_sequence(IOController* controller) {",
        "int IoEngine::remove(IOController* controller, IOController::Index slot) {");
    if (!contains_text(add_seq, "controller->m_persistent_poll_mask |= poller::kPollRead") ||
        !contains_text(add_seq, "controller->m_persistent_poll_mask |= poller::kPollWrite")) {
        std::cerr << "[T93] expected IoEngine::add_sequence to preserve persistent READ/WRITE masks\n";
        return 1;
    }

    if (contains_text(engine_text, "m_sequence_armed_mask & ~fired_mask")) {
        std::cerr << "[T93] expected sequence event path to keep persistent armed mask\n";
        return 1;
    }

    std::cout << "T93-KqueueSequencePersistentRegistrationSourceCase PASS\n";
    return 0;
}
