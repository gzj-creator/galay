#include "../common/test_socket.h"
#include <arpa/inet.h>
#include <chrono>
#include <future>
#include <iostream>
#include <limits>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>

#include <galay/cpp/galay-http/client/http_client.h>
#include <galay/cpp/galay-http/kernel/http_session.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

namespace {

galay::kernel::Task<bool> read_moved_session()
{
    galay::async::AsyncTcpSocket socket(GHandle::invalid());
    galay::http::HttpSession original(socket);
    constexpr std::string_view wire = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    if (original.get_ring_buffer().try_write_batch(wire) != wire.size()) {
        co_return false;
    }
    galay::http::HttpSession moved(std::move(original));
    galay::http::HttpResponse response;
    auto read = co_await moved.get_response(response);
    co_return read && *read && response.body_str() == "ok" && moved.get_ring_buffer().readable() == 0;
}

galay::kernel::Task<bool> check_configured_recv_timeout()
{
    using galay::async::AsyncTcpSocket;
    using galay::http::HttpReaderSetting;
    using galay::http::HttpSession;
    using galay::http::HttpWriterSetting;
    using galay::http::kRequestTimeOut;

    int fds[2]{-1, -1};
    if (test_socket_pair(fds) != 0) {
        co_return false;
    }
    AsyncTcpSocket client_sock(GHandle{fds[0]});
    (void)client_sock.option().handle_non_block();
    HttpReaderSetting r_set;
    r_set.set_recv_timeout(30);
    HttpWriterSetting w_set;
    w_set.set_send_timeout(0);
    HttpSession sess(client_sock, 4096, r_set, w_set);
    auto res = co_await sess.get("/silent");
    ::close(fds[1]);
    (void)co_await client_sock.close();
    co_return !res.has_value() && res.error().code() == kRequestTimeOut;
}

galay::kernel::Task<void> run_delayed_http_server(int peer_fd)
{
    using namespace std::chrono_literals;
    using galay::async::AsyncTcpSocket;

    AsyncTcpSocket srv_sock(GHandle{peer_fd});
    (void)srv_sock.option().handle_non_block();
    char req_buf[512];
    (void)co_await srv_sock.recv(req_buf, sizeof(req_buf));
    co_await galay::kernel::sleep(45ms);
    static constexpr std::string_view kResp =
        "HTTP/1.1 200 OK\r\nContent-Length: 7\r\n\r\ndelayed";
    (void)co_await srv_sock.send(kResp.data(), kResp.size());
    (void)co_await srv_sock.close();
}

galay::kernel::Task<bool> check_zero_timeout_disabled(int cfd)
{
    using galay::async::AsyncTcpSocket;
    using galay::http::HttpReaderSetting;
    using galay::http::HttpSession;
    using galay::http::HttpWriterSetting;

    AsyncTcpSocket client_sock(GHandle{cfd});
    (void)client_sock.option().handle_non_block();
    HttpReaderSetting r_set;
    r_set.set_recv_timeout(0);
    HttpWriterSetting w_set;
    w_set.set_send_timeout(0);
    HttpSession sess(client_sock, 4096, r_set, w_set);
    auto res = co_await sess.get("/delayed");
    (void)co_await client_sock.close();
    co_return res.has_value() && res->has_value() && (*res)->body_str() == "delayed";
}

galay::kernel::Task<bool> check_explicit_zero_timeout_c05()
{
    using namespace std::chrono_literals;
    using galay::async::AsyncTcpSocket;
    using galay::http::HttpReaderSetting;
    using galay::http::HttpSession;
    using galay::http::HttpWriterSetting;
    using galay::http::kRequestTimeOut;

    int fds[2]{-1, -1};
    if (test_socket_pair(fds) != 0) {
        co_return false;
    }
    AsyncTcpSocket client_sock(GHandle{fds[0]});
    (void)client_sock.option().handle_non_block();
    HttpReaderSetting r_set;
    r_set.set_recv_timeout(0);
    HttpWriterSetting w_set;
    w_set.set_send_timeout(0);
    HttpSession sess(client_sock, 4096, r_set, w_set);
    auto res = co_await sess.get("/c05").timeout(0ms);
    ::close(fds[1]);
    (void)co_await client_sock.close();
    co_return !res.has_value() && res.error().code() == kRequestTimeOut;
}

galay::kernel::Task<bool> connect_client_on_scheduler(
    galay::http::HttpClient* client,
    uint16_t port)
{
    auto res = co_await client->connect("http://127.0.0.1:" + std::to_string(port) + "/");
    co_return res.has_value();
}

galay::kernel::Task<void> connect_client_with_promise(
    galay::http::HttpClient* client,
    uint16_t port,
    std::promise<bool>* done)
{
    auto res = co_await client->connect("http://127.0.0.1:" + std::to_string(port) + "/");
    done->set_value(res.has_value());
    co_return;
}

galay::kernel::Task<bool> close_client_on_other_scheduler(galay::http::HttpClient* client)
{
    auto res = co_await client->close();
    co_return res.has_value() && !client->socket().has_value();
}

galay::kernel::Task<void> close_client_with_promise(
    galay::http::HttpClient* client,
    std::promise<bool>* done)
{
    auto res = co_await client->close();
    done->set_value(res.has_value() && !client->socket().has_value());
    co_return;
}

bool verify_cross_scheduler_client_close()
{
    using galay::http::HttpClient;
    using galay::http::HttpClientBuilder;
    using galay::kernel::Runtime;
    using galay::kernel::RuntimeBuilder;

    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd, 8) != 0) {
        ::close(listen_fd);
        return false;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(listen_fd);
        return false;
    }
    const uint16_t port = ntohs(addr.sin_port);

    // Case 1: connect on IO scheduler 0, close on IO scheduler 1 (exercises shared_ptr AsyncWaiter)
    {
        Runtime rt = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
        if (!rt.start().has_value()) {
            ::close(listen_fd);
            return false;
        }
        auto* sched_a = rt.get_io_scheduler(0);
        auto* sched_b = rt.get_io_scheduler(1);
        if (sched_a == nullptr || sched_b == nullptr || sched_a == sched_b) {
            rt.stop();
            ::close(listen_fd);
            return false;
        }

        HttpClient client = HttpClientBuilder().build();
        std::promise<bool> conn_promise;
        auto conn_future = conn_promise.get_future();
        if (!galay::kernel::schedule_task(sched_a, connect_client_with_promise(&client, port, &conn_promise))) {
            rt.stop();
            ::close(listen_fd);
            return false;
        }
        if (!conn_future.get()) {
            rt.stop();
            ::close(listen_fd);
            return false;
        }

        std::promise<bool> close_promise;
        auto close_future = close_promise.get_future();
        if (!galay::kernel::schedule_task(sched_b, close_client_with_promise(&client, &close_promise))) {
            rt.stop();
            ::close(listen_fd);
            return false;
        }
        const bool closed_ok = close_future.get();
        rt.stop();
        if (!closed_ok) {
            ::close(listen_fd);
            return false;
        }
    }

    // Case 2: connect on runtime A, stop runtime A, then close on runtime B
    // (exercises ~CrossSchedulerCloseState fallback notifying shared_ptr AsyncWaiter inline)
    {
        Runtime rt_a = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        Runtime rt_b = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!rt_a.start().has_value() || !rt_b.start().has_value()) {
            rt_a.stop();
            rt_b.stop();
            ::close(listen_fd);
            return false;
        }

        HttpClient client = HttpClientBuilder().build();
        auto connected = rt_a.block_on_io(connect_client_on_scheduler(&client, port));
        rt_a.stop();
        if (!connected || !*connected) {
            rt_b.stop();
            ::close(listen_fd);
            return false;
        }

        auto closed = rt_b.block_on_io(close_client_on_other_scheduler(&client));
        rt_b.stop();
        if (!closed || !*closed) {
            ::close(listen_fd);
            return false;
        }
    }

    ::close(listen_fd);
    return true;
}

bool verify_get_session_catches_allocation_failure()
{
    using galay::async::AsyncTcpSocket;
    using galay::http::HttpClient;
    using galay::http::kInternalError;

    int fds[2]{-1, -1};
    if (test_socket_pair(fds) != 0) {
        return false;
    }

    HttpClient client(AsyncTcpSocket(GHandle{fds[0]}));
    auto failed = client.get_session(std::numeric_limits<size_t>::max());
    if (failed.has_value() || failed.error().code() != kInternalError) {
        ::close(fds[1]);
        return false;
    }

    auto ok = client.get_session(4096);
    ::close(fds[1]);
    return ok.has_value() && ok.value() != nullptr;
}

} // namespace

int main()
{
    using galay::async::AsyncTcpSocket;
    using galay::http::HttpSession;
    using galay::http::detail::HttpSessionState;
    using galay::kernel::IPType;

    AsyncTcpSocket socket(IPType::IPV4);
    HttpSession session(socket);

    std::string raw_request =
        "POST /v3/kv/put HTTP/1.1\r\n"
        "Host: 127.0.0.1:2379\r\n"
        "Accept: application/json\r\n"
        "Connection: keep-alive\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 13\r\n"
        "\r\n"
        "{\"k\":\"v\"}";

    HttpSessionState<AsyncTcpSocket> state(session, std::move(raw_request));

    if (state.send_remaining() == 0) {
        std::cerr << "[T78] serialized request should expose pending bytes\n";
        return 1;
    }
    if (std::string(state.send_buffer(), state.send_remaining()).find("POST /v3/kv/put HTTP/1.1\r\n") != 0) {
        std::cerr << "[T78] serialized request should be preserved verbatim\n";
        return 1;
    }
    if (state.send_completed()) {
        std::cerr << "[T78] serialized request should not start completed\n";
        return 1;
    }

    state.on_bytes_sent(state.send_remaining());
    if (!state.send_completed()) {
        std::cerr << "[T78] serialized request should finish after all bytes are sent\n";
        return 1;
    }

    // R1-26: HttpSessionImpl honors configured reader/writer timeouts (> 0), disables <= 0, and preserves C-05 .timeout(<= 0)
    {
        using galay::kernel::Runtime;
        using galay::kernel::RuntimeBuilder;

        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!rt.start().has_value()) {
            std::cerr << "[T78] runtime start failed\n";
            return 1;
        }

        auto moved = rt.block_on_io(read_moved_session());
        if (!moved || !*moved) {
            rt.stop();
            std::cerr << "moved session did not consume its own buffered response\n";
            return 1;
        }

        // 1) Configured recv_timeout (30ms) fires automatically without explicit .timeout(...)
        auto cfg_timeout_ok = rt.block_on_io(check_configured_recv_timeout());

        // 2) Configured recv_timeout == 0 && send_timeout == 0 is disabled (waits cleanly for delayed response),
        //    while explicit .timeout(0ms) still expires immediately per C-05.
        int delay_fds[2]{-1, -1};
        if (test_socket_pair(delay_fds) != 0) {
            rt.stop();
            std::cerr << "[T78] socketpair failed\n";
            return 1;
        }
        auto server_join = rt.spawn_io(run_delayed_http_server(delay_fds[1]));

        auto zero_disabled_ok = rt.block_on_io(check_zero_timeout_disabled(delay_fds[0]));
        if (server_join) {
            (void)server_join->join();
        }

        auto explicit_c05_ok = rt.block_on_io(check_explicit_zero_timeout_c05());

        rt.stop();
        if (!cfg_timeout_ok || !*cfg_timeout_ok ||
            !zero_disabled_ok || !*zero_disabled_ok ||
            !explicit_c05_ok || !*explicit_c05_ok) {
            std::cerr << "[T78] R1-26 HttpSession configured/C-05 timeout checks failed\n";
            return 1;
        }
    }

    if (!verify_cross_scheduler_client_close()) {
        std::cerr << "[T78] HTTP-003 cross-scheduler client.close() check failed\n";
        return 1;
    }

    if (!verify_get_session_catches_allocation_failure()) {
        std::cerr << "[T78] HTTP-R2-004 get_session allocation failure handling check failed\n";
        return 1;
    }

    std::cout << "T78-HttpSessionSerializedRequest PASS\n";
    return 0;
}
