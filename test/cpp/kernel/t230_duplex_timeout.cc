/**
 * @file t230_duplex_timeout.cc
 * @brief 验证同一全双工 socket 上一侧超时不误伤另一侧挂起的操作。
 *
 * 覆盖 recv/send 与 readv/writev 两组，每组覆盖：
 * - 读超时，写挂起（对端排空后写操作应在 500ms 内成功完成且数据完整）；
 * - 写超时，读挂起（对端写入后读操作应在 500ms 内拿到一致字节，且超时写不发出任何字节）。
 */
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>

using namespace galay::kernel;
using namespace galay::async;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

bool set_nonblocking(int fd)
{
    const int flags = ::fcntl(fd, F_GETFL, 0);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool shrink_buffers(int fd)
{
    int sz = 4096;
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
    return true;
}

size_t prefill_send_buffer(int fd)
{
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

Task<bool> run_read_timeout_write_pending(Runtime* runtime, bool use_vec)
{
    int fds[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        std::cerr << "[T230] socketpair failed\n";
        co_return false;
    }
    shrink_buffers(fds[0]);
    shrink_buffers(fds[1]);
    if (!set_nonblocking(fds[0]) || !set_nonblocking(fds[1])) {
        ::close(fds[0]);
        ::close(fds[1]);
        co_return false;
    }

    AsyncTcpSocket sock(GHandle{.fd = fds[0]});
    const int peer_fd = fds[1];
    const size_t prefilled = prefill_send_buffer(fds[0]);
    if (prefilled == 0) {
        std::cerr << "[T230] prefill wrote 0 bytes\n";
        (void)co_await sock.close();
        ::close(peer_fd);
        co_return false;
    }

    std::vector<char> write_buf(3000);
    for (size_t i = 0; i < write_buf.size(); ++i) {
        write_buf[i] = static_cast<char>('A' + (i % 26));
    }

    std::atomic<bool> write_done{false};
    std::expected<size_t, IOError> write_res = std::unexpected(IOError(kNotReady, 0));
    Clock::time_point write_finished_at{};

    auto writer = runtime->spawn_io([](AsyncTcpSocket* s,
                                       std::vector<char>* buf,
                                       bool vec,
                                       std::expected<size_t, IOError>* res,
                                       Clock::time_point* finished_at,
                                       std::atomic<bool>* done) -> Task<void> {
        if (vec) {
            std::array<struct iovec, 2> iovs{};
            iovs[0].iov_base = buf->data();
            iovs[0].iov_len = 1200;
            iovs[1].iov_base = buf->data() + 1200;
            iovs[1].iov_len = buf->size() - 1200;
            *res = co_await s->writev(iovs, 2).timeout(2000ms);
        } else {
            *res = co_await s->send(buf->data(), buf->size()).timeout(2000ms);
        }
        *finished_at = Clock::now();
        done->store(true, std::memory_order_release);
    }(&sock, &write_buf, use_vec, &write_res, &write_finished_at, &write_done));
    if (!writer) {
        (void)co_await sock.close();
        ::close(peer_fd);
        co_return false;
    }

    co_await sleep(2ms);

    std::array<char, 64> read_buf{};
    std::expected<size_t, IOError> read_res = std::unexpected(IOError(kNotReady, 0));
    if (use_vec) {
        std::array<struct iovec, 2> iovs{};
        iovs[0].iov_base = read_buf.data();
        iovs[0].iov_len = 32;
        iovs[1].iov_base = read_buf.data() + 32;
        iovs[1].iov_len = 32;
        read_res = co_await sock.readv(iovs, 2).timeout(10ms);
    } else {
        read_res = co_await sock.recv(read_buf.data(), read_buf.size()).timeout(10ms);
    }

    bool ok = true;
    if (read_res || !IOError::contains(read_res.error().code(), kTimeout)) {
        std::cerr << "[T230] read_timeout(" << (use_vec ? "vec" : "stream")
                  << "): expected kTimeout\n";
        ok = false;
    }

    co_await sleep(5ms);

    const auto drain_start = Clock::now();
    std::vector<char> drained;
    drained.reserve(prefilled + write_buf.size());
    std::array<char, 4096> tmp{};
    const auto drain_deadline = drain_start + 2500ms;
    while (Clock::now() < drain_deadline) {
        for (;;) {
            const ssize_t n = ::recv(peer_fd, tmp.data(), tmp.size(), 0);
            if (n > 0) {
                drained.insert(drained.end(), tmp.data(), tmp.data() + n);
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        if (write_done.load(std::memory_order_acquire)) {
            const size_t expected_total = prefilled + (write_res ? *write_res : 0);
            if (drained.size() >= expected_total) {
                break;
            }
        }
        co_await sleep(1ms);
    }

    (void)co_await *writer;

    if (!write_res || *write_res == 0 || *write_res > write_buf.size()) {
        std::cerr << "[T230] read_timeout(" << (use_vec ? "vec" : "stream")
                  << "): pending write failed: "
                  << (write_res ? "0 bytes" : write_res.error().message()) << '\n';
        ok = false;
    } else {
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            write_finished_at - drain_start).count();
        if (elapsed_ms > 500) {
            std::cerr << "[T230] read_timeout(" << (use_vec ? "vec" : "stream")
                      << "): pending write took " << elapsed_ms << "ms\n";
            ok = false;
        }
        if (drained.size() != prefilled + *write_res) {
            std::cerr << "[T230] read_timeout(" << (use_vec ? "vec" : "stream")
                      << "): drained=" << drained.size()
                      << " expected=" << (prefilled + *write_res) << '\n';
            ok = false;
        } else {
            for (size_t i = 0; i < prefilled; ++i) {
                if (drained[i] != 'P') {
                    std::cerr << "[T230] prefill byte mismatch at " << i << '\n';
                    ok = false;
                    break;
                }
            }
            if (ok && std::memcmp(drained.data() + prefilled, write_buf.data(), *write_res) != 0) {
                std::cerr << "[T230] payload byte mismatch\n";
                ok = false;
            }
        }
    }

    (void)co_await sock.close();
    ::close(peer_fd);
    co_return ok;
}

Task<bool> run_write_timeout_read_pending(Runtime* runtime, bool use_vec)
{
    int fds[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        std::cerr << "[T230] socketpair failed\n";
        co_return false;
    }
    shrink_buffers(fds[0]);
    shrink_buffers(fds[1]);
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

    std::vector<char> read_buf(1024, 0);
    std::expected<size_t, IOError> read_res = std::unexpected(IOError(kNotReady, 0));
    Clock::time_point read_finished_at{};

    auto reader = runtime->spawn_io([](AsyncTcpSocket* s,
                                       std::vector<char>* buf,
                                       bool vec,
                                       std::expected<size_t, IOError>* res,
                                       Clock::time_point* finished_at) -> Task<void> {
        if (vec) {
            std::array<struct iovec, 2> iovs{};
            iovs[0].iov_base = buf->data();
            iovs[0].iov_len = 16;
            iovs[1].iov_base = buf->data() + 16;
            iovs[1].iov_len = buf->size() - 16;
            *res = co_await s->readv(iovs, 2).timeout(2000ms);
        } else {
            *res = co_await s->recv(buf->data(), buf->size()).timeout(2000ms);
        }
        *finished_at = Clock::now();
    }(&sock, &read_buf, use_vec, &read_res, &read_finished_at));
    if (!reader) {
        (void)co_await sock.close();
        ::close(peer_fd);
        co_return false;
    }

    co_await sleep(2ms);

    std::vector<char> write_buf(3000, 'W');
    std::expected<size_t, IOError> write_res = std::unexpected(IOError(kNotReady, 0));
    if (use_vec) {
        std::array<struct iovec, 2> iovs{};
        iovs[0].iov_base = write_buf.data();
        iovs[0].iov_len = 1000;
        iovs[1].iov_base = write_buf.data() + 1000;
        iovs[1].iov_len = write_buf.size() - 1000;
        write_res = co_await sock.writev(iovs, 2).timeout(10ms);
    } else {
        write_res = co_await sock.send(write_buf.data(), write_buf.size()).timeout(10ms);
    }

    bool ok = true;
    if (write_res || !IOError::contains(write_res.error().code(), kTimeout)) {
        std::cerr << "[T230] write_timeout(" << (use_vec ? "vec" : "stream")
                  << "): expected kTimeout\n";
        ok = false;
    }

    co_await sleep(5ms);

    const std::string peer_msg = "hello-after-write-timeout-payload";
    const auto send_at = Clock::now();
    const ssize_t sent = ::send(peer_fd, peer_msg.data(), peer_msg.size(), 0);
    if (sent != static_cast<ssize_t>(peer_msg.size())) {
        std::cerr << "[T230] peer send failed\n";
        ok = false;
    }

    (void)co_await *reader;

    if (!read_res || *read_res != peer_msg.size() ||
        std::memcmp(read_buf.data(), peer_msg.data(), peer_msg.size()) != 0) {
        std::cerr << "[T230] write_timeout(" << (use_vec ? "vec" : "stream")
                  << "): pending read failed: "
                  << (read_res ? "length/content mismatch" : read_res.error().message()) << '\n';
        ok = false;
    } else {
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            read_finished_at - send_at).count();
        if (elapsed_ms > 500) {
            std::cerr << "[T230] write_timeout(" << (use_vec ? "vec" : "stream")
                      << "): pending read took " << elapsed_ms << "ms\n";
            ok = false;
        }
    }

    // Drain peer and confirm timed-out write emitted zero bytes.
    std::vector<char> drained;
    std::array<char, 4096> tmp{};
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1) {
            co_await sleep(30ms);
        }
        for (;;) {
            const ssize_t n = ::recv(peer_fd, tmp.data(), tmp.size(), 0);
            if (n > 0) {
                drained.insert(drained.end(), tmp.data(), tmp.data() + n);
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
    }
    if (drained.size() != prefilled) {
        std::cerr << "[T230] write_timeout(" << (use_vec ? "vec" : "stream")
                  << "): leaked bytes from timed-out write: drained=" << drained.size()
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
    if (!runtime.start()) {
        return 1;
    }
    bool ok = true;
    for (const bool use_vec : {false, true}) {
        auto r = runtime.block_on_io(run_read_timeout_write_pending(&runtime, use_vec));
        ok = (r && *r) && ok;
        auto w = runtime.block_on_io(run_write_timeout_read_pending(&runtime, use_vec));
        ok = (w && *w) && ok;
    }
    runtime.stop();
    if (!ok) {
        std::cerr << "[T230] duplex timeout FAIL\n";
        return 1;
    }
    std::cout << "[T230] duplex timeout PASS\n";
    return 0;
}
