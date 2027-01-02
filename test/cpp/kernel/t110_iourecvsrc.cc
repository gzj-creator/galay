/**
 * @file t110_iourecvsrc.cc
 * @brief 用途：锁定 io_uring multishot recv + provided buffer ring 的源码边界（IoEngine + IoUringPoller）。
 * 关键覆盖点：provided buffer ring 建立、buffer select、multishot recv 提交、controller 侧 ready recv queue。
 * 通过条件：源码包含目标 token，并且 recv completion 路径解析 buffer id 并归还 buf ring。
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
    const auto iocontroller = root / "galay-kernel" / "core" / "io_controller.hpp";
    const auto engine_h = root / "galay-kernel" / "core" / "io_engine.h";
    const auto poller_cc = root / "galay-kernel" / "common" / "poller" / "uring_poller.cc";

    const std::string iocontroller_text = read_all(iocontroller);
    const std::string engine_h_text = read_all(engine_h);
    const std::string poller_cc_text = read_all(poller_cc);
    if (iocontroller_text.empty() || engine_h_text.empty() || poller_cc_text.empty()) {
        std::cerr << "[T110] failed to read source files\n";
        return 1;
    }

    if (!contains_text(iocontroller_text, "m_ready_recvs")) {
        std::cerr << "[T110] expected IOController to keep queued ready recv payloads\n";
        return 1;
    }
    if (!contains_text(iocontroller_text, "m_buffer_recv_token")) {
        std::cerr << "[T110] expected IOController to track active multishot recv token\n";
        return 1;
    }

    if (!contains_text(engine_h_text, "process_uring_recv")) {
        std::cerr << "[T110] expected IoEngine to define process_uring_recv helper\n";
        return 1;
    }
    if (!contains_text(poller_cc_text, "io_uring_setup_buf_ring(")) {
        std::cerr << "[T110] expected IoUringPoller to allocate a provided buffer ring\n";
        return 1;
    }
    if (!contains_text(poller_cc_text, "io_uring_prep_recv_multishot(")) {
        std::cerr << "[T110] expected IoUringPoller recv path to use multishot recv submission\n";
        return 1;
    }
    if (!contains_text(poller_cc_text, "IOSQE_BUFFER_SELECT")) {
        std::cerr << "[T110] expected IoUringPoller recv SQE to enable IOSQE_BUFFER_SELECT\n";
        return 1;
    }
    if (!contains_text(poller_cc_text, "IORING_CQE_F_BUFFER")) {
        std::cerr << "[T110] expected recv completion path to inspect IORING_CQE_F_BUFFER\n";
        return 1;
    }
    if (!contains_text(poller_cc_text, "io_uring_buf_ring_add(") ||
        !contains_text(poller_cc_text, "io_uring_buf_ring_advance(")) {
        std::cerr << "[T110] expected IoUringPoller to return consumed buffers back to buf ring\n";
        return 1;
    }

    std::cout << "T110-IOUringMultishotRecvSourceCase PASS\n";
    return 0;
}
