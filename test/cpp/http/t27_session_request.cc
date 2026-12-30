#include "../common/test_socket.h"
#include <chrono>
#include <iostream>
#include <string>

#include <galay/cpp/galay-http/kernel/http_session.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

static galay::kernel::Task<bool> read_moved_session()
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
        using namespace std::chrono_literals;
        using galay::http::HttpReaderSetting;
        using galay::http::HttpWriterSetting;
        using galay::http::kRequestTimeOut;
        using ::GHandle;
        using galay::kernel::Runtime;
        using galay::kernel::RuntimeBuilder;
        using galay::kernel::Task;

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
        auto cfg_timeout_ok = rt.block_on_io([]() -> Task<bool> {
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
        }());

        // 2) Configured recv_timeout == 0 && send_timeout == 0 is disabled (waits cleanly for delayed response),
        //    while explicit .timeout(0ms) still expires immediately per C-05.
        int delay_fds[2]{-1, -1};
        if (test_socket_pair(delay_fds) != 0) {
            rt.stop();
            std::cerr << "[T78] socketpair failed\n";
            return 1;
        }
        auto server_join = rt.spawn_io([](int peer_fd) -> Task<void> {
            AsyncTcpSocket srv_sock(GHandle{peer_fd});
            (void)srv_sock.option().handle_non_block();
            char req_buf[512];
            (void)co_await srv_sock.recv(req_buf, sizeof(req_buf));
            co_await galay::kernel::sleep(45ms);
            static constexpr std::string_view kResp =
                "HTTP/1.1 200 OK\r\nContent-Length: 7\r\n\r\ndelayed";
            (void)co_await srv_sock.send(kResp.data(), kResp.size());
            (void)co_await srv_sock.close();
        }(delay_fds[1]));

        auto zero_disabled_ok = rt.block_on_io([](int cfd) -> Task<bool> {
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
        }(delay_fds[0]));
        if (server_join) {
            (void)server_join->join();
        }

        auto explicit_c05_ok = rt.block_on_io([]() -> Task<bool> {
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
        }());

        rt.stop();
        if (!cfg_timeout_ok || !*cfg_timeout_ok ||
            !zero_disabled_ok || !*zero_disabled_ok ||
            !explicit_c05_ok || !*explicit_c05_ok) {
            std::cerr << "[T78] R1-26 HttpSession configured/C-05 timeout checks failed\n";
            return 1;
        }
    }

    std::cout << "T78-HttpSessionSerializedRequest PASS\n";
    return 0;
}
