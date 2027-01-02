/**
 * @file t241_iouring_stream_submission.cc
 * @brief 在真正的内核提交与用户态 CQE 派发之间检查 TCP 完整帧的收发、撤销及背压。
 */
#include <galay/cpp/galay-kernel/async/async_tcp.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

#ifdef USE_IOURING
#include <galay/cpp/galay-kernel/core/io_engine.h>

using namespace galay::kernel;
using galay::async::AsyncTcpSocket;

namespace galay::poller {
struct PollerTestAccess {
    static io_uring& ring(IoUringPoller& poller) { return poller.m_ring; }
    static int submit(IoUringPoller& poller) { return poller.submit_ring_internal(); }
    static const io_uring_sqe* pending(const IoUringPoller& poller) {
        const auto& sq = poller.m_ring.sq;
        return sq.sqe_tail == sq.sqe_head ? nullptr : &sq.sqes[(sq.sqe_tail - 1) & sq.ring_mask];
    }
    template <typename Visitor>
    static void deliver_cqe(IoUringPoller& poller, const io_uring_cqe& cqe, Visitor&& on_event) {
        PollWaitResult dummy{};
        poller.dispatch_cqe_inline(cqe, std::forward<Visitor>(on_event), dummy);
    }
};
}  // namespace galay::poller

namespace galay::kernel {

struct IoEngineTestAccess {
    static bool dispatch_next(IoEngine& engine)
    {
        auto& ring = poller::PollerTestAccess::ring(engine.m_poller);
        io_uring_cqe* entry = nullptr;
        __kernel_timespec timeout{1, 0};
        const int rc = io_uring_submit_and_wait_timeout(&ring, &entry, 1, &timeout, nullptr);
        if (rc < 0 || !entry) {
            std::cerr << "waiting for completion failed " << rc << '\n';
            return false;
        }
        io_uring_cqe copy = *entry;
        io_uring_cqe_seen(&ring, entry);
        poller::PollerTestAccess::deliver_cqe(engine.m_poller, copy, [&](const poller::PollEvent& ev) noexcept {
            engine.dispatch_uring_event(ev);
        });
        return true;
    }

    static int submit(IoEngine& engine)
    {
        return poller::PollerTestAccess::submit(engine.m_poller);
    }

    static const io_uring_sqe* pending(const IoEngine& engine)
    {
        return poller::PollerTestAccess::pending(engine.m_poller);
    }
};

} // namespace galay::kernel

namespace {

using Access = IoEngineTestAccess;
constexpr std::string_view kPayload = "frame-0123456789";

bool enqueue(IoEngine& reactor, SequenceAwaitableBase& op)
{
    return op.claim_requested_domain() &&
           op.prepare_for_submit() == SequenceProgress::kNeedWait &&
           reactor.add_sequence(op.m_controller) == 0;
}

bool would_block(int fd)
{
    char byte{};
    const auto n = ::recv(fd, &byte, 1, MSG_DONTWAIT);
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}

bool receive_frame(int fd)
{
    std::array<char, kPayload.size()> data{};
    const auto n = ::recv(fd, data.data(), data.size(), MSG_DONTWAIT);
    return n == static_cast<ssize_t>(data.size()) &&
           std::string_view(data.data(), data.size()) == kPayload && would_block(fd);
}

bool direct_send(IoEngine& reactor, AsyncTcpSocket& socket, int peer)
{
    auto op = socket.write_all(kPayload);
    if (!enqueue(reactor, op)) return false;
    const auto* sqe = Access::pending(reactor);
    if (!sqe || sqe->opcode != IORING_OP_SEND || sqe->len != kPayload.size() ||
        (sqe->msg_flags & MSG_NOSIGNAL) == 0 || (sqe->msg_flags & MSG_DONTWAIT) == 0 ||
        sqe->addr == reinterpret_cast<uintptr_t>(kPayload.data())) {
        std::cerr << "short write was not staged as a nonblocking SEND\n";
        return false;
    }
    if (!Access::dispatch_next(reactor) || !op.m_completed) return false;
    auto sent = op.await_resume();
    return sent && *sent == kPayload.size() && receive_frame(peer);
}

bool bounded_receive(IoEngine& reactor, AsyncTcpSocket& socket, int peer)
{
    std::array<char, kPayload.size()> data{};
    auto op = socket.read_exact(data);
    if (!enqueue(reactor, op)) return false;
    if (!op.front() || op.front()->type != RECV) {
        std::cerr << "contiguous exact read did not use the scalar receive context\n";
        return false;
    }
    const auto* sqe = Access::pending(reactor);
    if (!sqe || sqe->opcode != IORING_OP_RECV || sqe->len != data.size() ||
        (sqe->flags & IOSQE_BUFFER_SELECT) == 0 || (sqe->ioprio & IORING_RECV_MULTISHOT) != 0) {
        std::cerr << "exact read did not limit the provided buffer to the current frame\n";
        return false;
    }
    if (Access::submit(reactor) != 1) return false;
    constexpr size_t kPrefix = 3;
    if (::send(peer, kPayload.data(), kPrefix, MSG_NOSIGNAL) != kPrefix ||
        !Access::dispatch_next(reactor) || op.m_completed || op.machine().offset != kPrefix) {
        return false;
    }
    sqe = Access::pending(reactor);
    if (!sqe || sqe->len != data.size() - kPrefix) return false;
    constexpr size_t kSuffix = kPayload.size() - kPrefix;
    if (::send(peer, kPayload.data() + kPrefix, kSuffix, MSG_NOSIGNAL) != kSuffix ||
        ::send(peer, kPayload.data(), kPayload.size(), MSG_NOSIGNAL) != kPayload.size() ||
        !Access::dispatch_next(reactor) || !op.m_completed) {
        return false;
    }
    auto read = op.await_resume();
    return read && *read == data.size() &&
           std::string_view(data.data(), data.size()) == kPayload && receive_frame(socket.handle().fd);
}

bool replace_pending_reader(IoEngine& reactor, AsyncTcpSocket& socket, int peer)
{
    std::array<char, kPayload.size()> original{};
    auto first = socket.read_exact(original);
    if (!enqueue(reactor, first) || Access::submit(reactor) != 1) return false;
    // 模拟超时摘除等待者。已提交的读取仍由 socket 持有。
    first.on_completed();
    std::array<char, 4> prefix{};
    auto next = socket.read_exact(prefix);
    if (!enqueue(reactor, next) || Access::pending(reactor) ||
        ::send(peer, kPayload.data(), kPayload.size(), MSG_NOSIGNAL) != kPayload.size() ||
        !Access::dispatch_next(reactor) || !next.m_completed) {
        return false;
    }
    auto read = next.await_resume();
    if (!read || *read != prefix.size() ||
        std::string_view(prefix.data(), prefix.size()) != kPayload.substr(0, prefix.size()) ||
        original != std::array<char, kPayload.size()>{}) {
        return false;
    }
    std::array<char, kPayload.size() - prefix.size()> suffix{};
    auto last = socket.read_exact(suffix);
    if (!last.claim_requested_domain() || last.prepare_for_submit() != SequenceProgress::kNeedWait) {
        return false;
    }
    last.m_in_await_suspend = true;
    const int ready = reactor.add_sequence(socket.controller());
    last.m_in_await_suspend = false;
    if (ready != 1 || Access::pending(reactor)) {
        return false;
    }
    auto tail = last.await_resume();
    return tail && *tail == suffix.size() &&
           std::string_view(suffix.data(), suffix.size()) == kPayload.substr(prefix.size());
}

bool backpressure(IoEngine& reactor, AsyncTcpSocket& socket, int peer)
{
    constexpr int kCapacity = 4096;
    const int fd = socket.handle().fd;
    if (::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &kCapacity, sizeof(kCapacity)) != 0) return false;
    std::array<char, 4096> block{};
    size_t filled = 0;
    for (;;) {
        const auto n = ::send(fd, block.data(), block.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n <= 0) return false;
        filled += static_cast<size_t>(n);
    }
    auto op = socket.write_all(kPayload);
    if (!enqueue(reactor, op) || !Access::dispatch_next(reactor) || op.m_completed) return false;
    const auto* sqe = Access::pending(reactor);
    if (!sqe || sqe->opcode != IORING_OP_POLL_ADD) return false;
    while (filled > 0) {
        const auto n = ::recv(peer, block.data(), block.size(), MSG_DONTWAIT);
        if (n <= 0 || static_cast<size_t>(n) > filled) return false;
        filled -= static_cast<size_t>(n);
    }
    if (!Access::dispatch_next(reactor) || !op.m_completed) return false;
    auto sent = op.await_resume();
    return sent && *sent == kPayload.size() && receive_frame(peer);
}

bool cancel_before_submit(IoEngine& reactor, AsyncTcpSocket& socket, int peer)
{
    auto op = socket.write_all(kPayload);
    if (!enqueue(reactor, op) || reactor.remove(socket.controller(), IOController::WRITE) != 0) {
        return false;
    }
    const auto* nop = Access::pending(reactor);
    if (!nop || nop->opcode != IORING_OP_NOP || nop->rw_flags || nop->flags || nop->ioprio) {
        std::cerr << "cancelled SQE retained operation flags\n";
        return false;
    }
    op.on_completed();
    auto next = socket.write_all(kPayload);
    if (!enqueue(reactor, next) || !Access::dispatch_next(reactor) ||
        !Access::dispatch_next(reactor) || !next.m_completed) {
        return false;
    }
    auto sent = next.await_resume();
    return sent && *sent == kPayload.size() && receive_frame(peer);
}

bool stop_before_submit(IoEngine& reactor, AsyncTcpSocket& socket, int peer)
{
    auto op = socket.write_all(kPayload);
    if (!enqueue(reactor, op)) return false;
    reactor.stop_non_accepts();
    if (!op.m_completed) return false;
    auto sent = op.await_resume();
    return !sent && IOError::contains(sent.error().code(), kClosed) && would_block(peer);
}

bool close_before_submit(IoEngine& reactor, AsyncTcpSocket& socket, int peer)
{
    auto op = socket.write_all(kPayload);
    if (!enqueue(reactor, op) || reactor.add_close(socket.controller()) != 0 || !op.m_completed) {
        return false;
    }
    auto sent = op.await_resume();
    if (sent || !IOError::contains(sent.error().code(), kClosed)) {
        return false;
    }
    // 消费撤销前的 NOP、按 fd 取消和异步 close 的全部 CQE，再检查对端读到 EOF。
    for (int i = 0; i < 3; ++i) {
        if (!Access::dispatch_next(reactor)) return false;
    }
    char byte{};
    return ::recv(peer, &byte, 1, MSG_DONTWAIT) == 0;
}

bool run(std::string_view name, bool (*test)(IoEngine&, AsyncTcpSocket&, int))
{
    int fds[2]{};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, fds) != 0) {
        return false;
    }
    std::atomic<uint64_t> error{};
    AsyncTcpSocket socket(GHandle{fds[0]});
    IoEngine reactor(32, error);
    const bool passed = reactor.start().has_value() && test(reactor, socket, fds[1]);
    const bool closed = ::close(fds[1]) == 0;
    if (!passed || !closed || error.load() != 0) {
        std::cerr << name << " failed, backend error " << error.load() << '\n';
        return false;
    }
    return true;
}

} // namespace
#endif

int main()
{
#ifdef USE_IOURING
    bool ok = run("direct_send", direct_send);
    ok = run("bounded_receive", bounded_receive) && ok;
    ok = run("replace_pending_reader", replace_pending_reader) && ok;
    ok = run("backpressure", backpressure) && ok;
    ok = run("cancel_before_submit", cancel_before_submit) && ok;
    ok = run("stop_before_submit", stop_before_submit) && ok;
    ok = run("close_before_submit", close_before_submit) && ok;
    return ok ? 0 : 1;
#else
    return 77;
#endif
}
