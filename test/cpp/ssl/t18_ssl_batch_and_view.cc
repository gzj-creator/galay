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

} // namespace

int main() {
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

    scheduler.stop();
    if (!state.ok.load(std::memory_order_acquire)) {
        std::cerr << "[t18_ssl] TLS batch/view verification failed\n";
        return 1;
    }

    std::cout << "t18_ssl_batch_and_view PASS\n";
    return 0;
}
