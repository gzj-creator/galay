#include <galay/cpp/galay-http/client/http_client.h>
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

using namespace galay::http;
using namespace galay::kernel;

namespace {

[[noreturn]] void fail(const char* message)
{
    std::cerr << "[T87] " << message << "\n";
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
            std::cerr << "[T87] close listener failed: " << std::strerror(errno) << "\n";
        }
    }

    LoopbackListener(const LoopbackListener&) = delete;
    LoopbackListener& operator=(const LoopbackListener&) = delete;

    uint16_t port() const { return m_port; }

    int accept_peer_with_timeout()
    {
        sockaddr_in peer{};
        socklen_t len = sizeof(peer);
        const int fd = ::accept(m_fd, reinterpret_cast<sockaddr*>(&peer), &len);
        if (fd < 0) {
            fail("accept failed on LoopbackListener");
        }
        timeval tv{2, 0};
        if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
            ::close(fd);
            fail("setsockopt(SO_RCVTIMEO) failed on accepted peer");
        }
        return fd;
    }

private:
    int m_fd = -1;
    uint16_t m_port = 0;
};

int read_tcp_no_delay(int fd)
{
    int value = 0;
    socklen_t value_len = sizeof(value);
    if (::getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &value, &value_len) != 0) {
        std::cerr << "[T87] getsockopt(TCP_NODELAY) failed: " << std::strerror(errno) << "\n";
        std::abort();
    }
    return value;
}

int observe_http_client_tcp_no_delay(bool tcp_no_delay)
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    LoopbackListener listener;
    HttpClient client = HttpClientBuilder().tcp_no_delay(tcp_no_delay).build();

    auto connect_result = runtime.block_on_io(
        client.connect("http://127.0.0.1:" + std::to_string(listener.port()) + "/"));
    require(connect_result.has_value(), "runtime should run HttpClient connect task");
    require(connect_result.value().has_value(), "HttpClient connect should succeed against loopback listener");

    auto socket_result = client.socket();
    require(socket_result.has_value(), "HttpClient should expose connected socket");
    const int observed = read_tcp_no_delay(socket_result->get().handle().fd);

    auto close_result = runtime.block_on_io(client.close());
    require(close_result.has_value(), "runtime should run HttpClient close task");
    require(close_result.value().has_value(), "HttpClient close should succeed");
    runtime.stop();
    return observed;
}

#ifdef GALAY_SSL_FEATURE_ENABLED
int observe_https_client_tcp_no_delay(bool tcp_no_delay)
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    LoopbackListener listener;
    HttpsClient client = HttpsClientBuilder().tcp_no_delay(tcp_no_delay).build();

    auto connect_result = runtime.block_on_io(
        client.connect("https://127.0.0.1:" + std::to_string(listener.port()) + "/"));
    require(connect_result.has_value(), "runtime should run HttpsClient connect task");
    require(connect_result.value().has_value(), "HttpsClient connect should succeed against loopback listener");

    auto socket_result = client.socket();
    require(socket_result.has_value(), "HttpsClient should expose connected socket");
    const int observed = read_tcp_no_delay(socket_result->get().handle().fd);

    auto close_result = runtime.block_on_io(client.close());
    require(close_result.has_value(), "runtime should run HttpsClient close task");
    require(close_result.value().has_value(), "HttpsClient close should succeed");
    runtime.stop();
    return observed;
}
#endif

void test_builder_config_surface()
{
    auto default_http_config = HttpClientBuilder().build_config();
    require(default_http_config.tcp_no_delay, "HttpClientConfig should enable TCP_NODELAY by default");

    auto disabled_http_config = HttpClientBuilder().tcp_no_delay(false).build_config();
    require(!disabled_http_config.tcp_no_delay, "HttpClientBuilder should support disabling TCP_NODELAY");

#ifdef GALAY_SSL_FEATURE_ENABLED
    auto default_https_config = HttpsClientBuilder().build_config();
    require(default_https_config.tcp_no_delay, "HttpsClientConfig should enable TCP_NODELAY by default");

    auto disabled_https_config = HttpsClientBuilder().tcp_no_delay(false).build_config();
    require(!disabled_https_config.tcp_no_delay, "HttpsClientBuilder should support disabling TCP_NODELAY");
#endif
}

void test_plain_client_applies_config_to_connected_socket()
{
    const int default_nodelay = observe_http_client_tcp_no_delay(true);
    require(default_nodelay != 0, "default HttpClient socket should have TCP_NODELAY enabled");

    const int disabled_nodelay = observe_http_client_tcp_no_delay(false);
    require(disabled_nodelay == 0, "disabled HttpClient socket should leave TCP_NODELAY off");
}

#ifdef GALAY_SSL_FEATURE_ENABLED
void test_https_client_applies_config_to_connected_socket()
{
    const int default_nodelay = observe_https_client_tcp_no_delay(true);
    require(default_nodelay != 0, "default HttpsClient socket should have TCP_NODELAY enabled");

    const int disabled_nodelay = observe_https_client_tcp_no_delay(false);
    require(disabled_nodelay == 0, "disabled HttpsClient socket should leave TCP_NODELAY off");
}
#endif

Task<void> connect_http_client_task(HttpClient* client,
                                    std::string url,
                                    AsyncWaiter<std::expected<void, IOError>>* waiter)
{
    auto res = co_await client->connect(url);
    (void)waiter->notify(res ? std::move(*res) : std::unexpected(IOError(kConnectFailed, 0)));
    co_return;
}

Task<void> check_invalid_scheme_task(HttpClient* client, AsyncWaiter<bool>* waiter)
{
    auto bad = co_await client->connect("https://127.0.0.1/wrong-scheme");
    (void)waiter->notify(bad.has_value() && !bad->has_value());
    co_return;
}

Task<void> close_http_client_task(HttpClient* client,
                                  AsyncWaiter<std::expected<void, IOError>>* waiter)
{
    auto res = co_await client->close();
    (void)waiter->notify(res ? std::move(*res) : std::unexpected(IOError(kDisconnectError, 0)));
    co_return;
}

template <typename T>
Task<bool> wait_expected_ok_task(AsyncWaiter<std::expected<T, IOError>>* waiter)
{
    auto r = co_await waiter->wait();
    co_return r.has_value() && r->has_value();
}

Task<bool> wait_bool_task(AsyncWaiter<bool>* waiter)
{
    auto r = co_await waiter->wait();
    co_return r.has_value() && *r;
}

#ifdef GALAY_SSL_FEATURE_ENABLED
Task<void> reconnect_https_client_task(HttpsClient* client,
                                       uint16_t port1,
                                       uint16_t port2,
                                       AsyncWaiter<bool>* waiter)
{
    auto r1 = co_await client->connect("https://127.0.0.1:" + std::to_string(port1) + "/");
    if (!r1 || !*r1) {
        (void)waiter->notify(false);
        co_return;
    }
    auto r2 = co_await client->connect("https://127.0.0.1:" + std::to_string(port2) + "/");
    (void)waiter->notify(r2.has_value() && r2->has_value());
    co_return;
}

Task<void> close_https_client_task(HttpsClient* client, AsyncWaiter<bool>* waiter)
{
    auto r = co_await client->close();
    (void)waiter->notify(r.has_value() && r->has_value());
    co_return;
}
#endif

void test_client_reconnect_and_cross_scheduler_close()
{
    // R1-21:
    // 1. Re-calling connect() on an already-connected HttpClient must close & deregister the previous socket first.
    // 2. Calling close() from a DIFFERENT scheduler than the owner IOScheduler must dispatch close to the owner
    //    IOScheduler and reset m_socket so subsequent socket()/get_session() fail cleanly.
    Runtime runtime = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(1).build();
    require(runtime.start().has_value(), "R1-21 multi-scheduler runtime start failed");

    auto* io0 = runtime.get_io_scheduler(0);
    auto* io1 = runtime.get_io_scheduler(1);
    require(io0 != nullptr && io1 != nullptr && io0 != io1, "R1-21 requires two distinct IO schedulers");

    LoopbackListener listener1;
    LoopbackListener listener2;
    HttpClient client = HttpClientBuilder().build();

    AsyncWaiter<std::expected<void, IOError>> connect1_done;
    require(schedule_task(
                io0,
                connect_http_client_task(
                    &client,
                    "http://127.0.0.1:" + std::to_string(listener1.port()) + "/first",
                    &connect1_done)),
            "schedule first connect on io0");

    auto c1 = runtime.block_on_cpu(wait_expected_ok_task(&connect1_done));
    require(c1.has_value() && *c1, "R1-21 first connect on io0 failed");
    require(client.socket().has_value() && client.get_session().has_value(),
            "R1-21 connected client must expose socket and session");

    const int peer1 = listener1.accept_peer_with_timeout();

    // Reconnect on io0 without calling close() first -> peer1 must immediately see EOF!
    AsyncWaiter<std::expected<void, IOError>> connect2_done;
    require(schedule_task(
                io0,
                connect_http_client_task(
                    &client,
                    "http://127.0.0.1:" + std::to_string(listener2.port()) + "/second",
                    &connect2_done)),
            "schedule reconnect on io0");

    auto c2 = runtime.block_on_cpu(wait_expected_ok_task(&connect2_done));
    require(c2.has_value() && *c2, "R1-21 reconnect on io0 failed");

    char probe = 0;
    const ssize_t peer1_rc = ::recv(peer1, &probe, 1, 0);
    ::close(peer1);
    require(peer1_rc == 0, "R1-21 reconnect must close previous socket cleanly (peer1 observed EOF)");

    const int peer2 = listener2.accept_peer_with_timeout();

    // Invalid reconnect URL must NOT tear down active connection
    AsyncWaiter<bool> bad_url_done;
    require(schedule_task(io0, check_invalid_scheme_task(&client, &bad_url_done)),
            "schedule invalid scheme check on io0");
    auto bad_ok = runtime.block_on_cpu(wait_bool_task(&bad_url_done));
    require(bad_ok.has_value() && *bad_ok && client.socket().has_value(),
            "R1-21 parameter-invalid connect must reject without dropping existing connection");

    // Cross-scheduler close(): connect happened on io0, now close from io1!
    AsyncWaiter<std::expected<void, IOError>> cross_close_done;
    require(schedule_task(io1, close_http_client_task(&client, &cross_close_done)),
            "schedule cross-scheduler close on io1");

    auto closed = runtime.block_on_cpu(wait_expected_ok_task(&cross_close_done));
    require(closed.has_value() && *closed, "R1-21 cross-scheduler HttpClient::close() failed");

    const ssize_t peer2_rc = ::recv(peer2, &probe, 1, 0);
    ::close(peer2);
    require(peer2_rc == 0, "R1-21 cross-scheduler close must close underlying FD");

    require(!client.socket().has_value(), "R1-21 HttpClient::socket() must fail after close()");
    require(!client.get_session().has_value(), "R1-21 HttpClient::get_session() must fail after close()");

    auto second_close = runtime.block_on_io(client.close());
    require(second_close.has_value() && !second_close->has_value() &&
                second_close->error().code() == kNotReady,
            "R1-21 second HttpClient::close() must return kNotReady");

#ifdef GALAY_SSL_FEATURE_ENABLED
    LoopbackListener tls_listener1;
    LoopbackListener tls_listener2;
    HttpsClient https_client = HttpsClientBuilder().build();

    AsyncWaiter<bool> tls_ok_waiter;
    require(schedule_task(
                io0,
                reconnect_https_client_task(
                    &https_client, tls_listener1.port(), tls_listener2.port(), &tls_ok_waiter)),
            "schedule HttpsClient reconnect on io0");

    const int tls_peer1 = tls_listener1.accept_peer_with_timeout();
    auto tls_reconnected = runtime.block_on_cpu(wait_bool_task(&tls_ok_waiter));
    require(tls_reconnected.has_value() && *tls_reconnected, "R1-21 HttpsClient reconnect failed");
    const ssize_t tls_peer1_rc = ::recv(tls_peer1, &probe, 1, 0);
    ::close(tls_peer1);
    require(tls_peer1_rc == 0, "R1-21 HttpsClient reconnect must close previous socket");

    const int tls_peer2 = tls_listener2.accept_peer_with_timeout();
    AsyncWaiter<bool> tls_close_waiter;
    require(schedule_task(io1, close_https_client_task(&https_client, &tls_close_waiter)),
            "schedule cross-scheduler HttpsClient::close on io1");
    auto tls_closed = runtime.block_on_cpu(wait_bool_task(&tls_close_waiter));
    require(tls_closed.has_value() && *tls_closed, "R1-21 cross-scheduler HttpsClient::close() failed");
    const ssize_t tls_peer2_rc = ::recv(tls_peer2, &probe, 1, 0);
    ::close(tls_peer2);
    require(tls_peer2_rc == 0 && !https_client.socket().has_value() && !https_client.get_session().has_value(),
            "R1-21 HttpsClient must reset m_socket on close()");
#endif

    runtime.stop();
}

} // namespace

int main()
{
    test_builder_config_surface();
    test_plain_client_applies_config_to_connected_socket();
#ifdef GALAY_SSL_FEATURE_ENABLED
    test_https_client_applies_config_to_connected_socket();
#endif
    test_client_reconnect_and_cross_scheduler_close();

    std::cout << "T87-HttpClientNoDelayConfig PASS\n";
    return 0;
}
