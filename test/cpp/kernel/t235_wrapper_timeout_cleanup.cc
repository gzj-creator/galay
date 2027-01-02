/**
 * @file t235_wrapper_timeout_cleanup.cc
 * @brief 验证无 m_controller 成员的 ForwardingAwaitable 超时时正确清理内部 IO 注册，
 *        且只撤销自身槽位、不误伤另一方向挂起的操作。
 */
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/awaitable.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <expected>
#include <fcntl.h>
#include <iostream>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace galay::kernel;
using namespace galay::async;
using namespace std::chrono_literals;

namespace {

bool set_nonblocking(int fd)
{
    const int flags = ::fcntl(fd, F_GETFL, 0);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

size_t prefill_send_buffer(int fd)
{
    int sz = 4096;
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
    std::array<char, 4096> chunk{};
    chunk.fill('P');
    size_t total = 0;
    for (;;) {
        const ssize_t n = ::send(fd, chunk.data(), chunk.size(), 0);
        if (n > 0) {
            total += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    return total;
}

struct WriteOneMachine {
    using result_type = std::expected<size_t, IOError>;
    static constexpr SequenceOwnerDomain kSequenceOwnerDomain = SequenceOwnerDomain::Write;

    const char* data;
    size_t length;
    std::optional<result_type> done;

    MachineAction<result_type> advance() {
        if (done.has_value()) {
            return MachineAction<result_type>::complete(std::move(*done));
        }
        return MachineAction<result_type>::wait_write(data, length);
    }

    void on_read(std::expected<size_t, IOError>) {}

    void on_write(std::expected<size_t, IOError> result) {
        done = std::move(result);
    }
};

// 模仿 galay-rpc 的 SendRpcRequestAwaitable：无 m_controller 成员，通过 ForwardingAwaitable 转发。
class WrappedWriteAwaitable
    : public ForwardingAwaitable<WrappedWriteAwaitable>
    , public TimeoutSupport<WrappedWriteAwaitable>
{
public:
    friend class ForwardingAwaitable<WrappedWriteAwaitable>;

    WrappedWriteAwaitable(IOController* controller, const char* data, size_t length)
        : m_inner(AwaitableBuilder<std::expected<size_t, IOError>>::from_state_machine(
                      controller, WriteOneMachine{data, length, std::nullopt})
                      .build()) {}

private:
    StateMachineAwaitable<WriteOneMachine> m_inner;
};

Task<void> wrapper_pending_reader(AsyncTcpSocket* s,
                                  std::array<char, 64>* buf,
                                  std::expected<size_t, IOError>* res)
{
    *res = co_await s->recv(buf->data(), buf->size()).timeout(2000ms);
}

Task<bool> run_wrapper_timeout_test(Runtime* runtime)
{
    int fds[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        co_return false;
    }
    if (!set_nonblocking(fds[0]) || !set_nonblocking(fds[1])) {
        ::close(fds[0]);
        ::close(fds[1]);
        co_return false;
    }

    AsyncTcpSocket sock(GHandle{.fd = fds[0]});
    const int peer_fd = fds[1];
    const size_t prefilled = prefill_send_buffer(fds[0]);
    if (prefilled == 0) {
        (void)co_await sock.close();
        ::close(peer_fd);
        co_return false;
    }

    // 挂起读操作，验证写包装 awaitable 超时不会误伤读槽位。
    std::array<char, 64> read_buf{};
    std::expected<size_t, IOError> read_res = std::unexpected(IOError(kNotReady, 0));
    auto reader = runtime->spawn_io(wrapper_pending_reader(&sock, &read_buf, &read_res));
    if (!reader) {
        (void)co_await sock.close();
        ::close(peer_fd);
        co_return false;
    }

    co_await sleep(2ms);

    std::vector<char> write_buf(3000, 'W');
    WrappedWriteAwaitable wrapped(sock.controller(), write_buf.data(), write_buf.size());
    // 静态确认：转发包装器具备 controller 和 slot_mask 提取能力。
    if (detail::io_registration_controller(wrapped) != sock.controller()) {
        std::cerr << "[T235] io_registration_controller did not resolve through ForwardingAwaitable\n";
        (void)co_await sock.close();
        ::close(peer_fd);
        co_return false;
    }

    auto write_res = co_await std::move(wrapped).timeout(10ms);
    bool ok = true;
    if (write_res || !IOError::contains(write_res.error().code(), kTimeout)) {
        std::cerr << "[T235] wrapped write expected kTimeout\n";
        ok = false;
    }
    if (sock.controller()->m_sequence_owner[IOController::WRITE] != nullptr) {
        std::cerr << "[T235] wrapped write left WRITE sequence owner registered\n";
        ok = false;
    }
#ifdef USE_KQUEUE
    if ((sock.controller()->m_sequence_armed_mask &
         detail::sequence_slot_mask(IOController::WRITE)) != 0) {
        std::cerr << "[T235] wrapped write timeout did not clear WRITE armed mask on kqueue\n";
        ok = false;
    }
#endif

    co_await sleep(5ms);

    // 读槽位应仍正常工作。
    const char msg[] = "wrapper-ok";
    if (::send(peer_fd, msg, sizeof(msg) - 1, 0) != static_cast<ssize_t>(sizeof(msg) - 1)) {
        ok = false;
    }
    (void)co_await *reader;
    if (!read_res || *read_res != sizeof(msg) - 1 ||
        std::memcmp(read_buf.data(), msg, sizeof(msg) - 1) != 0) {
        std::cerr << "[T235] pending read broken by wrapped write timeout\n";
        ok = false;
    }

    // 排空对端，确认超时的包装写未泄漏字节。
    size_t drained = 0;
    std::array<char, 4096> tmp{};
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1) co_await sleep(20ms);
        for (;;) {
            const ssize_t n = ::recv(peer_fd, tmp.data(), tmp.size(), 0);
            if (n > 0) {
                drained += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            break;
        }
    }
    if (drained != prefilled) {
        std::cerr << "[T235] timed-out wrapped write leaked bytes: drained=" << drained
                  << " prefilled=" << prefilled << '\n';
        ok = false;
    }

    (void)co_await sock.close();
    ::close(peer_fd);
    co_return ok;
}

} // namespace

int main()
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!runtime.start()) return 1;
    auto ok = runtime.block_on_io(run_wrapper_timeout_test(&runtime));
    runtime.stop();
    if (!ok || !*ok) {
        std::cerr << "[T235] wrapper timeout cleanup FAIL\n";
        return 1;
    }
    std::cout << "[T235] wrapper timeout cleanup PASS\n";
    return 0;
}
