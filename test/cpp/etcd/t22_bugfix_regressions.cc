#include <galay/cpp/galay-etcd/async/client.h>
#include <galay/cpp/galay-etcd/base/etcd_internal.h>
#include <galay/cpp/galay-etcd/cluster/etcd_cluster_client.h>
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
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace galay::etcd;

namespace {

bool send_all_bytes(int fd, std::string_view data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

std::optional<std::string> read_http_request_message(int fd, int timeout_ms = 2000)
{
    std::string req;
    char buf[4096];
    size_t expected_len = 0;
    size_t header_end = std::string::npos;

    while (true) {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::nullopt;
        }
        if (pr == 0) {
            return std::nullopt;
        }

        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::nullopt;
        }
        if (n == 0) {
            return std::nullopt;
        }
        req.append(buf, static_cast<size_t>(n));
        if (header_end == std::string::npos) {
            header_end = req.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                const size_t cl_pos = req.find("Content-Length: ");
                if (cl_pos != std::string::npos && cl_pos < header_end) {
                    const size_t cl_end = req.find("\r\n", cl_pos);
                    size_t body_len = 0;
                    const std::string_view digits(
                        req.data() + cl_pos + 16,
                        cl_end - (cl_pos + 16));
                    for (const char ch : digits) {
                        if (ch < '0' || ch > '9') {
                            return std::nullopt;
                        }
                        body_len = body_len * 10 + static_cast<size_t>(ch - '0');
                    }
                    expected_len = header_end + 4 + body_len;
                } else {
                    expected_len = header_end + 4;
                }
            }
        }
        if (header_end != std::string::npos && req.size() >= expected_len) {
            if (req.size() > expected_len) {
                req.resize(expected_len);
            }
            return req;
        }
    }
}

std::string build_http_json_response(
    int status_code,
    std::string_view reason,
    std::string_view body,
    bool keep_alive = true)
{
    std::string resp = "HTTP/1.1 " + std::to_string(status_code) + " " + std::string(reason) +
        "\r\nContent-Type: application/json\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\nConnection: " +
        (keep_alive ? "keep-alive" : "close") + "\r\n\r\n";
    resp.append(body);
    return resp;
}

std::string encode_chunk(std::string_view payload)
{
    char hex_buf[32]{};
    const int n = std::snprintf(hex_buf, sizeof(hex_buf), "%zx\r\n", payload.size());
    std::string out;
    out.append(hex_buf, static_cast<size_t>(n));
    out.append(payload);
    out.append("\r\n");
    return out;
}

bool create_loopback_listener(int& out_fd, uint16_t& out_port)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    int opt = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        ::close(fd);
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd, 8) != 0) {
        ::close(fd);
        return false;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return false;
    }
    out_fd = fd;
    out_port = ntohs(addr.sin_port);
    return true;
}

bool allocate_closed_loopback_port(uint16_t& out_port)
{
    int fd = -1;
    if (!create_loopback_listener(fd, out_port)) {
        return false;
    }
    ::close(fd);
    return true;
}

galay::kernel::Task<void> make_aborted_drain_coroutine(
    AsyncEtcdClient::DrainToken token,
    bool* body_entered)
{
    (void)token;
    if (body_entered != nullptr) {
        *body_entered = true;
    }
    co_return;
}

bool test_lease_keep_alive_expiry_and_id_validation()
{
    const auto ok_stream = internal::parse_lease_keep_alive_response_id(
        R"({"result":{"header":{"revision":"9"},"ID":"77","TTL":"12"}})" "\n",
        77);
    if (!ok_stream.has_value() || *ok_stream != 77) {
        std::cerr << "valid streaming keepalive response must succeed\n";
        return false;
    }

    const auto ok_flat = internal::parse_lease_keep_alive_response_id(
        R"({"ID":"77","TTL":5})",
        77);
    if (!ok_flat.has_value() || *ok_flat != 77) {
        std::cerr << "valid flat keepalive response must succeed\n";
        return false;
    }

    const auto zero_ttl = internal::parse_lease_keep_alive_response_id(
        R"({"result":{"header":{"revision":"9"},"ID":"77","TTL":"0"}})",
        77);
    if (zero_ttl.has_value() ||
        zero_ttl.error().type() != EtcdErrorCode::kServer ||
        zero_ttl.error().message().find("lease expired or not found") == std::string::npos) {
        std::cerr << "zero TTL keepalive response must report kServer lease expired\n";
        return false;
    }

    const auto neg_ttl = internal::parse_lease_keep_alive_response_id(
        R"({"result":{"ID":"77","TTL":-1}})",
        77);
    if (neg_ttl.has_value() || neg_ttl.error().type() != EtcdErrorCode::kServer) {
        std::cerr << "negative TTL keepalive response must report kServer\n";
        return false;
    }

    const auto missing_ttl = internal::parse_lease_keep_alive_response_id(
        R"({"result":{"header":{"revision":"9"},"ID":"77"}})",
        77);
    if (missing_ttl.has_value() ||
        missing_ttl.error().type() != EtcdErrorCode::kServer ||
        missing_ttl.error().message().find("lease expired or not found") == std::string::npos) {
        std::cerr << "missing TTL keepalive response must report kServer lease expired\n";
        return false;
    }

    const auto mismatched_id = internal::parse_lease_keep_alive_response_id(
        R"({"result":{"ID":"99","TTL":"12"}})",
        77);
    if (mismatched_id.has_value() || mismatched_id.error().type() != EtcdErrorCode::kParse) {
        std::cerr << "mismatched ID keepalive response must report kParse\n";
        return false;
    }

    return true;
}

bool verify_serialized_http_body(std::string_view wire, std::string_view expected_body)
{
    const size_t header_end = wire.find("\r\n\r\n");
    if (header_end == std::string::npos) {
        return false;
    }
    const std::string expected_cl =
        "Content-Length: " + std::to_string(expected_body.size()) + "\r\n";
    if (wire.substr(0, header_end + 2).find(expected_cl) == std::string_view::npos) {
        return false;
    }
    return wire.substr(header_end + 4) == expected_body;
}

bool test_single_buffer_serializers_and_auth_header()
{
    std::string wire;
    auto put_res = internal::serialize_put_http_request(
        wire, "/v3", "127.0.0.1:2379", true, "tok-123", "/svc/node", "payload", 88);
    auto put_body = internal::build_put_request_body("/svc/node", "payload", 88);
    if (!put_res.has_value() || !put_body.has_value()) {
        std::cerr << "serialize_put_http_request failed\n";
        return false;
    }
    if (wire.find("POST /v3/kv/put HTTP/1.1\r\n") != 0 ||
        wire.find("Authorization: tok-123\r\n") == std::string::npos ||
        !verify_serialized_http_body(wire, *put_body)) {
        std::cerr << "serialized put HTTP frame mismatch: " << wire << "\n";
        return false;
    }

    const std::string all_ff_key(1, '\xFF');
    auto get_res = internal::serialize_get_http_request(
        wire, "/v3", "127.0.0.1:2379", true, "", all_ff_key, true, 5);
    auto get_body = internal::build_get_request_body(all_ff_key, true, 5);
    if (!get_res.has_value() || !get_body.has_value() ||
        wire.find("Authorization:") != std::string::npos ||
        wire.find("\"range_end\":\"AA==\"") == std::string::npos ||
        !verify_serialized_http_body(wire, *get_body)) {
        std::cerr << "serialized prefix get (0xFF) HTTP frame mismatch\n";
        return false;
    }

    auto del_res = internal::serialize_delete_http_request(
        wire, "/v3", "127.0.0.1:2379", false, "tok-del", "/svc/", true);
    auto del_body = internal::build_delete_request_body("/svc/", true);
    if (!del_res.has_value() || !del_body.has_value() ||
        wire.find("Connection: close\r\n") == std::string::npos ||
        !verify_serialized_http_body(wire, *del_body)) {
        std::cerr << "serialized delete HTTP frame mismatch\n";
        return false;
    }

    auto grant_res = internal::serialize_lease_grant_http_request(
        wire, "/v3", "127.0.0.1:2379", true, "tok-lease", 30);
    auto grant_body = internal::build_lease_grant_request_body(30);
    if (!grant_res.has_value() || !grant_body.has_value() ||
        !verify_serialized_http_body(wire, *grant_body)) {
        std::cerr << "serialized lease grant HTTP frame mismatch\n";
        return false;
    }

    auto keep_res = internal::serialize_lease_id_http_request(
        wire, "/v3", "lease/keepalive", "127.0.0.1:2379", true, "tok-lease", 99);
    auto keep_body = internal::build_lease_keep_alive_request_body(99);
    if (!keep_res.has_value() || !keep_body.has_value() ||
        !verify_serialized_http_body(wire, *keep_body)) {
        std::cerr << "serialized lease keepalive HTTP frame mismatch\n";
        return false;
    }

    EtcdWatchOptions watch_opts;
    watch_opts.prefix = true;
    watch_opts.start_revision = 42;
    watch_opts.prev_kv = true;
    watch_opts.progress_notify = true;
    auto watch_res = internal::serialize_watch_http_request(
        wire, "/v3", "127.0.0.1:2379", true, "tok-watch", "/svc/", watch_opts);
    auto watch_body = internal::build_watch_request_body("/svc/", watch_opts);
    if (!watch_res.has_value() || !watch_body.has_value() ||
        !verify_serialized_http_body(wire, *watch_body)) {
        std::cerr << "serialized watch HTTP frame mismatch\n";
        return false;
    }

    std::vector<PipelineOp> ops;
    ops.reserve(3);
    ops.push_back(PipelineOp::put("/a", "1", 10));
    ops.push_back(PipelineOp::get("/a", true, 3));
    ops.push_back(PipelineOp::del("/b", false));
    auto txn_res = internal::serialize_txn_http_request(
        wire, "/v3", "127.0.0.1:2379", true, "tok-txn", ops);
    auto txn_body = internal::build_txn_body(ops);
    if (!txn_res.has_value() || !txn_body.has_value() ||
        !verify_serialized_http_body(wire, *txn_body)) {
        std::cerr << "serialized txn HTTP frame mismatch\n";
        return false;
    }

    EtcdCredentialConfig creds;
    creds.username = "root";
    creds.password = "super-secret-pass";
    creds.auth_token = "super-secret-token";
    const std::string summary = creds.redacted_string();
    if (summary.find("super-secret-pass") != std::string::npos ||
        summary.find("super-secret-token") != std::string::npos ||
        summary.find("<redacted>") == std::string::npos) {
        std::cerr << "EtcdCredentialConfig::summary() failed to redact secrets\n";
        return false;
    }

    return true;
}

void serve_auth_and_refresh_sequence(
    int listen_fd,
    std::atomic<int>& auth_calls,
    std::atomic<int>& put_401_calls,
    std::atomic<int>& put_ok_calls)
{
    int client_fd = -1;
    auto accept_next = [&]() -> bool {
        if (client_fd >= 0) {
            return true;
        }
        pollfd pfd{};
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        while (true) {
            const int pr = ::poll(&pfd, 1, 3000);
            if (pr < 0 && errno == EINTR) {
                continue;
            }
            if (pr <= 0) {
                return false;
            }
            break;
        }
        client_fd = ::accept(listen_fd, nullptr, nullptr);
        return client_fd >= 0;
    };

    for (int step = 0; step < 4; ++step) {
        if (!accept_next()) {
            break;
        }
        auto req_opt = read_http_request_message(client_fd, 2500);
        if (!req_opt.has_value()) {
            ::close(client_fd);
            client_fd = -1;
            if (!accept_next()) {
                break;
            }
            req_opt = read_http_request_message(client_fd, 2500);
            if (!req_opt.has_value()) {
                break;
            }
        }
        const std::string& req = *req_opt;
        if (req.find("POST /v3/auth/authenticate ") == 0) {
            const int idx = auth_calls.fetch_add(1, std::memory_order_acq_rel) + 1;
            const std::string token = (idx == 1) ? "tok-v1" : "tok-v2";
            const std::string resp = build_http_json_response(
                200, "OK", "{\"token\":\"" + token + "\"}", true);
            if (!send_all_bytes(client_fd, resp)) {
                ::close(client_fd);
                client_fd = -1;
            }
        } else if (req.find("POST /v3/kv/put ") == 0) {
            if (req.find("Authorization: tok-v1\r\n") != std::string::npos) {
                put_401_calls.fetch_add(1, std::memory_order_acq_rel);
                const std::string resp = build_http_json_response(
                    401,
                    "Unauthorized",
                    R"({"error":"etcdserver: invalid auth token","code":16})",
                    true);
                if (!send_all_bytes(client_fd, resp)) {
                    ::close(client_fd);
                    client_fd = -1;
                }
            } else if (req.find("Authorization: tok-v2\r\n") != std::string::npos) {
                put_ok_calls.fetch_add(1, std::memory_order_acq_rel);
                const std::string resp = build_http_json_response(
                    200, "OK", R"({"header":{"revision":"5"}})", true);
                (void)send_all_bytes(client_fd, resp);
                break;
            } else {
                const std::string resp = build_http_json_response(
                    401,
                    "Unauthorized",
                    R"({"error":"etcdserver: auth token is not provided","code":16})",
                    false);
                (void)send_all_bytes(client_fd, resp);
                ::close(client_fd);
                client_fd = -1;
            }
        }
    }

    if (client_fd >= 0) {
        ::close(client_fd);
    }
}

bool test_sync_and_async_auth_and_401_refresh()
{
    // 1. Sync EtcdClient: /v3/auth/authenticate + 401 token refresh
    {
        int listen_fd = -1;
        uint16_t port = 0;
        if (!create_loopback_listener(listen_fd, port)) {
            return false;
        }
        std::atomic<int> auth_calls{0};
        std::atomic<int> put_401_calls{0};
        std::atomic<int> put_ok_calls{0};

        std::thread server_thread([&] {
            serve_auth_and_refresh_sequence(listen_fd, auth_calls, put_401_calls, put_ok_calls);
        });

        EtcdConfig cfg;
        cfg.endpoint = "http://127.0.0.1:" + std::to_string(port);
        cfg.request_timeout = std::chrono::seconds(2);
        cfg.credentials.username = "root";
        cfg.credentials.password = "secret";

        EtcdClient client(cfg);
        const auto connected = client.connect();
        const auto put_res = connected.has_value()
            ? client.put("/auth/key", "val")
            : EtcdBoolResult(std::unexpected(connected.error()));
        const EtcdClientStats stats = client.get_stats();
        (void)client.close();

        (void)::shutdown(listen_fd, SHUT_RDWR);
        ::close(listen_fd);
        server_thread.join();

        if (!connected.has_value() || !put_res.has_value() ||
            auth_calls.load(std::memory_order_acquire) != 2 ||
            put_401_calls.load(std::memory_order_acquire) != 1 ||
            put_ok_calls.load(std::memory_order_acquire) != 1 ||
            stats.auth_refreshes != 1) {
            std::cerr << "sync EtcdClient auth + 401 refresh failed\n";
            return false;
        }
    }

    // 2. Async AsyncEtcdClient: /v3/auth/authenticate + 401 token refresh
    {
        int listen_fd = -1;
        uint16_t port = 0;
        if (!create_loopback_listener(listen_fd, port)) {
            return false;
        }
        std::atomic<int> auth_calls{0};
        std::atomic<int> put_401_calls{0};
        std::atomic<int> put_ok_calls{0};

        std::thread server_thread([&] {
            serve_auth_and_refresh_sequence(listen_fd, auth_calls, put_401_calls, put_ok_calls);
        });

        galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        if (!runtime.start()) {
            (void)::shutdown(listen_fd, SHUT_RDWR);
            ::close(listen_fd);
            server_thread.join();
            return false;
        }

        auto* scheduler = runtime.get_io_scheduler(0);
        auto run_coro = [&]() -> galay::kernel::Task<bool> {
            EtcdCredentialConfig creds;
            creds.username = "root";
            creds.password = "secret";

            auto client = AsyncEtcdClientBuilder()
                .scheduler(scheduler)
                .endpoint("http://127.0.0.1:" + std::to_string(port))
                .request_timeout(std::chrono::seconds(2))
                .credentials(std::move(creds))
                .build();

            auto connected = co_await client.connect();
            if (!connected.has_value() || !*connected) {
                co_return false;
            }
            auto put_res = co_await client.put("/auth/key", "val");
            const EtcdClientStats stats = client.get_stats();
            auto closed = co_await client.close();
            co_return put_res.has_value() &&
                      *put_res &&
                      closed.has_value() &&
                      stats.auth_refreshes == 1;
        };

        bool async_ok = false;
        if (auto join = runtime.spawn_io(run_coro()); join.has_value()) {
            auto res = join->join();
            async_ok = res.has_value() && *res;
        }
        runtime.stop();

        (void)::shutdown(listen_fd, SHUT_RDWR);
        ::close(listen_fd);
        server_thread.join();

        if (!async_ok ||
            auth_calls.load(std::memory_order_acquire) != 2 ||
            put_401_calls.load(std::memory_order_acquire) != 1 ||
            put_ok_calls.load(std::memory_order_acquire) != 1) {
            std::cerr << "async AsyncEtcdClient auth + 401 refresh failed\n";
            return false;
        }
    }

    return true;
}

bool test_watch_midstream_error_envelope_no_spin()
{
    const auto midstream_err = internal::parse_watch_response(
        R"({"error":{"grpc_code":14,"message":"watch stream broken"}})");
    if (midstream_err.has_value()) {
        std::cerr << "midstream watch error envelope must return EtcdError\n";
        return false;
    }

    int listen_fd = -1;
    uint16_t port = 0;
    if (!create_loopback_listener(listen_fd, port)) {
        return false;
    }

    std::atomic<int> accepted_watch_conns{0};
    std::atomic<bool> stop_server{false};
    const std::string key_b64 = internal::encode_base64("/svc/item");
    const std::string val_b64 = internal::encode_base64("ready");

    std::thread server_thread([&] {
        while (!stop_server.load(std::memory_order_acquire)) {
            pollfd pfd{};
            pfd.fd = listen_fd;
            pfd.events = POLLIN;
            const int pr = ::poll(&pfd, 1, 50);
            if (pr <= 0) {
                continue;
            }
            const int fd = ::accept(listen_fd, nullptr, nullptr);
            if (fd < 0) {
                break;
            }
            const int conn_num = accepted_watch_conns.fetch_add(1, std::memory_order_acq_rel) + 1;
            auto req = read_http_request_message(fd, 1000);
            if (req.has_value() && conn_num == 1) {
                const std::string headers =
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n";
                const std::string line1 =
                    R"({"result":{"header":{"revision":"20"},"created":true}})" "\n"
                    R"({"result":{"header":{"revision":"21"},"events":[{"type":"PUT","kv":{"key":")" +
                    key_b64 + R"(","value":")" + val_b64 + R"("}}]}})" "\n";
                const std::string line2 =
                    R"({"error":{"grpc_code":14,"message":"watch stream broken"}})" "\n";
                std::string wire = headers + encode_chunk(line1) + encode_chunk(line2) + "0\r\n\r\n";
                (void)send_all_bytes(fd, wire);
            }
            ::close(fd);
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    if (!runtime.start()) {
        stop_server.store(true, std::memory_order_release);
        (void)::shutdown(listen_fd, SHUT_RDWR);
        ::close(listen_fd);
        server_thread.join();
        return false;
    }

    std::atomic<int> put_events{0};
    std::atomic<bool> saw_terminal_error{false};
    auto* scheduler = runtime.get_io_scheduler(0);

    auto run_coro = [&]() -> galay::kernel::Task<bool> {
        auto client = AsyncEtcdClientBuilder()
            .scheduler(scheduler)
            .endpoint("http://127.0.0.1:" + std::to_string(port))
            .request_timeout(std::chrono::seconds(2))
            .build();

        EtcdWatchOptions opts;
        opts.auto_reconnect = true;
        opts.reconnect_backoff = std::chrono::milliseconds(10);

        galay::kernel::AsyncWaiter<void> error_waiter;
        auto started = client.watch("/svc/item", opts, [&](EtcdWatchResponse resp) {
            if (!resp.events.empty()) {
                put_events.fetch_add(static_cast<int>(resp.events.size()), std::memory_order_acq_rel);
            }
            if (resp.canceled && resp.error.has_value()) {
                saw_terminal_error.store(true, std::memory_order_release);
                (void)error_waiter.notify();
            }
        });
        if (!started.has_value() || !*started) {
            co_return false;
        }

        auto waited = co_await error_waiter.wait().timeout(std::chrono::seconds(2));
        // Wait briefly to confirm auto_reconnect does NOT spin after an error envelope.
        co_await galay::kernel::sleep(std::chrono::milliseconds(45));
        auto closed = co_await client.close();
        co_return waited.has_value() && closed.has_value();
    };

    bool watch_ok = false;
    if (auto join = runtime.spawn_io(run_coro()); join.has_value()) {
        auto res = join->join();
        watch_ok = res.has_value() && *res;
    }
    runtime.stop();

    stop_server.store(true, std::memory_order_release);
    (void)::shutdown(listen_fd, SHUT_RDWR);
    ::close(listen_fd);
    server_thread.join();

    if (!watch_ok ||
        put_events.load(std::memory_order_acquire) != 1 ||
        !saw_terminal_error.load(std::memory_order_acquire) ||
        accepted_watch_conns.load(std::memory_order_acquire) != 1) {
        std::cerr << "watch midstream error envelope regression failed (conns="
                  << accepted_watch_conns.load() << ")\n";
        return false;
    }

    return true;
}

bool test_lifecycle_close_awaitable_drain_token_and_off_scheduler_close()
{
    // 1. EtcdDrainToken destroyed at initial_suspend() before coroutine body runs
    {
        auto drain = std::make_shared<details::EtcdWatchDrainState>();
        drain->remaining.store(1, std::memory_order_release);
        bool body_entered = false;
        {
            auto aborted_task = make_aborted_drain_coroutine(
                AsyncEtcdClient::DrainToken(drain), &body_entered);
            (void)aborted_task;
        }
        if (body_entered || drain->remaining.load(std::memory_order_acquire) != 0) {
            std::cerr << "EtcdDrainToken failed to decrement remaining on early frame destruction\n";
            return false;
        }
        auto wait_ready = drain->waiter.wait();
        if (!wait_ready.await_ready()) {
            std::cerr << "EtcdDrainToken failed to notify drain waiter on early frame destruction\n";
            return false;
        }
    }

    // 2. Un-awaited CloseAwaitable must NOT mutate connected state + off-scheduler close()
    int listen_fd = -1;
    uint16_t port = 0;
    if (!create_loopback_listener(listen_fd, port)) {
        return false;
    }

    std::thread server_thread([&] {
        const int fd = ::accept(listen_fd, nullptr, nullptr);
        if (fd >= 0) {
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            (void)::poll(&pfd, 1, 2000);
            ::close(fd);
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(1)
        .build();
    if (!runtime.start()) {
        (void)::shutdown(listen_fd, SHUT_RDWR);
        ::close(listen_fd);
        server_thread.join();
        return false;
    }

    auto* io_sched = runtime.get_io_scheduler(0);
    auto client = AsyncEtcdClientBuilder()
        .scheduler(io_sched)
        .endpoint("http://127.0.0.1:" + std::to_string(port))
        .request_timeout(std::chrono::seconds(2))
        .build();

    auto connect_and_check_unawaited = [&]() -> galay::kernel::Task<bool> {
        auto connected = co_await client.connect();
        if (!connected.has_value() || !*connected || !client.connected()) {
            co_return false;
        }
        {
            auto unawaited_close = client.close();
            (void)unawaited_close;
        }
        co_return client.connected();
    };

    bool step1_ok = false;
    if (auto join1 = runtime.spawn_io(connect_and_check_unawaited()); join1.has_value()) {
        auto res1 = join1->join();
        step1_ok = res1.has_value() && *res1;
    }

    auto close_from_cpu_scheduler = [&]() -> galay::kernel::Task<bool> {
        auto closed = co_await client.close();
        co_return closed.has_value() && *closed && !client.connected();
    };

    bool step2_ok = false;
    if (step1_ok) {
        if (auto join2 = runtime.spawn_cpu(close_from_cpu_scheduler()); join2.has_value()) {
            auto res2 = join2->join();
            step2_ok = res2.has_value() && *res2;
        }
    }

    runtime.stop();
    (void)::shutdown(listen_fd, SHUT_RDWR);
    ::close(listen_fd);
    server_thread.join();

    if (!step1_ok || !step2_ok) {
        std::cerr << "CloseAwaitable / off-scheduler close regression failed (step1="
                  << step1_ok << ", step2=" << step2_ok << ")\n";
        return false;
    }

    return true;
}

bool test_cluster_failover_and_retry_sync_and_async()
{
    uint16_t dead_port = 0;
    if (!allocate_closed_loopback_port(dead_port)) {
        return false;
    }

    int live_fd = -1;
    uint16_t live_port = 0;
    if (!create_loopback_listener(live_fd, live_port)) {
        return false;
    }

    std::atomic<bool> stop_server{false};
    const std::string key_b64 = internal::encode_base64("k1");
    const std::string val_b64 = internal::encode_base64("v1");

    std::thread server_thread([&] {
        while (!stop_server.load(std::memory_order_acquire)) {
            pollfd pfd{};
            pfd.fd = live_fd;
            pfd.events = POLLIN;
            const int pr = ::poll(&pfd, 1, 50);
            if (pr <= 0) {
                continue;
            }
            const int fd = ::accept(live_fd, nullptr, nullptr);
            if (fd < 0) {
                break;
            }
            while (!stop_server.load(std::memory_order_acquire)) {
                auto req = read_http_request_message(fd, 500);
                if (!req.has_value()) {
                    break;
                }
                const std::string body =
                    R"({"header":{"revision":"3"},"kvs":[{"key":")" + key_b64 +
                    R"(","value":")" + val_b64 + R"("}],"count":"1"})";
                const std::string resp = build_http_json_response(200, "OK", body, true);
                if (!send_all_bytes(fd, resp)) {
                    break;
                }
            }
            ::close(fd);
        }
    });

    EtcdProductionConfig prod;
    prod.endpoints = {
        "http://127.0.0.1:" + std::to_string(dead_port),
        "http://127.0.0.1:" + std::to_string(live_port),
    };
    prod.connections_per_endpoint = 1;
    prod.health_interval = std::chrono::milliseconds(5000);
    prod.retry.attempts = 2;
    prod.retry.initial_backoff = std::chrono::milliseconds(1);
    prod.retry.max_backoff = std::chrono::milliseconds(2);

    // 1. Sync EtcdClusterClient failover
    bool sync_ok = false;
    {
        EtcdClusterClient cluster = EtcdClusterClientBuilder()
            .production_config(prod)
            .request_timeout(std::chrono::milliseconds(500))
            .build();
        const auto get_res = cluster.get("k1");
        const auto stats = cluster.get_stats();
        const auto snapshots = cluster.get_endpoint_snapshots();
        sync_ok = get_res.has_value() &&
            get_res->size() == 1 &&
            (*get_res)[0].value == "v1" &&
            stats.retries >= 1 &&
            stats.endpoint_switches >= 1 &&
            snapshots.size() == 2 &&
            snapshots[0].state == EtcdEndpointHealthState::Unhealthy &&
            snapshots[1].state == EtcdEndpointHealthState::Healthy;
    }

    // 2. Async AsyncEtcdClusterClient failover
    bool async_ok = false;
    {
        galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        if (runtime.start()) {
            auto* scheduler = runtime.get_io_scheduler(0);
            auto run_coro = [&]() -> galay::kernel::Task<bool> {
                auto cluster = AsyncEtcdClusterClientBuilder()
                    .scheduler(scheduler)
                    .production_config(prod)
                    .request_timeout(std::chrono::milliseconds(500))
                    .build();
                auto get_task_res = co_await cluster.get("k1");
                const auto stats = cluster.get_stats();
                const auto snapshots = cluster.get_endpoint_snapshots();
                co_return get_task_res.has_value() &&
                          get_task_res->has_value() &&
                          (*get_task_res)->size() == 1 &&
                          (**get_task_res)[0].value == "v1" &&
                          stats.retries >= 1 &&
                          stats.endpoint_switches >= 1 &&
                          snapshots.size() == 2 &&
                          snapshots[0].state == EtcdEndpointHealthState::Unhealthy &&
                          snapshots[1].state == EtcdEndpointHealthState::Healthy;
            };
            if (auto join = runtime.spawn_io(run_coro()); join.has_value()) {
                auto res = join->join();
                async_ok = res.has_value() && *res;
            }
            runtime.stop();
        }
    }

    stop_server.store(true, std::memory_order_release);
    (void)::shutdown(live_fd, SHUT_RDWR);
    ::close(live_fd);
    server_thread.join();

    if (!sync_ok || !async_ok) {
        std::cerr << "cluster failover regression failed (sync=" << sync_ok
                  << ", async=" << async_ok << ")\n";
        return false;
    }
    return true;
}

} // namespace

int main()
{
    if (!test_lease_keep_alive_expiry_and_id_validation()) {
        return 1;
    }
    if (!test_single_buffer_serializers_and_auth_header()) {
        return 1;
    }
    if (!test_sync_and_async_auth_and_401_refresh()) {
        return 1;
    }
    if (!test_watch_midstream_error_envelope_no_spin()) {
        return 1;
    }
    if (!test_lifecycle_close_awaitable_drain_token_and_off_scheduler_close()) {
        return 1;
    }
    if (!test_cluster_failover_and_retry_sync_and_async()) {
        return 1;
    }
    std::cout << "t22_bugfix_regressions passed\n";
    return 0;
}
