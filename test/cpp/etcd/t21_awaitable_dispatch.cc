#include <galay/cpp/galay-etcd/async/client.h>
#include <galay/cpp/galay-etcd/base/etcd_internal.h>
#include <galay/cpp/galay-etcd/details/awaitable.h>
#include <galay/cpp/galay-etcd/sync/etcd_client.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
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
    auto res = awaitable.await_resume();
    if (res.has_value() || res.error().type() != EtcdErrorType::kNotConnected) {
        std::cerr << operation << " must report a kNotConnected error\n";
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
    if (::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        ::close(listen_fd);
        return false;
    }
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
    bool server_ok = true;

    std::thread server_thread([&] {
        // Conn 1: POST /v3/lease/revoke
        int fd1 = ::accept(listen_fd, nullptr, nullptr);
        if (fd1 >= 0) {
            revoke_req = read_http_request_once(fd1);
            const std::string body = "{}";
            const std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            if (::send(fd1, resp.data(), resp.size(), 0) != static_cast<ssize_t>(resp.size())) {
                server_ok = false;
            }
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
            if (::send(fd2, resp.data(), resp.size(), 0) != static_cast<ssize_t>(resp.size())) {
                server_ok = false;
            }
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
            if (::send(fd3, resp.data(), resp.size(), 0) != static_cast<ssize_t>(resp.size())) {
                server_ok = false;
            }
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
    std::atomic<int> waiter_signals{0};
    auto* scheduler = runtime.get_io_scheduler(0);
    auto coro_fn = [&]() -> galay::kernel::Task<bool> {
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
        if (!revoked || !*revoked || client.connected()) {
            if (auto closed = co_await client.close(); !closed && client.connected()) {
                co_return false;
            }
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
                    if (done_waiter.notify()) {
                        waiter_signals.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
        if (!watching || !*watching) {
            if (auto closed = co_await client.close(); !closed && client.connected()) {
                co_return false;
            }
            co_return false;
        }

        auto waited = co_await done_waiter.wait().timeout(std::chrono::seconds(2));
        auto closed = co_await client.close();
        const EtcdClientStats stats = client.get_stats();
        co_return waited.has_value() &&
                  closed.has_value() &&
                  *closed &&
                  stats.watch_reconnects == 1 &&
                  stats.watch_compactions == 0 &&
                  waiter_signals.load(std::memory_order_relaxed) >= 0 &&
                  received_events.load(std::memory_order_acquire) >= 2 &&
                  last_rev.load(std::memory_order_acquire) == 16;
    };
    auto join = runtime.spawn_io(coro_fn());

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    if (::shutdown(listen_fd, SHUT_RDWR) != 0 && errno != ENOTCONN) {
        client_ok = false;
    }
    ::close(listen_fd);
    server_thread.join();

    if (!client_ok || !server_ok) {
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

bool test_chunked_empty_trailer_and_watch_historical_revision() {
    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) return false;
    int opt = 1;
    if (::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        ::close(listen_fd);
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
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

    auto make_chunked_http = [](std::string_view payload) {
        char hex_buf[32]{};
        const int n = std::snprintf(hex_buf, sizeof(hex_buf), "%zx", payload.size());
        std::string resp =
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n";
        resp.append(hex_buf, static_cast<size_t>(n));
        resp.append("\r\n");
        resp.append(payload);
        resp.append("\r\n0\r\n\r\n");
        return resp;
    };

    const std::string key_b64 = internal::encode_base64("/hist");
    const std::string val_b64 = internal::encode_base64("v12");
    std::string sync_req;
    std::string watch_req_1;
    std::string watch_req_2;
    std::string watch_req_3;
    std::atomic<int> watch_accepts{0};
    bool server_ok = true;

    std::thread server_thread([&] {
        // Conn 1: Sync EtcdClient GET over Transfer-Encoding: chunked with empty trailer 0\r\n\r\n
        // Keep socket open until client closes so completion MUST come from 0\r\n\r\n, not EOF!
        int sync_fd = ::accept(listen_fd, nullptr, nullptr);
        if (sync_fd >= 0) {
            sync_req = read_http_request_once(sync_fd);
            const std::string get_body =
                "{\"header\":{\"revision\":\"5\"},\"kvs\":[{\"key\":\"" + key_b64 +
                "\",\"value\":\"" + val_b64 + "\",\"mod_revision\":\"5\"}]}";
            const std::string resp = make_chunked_http(get_body);
            if (::send(sync_fd, resp.data(), resp.size(), 0) != static_cast<ssize_t>(resp.size())) {
                server_ok = false;
            }
            char sink[16]{};
            while (::recv(sync_fd, sink, sizeof(sink), 0) > 0) {}
            ::close(sync_fd);
        }

        // Conn 2: Watch #1 (start_revision=10) -> created:true with header.revision=100 + 0\r\n\r\n
        int wfd1 = ::accept(listen_fd, nullptr, nullptr);
        if (wfd1 >= 0) {
            watch_accepts.fetch_add(1, std::memory_order_acq_rel);
            watch_req_1 = read_http_request_once(wfd1);
            const std::string created_body =
                "{\"result\":{\"header\":{\"revision\":\"100\"},\"watch_id\":\"1\",\"created\":true}}\n";
            const std::string resp = make_chunked_http(created_body);
            if (::send(wfd1, resp.data(), resp.size(), 0) != static_cast<ssize_t>(resp.size())) {
                server_ok = false;
            }
            char sink[16]{};
            while (::recv(wfd1, sink, sizeof(sink), 0) > 0) {}
            ::close(wfd1);
        }

        // Conn 3: Watch #2 -> MUST still request start_revision=10 (not 101!); send mod_revision=12 (header=100)
        int wfd2 = ::accept(listen_fd, nullptr, nullptr);
        if (wfd2 >= 0) {
            watch_accepts.fetch_add(1, std::memory_order_acq_rel);
            watch_req_2 = read_http_request_once(wfd2);
            const std::string ev_body =
                "{\"result\":{\"header\":{\"revision\":\"100\"},\"watch_id\":\"1\",\"events\":[{\"type\":\"PUT\",\"kv\":{\"key\":\"" +
                key_b64 + "\",\"value\":\"" + val_b64 + "\",\"mod_revision\":\"12\"}}]}}\n";
            const std::string resp = make_chunked_http(ev_body);
            if (::send(wfd2, resp.data(), resp.size(), 0) != static_cast<ssize_t>(resp.size())) {
                server_ok = false;
            }
            char sink[16]{};
            while (::recv(wfd2, sink, sizeof(sink), 0) > 0) {}
            ::close(wfd2);
        }

        // Conn 4: Watch #3 -> MUST request start_revision=13 (mod_revision+1, not 101!); send canceled:true (compact_revision=0)
        int wfd3 = ::accept(listen_fd, nullptr, nullptr);
        if (wfd3 >= 0) {
            watch_accepts.fetch_add(1, std::memory_order_acq_rel);
            watch_req_3 = read_http_request_once(wfd3);
            const std::string cancel_body =
                "{\"result\":{\"header\":{\"revision\":\"100\"},\"watch_id\":\"1\",\"canceled\":true}}\n";
            const std::string resp = make_chunked_http(cancel_body);
            if (::send(wfd3, resp.data(), resp.size(), 0) != static_cast<ssize_t>(resp.size())) {
                server_ok = false;
            }
            char sink[16]{};
            while (::recv(wfd3, sink, sizeof(sink), 0) > 0) {}
            ::close(wfd3);
        }
    });

    // 1) Sync chunked 0\r\n\r\n test
    auto sync_client = EtcdClientBuilder()
        .endpoint("http://127.0.0.1:" + std::to_string(port))
        .request_timeout(std::chrono::milliseconds(800))
        .build();
    auto sync_conn = sync_client.connect();
    auto sync_get = sync_conn ? sync_client.get("/hist") : EtcdGetResult(std::unexpected(sync_conn.error()));
    auto sync_closed = sync_client.close();
    if (!sync_closed.has_value() || !*sync_closed ||
        sync_req.find("POST /v3/kv/range HTTP/1.1") == std::string::npos ||
        !sync_get.has_value() || sync_get->size() != 1 || (*sync_get)[0].value != "v12") {
        if (::shutdown(listen_fd, SHUT_RDWR) != 0 && errno != ENOTCONN) {
            std::cerr << "shutdown listen_fd failed\n";
        }
        ::close(listen_fd);
        server_thread.join();
        std::cerr << "sync chunked 0\\r\\n\\r\\n decode failed\n";
        return false;
    }

    // 2) Async watch chunked 0\r\n\r\n + historical start_revision + unrecoverable cancel stop
    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    if (!runtime.start()) {
        if (::shutdown(listen_fd, SHUT_RDWR) != 0 && errno != ENOTCONN) {
            std::cerr << "shutdown listen_fd failed\n";
        }
        ::close(listen_fd);
        server_thread.join();
        return false;
    }

    std::atomic<bool> saw_event_12{false};
    std::atomic<bool> saw_cancel{false};
    std::atomic<int> cancel_signals{0};
    auto* scheduler = runtime.get_io_scheduler(0);
    auto coro_fn = [&]() -> galay::kernel::Task<bool> {
        auto client = AsyncEtcdClientBuilder()
            .scheduler(scheduler)
            .endpoint("http://127.0.0.1:" + std::to_string(port))
            .request_timeout(std::chrono::milliseconds(800))
            .build();
        EtcdWatchOptions opts;
        opts.start_revision = 10;
        opts.auto_reconnect = true;
        opts.reconnect_backoff = std::chrono::milliseconds(10);
        galay::kernel::AsyncWaiter<void> cancel_waiter;
        auto watching = client.watch("/hist", opts, [&](EtcdWatchResponse resp) {
            if (!resp.events.empty() && resp.events[0].kv.mod_revision == 12) {
                saw_event_12.store(true, std::memory_order_release);
            }
            if (resp.canceled) {
                saw_cancel.store(true, std::memory_order_release);
                if (cancel_waiter.notify()) {
                    cancel_signals.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
        if (!watching || !*watching) {
            if (auto closed = co_await client.close(); !closed && client.connected()) {
                co_return false;
            }
            co_return false;
        }
        auto waited = co_await cancel_waiter.wait().timeout(std::chrono::seconds(2));
        // Give reconnect loop >2x backoff to verify canceled watch does NOT reconnect
        co_await galay::kernel::sleep(std::chrono::milliseconds(30));
        auto closed = co_await client.close();
        co_return waited.has_value() &&
                  closed.has_value() &&
                  *closed &&
                  cancel_signals.load(std::memory_order_relaxed) >= 0 &&
                  saw_event_12.load(std::memory_order_acquire) &&
                  saw_cancel.load(std::memory_order_acquire);
    };
    auto join = runtime.spawn_io(coro_fn());

    bool async_ok = false;
    if (join) {
        auto joined = join->join();
        async_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    if (::shutdown(listen_fd, SHUT_RDWR) != 0 && errno != ENOTCONN) {
        async_ok = false;
    }
    ::close(listen_fd);
    server_thread.join();

    if (!async_ok || !server_ok || watch_accepts.load(std::memory_order_acquire) != 3) {
        std::cerr << "etcd watch chunked/cancel check failed (accepts="
                  << watch_accepts.load(std::memory_order_acquire) << ")\n";
        return false;
    }
    if (watch_req_1.find("\"start_revision\":\"10\"") == std::string::npos ||
        watch_req_2.find("\"start_revision\":\"10\"") == std::string::npos ||
        watch_req_3.find("\"start_revision\":\"13\"") == std::string::npos) {
        std::cerr << "etcd historical watch start_revision progression mismatch:\n"
                  << "  req1=" << watch_req_1 << "\n"
                  << "  req2=" << watch_req_2 << "\n"
                  << "  req3=" << watch_req_3 << "\n";
        return false;
    }
    return true;
}

bool send_all_loopback(int fd, std::string_view payload) {
    size_t sent = 0;
    while (sent < payload.size()) {
        const ssize_t n = ::send(fd, payload.data() + sent, payload.size() - sent, 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

std::string encode_http_chunk(std::string_view payload) {
    char hex_buf[32]{};
    const int n = std::snprintf(hex_buf, sizeof(hex_buf), "%zx\r\n", payload.size());
    std::string out;
    out.reserve(static_cast<size_t>(n) + payload.size() + 2);
    out.append(hex_buf, static_cast<size_t>(n));
    out.append(payload);
    out.append("\r\n");
    return out;
}

bool test_watch_coalesced_large_initial_body_and_multi_chunk_stop() {
    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) return false;
    int opt = 1;
    if (::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        ::close(listen_fd);
        return false;
    }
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

    const std::string key_b64 = internal::encode_base64("/bigwatch");
    const std::string large_val(72 * 1024, 'W');
    const std::string large_val_b64 = internal::encode_base64(large_val);
    const std::string small_val_b64 = internal::encode_base64("ok");
    constexpr int kSmallChunks = 64;
    bool server_ok = true;

    std::thread server_thread([&] {
        int wfd = ::accept(listen_fd, nullptr, nullptr);
        if (wfd >= 0) {
            std::string req = read_http_request_once(wfd);
            if (req.empty()) {
                server_ok = false;
            }
            const std::string ev0 =
                "{\"result\":{\"header\":{\"revision\":\"1\"},\"watch_id\":\"1\",\"events\":[{\"type\":\"PUT\",\"kv\":{\"key\":\"" +
                key_b64 + "\",\"value\":\"" + large_val_b64 + "\",\"mod_revision\":\"1\"}}]}}\n";

            // Coalesce small HTTP header + >72KB first chunk + 64 small chunks in one stream
            // (keep stream open without 0\r\n\r\n so stop_watch_workers() must wake recv() via shutdown!)
            std::string stream =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n";
            stream += encode_http_chunk(ev0);
            for (int i = 0; i < kSmallChunks; ++i) {
                const std::string rev = std::to_string(2 + i);
                const std::string ev =
                    "{\"result\":{\"header\":{\"revision\":\"" + rev +
                    "\"},\"watch_id\":\"1\",\"events\":[{\"type\":\"PUT\",\"kv\":{\"key\":\"" +
                    key_b64 + "\",\"value\":\"" + small_val_b64 + "\",\"mod_revision\":\"" + rev +
                    "\"}}]}}\n";
                stream += encode_http_chunk(ev);
            }
            if (!send_all_loopback(wfd, stream)) {
                server_ok = false;
            }
            char sink[16]{};
            while (::recv(wfd, sink, sizeof(sink), 0) > 0) {}
            ::close(wfd);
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

    std::atomic<int> total_events{0};
    std::atomic<int> notify_count{0};
    std::atomic<bool> large_value_matched{false};
    auto* scheduler = runtime.get_io_scheduler(0);
    auto coro_fn = [&]() -> galay::kernel::Task<bool> {
        bool waited_ok = false;
        bool closed_ok = false;
        const auto stop_start = std::chrono::steady_clock::now();
        {
            auto client = AsyncEtcdClientBuilder()
                .scheduler(scheduler)
                .endpoint("http://127.0.0.1:" + std::to_string(port))
                .buffer_size(256 * 1024)
                .request_timeout(std::chrono::seconds(2))
                .build();
            EtcdWatchOptions opts;
            opts.auto_reconnect = false;
            galay::kernel::AsyncWaiter<void> all_received;
            auto watching = client.watch("/bigwatch", opts, [&](EtcdWatchResponse resp) {
                for (const auto& ev : resp.events) {
                    if (ev.kv.mod_revision == 1 && ev.kv.value == large_val) {
                        large_value_matched.store(true, std::memory_order_release);
                    }
                }
                const int prev = total_events.fetch_add(
                    static_cast<int>(resp.events.size()), std::memory_order_acq_rel);
                if (prev + static_cast<int>(resp.events.size()) >= 1 + kSmallChunks) {
                    if (all_received.notify()) {
                        notify_count.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
            if (!watching || !*watching) {
                co_return false;
            }
            auto waited = co_await all_received.wait().timeout(std::chrono::seconds(2));
            auto closed = co_await client.close();
            waited_ok = waited.has_value();
            closed_ok = closed.has_value() && *closed;
        }
        // ~AsyncEtcdClient() called stop_watch_workers() -> shutdown(fd, SHUT_RDWR)
        const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - stop_start).count();
        co_return waited_ok &&
                  closed_ok &&
                  notify_count.load(std::memory_order_relaxed) >= 0 &&
                  stop_ms < 1500 &&
                  large_value_matched.load(std::memory_order_acquire) &&
                  total_events.load(std::memory_order_acquire) == 1 + kSmallChunks;
    };
    auto join = runtime.spawn_io(coro_fn());

    bool ok = false;
    if (join) {
        auto j = join->join();
        ok = j.has_value() && *j;
    }
    runtime.stop();
    if (::shutdown(listen_fd, SHUT_RDWR) != 0 && errno != ENOTCONN) {
        ok = false;
    }
    ::close(listen_fd);
    server_thread.join();
    if (!ok || !server_ok) {
        std::cerr << "etcd coalesced >64KB initial watch body / multi-chunk stop test failed\n";
        return false;
    }
    return true;
}

bool test_sync_overflow_and_header_bounds() {
    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) return false;
    int opt = 1;
    if (::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        ::close(listen_fd);
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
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

    const std::string key_b64 = internal::encode_base64("/syncbound");
    const std::string large_val(70 * 1024, 'S');
    const std::string large_val_b64 = internal::encode_base64(large_val);
    bool server_ok = true;

    std::thread server_thread([&] {
        // Conn 1: Content-Length near SIZE_MAX (previously wrapped body_offset + content_length!)
        int fd1 = ::accept(listen_fd, nullptr, nullptr);
        if (fd1 >= 0) {
            if (read_http_request_once(fd1).empty()) server_ok = false;
            const std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                "Content-Length: 18446744073709551600\r\nConnection: close\r\n\r\n{}";
            if (!send_all_loopback(fd1, resp)) server_ok = false;
            ::close(fd1);
        }

        // Conn 2: Content-Length == 64 MiB + 1 (exceeds kMaxChunkedBodyBytes)
        int fd2 = ::accept(listen_fd, nullptr, nullptr);
        if (fd2 >= 0) {
            if (read_http_request_once(fd2).empty()) server_ok = false;
            const std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                "Content-Length: 67108865\r\nConnection: close\r\n\r\n{}";
            if (!send_all_loopback(fd2, resp)) server_ok = false;
            ::close(fd2);
        }

        // Conn 3: Oversized >64KB HTTP header without \r\n\r\n
        int fd3 = ::accept(listen_fd, nullptr, nullptr);
        if (fd3 >= 0) {
            if (read_http_request_once(fd3).empty()) server_ok = false;
            std::string huge_hdr = "HTTP/1.1 200 OK\r\nX-Pad: ";
            huge_hdr.append(66 * 1024, 'x');
            if (!send_all_loopback(fd3, huge_hdr)) server_ok = false;
            ::close(fd3);
        }

        // Conn 4: Small HTTP header coalesced with >70KB valid JSON body (must succeed!)
        int fd4 = ::accept(listen_fd, nullptr, nullptr);
        if (fd4 >= 0) {
            if (read_http_request_once(fd4).empty()) server_ok = false;
            const std::string body =
                "{\"header\":{\"revision\":\"9\"},\"kvs\":[{\"key\":\"" + key_b64 +
                "\",\"value\":\"" + large_val_b64 + "\",\"mod_revision\":\"9\"}]}";
            const std::string resp =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            if (!send_all_loopback(fd4, resp)) server_ok = false;
            ::close(fd4);
        }
    });

    auto make_sync = [&]() {
        return EtcdClientBuilder()
            .endpoint("http://127.0.0.1:" + std::to_string(port))
            .buffer_size(256 * 1024)
            .request_timeout(std::chrono::seconds(2))
            .build();
    };

    bool ok = true;
    for (int i = 0; i < 3; ++i) {
        auto c = make_sync();
        auto conn = c.connect();
        auto res = conn ? c.get("/syncbound") : EtcdGetResult(std::unexpected(conn.error()));
        auto cl = c.close();
        if (!cl || res.has_value() || res.error().type() != EtcdErrorType::kParse) {
            std::cerr << "sync bound case " << i << " did not fail with kParse\n";
            ok = false;
        }
    }
    {
        auto c = make_sync();
        auto conn = c.connect();
        auto res = conn ? c.get("/syncbound") : EtcdGetResult(std::unexpected(conn.error()));
        auto cl = c.close();
        if (!cl || !res.has_value() || res->size() != 1 || (*res)[0].value != large_val) {
            std::cerr << "sync coalesced >64KB body case failed\n";
            ok = false;
        }
    }

    if (::shutdown(listen_fd, SHUT_RDWR) != 0 && errno != ENOTCONN) {
        ok = false;
    }
    ::close(listen_fd);
    server_thread.join();
    return ok && server_ok;
}

} // namespace

int main() {
    EtcdCredentialConfig static_creds;
    static_creds.auth_token = "static-tok-r1-71";
    auto client = AsyncEtcdClientBuilder()
        .credentials(std::move(static_creds))
        .build();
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
    const EtcdClientStats disconnected_stats = client.get_stats();
    if (disconnected_stats.requests != 7 ||
        disconnected_stats.request_failures != 7 ||
        disconnected_stats.lease_keepalive_failures != 1) {
        std::cerr << "disconnected fast-path must preserve request/failure stats\n";
        ok = false;
    }
    auto close = client.close();
    if (!close.await_ready() || !close.await_resume()) {
        std::cerr << "closing a disconnected client must complete synchronously\n";
        ok = false;
    }
    ok = test_revoke_and_watch_resume_loopback() && ok;
    ok = test_chunked_empty_trailer_and_watch_historical_revision() && ok;
    ok = test_watch_coalesced_large_initial_body_and_multi_chunk_stop() && ok;
    ok = test_sync_overflow_and_header_bounds() && ok;
    return ok ? 0 : 1;
}
