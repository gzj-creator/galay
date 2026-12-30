#include <galay/cpp/galay-ws/client/ws_client.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

using namespace galay::kernel;
using namespace galay::websocket;

namespace {

[[noreturn]] void fail(const char* message)
{
    std::cerr << "[T88] " << message << "\n";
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
            std::cerr << "[T88] close listener failed: " << std::strerror(errno) << "\n";
        }
    }

    LoopbackListener(const LoopbackListener&) = delete;
    LoopbackListener& operator=(const LoopbackListener&) = delete;

    uint16_t port() const { return m_port; }

private:
    int m_fd = -1;
    uint16_t m_port = 0;
};

int read_tcp_no_delay(int fd)
{
    int value = 0;
    socklen_t value_len = sizeof(value);
    if (::getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &value, &value_len) != 0) {
        std::cerr << "[T88] getsockopt(TCP_NODELAY) failed: " << std::strerror(errno) << "\n";
        std::abort();
    }
    return value;
}

int observe_ws_client_tcp_no_delay(bool tcp_no_delay)
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    LoopbackListener listener;
    WsClient client = WsClientBuilder().tcp_no_delay(tcp_no_delay).build();

    auto connect_result = runtime.block_on_io(
        client.connect("ws://127.0.0.1:" + std::to_string(listener.port()) + "/ws"));
    require(connect_result.has_value(), "runtime should run WsClient connect task");
    require(connect_result.value().has_value(), "WsClient connect should succeed against loopback listener");

    auto* socket = client.get_socket();
    require(socket != nullptr, "WsClient should expose connected socket");
    const int observed = read_tcp_no_delay(socket->handle().fd);

    auto rejected = runtime.block_on_io(client.connect("wss://other.example/rejected"));
    require(rejected && !*rejected && rejected->error().code() == kWsConnectionError,
            "plain client must reject a secure URL");
    require(client.get_socket() == socket && client.url().host == "127.0.0.1" &&
                client.url().port == listener.port() && client.url().path == "/ws" &&
                !client.url().is_secure,
            "rejected reconnect must preserve the connected socket's URL");

    auto close_result = runtime.block_on_io(client.close());
    require(close_result.has_value(), "runtime should run WsClient close task");
    require(close_result.value().has_value(), "WsClient close should succeed");
    runtime.stop();
    return observed;
}

#ifdef GALAY_SSL_FEATURE_ENABLED
int observe_wss_client_tcp_no_delay(bool tcp_no_delay)
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    LoopbackListener listener;
    WssClient client = WssClientBuilder().tcp_no_delay(tcp_no_delay).build();

    auto connect_result = runtime.block_on_io(
        client.connect("wss://127.0.0.1:" + std::to_string(listener.port()) + "/ws"));
    require(connect_result.has_value(), "runtime should run WssClient connect task");
    require(connect_result.value().has_value(), "WssClient connect should succeed against loopback listener");

    auto* socket = client.get_socket();
    require(socket != nullptr, "WssClient should expose connected socket");
    auto* ssl = socket->engine()->native();
    char* ip = X509_VERIFY_PARAM_get1_ip_asc(SSL_get0_param(ssl));
    require(ip && std::string_view(ip) == "127.0.0.1", "TLS must bind the expected address");
    OPENSSL_free(ip);
    require(!SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name), "IP addresses must not set SNI");
    require(!client.is_handshake_completed(), "WssClient must report handshake incomplete before handshake()");
    const int observed = read_tcp_no_delay(socket->handle().fd);

    auto rejected = runtime.block_on_io(client.connect("ws://other.example/rejected"));
    require(rejected && !*rejected && rejected->error().code() == kWsConnectionError,
            "secure client must reject a plain URL");
    require(client.get_socket() == socket && client.url().host == "127.0.0.1" &&
                client.url().port == listener.port() && client.url().path == "/ws" &&
                client.url().is_secure,
            "rejected reconnect must preserve the TLS socket's URL");

    auto close_result = runtime.block_on_io(client.close());
    require(close_result.has_value(), "runtime should run WssClient close task");
    require(close_result.value().has_value(), "WssClient close should succeed");
    runtime.stop();
    return observed;
}
#endif

void test_builder_config_surface()
{
    auto default_ws_config = WsClientBuilder().build_config();
    require(default_ws_config.tcp_no_delay, "WsClientConfig should enable TCP_NODELAY by default");

    auto disabled_ws_config = WsClientBuilder().tcp_no_delay(false).build_config();
    require(!disabled_ws_config.tcp_no_delay, "WsClientBuilder should support disabling TCP_NODELAY");

#ifdef GALAY_SSL_FEATURE_ENABLED
    auto default_wss_config = WssClientBuilder().build_config();
    require(default_wss_config.tcp_no_delay, "WssClientConfig should enable TCP_NODELAY by default");

    auto disabled_wss_config = WssClientBuilder().tcp_no_delay(false).build_config();
    require(!disabled_wss_config.tcp_no_delay, "WssClientBuilder should support disabling TCP_NODELAY");
#endif
}

void test_plain_client_applies_config_to_connected_socket()
{
    const int default_nodelay = observe_ws_client_tcp_no_delay(true);
    require(default_nodelay != 0, "default WsClient socket should have TCP_NODELAY enabled");

    const int disabled_nodelay = observe_ws_client_tcp_no_delay(false);
    require(disabled_nodelay == 0, "disabled WsClient socket should leave TCP_NODELAY off");
}

#ifdef GALAY_SSL_FEATURE_ENABLED
static_assert(![]<typename T = WsClientImpl<galay::ssl::SslSocket>> {
    return requires(T& base) { base.connect("wss://127.0.0.1/ws"); };
}());
static_assert(&WssClient::is_handshake_completed ==
              &WsClientImpl<galay::ssl::SslSocket>::is_handshake_completed);

void test_wss_client_applies_config_to_connected_socket()
{
    const int default_nodelay = observe_wss_client_tcp_no_delay(true);
    require(default_nodelay != 0, "default WssClient socket should have TCP_NODELAY enabled");

    const int disabled_nodelay = observe_wss_client_tcp_no_delay(false);
    require(disabled_nodelay == 0, "disabled WssClient socket should leave TCP_NODELAY off");
}
#endif

Task<void> check_client_ownership(std::string url)
{
    WsClient client = WsClientBuilder().build();
    auto c1 = co_await client.connect(url);
    require(c1 && *c1, "initial WsClient connect should succeed");
    // Reconnect while use_count() == 1 -> closes previous socket on reactor without leaking
    auto c2 = co_await client.connect(url);
    require(c2 && *c2, "reconnect WsClient connect should succeed");

    auto sess_res = client.get_session(WsWriterSetting::by_client());
    require(sess_res.has_value(), "get_session after reconnect should succeed");
    auto session = std::move(*sess_res);

    // Reconnecting client again while session is alive must NOT destroy session's socket
    auto c3 = co_await client.connect(url);
    require(c3 && *c3, "third connect while session co-owns previous socket should succeed");
    require(!session->is_upgraded(), "surviving session remains addressable without UAF");

    auto closed = co_await client.close();
    require(closed && *closed, "WsClient close should succeed");
    require(client.get_socket() == nullptr, "WsClient close must clear m_socket");
    require(!client.get_session(WsWriterSetting::by_client()).has_value(),
            "get_session after close must fail");

    // Destroy client before session; session still co-owns its shared_ptr<AsyncTcpSocket>
    {
        WsClient transient = WsClientBuilder().build();
        auto ct = co_await transient.connect(url);
        require(ct && *ct, "transient client connect should succeed");
        auto s2 = transient.get_session(WsWriterSetting::by_client());
        require(s2.has_value(), "transient get_session should succeed");
        session = std::move(*s2);
    }
    auto ping = co_await session->send_ping("probe");
    require(ping && *ping, "session should be writable after client destruction");
}

} // namespace

int main()
{
    test_builder_config_surface();
    test_plain_client_applies_config_to_connected_socket();
#ifdef GALAY_SSL_FEATURE_ENABLED
    test_wss_client_applies_config_to_connected_socket();
#endif

    // R1-35: Reconnect closes previous unshared socket cleanly; shared session survives client destruction/reconnect
    {
        Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        LoopbackListener listener;
        const std::string url = "ws://127.0.0.1:" + std::to_string(listener.port()) + "/ws";

        auto ran = runtime.block_on_io(check_client_ownership(url));
        require(ran.has_value(), "R1-35 WsClient ownership & reconnect checks should run");
        runtime.stop();
    }

    std::cout << "T88-WsClientNoDelayConfig PASS\n";
    return 0;
}
