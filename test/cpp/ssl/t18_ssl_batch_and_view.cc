/**
 * @file t18_ssl_batch_and_view.cc
 * @brief 验证 SslSocket 的视图重载、read_exact 以及零堆分配批量 write_all / writev_all。
 */

#include <galay/cpp/galay-ssl/async/ssl_socket.h>
#include <galay/cpp/galay-ssl/ssl/ssl_context.h>
#include <galay/cpp/galay-kernel/core/task.h>

#include <array>
#include <atomic>
#include <chrono>
#include <iostream>
#include <limits>
#include <netinet/in.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/uio.h>
#include <thread>
#include <vector>

#ifdef USE_KQUEUE
#include <galay/cpp/galay-kernel/core/kqueue_scheduler.h>
using TestScheduler = galay::kernel::KqueueScheduler;
#elif defined(USE_EPOLL)
#include <galay/cpp/galay-kernel/core/epoll_scheduler.h>
using TestScheduler = galay::kernel::EpollScheduler;
#elif defined(USE_IOURING)
#include <galay/cpp/galay-kernel/core/uring_scheduler.h>
using TestScheduler = galay::kernel::IOUringScheduler;
#endif

using namespace galay::ssl;
using namespace galay::kernel;

static_assert(galay::async::AsyncBatchByteStream<SslSocket>);

namespace {

uint16_t query_bound_port(int fd) {
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        return 0;
    }
    return ntohs(addr.sin_port);
}

struct LoopbackState {
    std::atomic<uint16_t> port{0};
    std::atomic<bool> server_ready{false};
    std::atomic<bool> server_done{false};
    std::atomic<bool> client_done{false};
    std::atomic<bool> ok{true};
    std::string expected_views;
    std::string expected_iovs;
};

Task<void> run_server(SslContext* ctx, LoopbackState* state) {
    SslSocket listener(ctx);
    if (!listener.is_valid()) {
        state->ok.store(false, std::memory_order_release);
        state->server_ready.store(true, std::memory_order_release);
        state->server_done.store(true, std::memory_order_release);
        co_return;
    }
    (void)listener.option().handle_reuse_addr();
    (void)listener.option().handle_non_block();

    if (!listener.bind(Host(IPType::IPV4, "127.0.0.1", 0)) || !listener.listen(16)) {
        state->ok.store(false, std::memory_order_release);
        (void)co_await listener.close();
        state->server_ready.store(true, std::memory_order_release);
        state->server_done.store(true, std::memory_order_release);
        co_return;
    }

    state->port.store(query_bound_port(listener.handle().fd), std::memory_order_release);
    state->server_ready.store(true, std::memory_order_release);

    Host client_host{};
    auto accepted = co_await listener.accept(&client_host);
    if (!accepted) {
        state->ok.store(false, std::memory_order_release);
        (void)co_await listener.close();
        state->server_done.store(true, std::memory_order_release);
        co_return;
    }

    SslSocket peer(ctx, *accepted);
    (void)peer.option().handle_non_block();
    if (!(co_await peer.handshake())) {
        state->ok.store(false, std::memory_order_release);
        (void)co_await peer.close();
        (void)co_await listener.close();
        state->server_done.store(true, std::memory_order_release);
        co_return;
    }

    // 使用 SslSocket::read_exact(std::span<char>) 精确读取完整批次字节流
    const size_t total_expected = 10 + state->expected_views.size() + state->expected_iovs.size();
    std::string received(total_expected, '\0');
    auto r = co_await peer.read_exact(std::span<char>(received.data(), received.size()));
    if (!r || *r != total_expected) {
        state->ok.store(false, std::memory_order_release);
    } else {
        const std::string full_expected = "ssl-hello!" + state->expected_views + state->expected_iovs;
        if (received != full_expected) {
            state->ok.store(false, std::memory_order_release);
        }
    }

    auto echo = co_await peer.write_all(std::string_view("ack-ok"));
    if (!echo || *echo != 6) {
        state->ok.store(false, std::memory_order_release);
    }

    (void)co_await peer.shutdown();
    (void)co_await peer.close();
    (void)co_await listener.close();
    state->server_done.store(true, std::memory_order_release);
}

Task<void> run_client(SslContext* ctx,
                      LoopbackState* state,
                      std::span<const std::string_view> views,
                      std::span<const struct iovec> iovecs) {
    SslSocket client(ctx);
    (void)client.option().handle_non_block();
    const uint16_t port = state->port.load(std::memory_order_acquire);
    if (!(co_await client.connect(Host(IPType::IPV4, "127.0.0.1", port))) ||
        !(co_await client.handshake())) {
        state->ok.store(false, std::memory_order_release);
        (void)co_await client.close();
        state->client_done.store(true, std::memory_order_release);
        co_return;
    }

    auto w0 = co_await client.send(std::string_view("ssl-hello!"));
    auto w1 = co_await client.write_all(views);
    auto w2 = co_await client.writev_all(iovecs);
    if (!w0 || *w0 != 10 ||
        !w1 || *w1 != state->expected_views.size() ||
        !w2 || *w2 != state->expected_iovs.size()) {
        state->ok.store(false, std::memory_order_release);
    }

    std::array<char, 6> ack{};
    auto r_ack = co_await client.read_exact(std::span<char>(ack));
    if (!r_ack || *r_ack != 6 || std::string_view(ack.data(), ack.size()) != "ack-ok") {
        state->ok.store(false, std::memory_order_release);
    }

    (void)co_await client.shutdown();
    (void)co_await client.close();
    state->client_done.store(true, std::memory_order_release);
}

bool wait_flag(const std::atomic<bool>& flag) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!flag.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

bool test_select_ssl_coalesced_chunk_overflow_boundaries() {
    std::array<char, 64> scratch{};
    char dummy_a = 'a';
    char dummy_b = 'b';

    // (a) first_len = SIZE_MAX - 8, next_len = 16, scratch = 64B:
    // Must not wrap around (first_len + next_len) and must return first segment zero-copy.
    {
        const size_t huge_first = std::numeric_limits<size_t>::max() - 8;
        const std::array<iovec, 2> segs = {
            iovec{&dummy_a, huge_first},
            iovec{&dummy_b, 16},
        };
        const auto res = galay::ssl::detail::select_ssl_coalesced_chunk(
            std::span<const iovec>(segs),
            std::span<char>(scratch));
        if (res.invalid_segment ||
            res.consumed_segments != 1 ||
            res.chunk.data() != &dummy_a ||
            res.chunk.size() != huge_first) {
            std::cerr << "[t18_ssl] overflow boundary (a) failed\n";
            return false;
        }
    }

    // (b) 3 segments {"ab", "cd", {dummy, SIZE_MAX - 1}} with scratch = 64B:
    // Must coalesce first two into "abcd" and break safely before segment 2 without wrap-around memcpy.
    {
        char seg0[2] = {'a', 'b'};
        char seg1[2] = {'c', 'd'};
        const std::array<iovec, 3> segs = {
            iovec{seg0, 2},
            iovec{seg1, 2},
            iovec{&dummy_a, std::numeric_limits<size_t>::max() - 1},
        };
        const auto res = galay::ssl::detail::select_ssl_coalesced_chunk(
            std::span<const iovec>(segs),
            std::span<char>(scratch));
        if (res.invalid_segment ||
            res.consumed_segments != 2 ||
            res.chunk.data() != scratch.data() ||
            res.chunk != "abcd") {
            std::cerr << "[t18_ssl] overflow boundary (b) failed\n";
            return false;
        }
    }

    // (c) Exact boundary first_len == scratch.size() with next_len = 1:
    // Must return first segment zero-copy with consumed_segments == 1.
    {
        std::array<char, 64> exact_buf{};
        exact_buf.fill('E');
        const std::array<std::string_view, 2> segs = {
            std::string_view(exact_buf.data(), exact_buf.size()),
            std::string_view("x", 1),
        };
        const auto res = galay::ssl::detail::select_ssl_coalesced_chunk(
            std::span<const std::string_view>(segs),
            std::span<char>(scratch));
        if (res.invalid_segment ||
            res.consumed_segments != 1 ||
            res.chunk.data() != exact_buf.data() ||
            res.chunk.size() != exact_buf.size()) {
            std::cerr << "[t18_ssl] exact boundary (c) failed\n";
            return false;
        }
    }

    return true;
}

bool test_segments_send_machine_move_assign_preserves_dispatched() {
    const std::span<const std::string_view> empty_views{};
    galay::ssl::detail::SslSpanSendMachine first(empty_views);
    const auto a0 = first.advance();
    if (a0.signal != SslMachineSignal::kSend ||
        a0.write_buffer != nullptr ||
        a0.write_length != 0) {
        std::cerr << "[t18_ssl] zero-length SslSpanSendMachine must dispatch send(nullptr, 0) once\n";
        return false;
    }
    first.on_send(size_t{0});

    galay::ssl::detail::SslSpanSendMachine moved_target(empty_views);
    moved_target = std::move(first);
    const auto a1 = moved_target.advance();
    if (a1.signal != SslMachineSignal::kComplete ||
        !a1.result.has_value() ||
        !a1.result->has_value() ||
        **a1.result != 0) {
        std::cerr << "[t18_ssl] move-assigned SslSpanSendMachine must complete with 0 instead of re-dispatching\n";
        return false;
    }
    return true;
}

struct ZeroLenValidationState {
    std::atomic<uint16_t> port{0};
    std::atomic<bool> server_ready{false};
    std::atomic<bool> server_done{false};
    std::atomic<bool> client_done{false};
    std::atomic<bool> ok{true};
};

Task<void> run_zero_len_server(SslContext* ctx, ZeroLenValidationState* state) {
    SslSocket listener(ctx);
    if (!listener.is_valid()) {
        state->ok.store(false, std::memory_order_release);
        state->server_ready.store(true, std::memory_order_release);
        state->server_done.store(true, std::memory_order_release);
        co_return;
    }
    (void)listener.option().handle_reuse_addr();
    (void)listener.option().handle_non_block();

    if (!listener.bind(Host(IPType::IPV4, "127.0.0.1", 0)) || !listener.listen(16)) {
        state->ok.store(false, std::memory_order_release);
        (void)co_await listener.close();
        state->server_ready.store(true, std::memory_order_release);
        state->server_done.store(true, std::memory_order_release);
        co_return;
    }

    state->port.store(query_bound_port(listener.handle().fd), std::memory_order_release);
    state->server_ready.store(true, std::memory_order_release);

    Host client_host{};
    auto accepted = co_await listener.accept(&client_host);
    if (!accepted) {
        state->ok.store(false, std::memory_order_release);
        (void)co_await listener.close();
        state->server_done.store(true, std::memory_order_release);
        co_return;
    }

    SslSocket peer(ctx, *accepted);
    (void)peer.option().handle_non_block();
    if (!(co_await peer.handshake())) {
        state->ok.store(false, std::memory_order_release);
        (void)co_await peer.close();
        (void)co_await listener.close();
        state->server_done.store(true, std::memory_order_release);
        co_return;
    }

    char dummy = '\0';
    (void)co_await peer.recv(&dummy, 1);
    (void)co_await peer.close();

    // Closed handshaked (uncorrupted) socket: zero-length ops must fail via !is_valid().
    {
        char dummy_buf[4]{};
        const std::span<const std::string_view> empty_views{};
        const std::array<std::string_view, 2> all_empty_views = {"", ""};
        const std::span<const struct iovec> empty_iovs{};
        const std::array<iovec, 2> all_empty_iovs = {
            iovec{nullptr, 0},
            iovec{dummy_buf, 0},
        };
        auto r0 = co_await peer.read_exact(nullptr, 0);
        auto r1 = co_await peer.read_exact(std::span<char>{});
        auto w0 = co_await peer.write_all(empty_views);
        auto w1 = co_await peer.write_all(std::span<const std::string_view>(all_empty_views));
        auto w2 = co_await peer.writev_all(empty_iovs);
        auto w3 = co_await peer.writev_all(std::span<const struct iovec>(all_empty_iovs));
        if (r0.has_value() || r0.error().code() != SslErrorCode::kReadFailed ||
            r1.has_value() || r1.error().code() != SslErrorCode::kReadFailed ||
            w0.has_value() || w0.error().code() != SslErrorCode::kWriteFailed ||
            w1.has_value() || w1.error().code() != SslErrorCode::kWriteFailed ||
            w2.has_value() || w2.error().code() != SslErrorCode::kWriteFailed ||
            w3.has_value() || w3.error().code() != SslErrorCode::kWriteFailed) {
            state->ok.store(false, std::memory_order_release);
        }
    }

    (void)co_await listener.close();
    state->server_done.store(true, std::memory_order_release);
}

Task<void> run_zero_len_client(SslContext* ctx, ZeroLenValidationState* state) {
    char dummy_buf[4]{};
    const std::span<const std::string_view> empty_views{};
    const std::array<std::string_view, 2> all_empty_views = {"", ""};
    const std::span<const struct iovec> empty_iovs{};
    const std::array<iovec, 2> all_empty_iovs = {
        iovec{nullptr, 0},
        iovec{dummy_buf, 0},
    };

    SslSocket client(ctx);
    (void)client.option().handle_non_block();

    // (b1) Uninitialized socket (before handshake): zero-length ops must fail with kReadFailed / kWriteFailed.
    {
        auto r0 = co_await client.read_exact(nullptr, 0);
        auto r1 = co_await client.read_exact(std::span<char>{});
        auto w0 = co_await client.write_all(empty_views);
        auto w1 = co_await client.write_all(std::span<const std::string_view>(all_empty_views));
        auto w2 = co_await client.writev_all(empty_iovs);
        auto w3 = co_await client.writev_all(std::span<const struct iovec>(all_empty_iovs));
        if (r0.has_value() || r0.error().code() != SslErrorCode::kReadFailed ||
            r1.has_value() || r1.error().code() != SslErrorCode::kReadFailed ||
            w0.has_value() || w0.error().code() != SslErrorCode::kWriteFailed ||
            w1.has_value() || w1.error().code() != SslErrorCode::kWriteFailed ||
            w2.has_value() || w2.error().code() != SslErrorCode::kWriteFailed ||
            w3.has_value() || w3.error().code() != SslErrorCode::kWriteFailed) {
            state->ok.store(false, std::memory_order_release);
        }
    }

    const uint16_t port = state->port.load(std::memory_order_acquire);
    if (!(co_await client.connect(Host(IPType::IPV4, "127.0.0.1", port))) ||
        !(co_await client.handshake())) {
        state->ok.store(false, std::memory_order_release);
        (void)co_await client.close();
        state->client_done.store(true, std::memory_order_release);
        co_return;
    }

    // (a) Valid handshaked socket: zero-length read_exact / write_all / writev_all must succeed with 0.
    {
        auto r0 = co_await client.read_exact(nullptr, 0);
        auto r1 = co_await client.read_exact(std::span<char>{});
        auto w0 = co_await client.write_all(empty_views);
        auto w1 = co_await client.write_all(std::span<const std::string_view>(all_empty_views));
        auto w2 = co_await client.writev_all(empty_iovs);
        auto w3 = co_await client.writev_all(std::span<const struct iovec>(all_empty_iovs));
        if (!r0 || *r0 != 0 ||
            !r1 || *r1 != 0 ||
            !w0 || *w0 != 0 ||
            !w1 || *w1 != 0 ||
            !w2 || *w2 != 0 ||
            !w3 || *w3 != 0) {
            state->ok.store(false, std::memory_order_release);
        }
    }

    // (c1) Read-corrupted handshaked socket: zero-length read_exact must fail with kReadFailed.
    client.engine()->mark_read_corrupted();
    {
        auto r0 = co_await client.read_exact(nullptr, 0);
        auto r1 = co_await client.read_exact(std::span<char>{});
        if (r0.has_value() || r0.error().code() != SslErrorCode::kReadFailed ||
            r1.has_value() || r1.error().code() != SslErrorCode::kReadFailed) {
            state->ok.store(false, std::memory_order_release);
        }
    }

    // (c2) Write-corrupted handshaked socket: zero-length write_all / writev_all must fail with kWriteFailed.
    client.engine()->mark_write_corrupted();
    {
        auto w0 = co_await client.write_all(empty_views);
        auto w1 = co_await client.write_all(std::span<const std::string_view>(all_empty_views));
        auto w2 = co_await client.writev_all(empty_iovs);
        auto w3 = co_await client.writev_all(std::span<const struct iovec>(all_empty_iovs));
        if (w0.has_value() || w0.error().code() != SslErrorCode::kWriteFailed ||
            w1.has_value() || w1.error().code() != SslErrorCode::kWriteFailed ||
            w2.has_value() || w2.error().code() != SslErrorCode::kWriteFailed ||
            w3.has_value() || w3.error().code() != SslErrorCode::kWriteFailed) {
            state->ok.store(false, std::memory_order_release);
        }
    }

    (void)co_await client.close();

    // (b2) Closed socket: zero-length ops must fail with kReadFailed / kWriteFailed.
    {
        auto r0 = co_await client.read_exact(nullptr, 0);
        auto r1 = co_await client.read_exact(std::span<char>{});
        auto w0 = co_await client.write_all(empty_views);
        auto w1 = co_await client.write_all(std::span<const std::string_view>(all_empty_views));
        auto w2 = co_await client.writev_all(empty_iovs);
        auto w3 = co_await client.writev_all(std::span<const struct iovec>(all_empty_iovs));
        if (r0.has_value() || r0.error().code() != SslErrorCode::kReadFailed ||
            r1.has_value() || r1.error().code() != SslErrorCode::kReadFailed ||
            w0.has_value() || w0.error().code() != SslErrorCode::kWriteFailed ||
            w1.has_value() || w1.error().code() != SslErrorCode::kWriteFailed ||
            w2.has_value() || w2.error().code() != SslErrorCode::kWriteFailed ||
            w3.has_value() || w3.error().code() != SslErrorCode::kWriteFailed) {
            state->ok.store(false, std::memory_order_release);
        }
    }

    state->client_done.store(true, std::memory_order_release);
}

} // namespace

int main() {
    if (!test_select_ssl_coalesced_chunk_overflow_boundaries()) {
        return 1;
    }
    if (!test_segments_send_machine_move_assign_preserves_dispatched()) {
        return 1;
    }
    SslContext server_ctx(SslMethod::TLS_Server);
    SslContext client_ctx(SslMethod::TLS_Client);
    if (!server_ctx.is_valid() || !client_ctx.is_valid() ||
        !server_ctx.load_certificate("test/cpp/ssl/certs/server.crt") ||
        !server_ctx.load_private_key("test/cpp/ssl/certs/server.key") ||
        !client_ctx.load_ca_certificate("test/cpp/ssl/certs/ca.crt")) {
        std::cerr << "[t18_ssl] failed to initialize TLS contexts\n";
        return 1;
    }
    client_ctx.set_verify_mode(SslVerifyMode::Peer);

    // 混合多段小视图（触发 16KB 栈上内联合并单条 TLS Record）、空视图与 24KB 大视图（触发零拷贝透传）
    std::vector<std::string> backing;
    for (int i = 0; i < 40; ++i) {
        backing.push_back("small-tls-seg-" + std::to_string(i) + ";");
    }
    backing.emplace_back(24 * 1024, 'L');
    for (int i = 0; i < 12; ++i) {
        backing.push_back("tail-" + std::to_string(i) + ";");
    }

    LoopbackState state;
    std::vector<std::string_view> views;
    std::vector<struct iovec> iovecs;
    views.emplace_back("");
    iovecs.push_back(iovec{nullptr, 0});
    for (auto& item : backing) {
        state.expected_views.append(item);
        state.expected_iovs.append(item);
        views.emplace_back(item);
        iovecs.push_back(iovec{item.data(), item.size()});
    }

    TestScheduler scheduler;
    if (!scheduler.start()) {
        std::cerr << "[t18_ssl] scheduler start failed\n";
        return 1;
    }

    if (!schedule_task(scheduler, run_server(&server_ctx, &state)) ||
        !wait_flag(state.server_ready) ||
        state.port.load(std::memory_order_acquire) == 0) {
        scheduler.stop();
        std::cerr << "[t18_ssl] server failed to become ready\n";
        return 1;
    }

    if (!schedule_task(scheduler, run_client(&client_ctx, &state, views, iovecs)) ||
        !wait_flag(state.client_done) ||
        !wait_flag(state.server_done)) {
        scheduler.stop();
        std::cerr << "[t18_ssl] loopback timed out\n";
        return 1;
    }

    ZeroLenValidationState zero_state;
    if (!schedule_task(scheduler, run_zero_len_server(&server_ctx, &zero_state)) ||
        !wait_flag(zero_state.server_ready) ||
        zero_state.port.load(std::memory_order_acquire) == 0) {
        scheduler.stop();
        std::cerr << "[t18_ssl] zero-len server failed to become ready\n";
        return 1;
    }

    if (!schedule_task(scheduler, run_zero_len_client(&client_ctx, &zero_state)) ||
        !wait_flag(zero_state.client_done) ||
        !wait_flag(zero_state.server_done)) {
        scheduler.stop();
        std::cerr << "[t18_ssl] zero-len loopback timed out\n";
        return 1;
    }

    scheduler.stop();
    if (!state.ok.load(std::memory_order_acquire)) {
        std::cerr << "[t18_ssl] TLS batch/view verification failed\n";
        return 1;
    }
    if (!zero_state.ok.load(std::memory_order_acquire)) {
        std::cerr << "[t18_ssl] SSL-R4-02 zero-length validation failed\n";
        return 1;
    }

    std::cout << "t18_ssl_batch_and_view PASS\n";
    return 0;
}
