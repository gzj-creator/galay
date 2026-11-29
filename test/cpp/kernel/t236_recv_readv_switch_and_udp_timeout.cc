/**
 * @file t236_recv_readv_switch_and_udp_timeout.cc
 * @brief 验证同一 TCP socket 在 recv / readv / 状态机读之间反复切换不丢数据，
 *        以及 UDP recvfrom 超时后立即再次 recvfrom 能正常收到后续数据报。
 */
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/async/async_udp.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/awaitable.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/uio.h>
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

bool send_all_nb(int fd, const std::string& data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

struct ReadExactMachine {
    using result_type = std::expected<std::string, IOError>;
    static constexpr SequenceOwnerDomain kSequenceOwnerDomain = SequenceOwnerDomain::Read;

    size_t target;
    bool use_readv;
    std::string collected;
    std::array<char, 64> buf1{};
    std::array<char, 64> buf2{};
    std::array<struct iovec, 2> iovs{};
    std::optional<result_type> done;

    MachineAction<result_type> advance() {
        if (done.has_value()) {
            return MachineAction<result_type>::complete(std::move(*done));
        }
        if (collected.size() >= target) {
            return MachineAction<result_type>::complete(std::move(collected));
        }
        const size_t rem = target - collected.size();
        if (use_readv) {
            const size_t first = std::min(rem, buf1.size());
            const size_t second = std::min(rem - first, buf2.size());
            iovs[0].iov_base = buf1.data();
            iovs[0].iov_len = first;
            iovs[1].iov_base = buf2.data();
            iovs[1].iov_len = second;
            return MachineAction<result_type>::wait_readv(iovs.data(), second > 0 ? 2 : 1);
        }
        return MachineAction<result_type>::wait_read(buf1.data(), std::min(rem, buf1.size()));
    }

    void on_read(std::expected<size_t, IOError> result) {
        if (!result) {
            done = std::unexpected(result.error());
            return;
        }
        if (*result == 0) {
            done = std::unexpected(IOError(kDisconnectError, 0));
            return;
        }
        size_t left = *result;
        const size_t take1 = std::min(left, use_readv ? iovs[0].iov_len : buf1.size());
        collected.append(buf1.data(), take1);
        left -= take1;
        if (left > 0) {
            collected.append(buf2.data(), left);
        }
    }

    void on_write(std::expected<size_t, IOError>) {}
};

Task<bool> test_tcp_read_mode_switching(Runtime* runtime)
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

    // 1. 先 recv，再在预读已有数据时切 readv（到达时刻 a），再切回 recv，再切状态机读，最后写完关连接。
    std::string expected;
    std::string received;

    auto send_chunk = [&](const std::string& chunk) -> bool {
        expected += chunk;
        return send_all_nb(peer_fd, chunk);
    };

    bool ok = send_chunk("01-recv-first-");
    // 紧接着再发一段，测试 recv 只读一部分后剩余数据留给 readv（时刻 a）。
    ok = ok && send_chunk("02-buffered-for-readv-");

    std::array<char, 14> rbuf{};
    auto r1 = co_await sock.recv(rbuf.data(), rbuf.size()).timeout(1000ms);
    if (!r1 || *r1 == 0) {
        std::cerr << "[T236] initial recv failed\n";
        ok = false;
    } else {
        received.append(rbuf.data(), *r1);
    }

    // 切到 readv（双 iovec），中途由对端再写入（时刻 b/c）。
    auto delayed_writer = runtime->spawn_io([](int fd) -> Task<void> {
        co_await sleep(10ms);
        (void)send_all_nb(fd, "03-arrived-during-readv-");
        co_await sleep(10ms);
        (void)send_all_nb(fd, "04-for-state-machine-read-");
        co_await sleep(10ms);
        (void)send_all_nb(fd, "05-back-to-recv-final");
        ::shutdown(fd, SHUT_WR);
    }(peer_fd));
    expected += "03-arrived-during-readv-";
    expected += "04-for-state-machine-read-";
    expected += "05-back-to-recv-final";

    // readv 读到 "03-arrived-during-readv-" 末尾
    const size_t after_readv_target = std::string("01-recv-first-02-buffered-for-readv-03-arrived-during-readv-").size();
    while (ok && received.size() < after_readv_target) {
        const size_t rem = after_readv_target - received.size();
        std::array<char, 17> v1{};
        std::array<char, 19> v2{};
        const size_t l1 = std::min(rem, v1.size());
        const size_t l2 = std::min(rem - l1, v2.size());
        std::array<struct iovec, 2> iovs{};
        iovs[0] = {v1.data(), l1};
        iovs[1] = {v2.data(), l2};
        auto rv = co_await sock.readv(iovs, l2 > 0 ? 2 : 1).timeout(1000ms);
        if (!rv || *rv == 0) {
            std::cerr << "[T236] readv failed after recv switch\n";
            ok = false;
            break;
        }
        const size_t take1 = std::min(*rv, l1);
        received.append(v1.data(), take1);
        if (*rv > take1) {
            received.append(v2.data(), *rv - take1);
        }
    }

    // 切到状态机读（wait_read + wait_readv）
    if (ok) {
        const size_t sm_len = std::string("04-for-state-machine-read-").size();
        const size_t half = sm_len / 2;
        auto sm1 = co_await AwaitableBuilder<std::expected<std::string, IOError>>::from_state_machine(
                       sock.controller(), ReadExactMachine{half, false, {}, {}, {}, {}, std::nullopt})
                       .build()
                       .timeout(1000ms);
        auto sm2 = co_await AwaitableBuilder<std::expected<std::string, IOError>>::from_state_machine(
                       sock.controller(), ReadExactMachine{sm_len - half, true, {}, {}, {}, {}, std::nullopt})
                       .build()
                       .timeout(1000ms);
        if (!sm1 || !sm2) {
            std::cerr << "[T236] state machine read failed\n";
            ok = false;
        } else {
            received += *sm1;
            received += *sm2;
        }
    }

    // 切回 recv，读至 EOF（recv 返回 0）。
    while (ok) {
        std::array<char, 64> tail{};
        auto r = co_await sock.recv(tail.data(), tail.size()).timeout(1000ms);
        if (!r) {
            std::cerr << "[T236] final recv error: " << r.error().message() << '\n';
            ok = false;
            break;
        }
        if (*r == 0) {
            break;
        }
        received.append(tail.data(), *r);
    }

    if (delayed_writer) {
        (void)co_await *delayed_writer;
    }

    if (ok && received != expected) {
        std::cerr << "[T236] stream mismatch: got '" << received << "' expected '" << expected << "'\n";
        ok = false;
    }

    (void)co_await sock.close();
    ::close(peer_fd);
    co_return ok;
}

Task<bool> test_udp_recvfrom_after_timeout(Runtime* runtime)
{
    AsyncUdpSocket receiver(IPType::IPV4);
    if (!receiver.option().handle_non_block()) {
        co_return false;
    }
    if (!receiver.bind(Host(IPType::IPV4, "127.0.0.1", 0))) {
        (void)co_await receiver.close();
        co_return false;
    }
    sockaddr_in bound{};
    socklen_t len = sizeof(bound);
    if (::getsockname(receiver.handle().fd, reinterpret_cast<sockaddr*>(&bound), &len) != 0) {
        (void)co_await receiver.close();
        co_return false;
    }
    const uint16_t port = ntohs(bound.sin_port);

    int sender_fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sender_fd < 0) {
        (void)co_await receiver.close();
        co_return false;
    }

    bool ok = true;
    for (int round = 0; round < 8 && ok; ++round) {
        std::array<char, 64> buf{};
        Host from;
        auto t = co_await receiver.recvfrom(buf.data(), buf.size(), &from).timeout(10ms);
        if (t || !IOError::contains(t.error().code(), kTimeout)) {
            std::cerr << "[T236] udp round " << round << ": expected kTimeout\n";
            ok = false;
            break;
        }

        const std::string payload = "udp-msg-" + std::to_string(round);
        auto sender = runtime->spawn_io([](int fd, uint16_t dst_port, std::string msg) -> Task<void> {
            co_await sleep(5ms);
            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port = htons(dst_port);
            dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            (void)::sendto(fd, msg.data(), msg.size(), 0,
                           reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
        }(sender_fd, port, payload));

        // 紧跟超时后立即发起下一次 recvfrom（不经任何 co_await）。
        auto r = co_await receiver.recvfrom(buf.data(), buf.size(), &from).timeout(1000ms);
        if (sender) {
            (void)co_await *sender;
        }
        if (!r || *r != payload.size() || std::memcmp(buf.data(), payload.data(), payload.size()) != 0) {
            std::cerr << "[T236] udp round " << round << ": recvfrom after timeout failed\n";
            ok = false;
            break;
        }
    }

    ::close(sender_fd);
    (void)co_await receiver.close();
    co_return ok;
}

} // namespace

int main()
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!runtime.start()) return 1;
    auto ok1 = runtime.block_on_io(test_tcp_read_mode_switching(&runtime));
    auto ok2 = runtime.block_on_io(test_udp_recvfrom_after_timeout(&runtime));
    runtime.stop();
    if (!ok1 || !*ok1 || !ok2 || !*ok2) {
        std::cerr << "[T236] recv/readv switch & udp timeout FAIL\n";
        return 1;
    }
    std::cout << "[T236] recv/readv switch & udp timeout PASS\n";
    return 0;
}
