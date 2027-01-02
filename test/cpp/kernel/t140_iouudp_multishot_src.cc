/**
 * @file t140_iouudp_multishot_src.cc
 * @brief 锁定 io_uring UDP multishot recvmsg、provided buffer 与 one-shot 回退源码边界（IoEngine + IoUringPoller）。
 * @details 验证 UDP 使用独立的数据报 ready queue，完成路径解析 recvmsg 元数据和源地址，
 *          延迟初始化 UDP provided buffer pool，并在能力探测失败时保留回退路径。
 */

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

std::string read_all(const std::filesystem::path& path)
{
    std::ifstream input(path);
    if (!input.is_open()) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(input)),
                       std::istreambuf_iterator<char>());
}

bool require_text(const std::string& text, const std::string& needle, const char* message)
{
    if (text.find(needle) != std::string::npos) {
        return true;
    }
    std::cerr << "[T140] " << message << '\n';
    return false;
}

bool reject_text(const std::string& text, const std::string& needle, const char* message)
{
    if (text.find(needle) == std::string::npos) {
        return true;
    }
    std::cerr << "[T140] " << message << '\n';
    return false;
}

std::string extract_section(const std::string& content,
                            const std::string& begin,
                            const std::string& end)
{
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

int main()
{
    const std::filesystem::path root(GALAY_SOURCE_ROOT);
    const std::string controller = read_all(root / "galay-kernel/core/io_controller.hpp");
    const std::string engine_h = read_all(root / "galay-kernel/core/io_engine.h");
    const std::string engine_cc = read_all(root / "galay-kernel/core/io_engine.cc");
    const std::string poller_h = read_all(root / "galay-kernel/common/poller/uring_poller.h");
    const std::string poller_cc = read_all(root / "galay-kernel/common/poller/uring_poller.cc");
    if (controller.empty() || engine_h.empty() || engine_cc.empty() ||
        poller_h.empty() || poller_cc.empty()) {
        std::cerr << "[T140] failed to read io_uring source files\n";
        return 1;
    }

    bool ok = true;
    ok = require_text(controller, "ReadyRecvDatagram",
                      "expected a datagram-specific ready queue entry") && ok;
    ok = require_text(controller, "m_ready_recvfrom",
                      "expected IOController to queue complete UDP datagrams") && ok;
    ok = require_text(controller, "try_consume_ready_recv_from",
                      "expected queued datagrams to be delivered without stream concatenation") && ok;
    ok = require_text(controller, "m_recvfrom_multishot_armed",
                      "expected IOController to track persistent recvmsg state") && ok;
    ok = reject_text(controller, "m_recvfrom_result_assigned",
                     "expected dead m_recvfrom_result_assigned flag to be removed") && ok;

    ok = require_text(engine_h, "submit_multishot_recv_from",
                      "expected a dedicated UDP multishot submit path in IoEngine") && ok;
    ok = require_text(engine_h, "process_uring_recv_from",
                      "expected a dedicated UDP multishot completion path in IoEngine") && ok;
    ok = require_text(poller_h, "m_recvmsg_multishot_supported",
                      "expected runtime capability gating for recvmsg multishot") && ok;
    ok = require_text(poller_h, "m_recvmsg_multishot_confirmed",
                      "expected successful CQEs to confirm recvmsg multishot capability") && ok;
    ok = require_text(poller_h, "ensure_recvfrom_pool",
                      "expected lazy UDP provided-buffer initialization") && ok;

    ok = require_text(poller_cc, "io_uring_prep_recvmsg_multishot(",
                      "expected recvmsg multishot SQE preparation") && ok;
    ok = require_text(poller_cc, "kernel_at_least(6, 0)",
                      "expected the UDP multishot path to require Linux kernel 6.0+") && ok;
    ok = require_text(poller_cc, "io_uring_opcode_supported(probe, IORING_OP_RECVMSG)",
                      "expected RECVMSG opcode probing before multishot enablement") && ok;
    ok = require_text(poller_cc, "io_uring_recvmsg_validate(",
                      "expected recvmsg CQE metadata validation") && ok;
    ok = require_text(poller_cc, "io_uring_recvmsg_payload(",
                      "expected payload extraction from the selected buffer") && ok;
    ok = require_text(poller_cc, "io_uring_recvmsg_name(",
                      "expected source address extraction from recvmsg output") && ok;
    ok = require_text(engine_cc, "submit_poll_one_shot(controller, IOController::READ, poller::kPollRead)",
                      "expected fallback poll/recvfrom path when multishot is unavailable") && ok;

    const std::string open_fn = extract_section(
        poller_cc,
        "PollError IoUringPoller::open(const PollerConfig& cfg) noexcept {",
        "void IoUringPoller::release_owner_resources() noexcept {");
    ok = reject_text(open_fn, "m_recvfrom_pool =",
                     "IoUringPoller::open must not eagerly allocate the optional UDP pool") && ok;

    const std::string completion = extract_section(
        poller_cc,
        "bool IoUringPoller::process_cqe_to_event(",
        "}  // namespace galay::poller");
    ok = require_text(completion, "err_no == EINVAL && !m_recvmsg_multishot_confirmed",
                      "expected EINVAL to disable multishot only before capability confirmation") && ok;

    if (!ok) {
        return 1;
    }
    std::cout << "T140-IOUringUdpMultishotSourceCase PASS\n";
    return 0;
}
