/**
 * @file t249_poller_standalone_and_module.cc
 * @brief 自动化独立物理拷贝隔离编译与跨翻译单元头文件顺序链接测试：
 *        1. 完整独立拷贝在 -std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -O3 下：
 *           - 禁用 io_uring 自动选 EpollPoller（无需 -luring）
 *           - 默认自动优先选 IoUringPoller（当工具链可链接 -luring 时）
 *        2. 最小 4 文件单后端物理拷贝：分别验证 epoll 四文件与 io_uring 四文件独立编译运行
 *        3. 模拟外部仅依赖 kernel 头文件的多翻译单元消费者：
 *           两个 TU 以相反顺序包含 poller.h 与 io_engine.h，在默认 kernel、显式 epoll、显式 io_uring
 *           三种宏配置下验证 DefaultPoller == IoEngine::PollerType 且 sizeof(IoEngine) 完全一致并成功链接。
 */

#include <galay/cpp/galay-kernel/common/poller/poller.h>
#include <galay/cpp/galay-kernel/core/io_engine.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <sys/wait.h>
#include <type_traits>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

int run_cmd(const std::string& cmd) {
    const int status = std::system(cmd.c_str());
    if (status == -1 || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

std::string find_cxx_compiler(const char* min_std_flag) {
    for (const char* cand : {"/usr/bin/g++", "/usr/bin/clang++", "g++", "clang++"}) {
        const std::string probe = std::string(cand) + " " + min_std_flag +
            " -x c++ - -fsyntax-only </dev/null >/dev/null 2>&1";
        if (run_cmd(probe) == 0) return cand;
    }
    return {};
}

bool can_link_liburing(const std::string& cxx, const fs::path& scratch) {
    const fs::path probe_cc = scratch / "uring_probe.cc";
    const fs::path probe_bin = scratch / "uring_probe_bin";
    std::ofstream out(probe_cc);
    out << "#include <liburing.h>\nint main(){ io_uring r{}; (void)r; return 0; }\n";
    out.close();
    return run_cmd(cxx + " -std=c++20 " + probe_cc.string() + " -luring -o " +
                   probe_bin.string() + " >/dev/null 2>&1") == 0;
}

bool write_text(const fs::path& p, const std::string& content) {
    std::ofstream out(p);
    if (!out.is_open()) return false;
    out << content;
    return out.good();
}

}  // namespace

int main() {
    static_assert(galay::poller::PollerConcept<galay::poller::DefaultPoller>);
    static_assert(std::is_same_v<galay::poller::DefaultPoller, galay::kernel::IoEngine::PollerType>);

    const std::string cxx = find_cxx_compiler("-std=c++20");
    if (cxx.empty()) {
        std::cout << "T249 SKIP (no host C++20 compiler found in PATH)\n";
        return 0;
    }

    const fs::path repo_src = fs::path(GALAY_SOURCE_ROOT);
    const fs::path repo_root = repo_src.parent_path().parent_path();
    const fs::path src_poller = repo_src / "galay-kernel" / "common" / "poller";
    const fs::path tmp_root =
        fs::temp_directory_path() / ("galay_t249_poller_isolated_" + std::to_string(::getpid()));

    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const fs::path full_dir = tmp_root / "full" / "poller";
    const fs::path min_epoll_dir = tmp_root / "min_epoll" / "poller";
    const fs::path min_uring_dir = tmp_root / "min_uring" / "poller";
    const fs::path order_dir = tmp_root / "header_order";
    fs::create_directories(full_dir, ec);
    fs::create_directories(min_epoll_dir, ec);
    fs::create_directories(min_uring_dir, ec);
    fs::create_directories(order_dir, ec);

    const auto cleanup = [&]() {
        std::error_code rm_ec;
        fs::remove_all(tmp_root, rm_ec);
    };

    for (const auto& entry : fs::directory_iterator(src_poller)) {
        if (entry.is_regular_file()) {
            fs::copy_file(entry.path(), full_dir / entry.path().filename(),
                          fs::copy_options::overwrite_existing, ec);
            if (ec) {
                std::cerr << "[T249] copy_file failed: " << ec.message() << '\n';
                cleanup();
                return 1;
            }
        }
    }

    for (const char* f : {"poller_error.h", "poller_defs.h", "epoll_poller.h", "epoll_poller.cc"}) {
        fs::copy_file(src_poller / f, min_epoll_dir / f, fs::copy_options::overwrite_existing, ec);
        if (ec) { cleanup(); return 1; }
    }
    for (const char* f : {"poller_error.h", "poller_defs.h", "uring_poller.h", "uring_poller.cc"}) {
        fs::copy_file(src_poller / f, min_uring_dir / f, fs::copy_options::overwrite_existing, ec);
        if (ec) { cleanup(); return 1; }
    }

    const std::string full_main = R"CPP(
#include "poller/poller.h"
#include <sys/socket.h>
#include <type_traits>
#include <unistd.h>

int main() {
    using namespace galay::poller;
    static_assert(PollerConcept<DefaultPoller>);
#if defined(EXPECT_URING)
    static_assert(std::is_same_v<DefaultPoller, IoUringPoller>);
#elif defined(EXPECT_EPOLL)
    static_assert(std::is_same_v<DefaultPoller, EpollPoller>);
#endif
    DefaultPoller p;
    if (!p.open().ok()) return 1;
    int sp[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) != 0) return 2;
    int tag = 7;
    if (!p.watch(sp[0], kPollRead, kPollOneShot | kPollImmediate, &tag).ok()) return 3;
    if (::send(sp[1], "Z", 1, MSG_NOSIGNAL) != 1) return 4;
    int hits = 0;
    auto wr = p.poll_each(200000000ULL, [&](const PollEvent& ev) noexcept {
        if (ev.fd == sp[0] && ev.user_data == &tag) ++hits;
    });
    ::close(sp[0]);
    ::close(sp[1]);
    p.close();
    return (wr.ok() && hits == 1) ? 0 : 5;
}
)CPP";

    const std::string min_epoll_main = R"CPP(
#include "poller/epoll_poller.h"
#include <sys/socket.h>
#include <unistd.h>

int main() {
    using namespace galay::poller;
    static_assert(PollerConcept<EpollPoller>);
    EpollPoller p;
    if (!p.open().ok()) return 1;
    int sp[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) != 0) return 2;
    int tag = 9;
    if (!p.watch(sp[0], kPollRead, kPollOneShot | kPollImmediate, &tag).ok()) return 3;
    if (::send(sp[1], "M", 1, MSG_NOSIGNAL) != 1) return 4;
    int hits = 0;
    auto wr = p.poll_each(200000000ULL, [&](const PollEvent& ev) noexcept {
        if (ev.fd == sp[0] && ev.user_data == &tag) ++hits;
    });
    ::close(sp[0]);
    ::close(sp[1]);
    p.close();
    return (wr.ok() && hits == 1) ? 0 : 5;
}
)CPP";

    const std::string min_uring_main = R"CPP(
#include "poller/uring_poller.h"
#include <sys/socket.h>
#include <unistd.h>

int main() {
    using namespace galay::poller;
    static_assert(CompletionPollerConcept<IoUringPoller>);
    IoUringPoller p;
    if (!p.open().ok()) return 1;
    int sp[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) != 0) return 2;
    int tag = 11;
    if (!p.submit_recv_multishot(sp[0], 0, kPollFlagNone, &tag).ok()) return 3;
    if (::send(sp[1], "U", 1, MSG_NOSIGNAL) != 1) return 4;
    int hits = 0;
    auto wr = p.poll_each(200000000ULL, [&](const PollEvent& ev) noexcept {
        if (ev.op == PollOp::kRecv && ev.user_data == &tag && ev.value == 1) {
            ++hits;
            if (ev.flags & kEventHasBuffer) p.release_buffer(ev.buf_token);
        }
    });
    ::close(sp[0]);
    ::close(sp[1]);
    p.close();
    return (wr.ok() && hits == 1) ? 0 : 5;
}
)CPP";

    const fs::path full_main_cc = tmp_root / "full" / "main.cc";
    const fs::path min_ep_cc = tmp_root / "min_epoll" / "main.cc";
    const fs::path min_ur_cc = tmp_root / "min_uring" / "main.cc";
    if (!write_text(full_main_cc, full_main) ||
        !write_text(min_ep_cc, min_epoll_main) ||
        !write_text(min_ur_cc, min_uring_main)) {
        cleanup();
        return 1;
    }

    const std::string common_flags =
        " -std=c++20 -O3 -fno-exceptions -fno-rtti -Wall -Wextra -Werror ";
    const bool has_uring_link = can_link_liburing(cxx, tmp_root);

#if defined(__linux__)
    // Case A: Epoll-only fallback (-DPOLLER_DISABLE_URING, NO -luring)
    {
        const fs::path bin = tmp_root / "full" / "epoll_bin";
        const std::string cmd = cxx + common_flags + "-DPOLLER_DISABLE_URING -DEXPECT_EPOLL -I" +
            (tmp_root / "full").string() + " " + full_main_cc.string() + " " +
            (full_dir / "epoll_poller.cc").string() + " -o " + bin.string() + " && " + bin.string();
        if (run_cmd(cmd) != 0) {
            std::cerr << "[T249] standalone epoll fallback build/run failed\n";
            cleanup();
            return 1;
        }
    }

    // Case B1: Minimal 4-file epoll copy
    {
        const fs::path bin = tmp_root / "min_epoll" / "min_ep_bin";
        const std::string cmd = cxx + common_flags + "-DPOLLER_DISABLE_URING -I" +
            (tmp_root / "min_epoll").string() + " " + min_ep_cc.string() + " " +
            (min_epoll_dir / "epoll_poller.cc").string() + " -o " + bin.string() + " && " + bin.string();
        if (run_cmd(cmd) != 0) {
            std::cerr << "[T249] minimal 4-file epoll build/run failed\n";
            cleanup();
            return 1;
        }
    }

    // Case B2 & C: Minimal 4-file io_uring copy + Full copy auto-preferring IoUringPoller
    if (has_uring_link) {
        const fs::path min_bin = tmp_root / "min_uring" / "min_ur_bin";
        const std::string min_cmd = cxx + common_flags + "-DPOLLER_DISABLE_EPOLL -I" +
            (tmp_root / "min_uring").string() + " " + min_ur_cc.string() + " " +
            (min_uring_dir / "uring_poller.cc").string() + " -luring -o " + min_bin.string() +
            " && " + min_bin.string();
        if (run_cmd(min_cmd) != 0) {
            std::cerr << "[T249] minimal 4-file io_uring build/run failed\n";
            cleanup();
            return 1;
        }

        const fs::path full_bin = tmp_root / "full" / "uring_bin";
        const std::string full_cmd = cxx + common_flags + "-DEXPECT_URING -I" +
            (tmp_root / "full").string() + " " + full_main_cc.string() + " " +
            (full_dir / "epoll_poller.cc").string() + " " +
            (full_dir / "uring_poller.cc").string() + " -luring -o " + full_bin.string() +
            " && " + full_bin.string();
        if (run_cmd(full_cmd) != 0) {
            std::cerr << "[T249] standalone io_uring preference build/run failed\n";
            cleanup();
            return 1;
        }
    }

    // Case D: 外部多翻译单元相反头文件包含顺序测试（poller.h 在前 vs io_engine.h 在前）
    const std::string cxx23 = find_cxx_compiler("-std=c++23");
    if (!cxx23.empty()) {
        const std::string tu1 = R"CPP(
#include <galay/cpp/galay-kernel/common/poller/poller.h>
#include <galay/cpp/galay-kernel/core/io_engine.h>
#include <type_traits>
#if defined(EXPECT_URING)
static_assert(std::is_same_v<galay::kernel::IoEngine::PollerType, galay::poller::IoUringPoller>);
#else
static_assert(std::is_same_v<galay::kernel::IoEngine::PollerType, galay::poller::EpollPoller>);
#endif
#if defined(CHECK_DEFAULT_MATCH)
static_assert(std::is_same_v<galay::poller::DefaultPoller, galay::kernel::IoEngine::PollerType>);
#endif
size_t tu1_engine_size() { return sizeof(galay::kernel::IoEngine); }
)CPP";
        const std::string tu2 = R"CPP(
#include <galay/cpp/galay-kernel/core/io_engine.h>
#include <galay/cpp/galay-kernel/common/poller/poller.h>
#include <sys/socket.h>
#include <type_traits>
#include <unistd.h>
#if defined(EXPECT_URING)
static_assert(std::is_same_v<galay::kernel::IoEngine::PollerType, galay::poller::IoUringPoller>);
#else
static_assert(std::is_same_v<galay::kernel::IoEngine::PollerType, galay::poller::EpollPoller>);
#endif
#if defined(CHECK_DEFAULT_MATCH)
static_assert(std::is_same_v<galay::poller::DefaultPoller, galay::kernel::IoEngine::PollerType>);
#endif
size_t tu1_engine_size();
int main() {
    if (tu1_engine_size() != sizeof(galay::kernel::IoEngine)) return 1;
    galay::kernel::IoEngine::PollerType p;
    if (!p.open().ok()) return 2;
    int sp[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) != 0) return 3;
    int tag = 1;
    if (!p.watch(sp[0], galay::poller::kPollRead,
                 galay::poller::kPollOneShot | galay::poller::kPollImmediate, &tag).ok()) return 4;
    if (::send(sp[1], "O", 1, MSG_NOSIGNAL) != 1) return 5;
    int got = 0;
    auto wr = p.poll_each(100000000ULL, [&](const galay::poller::PollEvent& ev) noexcept {
        if (ev.user_data == &tag) ++got;
    });
    ::close(sp[0]);
    ::close(sp[1]);
    p.close();
    return (wr.ok() && got == 1) ? 0 : 6;
}
)CPP";
        const fs::path tu1_cc = order_dir / "tu1.cc";
        const fs::path tu2_cc = order_dir / "tu2.cc";
        if (!write_text(tu1_cc, tu1) || !write_text(tu2_cc, tu2)) {
            cleanup();
            return 1;
        }
        const std::string inc_flags = " -std=c++23 -O2 -I" + (repo_root / "include").string() +
            " -I" + (repo_root / "src" / "cpp").string() + " ";

        // D1: 仅传 -DGALAY_KERNEL_FEATURE_ENABLED（无 POLLER_PREFER_EPOLL 时 IoEngine::PollerType 仍固定 EpollPoller）
        {
            const fs::path bin = order_dir / "d1_bin";
            const std::string cmd = cxx23 + inc_flags + "-DGALAY_KERNEL_FEATURE_ENABLED " +
                tu1_cc.string() + " " + tu2_cc.string() + " " +
                (src_poller / "epoll_poller.cc").string() + " -o " + bin.string() + " && " + bin.string();
            if (run_cmd(cmd) != 0) {
                std::cerr << "[T249] multi-TU raw GALAY_KERNEL_FEATURE_ENABLED order check failed\n";
                cleanup();
                return 1;
            }
        }
        // D2: mcpp 默认 kernel feature 传递宏 (-DGALAY_KERNEL_FEATURE_ENABLED -DPOLLER_PREFER_EPOLL)
        {
            const fs::path bin = order_dir / "d2_bin";
            const std::string cmd = cxx23 + inc_flags +
                "-DGALAY_KERNEL_FEATURE_ENABLED -DPOLLER_PREFER_EPOLL -DCHECK_DEFAULT_MATCH " +
                tu1_cc.string() + " " + tu2_cc.string() + " " +
                (src_poller / "epoll_poller.cc").string() + " -o " + bin.string() + " && " + bin.string();
            if (run_cmd(cmd) != 0) {
                std::cerr << "[T249] multi-TU mcpp default kernel feature order check failed\n";
                cleanup();
                return 1;
            }
        }
        // D3: mcpp backend-io-uring feature 传递宏
        if (has_uring_link) {
            const fs::path bin = order_dir / "d3_bin";
            const std::string cmd = cxx23 + inc_flags +
                "-DGALAY_KERNEL_FEATURE_ENABLED -DPOLLER_PREFER_EPOLL -DUSE_IOURING "
                "-DPOLLER_DISABLE_EPOLL -DPOLLER_DISABLE_KQUEUE -DEXPECT_URING -DCHECK_DEFAULT_MATCH " +
                tu1_cc.string() + " " + tu2_cc.string() + " " +
                (src_poller / "uring_poller.cc").string() + " -luring -o " + bin.string() +
                " && " + bin.string();
            if (run_cmd(cmd) != 0) {
                std::cerr << "[T249] multi-TU backend-io-uring order check failed\n";
                cleanup();
                return 1;
            }
        }
    }
#endif

    cleanup();
    std::cout << "T249-PollerStandaloneAndModule PASS\n";
    return 0;
}
