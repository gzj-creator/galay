/**
 * @file t139_sigpipe_policy.cc
 * @brief 验证 kernel 不修改全局 SIGPIPE，socket 写路径使用局部 SIGPIPE 抑制。
 */

#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/core/io_handlers.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <cctype>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

namespace {

bool check(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << "[t139] " << message << '\n';
    }
    return condition;
}

bool install_sigpipe_handler(void (*handler)(int), struct sigaction* previous)
{
    struct sigaction action{};
    action.sa_handler = handler;
    if (sigemptyset(&action.sa_mask) != 0) {
        return false;
    }
    action.sa_flags = 0;
    return ::sigaction(SIGPIPE, &action, previous) == 0;
}

bool restore_sigpipe_handler(const struct sigaction& previous)
{
    return ::sigaction(SIGPIPE, &previous, nullptr) == 0;
}

bool runtime_constructor_does_not_change_sigpipe()
{
    struct sigaction previous{};
    if (!check(install_sigpipe_handler(SIG_DFL, &previous), "failed to install default SIGPIPE handler")) {
        return false;
    }

    bool ok = true;
    {
        galay::kernel::Runtime runtime;
        struct sigaction current{};
        ok = check(::sigaction(SIGPIPE, nullptr, &current) == 0, "failed to read SIGPIPE handler") && ok;
        ok = check(current.sa_handler == SIG_DFL, "Runtime constructor must not ignore SIGPIPE globally") && ok;
    }

    ok = check(restore_sigpipe_handler(previous), "failed to restore SIGPIPE handler") && ok;
    return ok;
}

#if defined(__linux__) && !defined(USE_IOURING)
volatile sig_atomic_t g_sigpipe_seen = 0;

void sigpipe_handler(int)
{
    g_sigpipe_seen = 1;
}
#endif

#if defined(__linux__) && defined(USE_IOURING)
std::filesystem::path repo_root()
{
    std::filesystem::path file = __FILE__;
    return file.parent_path().parent_path().parent_path().parent_path();
}

std::string read_file(const std::filesystem::path& path)
{
    std::ifstream input(path);
    if (!input) {
        std::cerr << "[t139] failed to open " << path << '\n';
        return {};
    }

    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

std::string collapse_whitespace(std::string_view text)
{
    std::string result;
    result.reserve(text.size());
    bool in_space = false;
    for (const unsigned char ch : text) {
        if (std::isspace(ch) != 0) {
            if (!in_space) {
                result.push_back(' ');
                in_space = true;
            }
            continue;
        }
        result.push_back(static_cast<char>(ch));
        in_space = false;
    }
    return result;
}

bool contains(std::string_view text, std::string_view needle)
{
    return text.find(needle) != std::string_view::npos;
}

bool linux_uring_send_submissions_use_no_signal()
{
    const auto poller_source =
        read_file(repo_root() / "src/cpp/galay-kernel/common/poller/uring_poller.cc");
    const auto engine_source =
        read_file(repo_root() / "src/cpp/galay-kernel/core/io_engine.cc");
    if (!check(!poller_source.empty() && !engine_source.empty(),
               "failed to read io_uring poller/engine source")) {
        return false;
    }

    const auto compact_poller = collapse_whitespace(poller_source);
    const auto compact_engine = collapse_whitespace(engine_source);
    bool ok = true;
    ok = check(contains(compact_poller, "kSendNoSignalFlag") &&
                   contains(compact_poller, "MSG_NOSIGNAL"),
               "IoUringPoller must define a local no-SIGPIPE send flag") &&
         ok;
    ok = check(contains(compact_poller, "msg_flags | kSendNoSignalFlag"),
               "IoUringPoller send helper must merge MSG_NOSIGNAL into caller flags") &&
         ok;
    ok = check(contains(compact_poller, "io_uring_prep_send(sqe, fd, send_ptr, clamped, effective_flags)"),
               "IoUringPoller send helper must submit the merged no-SIGPIPE flags") &&
         ok;
    ok = check(contains(compact_engine, "::sendmsg(fd, &msg, kSendNoSignalFlag | MSG_DONTWAIT)"),
               "io_uring writev path must pass MSG_NOSIGNAL") &&
         ok;
    return ok;
}
#endif

#if defined(__linux__) && !defined(USE_IOURING)
bool make_broken_socket_pair(int fds[2])
{
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        return false;
    }
    if (::close(fds[1]) != 0) {
        const int close_errno = errno;
        const int cleanup_result = ::close(fds[0]);
        const int cleanup_errno = errno;
        fds[0] = -1;
        fds[1] = -1;
        errno = (cleanup_result == 0) ? close_errno : cleanup_errno;
        return false;
    }
    fds[1] = -1;
    return true;
}

bool close_fd(int& fd)
{
    if (fd < 0) {
        return true;
    }
    const int close_result = ::close(fd);
    fd = -1;
    return close_result == 0;
}

bool linux_send_does_not_deliver_sigpipe()
{
    struct sigaction previous{};
    if (!check(install_sigpipe_handler(sigpipe_handler, &previous), "failed to install SIGPIPE test handler")) {
        return false;
    }

    int fds[2]{-1, -1};
    bool ok = check(make_broken_socket_pair(fds), "failed to create broken socket pair");
    if (ok) {
        g_sigpipe_seen = 0;
        const char payload[] = "x";
        auto result = galay::kernel::io::handle_send(GHandle{.fd = fds[0]}, payload, sizeof(payload));
        ok = check(!result, "send to closed peer should fail") && ok;
        ok = check(g_sigpipe_seen == 0, "send path must pass MSG_NOSIGNAL") && ok;
    }

    ok = check(close_fd(fds[0]), "failed to close send test fd") && ok;
    ok = check(restore_sigpipe_handler(previous), "failed to restore SIGPIPE handler") && ok;
    return ok;
}

bool linux_writev_does_not_deliver_sigpipe()
{
    struct sigaction previous{};
    if (!check(install_sigpipe_handler(sigpipe_handler, &previous), "failed to install SIGPIPE test handler")) {
        return false;
    }

    int fds[2]{-1, -1};
    bool ok = check(make_broken_socket_pair(fds), "failed to create broken socket pair");
    if (ok) {
        g_sigpipe_seen = 0;
        char payload[] = "xy";
        struct iovec iovecs[2]{
            {.iov_base = payload, .iov_len = 1},
            {.iov_base = payload + 1, .iov_len = 1},
        };
        auto result = galay::kernel::io::handle_writev(GHandle{.fd = fds[0]}, iovecs, 2);
        ok = check(!result, "writev to closed peer should fail") && ok;
        ok = check(g_sigpipe_seen == 0, "writev path must use sendmsg with MSG_NOSIGNAL") && ok;
    }

    ok = check(close_fd(fds[0]), "failed to close writev test fd") && ok;
    ok = check(restore_sigpipe_handler(previous), "failed to restore SIGPIPE handler") && ok;
    return ok;
}
#endif

#if defined(SO_NOSIGPIPE)
bool tcp_create_enables_no_sigpipe()
{
    auto socket = galay::async::AsyncTcpSocket::create(galay::kernel::IPType::IPV4);
    if (!check(socket.has_value(), "failed to create TCP socket")) {
        return false;
    }

    int enabled = 0;
    socklen_t length = sizeof(enabled);
    bool ok = check(::getsockopt(socket->handle().fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, &length) == 0,
                    "failed to read SO_NOSIGPIPE") &&
              check(enabled == 1, "TCP socket should enable SO_NOSIGPIPE when the platform supports it");
    return ok;
}
#endif

} // namespace

int main()
{
    bool ok = true;
    ok = runtime_constructor_does_not_change_sigpipe() && ok;
#if defined(__linux__) && defined(USE_IOURING)
    ok = linux_uring_send_submissions_use_no_signal() && ok;
#elif defined(__linux__)
    ok = linux_send_does_not_deliver_sigpipe() && ok;
    ok = linux_writev_does_not_deliver_sigpipe() && ok;
#endif
#if defined(SO_NOSIGPIPE)
    ok = tcp_create_enables_no_sigpipe() && ok;
#endif
    return ok ? 0 : 1;
}
