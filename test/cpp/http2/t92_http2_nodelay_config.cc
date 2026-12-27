#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#define private public
#include <galay/cpp/galay-http2/client/h2c_client.h>
#include <galay/cpp/galay-http2/client/h2_client.h>
#include <galay/cpp/galay-http2/server/http2_server.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#undef private

using namespace galay::async;
using namespace galay::http2;
using namespace galay::kernel;

namespace {

struct ProbeState {
    std::atomic<int> calls{0};
    std::atomic<int> observed_nodelay{-1};
};

[[noreturn]] void fail(const char* message)
{
    std::cerr << "[T92] " << message << "\n";
    std::abort();
}

void require(bool condition, const char* message)
{
    if (!condition) {
        fail(message);
    }
}

class LoopbackListener {
public:
    LoopbackListener()
    {
        m_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (m_fd < 0) {
            fail("socket failed while creating listener");
        }

        int reuse = 1;
        if (::setsockopt(m_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
            fail("setsockopt(SO_REUSEADDR) failed while creating listener");
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0;
        int pton_ok = ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (pton_ok != 1) {
            fail("inet_pton failed while creating listener");
        }

        if (::bind(m_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            fail("bind failed while creating listener");
        }

        socklen_t len = sizeof(addr);
        if (::getsockname(m_fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            fail("getsockname failed while creating listener");
        }
        m_port = ntohs(addr.sin_port);

        if (::listen(m_fd, 16) != 0) {
            fail("listen failed while creating listener");
        }
    }

    ~LoopbackListener()
    {
        if (m_fd >= 0 && ::close(m_fd) != 0) {
            std::cerr << "[T92] close listener failed: " << std::strerror(errno) << "\n";
        }
    }

    LoopbackListener(const LoopbackListener&) = delete;
    LoopbackListener& operator=(const LoopbackListener&) = delete;

    uint16_t port() const { return m_port; }

private:
    int m_fd = -1;
    uint16_t m_port = 0;
};

uint16_t pick_free_port()
{
    LoopbackListener listener;
    return listener.port();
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
            std::cerr << "[T92] close failed after connect failure: " << std::strerror(errno) << "\n";
        }
        if (err == ECONNREFUSED || err == ETIMEDOUT || err == EHOSTUNREACH || err == ENETUNREACH) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }

        std::cerr << "[T92] connect failed, errno=" << err << "\n";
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
        std::cerr << "[T92] getsockopt(TCP_NODELAY) failed: " << std::strerror(errno) << "\n";
        std::abort();
    }
    return value;
}

template<typename SocketType>
class NoDelayProbePlugin final : public galay::http::plugin::AcceptPlugin<SocketType> {
public:
    explicit NoDelayProbePlugin(ProbeState* state)
        : m_state(state) {}

    Task<bool> handle(Runtime&, SocketType& socket, const Host&) override {
        m_state->observed_nodelay.store(read_tcp_no_delay(socket.handle().fd));
        m_state->calls.fetch_add(1);
        co_return false;
    }

private:
    ProbeState* m_state;
};

Task<std::expected<void, IOError>> close_tcp_socket(AsyncTcpSocket* socket)
{
    if (socket == nullptr) {
        co_return std::unexpected(IOError(kNotReady, 0));
    }
    co_return co_await socket->close();
}

int observe_h2c_client_tcp_no_delay(bool tcp_no_delay)
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    LoopbackListener listener;
    H2cClient client(H2cClientBuilder().tcp_no_delay(tcp_no_delay).build());

    auto connect_result = runtime.block_on_io(client.connect("127.0.0.1", listener.port()));
    require(connect_result.has_value(), "runtime should run H2cClient connect task");
    require(connect_result.value().has_value(), "H2cClient connect should succeed against loopback listener");
    require(client.m_socket != nullptr, "H2cClient should keep socket before upgrade");
    const int observed = read_tcp_no_delay(client.m_socket->handle().fd);

    auto close_result = runtime.block_on_io(close_tcp_socket(client.m_socket.get()));
    require(close_result.has_value(), "runtime should run H2cClient socket close task");
    require(close_result.value().has_value(), "H2cClient socket close should succeed");
    runtime.stop();
    return observed;
}

int observe_h2c_server_tcp_no_delay(bool tcp_no_delay)
{
    ProbeState state;
    const uint16_t port = pick_free_port();
    H2cServer server(H2cServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .tcp_no_delay(tcp_no_delay)
        .stream_handler([](Http2Stream::ptr) -> Task<void> {
            co_return;
        })
        .build_config());

    require(server.add_accept_plugin(std::make_unique<NoDelayProbePlugin<AsyncTcpSocket>>(&state)),
            "h2c nodelay probe plugin should register");

    if (const auto started = server.start(); !started) {

        std::cerr << "Server startup failed: " << started.error().message << '\n';

    }
    require(server.is_running(), "h2c server should start for nodelay probe");

    const int client_fd = connect_with_retry(port);
    wait_for_count(state.calls, 1, "h2c nodelay probe plugin did not observe accepted socket");

    if (::close(client_fd) != 0) {
        server.stop();
        fail("client close failed after h2c nodelay probe");
    }
    server.stop();
    return state.observed_nodelay.load();
}

#ifdef GALAY_SSL_FEATURE_ENABLED
int observe_h2_server_tcp_no_delay(bool tcp_no_delay)
{
    ProbeState state;
    const uint16_t port = pick_free_port();
    H2Server server(H2ServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .cert_path("test/cpp/http2/test.crt")
        .key_path("test/cpp/http2/test.key")
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .tcp_no_delay(tcp_no_delay)
        .stream_handler([](Http2Stream::ptr) -> Task<void> {
            co_return;
        })
        .build_config());

    require(server.add_accept_plugin(
                std::make_unique<NoDelayProbePlugin<galay::ssl::SslSocket>>(&state)),
            "h2 nodelay probe plugin should register");

    if (const auto started = server.start(); !started) {

        std::cerr << "Server startup failed: " << started.error().message << '\n';

    }
    require(server.is_running(), "h2 server should start for nodelay probe");

    const int client_fd = connect_with_retry(port);
    wait_for_count(state.calls, 1, "h2 nodelay probe plugin did not observe accepted socket");

    if (::close(client_fd) != 0) {
        server.stop();
        fail("client close failed after h2 nodelay probe");
    }
    server.stop();
    return state.observed_nodelay.load();
}

Task<void> idle_h2_connection_handler(Http2ConnContext& ctx)
{
    while (true) {
        auto streams = co_await ctx.get_active_streams(1);
        if (!streams) {
            break;
        }
    }
    co_return;
}

int observe_h2_client_tcp_no_delay(bool tcp_no_delay)
{
    const uint16_t port = pick_free_port();
    H2Server server(H2ServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .cert_path("test/cpp/http2/test.crt")
        .key_path("test/cpp/http2/test.key")
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .active_conn_handler(idle_h2_connection_handler)
        .build_config());

    if (const auto started = server.start(); !started) {

        std::cerr << "Server startup failed: " << started.error().message << '\n';

    }
    require(server.is_running(), "h2 server should start for client nodelay probe");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    H2Client invalid(H2ClientBuilder().verify_peer(true).ca_path("test/cpp/http2/missing-ca.crt").build());
    auto invalid_result = runtime.block_on_io(invalid.connect("127.0.0.1", port));
    require(invalid_result && !*invalid_result && !invalid.m_conn && !invalid.m_socket,
            "H2Client must reject a missing CA before opening a socket");

    H2Client client(H2ClientBuilder()
        .verify_peer(false)
        .tcp_no_delay(tcp_no_delay)
        .build());

    int observed = -1;
    auto probe_result = runtime.block_on_io([&client, port, &observed]() -> Task<bool> {
        auto connected = co_await client.connect("127.0.0.1", port);
        if (!connected || !*connected || !client.m_conn) {
            co_return false;
        }
        if (client.m_conn->stream_manager() == nullptr ||
            !client.m_conn->stream_manager()->is_running()) {
            co_return false;
        }
        auto* ssl = client.m_conn->socket().engine()->native();
        char* ip = X509_VERIFY_PARAM_get1_ip_asc(SSL_get0_param(ssl));
        const bool ip_ok = (ip != nullptr && std::string_view(ip) == "127.0.0.1");
        OPENSSL_free(ip);
        if (!ip_ok || SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name) != nullptr) {
            co_return false;
        }
        observed = read_tcp_no_delay(client.m_conn->socket().handle().fd);
        auto closed = co_await client.close();
        co_return closed.has_value() && *closed;
    }());
    require(probe_result.has_value() && *probe_result,
            "H2Client connect/probe/close on owner IO scheduler should succeed");
    runtime.stop();
    server.stop();
    return observed;
}

void test_h2_client_idle_connect_runs_stream_manager()
{
    const uint16_t port = pick_free_port();
    H2Server server(H2ServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .cert_path("test/cpp/http2/test.crt")
        .key_path("test/cpp/http2/test.key")
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .settings_ack_timeout(std::chrono::milliseconds(150))
        .ping_enabled(true)
        .ping_interval(std::chrono::milliseconds(60))
        .ping_timeout(std::chrono::milliseconds(120))
        .stream_handler([](Http2Stream::ptr stream) -> Task<void> {
            auto done = co_await stream->wait_request_complete();
            if (!done) {
                co_return;
            }
            const std::string body = "idle-alive";
            auto sent = co_await stream->reply_headers_and_data(
                Http2Headers().status(200).content_type("text/plain").content_length(body.size()),
                body);
            if (!sent) {
                co_return;
            }
        })
        .build_config());

    const auto started = server.start();
    require(started.has_value(), "h2 server should start for idle control-frame test");

    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto ok = runtime.block_on_io([port]() -> Task<bool> {
        H2Client client(H2ClientBuilder()
            .verify_peer(false)
            .build());
        auto connected = co_await client.connect("127.0.0.1", port);
        if (!connected || !*connected || !client.m_conn) {
            co_return false;
        }
        if (!client.m_conn->stream_manager() || !client.m_conn->stream_manager()->is_running()) {
            co_return false;
        }
        // Stay idle longer than settings_ack_timeout (150ms) and ping_interval+ping_timeout (180ms)
        // without opening any stream: active StreamManager must ACK SETTINGS and reply to PINGs.
        co_await galay::kernel::sleep(std::chrono::milliseconds(260));
        if (client.m_conn->is_settings_ack_pending() || client.m_conn->is_goaway_received()) {
            (void)co_await client.close();
            co_return false;
        }
        Http2Request req;
        req.method = "GET";
        req.scheme = "https";
        req.authority = "127.0.0.1";
        req.path = "/after-idle";
        auto resp = co_await client.request(std::move(req));
        auto closed = co_await client.close();
        if (!closed || !*closed) {
            co_return false;
        }
        co_return resp.has_value() && resp->has_value() &&
                  (*resp)->status == 200 && (*resp)->body == "idle-alive";
    }());
    runtime.stop();
    server.stop();
    require(ok.has_value() && *ok,
            "R1-32: idle H2Client after connect() must run StreamManager to ACK SETTINGS and reply to PING");
}
#endif

void test_builder_config_surface()
{
    auto default_h2c_client = H2cClientBuilder().build_config();
    require(default_h2c_client.tcp_no_delay, "H2cClientConfig should enable TCP_NODELAY by default");

    auto disabled_h2c_client = H2cClientBuilder().tcp_no_delay(false).build_config();
    require(!disabled_h2c_client.tcp_no_delay, "H2cClientBuilder should support disabling TCP_NODELAY");

    auto default_h2c_server = H2cServerBuilder<>().build_config();
    require(default_h2c_server.tcp_no_delay, "H2cServerConfig should enable TCP_NODELAY by default");

    auto disabled_h2c_server = H2cServerBuilder<>().tcp_no_delay(false).build_config();
    require(!disabled_h2c_server.tcp_no_delay, "H2cServerBuilder should support disabling TCP_NODELAY");

#ifdef GALAY_SSL_FEATURE_ENABLED
    auto default_h2_client = H2ClientBuilder().build_config();
    require(default_h2_client.tcp_no_delay, "H2ClientConfig should enable TCP_NODELAY by default");

    auto disabled_h2_client = H2ClientBuilder().tcp_no_delay(false).build_config();
    require(!disabled_h2_client.tcp_no_delay, "H2ClientBuilder should support disabling TCP_NODELAY");

    auto default_h2_server = H2ServerBuilder<>().build_config();
    require(default_h2_server.tcp_no_delay, "H2ServerConfig should enable TCP_NODELAY by default");

    auto disabled_h2_server = H2ServerBuilder<>().tcp_no_delay(false).build_config();
    require(!disabled_h2_server.tcp_no_delay, "H2ServerBuilder should support disabling TCP_NODELAY");
#endif
}

void test_h2c_client_applies_config_to_connected_socket()
{
    const int default_nodelay = observe_h2c_client_tcp_no_delay(true);
    require(default_nodelay != 0, "default H2cClient socket should have TCP_NODELAY enabled");

    const int disabled_nodelay = observe_h2c_client_tcp_no_delay(false);
    require(disabled_nodelay == 0, "disabled H2cClient socket should leave TCP_NODELAY off");
}

void test_h2c_server_applies_config_to_accepted_socket()
{
    const int default_nodelay = observe_h2c_server_tcp_no_delay(true);
    require(default_nodelay != 0, "default H2cServer accepted socket should have TCP_NODELAY enabled");

    const int disabled_nodelay = observe_h2c_server_tcp_no_delay(false);
    require(disabled_nodelay == 0, "disabled H2cServer accepted socket should leave TCP_NODELAY off");
}

#ifdef GALAY_SSL_FEATURE_ENABLED
void test_h2_server_applies_config_to_accepted_socket()
{
    const int default_nodelay = observe_h2_server_tcp_no_delay(true);
    require(default_nodelay != 0, "default H2Server accepted socket should have TCP_NODELAY enabled");

    const int disabled_nodelay = observe_h2_server_tcp_no_delay(false);
    require(disabled_nodelay == 0, "disabled H2Server accepted socket should leave TCP_NODELAY off");
}

void test_h2_client_applies_config_to_connected_socket()
{
    const int default_nodelay = observe_h2_client_tcp_no_delay(true);
    require(default_nodelay != 0, "default H2Client socket should have TCP_NODELAY enabled");

    const int disabled_nodelay = observe_h2_client_tcp_no_delay(false);
    require(disabled_nodelay == 0, "disabled H2Client socket should leave TCP_NODELAY off");
}
#endif

} // namespace

int main()
{
    test_builder_config_surface();
    test_h2c_client_applies_config_to_connected_socket();
    test_h2c_server_applies_config_to_accepted_socket();
#ifdef GALAY_SSL_FEATURE_ENABLED
    test_h2_server_applies_config_to_accepted_socket();
    test_h2_client_applies_config_to_connected_socket();
    test_h2_client_idle_connect_runs_stream_manager();
#endif

    std::cout << "T92-Http2NoDelayConfig PASS\n";
    return 0;
}
