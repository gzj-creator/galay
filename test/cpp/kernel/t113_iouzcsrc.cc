/**
 * @file t113_iouzcsrc.cc
 * @brief 用途：锁定 io_uring send_zc 的源码边界（IoEngine + IoUringPoller）。
 * 关键覆盖点：能力探测、send_zc 提交、notification CQE 合并处理、零拷贝发送阈值门控。
 * 通过条件：源码包含目标 token，且 send 路径支持 send_zc。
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
    const auto poller_h = root / "galay-kernel" / "common" / "poller" / "uring_poller.h";
    const auto poller_cc = root / "galay-kernel" / "common" / "poller" / "uring_poller.cc";
    const auto poller_defs = root / "galay-kernel" / "common" / "poller" / "poller_defs.h";

    const std::string poller_h_text = read_all(poller_h);
    const std::string poller_cc_text = read_all(poller_cc);
    const std::string poller_defs_text = read_all(poller_defs);
    if (poller_h_text.empty() || poller_cc_text.empty() || poller_defs_text.empty()) {
        std::cerr << "[T113] failed to read source files\n";
        return 1;
    }

    if (!contains_text(poller_h_text, "kSlotNotifyExpected")) {
        std::cerr << "[T113] expected UringReqSlot to track zero-copy notification state\n";
        return 1;
    }
    if (!contains_text(poller_defs_text, "send_zc_threshold")) {
        std::cerr << "[T113] expected PollerConfig to define send_zc_threshold\n";
        return 1;
    }
    if (!contains_text(poller_h_text, "m_send_zc_supported")) {
        std::cerr << "[T113] expected IoUringPoller to cache send_zc capability\n";
        return 1;
    }
    if (!contains_text(poller_cc_text, "io_uring_get_probe_ring(") ||
        !contains_text(poller_cc_text, "io_uring_opcode_supported(")) {
        std::cerr << "[T113] expected IoUringPoller to probe send_zc opcode support\n";
        return 1;
    }
    if (!contains_text(poller_cc_text, "io_uring_prep_send_zc(")) {
        std::cerr << "[T113] expected IoUringPoller send path to submit io_uring_prep_send_zc\n";
        return 1;
    }
    if (!contains_text(poller_cc_text, "IORING_SEND_ZC_REPORT_USAGE")) {
        std::cerr << "[T113] expected send_zc submissions to request usage reporting\n";
        return 1;
    }
    if (!contains_text(poller_cc_text, "IORING_CQE_F_NOTIF")) {
        std::cerr << "[T113] expected completion path to filter and merge notification CQEs\n";
        return 1;
    }

    std::cout << "T113-IOUringSendZcSourceCase PASS\n";
    return 0;
}
