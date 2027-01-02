/**
 * @file t117_sqestatesrc.cc
 * @brief 用途：锁定 io_uring 请求槽所有权收口到 IoUringPoller 非原子 Slab 池的源码边界。
 * 关键覆盖点：IOController 不再持有 SqeState/SqeHandleArena 的 shared_ptr，
 * 仅持有 8B 值类型 PollReqToken；IoUringPoller 使用非原子 UringReqSlot 池和 generation 防 ABA。
 * 通过条件：源码满足零 shared_ptr 与非原子请求槽约束。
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
    const auto controller_h = root / "galay-kernel" / "core" / "io_controller.hpp";
    const auto poller_h = root / "galay-kernel" / "common" / "poller" / "uring_poller.h";
    const std::string ctrl_text = read_all(controller_h);
    const std::string poller_text = read_all(poller_h);
    if (ctrl_text.empty() || poller_text.empty()) {
        std::cerr << "[T117] failed to read io_controller.hpp or uring_poller.h\n";
        return 1;
    }

    if (contains_text(ctrl_text, "std::shared_ptr<SqeState>") ||
        contains_text(ctrl_text, "std::shared_ptr<SqeHandleArena>") ||
        contains_text(ctrl_text, "SqeRequestHandle")) {
        std::cerr << "[T117] expected IOController to drop shared_ptr SqeState/SqeHandleArena\n";
        return 1;
    }
    if (!contains_text(ctrl_text, "poller::PollReqToken m_slot_req_tokens[SIZE]")) {
        std::cerr << "[T117] expected IOController to store lightweight PollReqToken per slot\n";
        return 1;
    }
    if (!contains_text(poller_text, "struct UringReqSlot") ||
        !contains_text(poller_text, "uint32_t generation = 1;") ||
        !contains_text(poller_text, "m_inline_slots[kInlineSlotCount]")) {
        std::cerr << "[T117] expected IoUringPoller to manage generation-guarded UringReqSlot slab pool\n";
        return 1;
    }

    std::cout << "T117-IOControllerSqeStateSourceCase PASS\n";
    return 0;
}
