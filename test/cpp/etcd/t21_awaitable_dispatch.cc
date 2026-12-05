#include <galay/cpp/galay-etcd/async/client.h>
#include <galay/cpp/galay-etcd/base/etcd_internal.h>
#include <galay/cpp/galay-etcd/details/awaitable.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace galay::etcd;

template<typename Awaitable>
bool check_disconnected(Awaitable awaitable, const char* operation) {
    if (!awaitable.await_ready()) {
        std::cerr << operation << " must complete synchronously without a connection\n";
        return false;
    }
    if (awaitable.await_resume().has_value()) {
        std::cerr << operation << " must report a disconnected error\n";
        return false;
    }
    return true;
}

namespace {

std::string read_http_request_once(int fd) {
    std::string req;
    char buf[4096];
    size_t expected_len = 0;
    size_t header_end = std::string::npos;
    while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        req.append(buf, static_cast<size_t>(n));
        if (header_end == std::string::npos) {
            header_end = req.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                const auto cl_pos = req.find("Content-Length: ");
                if (cl_pos != std::string::npos && cl_pos < header_end) {
                    const auto cl_end = req.find("\r\n", cl_pos);
                    const size_t body_len = static_cast<size_t>(
                        std::stoull(req.substr(cl_pos + 16, cl_end - (cl_pos + 16))));
                    expected_len = header_end + 4 + body_len;
                } else {
                    expected_len = header_end + 4;
                }
            }
        }
        if (header_end != std::string::npos && req.size() >= expected_len) {
            break;
        }
    }
    return req;
}

bool test_revoke_and_watch_resume_loopback() {
    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) return false;
    int opt = 1;
    (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd, 4) != 0) {
        ::close(listen_fd);
        return false;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(listen_fd);
        return false;
    }
    const uint16_t port = ntohs(addr.sin_port);

    std::string revoke_req;
    std::string watch_req_1;
    std::string watch_req_2;
    const std::string key_b64 = internal::encode_base64("/svc/a");
    const std::string val1_b64 = internal::encode_base64("v1");
    const std::string val2_b64 = internal::encode_base64("v2");

    std::thread server_thread([&] {
        // Conn 1: POST /v3/lease/revoke
        int fd1 = ::accept(listen_fd, nullptr, nullptr);
        if (fd1 >= 0) {
            revoke_req = read_http_request_once(fd1);
            const std::string body = "{}";
            const std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            (void)::send(fd1, resp.data(), resp.size(), 0);
            ::close(fd1);
        }

        // Conn 2: First watch connection -> deliver revision 15 and disconnect.
        int fd2 = ::accept(listen_fd, nullptr, nullptr);
        if (fd2 >= 0) {
            watch_req_1 = read_http_request_once(fd2);
            const std::string body =
                "{\"result\":{\"header\":{\"revision\":\"15\"},\"watch_id\":\"1\",\"events\":[{\"type\":\"PUT\",\"kv\":{\"key\":\"" +
                key_b64 + "\",\"value\":\"" + val1_b64 + "\",\"mod_revision\":\"15\"}}]}}\n";
            const std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            (void)::send(fd2, resp.data(), resp.size(), 0);
            ::close(fd2);
        }

        // Conn 3: Reconnected watch -> expect start_revision 16, deliver revision 16.
        int fd3 = ::accept(listen_fd, nullptr, nullptr);
        if (fd3 >= 0) {
            watch_req_2 = read_http_request_once(fd3);
            const std::string body =
                "{\"result\":{\"header\":{\"revision\":\"16\"},\"watch_id\":\"1\",\"events\":[{\"type\":\"PUT\",\"kv\":{\"key\":\"" +
                key_b64 + "\",\"value\":\"" + val2_b64 + "\",\"mod_revision\":\"16\"}}]}}\n";
            const std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            (void)::send(fd3, resp.data(), resp.size(), 0);
            ::close(fd3);
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    if (!runtime.start()) {
        ::close(listen_fd);
        server_thread.join();
        return false;
    }

    std::atomic<int> received_events{0};
    std::atomic<int64_t> last_rev{0};
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io([&]() -> galay::kernel::Task<bool> {
        auto client = AsyncEtcdClientBuilder()
            .scheduler(scheduler)
            .endpoint("http://127.0.0.1:" + std::to_string(port))
            .request_timeout(std::chrono::seconds(2))
            .build();
        auto connected = co_await client.connect();
        if (!connected || !*connected) {
            co_return false;
        }
        auto revoked = co_await client.revoke_lease(42);
        if (!revoked || !*revoked) {
            (void)co_await client.close();
            co_return false;
        }

        EtcdWatchOptions opts;
        opts.prefix = true;
        opts.start_revision = 10;
        opts.prev_kv = true;
        opts.auto_reconnect = true;
        opts.reconnect_backoff = std::chrono::milliseconds(15);
        galay::kernel::AsyncWaiter<void> done_waiter;
        auto watching = client.watch("/svc/", opts, [&](EtcdWatchResponse resp) {
            if (!resp.events.empty()) {
                last_rev.store(resp.header_revision, std::memory_order_release);
                if (received_events.fetch_add(static_cast<int>(resp.events.size()),
                                              std::memory_order_acq_rel) +
                        static_cast<int>(resp.events.size()) >= 2) {
                    (void)done_waiter.notify();
                }
            }
        });
        if (!watching || !*watching) {
            (void)co_await client.close();
            co_return false;
        }

        auto waited = co_await done_waiter.wait().timeout(std::chrono::seconds(2));
        (void)waited;
        (void)co_await client.close();
        co_return received_events.load(std::memory_order_acquire) >= 2 &&
                  last_rev.load(std::memory_order_acquire) == 16;
    }());

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    (void)::shutdown(listen_fd, SHUT_RDWR);
    ::close(listen_fd);
    server_thread.join();

    if (!client_ok) {
        std::cerr << "etcd revoke_lease / watch reconnect loopback failed\n";
        return false;
    }
    if (revoke_req.find("POST /v3/lease/revoke HTTP/1.1") == std::string::npos ||
        revoke_req.find("\"ID\":\"42\"") == std::string::npos) {
        std::cerr << "etcd revoke_lease wire request mismatch\n";
        return false;
    }
    if (watch_req_1.find("\"range_end\"") == std::string::npos ||
        watch_req_1.find("\"start_revision\":\"10\"") == std::string::npos ||
        watch_req_1.find("\"prev_kv\":true") == std::string::npos) {
        std::cerr << "etcd initial prefix watch wire request mismatch\n";
        return false;
    }
    if (watch_req_2.find("\"start_revision\":\"16\"") == std::string::npos ||
        watch_req_2.find("\"range_end\"") == std::string::npos) {
        std::cerr << "etcd resumed watch did not advance start_revision to 16: " << watch_req_2 << "\n";
        return false;
    }
    return true;
}

} // namespace

int main() {
    auto client = AsyncEtcdClientBuilder().build();
    bool ok = check_disconnected(client.put("key", "value"), "put");
    ok = check_disconnected(client.get("key"), "get") && ok;
    ok = check_disconnected(client.del("key"), "delete") && ok;
    ok = check_disconnected(client.grant_lease(10), "grant lease") && ok;
    ok = check_disconnected(client.keep_alive_once(1), "keep alive") && ok;
    ok = check_disconnected(client.revoke_lease(1), "revoke lease") && ok;
    std::vector<PipelineOp> operations;
    operations.push_back(PipelineOp::put("key", "value"));
    ok = check_disconnected(client.pipeline(std::move(operations)),
                            "pipeline") && ok;
    auto close = client.close();
    if (!close.await_ready() || !close.await_resume()) {
        std::cerr << "closing a disconnected client must complete synchronously\n";
        ok = false;
    }
    ok = test_revoke_and_watch_resume_loopback() && ok;
    return ok ? 0 : 1;
}
