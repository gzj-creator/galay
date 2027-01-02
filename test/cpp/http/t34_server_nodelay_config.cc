#include <galay/cpp/galay-http/server/http_server.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>

using namespace galay::async;
using namespace galay::http;
using namespace galay::kernel;

namespace {

struct ProbeState {
    std::atomic<int> calls{0};
    std::atomic<int> close_count{0};
    std::atomic<int> observed_nodelay{-1};
};

[[noreturn]] void fail(const char* message)
{
    std::cerr << "[T86] " << message << "\n";
    std::abort();
}

void require(bool condition, const char* message)
{
    if (!condition) {
        fail(message);
    }
}

uint16_t pick_free_port()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        fail("socket failed while picking a free port");
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    int pton_ok = ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (pton_ok != 1) {
        if (::close(fd) != 0) {
            std::cerr << "[T86] close failed after inet_pton failure: " << std::strerror(errno) << "\n";
        }
        fail("inet_pton failed while picking a free port");
    }

    int rc = ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc != 0) {
        if (::close(fd) != 0) {
            std::cerr << "[T86] close failed after bind failure: " << std::strerror(errno) << "\n";
        }
        fail("bind failed while picking a free port");
    }

    socklen_t len = sizeof(addr);
    rc = ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    if (rc != 0) {
        if (::close(fd) != 0) {
            std::cerr << "[T86] close failed after getsockname failure: " << std::strerror(errno) << "\n";
        }
        fail("getsockname failed while picking a free port");
    }

    const uint16_t port = ntohs(addr.sin_port);
    if (::close(fd) != 0) {
        fail("close failed after picking a free port");
    }
    return port;
}

int connect_with_retry(uint16_t port)
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    int pton_ok = ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (pton_ok != 1) {
        fail("inet_pton failed while connecting client");
    }

    for (int attempt = 0; attempt < 100; ++attempt) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            fail("socket failed while connecting client");
        }

        int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        if (rc == 0) {
            return fd;
        }

        const int err = errno;
        if (::close(fd) != 0) {
            std::cerr << "[T86] close failed after connect failure: " << std::strerror(errno) << "\n";
        }
        if (err == ECONNREFUSED || err == ETIMEDOUT || err == EHOSTUNREACH || err == ENETUNREACH) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }

        std::cerr << "[T86] connect failed, errno=" << err << "\n";
        std::abort();
    }

    fail("connect retry exhausted");
}

void wait_for_count(const std::atomic<int>& value, int expected, const char* message)
{
    for (int i = 0; i < 100; ++i) {
        if (value.load() >= expected) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    fail(message);
}

int read_tcp_no_delay(int fd)
{
    int value = 0;
    socklen_t value_len = sizeof(value);
    if (::getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &value, &value_len) != 0) {
        std::cerr << "[T86] getsockopt(TCP_NODELAY) failed: " << std::strerror(errno) << "\n";
        std::abort();
    }
    return value;
}

template<typename SocketType>
class NoDelayProbePlugin final : public plugin::AcceptPlugin<SocketType> {
public:
    explicit NoDelayProbePlugin(ProbeState* state, bool continue_after_probe = true)
        : m_state(state)
        , m_continue_after_probe(continue_after_probe) {}

    Task<bool> handle(Runtime&, SocketType& socket, const Host&) override {
        m_state->observed_nodelay.store(read_tcp_no_delay(socket.handle().fd));
        m_state->calls.fetch_add(1);
        co_return m_continue_after_probe;
    }

private:
    ProbeState* m_state;
    bool m_continue_after_probe;
};

Task<void> close_conn(HttpConn conn, ProbeState* state)
{
    auto close_result = co_await conn.close();
    if (!close_result) {
        std::cerr << "[T86] server close failed: " << close_result.error().message() << "\n";
        co_return;
    }
    state->close_count.fetch_add(1);
    co_return;
}

int observe_plain_server_tcp_no_delay(bool tcp_no_delay)
{
    ProbeState state;
    const uint16_t port = pick_free_port();
    HttpServer server(HttpServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(1)
        .tcp_no_delay(tcp_no_delay)
        .build_config());

    require(server.add_accept_plugin(std::make_unique<NoDelayProbePlugin<AsyncTcpSocket>>(&state)),
            "nodelay probe plugin should register");

    server.start([&state](HttpConn conn) {
        return close_conn(std::move(conn), &state);
    });
    require(server.is_running(), "server should start for nodelay probe");

    const int client_fd = connect_with_retry(port);
    wait_for_count(state.calls, 1, "nodelay probe plugin did not observe accepted socket");
    wait_for_count(state.close_count, 1, "server handler did not close accepted socket");

    if (::close(client_fd) != 0) {
        server.stop();
        fail("client close failed after nodelay probe");
    }
    server.stop();
    return state.observed_nodelay.load();
}

#ifdef GALAY_SSL_FEATURE_ENABLED
class AcceptSchedulerProbe final : public plugin::AcceptPlugin<galay::ssl::SslSocket> {
public:
    explicit AcceptSchedulerProbe(std::atomic<Scheduler*>& accepted_on)
        : m_accepted_on(accepted_on) {}

    Task<bool> handle(Runtime& runtime, galay::ssl::SslSocket&, const Host&) override {
        auto* current = galay::kernel::detail::current_scheduler();
        require(current != nullptr, "accept plugin must run on an I/O scheduler");
#if defined(__linux__)
        // Leave the round-robin cursor on the accepting scheduler so the old
        // cross-thread dispatch deterministically selects the other scheduler.
        Scheduler* selected = nullptr;
        for (std::size_t i = 0; i < runtime.get_io_scheduler_count(); ++i) {
            selected = runtime.get_next_io_scheduler();
            if (selected == current) break;
        }
        require(selected == current, "accepting scheduler must be part of the runtime");
#else
        (void)runtime;
#endif
        m_accepted_on.store(current, std::memory_order_release);
        co_return true;
    }

private:
    std::atomic<Scheduler*>& m_accepted_on;
};

Task<void> handle_https_dispatch_probe(
    HttpsConn conn,
    std::atomic<Scheduler*>* handled_on,
    std::atomic<int>* completed)
{
    handled_on->store(galay::kernel::detail::current_scheduler(), std::memory_order_release);
    require((co_await conn.close()).has_value(), "close HTTPS probe connection");
    completed->fetch_add(1, std::memory_order_release);
}

Task<void> close_https_fallback_conn(HttpsConn conn)
{
    auto close_result = co_await conn.close();
    if (!close_result) {
        std::cerr << "[T86] https fallback close failed: " << close_result.error().message() << "\n";
    }
    co_return;
}

void test_https_dispatch_retains_accept_scheduler()
{
    std::atomic<Scheduler*> accepted_on{nullptr};
    std::atomic<Scheduler*> handled_on{nullptr};
    std::atomic<int> completed{0};
    const uint16_t port = pick_free_port();
    HttpsServer server(HttpsServerBuilder<>()
        .host("127.0.0.1").port(port)
        .io_scheduler_count(2).parallel_scheduler_count(0)
        .cert_path("test/cpp/http/test.crt").key_path("test/cpp/http/test.key")
        .build_config());
    require(server.add_accept_plugin(std::make_unique<AcceptSchedulerProbe>(accepted_on)),
            "register HTTPS scheduler probe");
    server.start([&handled_on, &completed](HttpsConn conn) {
        return handle_https_dispatch_probe(std::move(conn), &handled_on, &completed);
    });
    require(server.is_running(), "start HTTPS dispatch probe");

    galay::ssl::SslContext context(galay::ssl::SslMethod::TLS_Client);
    require(context.is_valid(), "create HTTPS client context");
    for (int iter = 1; iter <= 2; ++iter) {
        accepted_on.store(nullptr, std::memory_order_release);
        handled_on.store(nullptr, std::memory_order_release);
        const int fd = connect_with_retry(port);
        const timeval deadline{2, 0};
        require(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &deadline, sizeof(deadline)) == 0,
                "set client receive timeout");
        galay::ssl::SslEngine engine(&context);
        require(engine.set_fd(fd).has_value() && SSL_connect(engine.native()) == 1,
                "complete local TLS handshake");
        wait_for_count(completed, iter, "HTTPS handler did not complete");
        require(::close(fd) == 0, "close HTTPS client descriptor");
        require(handled_on.load(std::memory_order_acquire) != nullptr &&
                    handled_on.load(std::memory_order_acquire) == accepted_on.load(std::memory_order_acquire),
                "HTTPS handler and AcceptPlugin must run on the exact same IOScheduler");
    }
    server.stop();
}

int observe_https_server_tcp_no_delay(bool tcp_no_delay)
{
    ProbeState state;
    const uint16_t port = pick_free_port();
    HttpsServer server(HttpsServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(1)
        .tcp_no_delay(tcp_no_delay)
        .build_config());

    require(server.add_accept_plugin(
                std::make_unique<NoDelayProbePlugin<galay::ssl::SslSocket>>(&state, false)),
            "https nodelay probe plugin should register");

    server.start(close_https_fallback_conn);
    require(server.is_running(), "https server should start for nodelay probe");

    const int client_fd = connect_with_retry(port);
    wait_for_count(state.calls, 1, "https nodelay probe plugin did not observe accepted socket");

    if (::close(client_fd) != 0) {
        server.stop();
        fail("client close failed after https nodelay probe");
    }
    server.stop();
    return state.observed_nodelay.load();
}
#endif

void test_builder_config_surface()
{
    auto default_http_config = HttpServerBuilder<>().build_config();
    require(default_http_config.tcp_no_delay, "HttpServerConfig should enable TCP_NODELAY by default");

    auto disabled_http_config = HttpServerBuilder<>().tcp_no_delay(false).build_config();
    require(!disabled_http_config.tcp_no_delay, "HttpServerBuilder should support disabling TCP_NODELAY");

#ifdef GALAY_SSL_FEATURE_ENABLED
    auto default_https_config = HttpsServerBuilder<>().build_config();
    require(default_https_config.tcp_no_delay, "HttpsServerConfig should enable TCP_NODELAY by default");

    auto disabled_https_config = HttpsServerBuilder<>().tcp_no_delay(false).build_config();
    require(!disabled_https_config.tcp_no_delay, "HttpsServerBuilder should support disabling TCP_NODELAY");
#endif
}

void test_plain_server_applies_config_to_accepted_socket()
{
    const int default_nodelay = observe_plain_server_tcp_no_delay(true);
    require(default_nodelay != 0, "default HttpServer accepted socket should have TCP_NODELAY enabled");

    const int disabled_nodelay = observe_plain_server_tcp_no_delay(false);
    require(disabled_nodelay == 0, "disabled HttpServer accepted socket should leave TCP_NODELAY off");
}

#ifdef GALAY_SSL_FEATURE_ENABLED
void test_https_server_applies_config_to_accepted_socket()
{
    const int default_nodelay = observe_https_server_tcp_no_delay(true);
    require(default_nodelay != 0, "default HttpsServer accepted socket should have TCP_NODELAY enabled");

    const int disabled_nodelay = observe_https_server_tcp_no_delay(false);
    require(disabled_nodelay == 0, "disabled HttpsServer accepted socket should leave TCP_NODELAY off");
}
#endif

} // namespace

int main()
{
    test_builder_config_surface();
    test_plain_server_applies_config_to_accepted_socket();
#ifdef GALAY_SSL_FEATURE_ENABLED
    test_https_server_applies_config_to_accepted_socket();
    test_https_dispatch_retains_accept_scheduler();
#endif

    std::cout << "T86-ServerNoDelayConfig PASS\n";
    return 0;
}
