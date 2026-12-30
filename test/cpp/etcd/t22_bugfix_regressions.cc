#include <galay/cpp/galay-etcd/async/client.h>
#include <galay/cpp/galay-etcd/base/etcd_internal.h>
#include <galay/cpp/galay-etcd/cluster/etcd_cluster_client.h>
#include <galay/cpp/galay-etcd/details/awaitable.h>
#include <galay/cpp/galay-etcd/sync/etcd_client.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/when_all.hpp>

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
    for (bool keepalive : {true, false}) {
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
        cfg.keepalive = keepalive;
        cfg.credentials.username = "root";
        cfg.credentials.password = "secret";

        EtcdClient client(cfg);
        const auto connected = client.connect();
        const bool ready = client.connected();
        const auto put_res = connected.has_value()
            ? client.put("/auth/key", "val")
            : EtcdBoolResult(std::unexpected(connected.error()));
        const EtcdClientStats stats = client.get_stats();
        (void)client.close();

        (void)::shutdown(listen_fd, SHUT_RDWR);
        ::close(listen_fd);
        server_thread.join();

        if (!connected.has_value() || !ready || !put_res.has_value() ||
            auth_calls.load(std::memory_order_acquire) != 2 ||
            put_401_calls.load(std::memory_order_acquire) != 1 ||
            put_ok_calls.load(std::memory_order_acquire) != 1 ||
            stats.auth_refreshes != 1) {
            std::cerr << "sync EtcdClient auth + 401 refresh failed, keepalive=" << keepalive << '\n';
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
                // A live Watch can consume more than 8 MiB of framing in total.
                // Each complete notification must release its framing budget.
                const std::string created = R"({"result":{"created":true}})" "\n";
                auto event = encode_chunk(created);
                event.insert(event.find("\r\n"), ";note=" + std::string(32768, 'a'));
                bool sent = send_all_bytes(fd, headers);
                for (int i = 0; sent && i < 260; ++i) {
                    sent = send_all_bytes(fd, event);
                }
                std::string wire = encode_chunk(line1) + encode_chunk(line2) + "0\r\n\r\n";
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

    auto close_on_owner_scheduler_and_interrupt_hanging_auth_op = [&]() -> galay::kernel::Task<bool> {
        auto closed = co_await client.close();
        if (!closed.has_value() || !*closed || client.connected()) {
            co_return false;
        }

        // Verify close() on the owner IOScheduler interrupts an in-flight post_coro even when request_timeout is disabled (-1ms)!
        int hang_listen_fd = -1;
        uint16_t hang_port = 0;
        if (!create_loopback_listener(hang_listen_fd, hang_port)) {
            co_return false;
        }
        std::atomic<bool> accepted_get{false};
        std::atomic<bool> release_hang{false};
        std::thread hang_srv([&] {
            int cfd1 = -1;
            while (!release_hang.load(std::memory_order_acquire)) {
                pollfd pfd{hang_listen_fd, POLLIN, 0};
                if (::poll(&pfd, 1, 20) > 0) {
                    cfd1 = ::accept(hang_listen_fd, nullptr, nullptr);
                    break;
                }
            }
            if (cfd1 >= 0) {
                auto req1 = read_http_request_message(cfd1, 1000);
                if (req1.has_value() && req1->find("/auth/authenticate") != std::string::npos) {
                    // Send Connection: keep-alive auth token, then stall forever on subsequent /kv/range!
                    (void)send_all_bytes(cfd1, build_http_json_response(200, "OK", R"({"token":"tok-hang"})", true));
                    auto req2 = read_http_request_message(cfd1, 1000);
                    if (req2.has_value()) {
                        accepted_get.store(true, std::memory_order_release);
                        while (!release_hang.load(std::memory_order_acquire)) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        }
                    }
                }
                ::close(cfd1);
            }
            ::close(hang_listen_fd);
        });

        EtcdCredentialConfig creds;
        creds.username = "root";
        creds.password = "secret";
        auto auth_cli = AsyncEtcdClientBuilder()
            .scheduler(io_sched)
            .endpoint("http://127.0.0.1:" + std::to_string(hang_port))
            .request_timeout(std::chrono::milliseconds(-1)) // disable request timeout (req_timeout == std::nullopt)!
            .credentials(std::move(creds))
            .build();

        auto conn_ok = co_await auth_cli.connect();
        if (!conn_ok.has_value() || !*conn_ok) {
            release_hang.store(true, std::memory_order_release);
            hang_srv.join();
            co_return false;
        }

        galay::kernel::AsyncWaiter<bool> get_done;
        auto run_hanging_get = [&]() -> galay::kernel::Task<void> {
            auto res = co_await auth_cli.get("stalled-key");
            (void)get_done.notify(!res.has_value());
            co_return;
        };
        if (!galay::kernel::schedule_task(io_sched, run_hanging_get())) {
            release_hang.store(true, std::memory_order_release);
            hang_srv.join();
            co_return false;
        }

        const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (!accepted_get.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < wait_deadline) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(5));
        }
        const auto close_t0 = std::chrono::steady_clock::now();
        const auto close_res = co_await auth_cli.close();
        const auto close_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - close_t0);
        const auto get_aborted = co_await get_done.wait().timeout(std::chrono::milliseconds(500));
        release_hang.store(true, std::memory_order_release);
        hang_srv.join();
        co_return accepted_get.load(std::memory_order_acquire) &&
                  close_res.has_value() && *close_res &&
                  close_elapsed < std::chrono::milliseconds(500) &&
                  get_aborted.has_value() && *get_aborted;
    };

    bool step2_ok = false;
    if (step1_ok) {
        if (auto join2 = runtime.spawn_io(close_on_owner_scheduler_and_interrupt_hanging_auth_op()); join2.has_value()) {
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

galay::kernel::Task<bool> check_nested_watch_close(AsyncEtcdClient& client)
{
    auto result = co_await client.close();
    co_return !result && result.error().type() == EtcdErrorType::kInvalidParam;
}

galay::kernel::Task<void> close_from_watch_handler(
    AsyncEtcdClient& client,
    galay::kernel::AsyncWaiter<bool>& checked,
    bool& rejected_during_drain)
{
    co_await galay::kernel::sleep(std::chrono::milliseconds(1));
    auto result = co_await client.close();
    auto nested = co_await check_nested_watch_close(client);
    auto [branch] = co_await galay::kernel::when_all(check_nested_watch_close(client));
    const bool rejected = !result && result.error().type() == EtcdErrorType::kInvalidParam;
    if (!checked.notify(rejected && nested && *nested && branch && *branch)) {
        std::cerr << "watch handler close notification failed\n";
    }
    // 让外层 close 先开始排空，当前回调仍应被识别为正在被等待的任务。
    co_await galay::kernel::sleep(std::chrono::milliseconds(25));
    auto during_drain = co_await client.close();
    rejected_during_drain = !during_drain &&
        during_drain.error().type() == EtcdErrorType::kInvalidParam;
}

// Stop on the owning scheduler after the worker publishes its result, before adoption.
struct WaitForConnectWorker
{
    AsyncEtcdClient::ConnectAwaitable& operation;

    bool await_ready() const { return operation.await_ready(); }

    template<typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle)
    {
        return operation.await_suspend(handle);
    }

    void await_resume() const noexcept {}
};

galay::kernel::Task<bool> check_watch_close(
    galay::kernel::IOScheduler* scheduler, uint16_t port)
{
    EtcdCredentialConfig credentials;
    credentials.username = "root";
    credentials.password = "secret";
    auto authenticating = AsyncEtcdClientBuilder()
        .scheduler(scheduler)
        .endpoint("http://127.0.0.1:" + std::to_string(port))
        .request_timeout(std::chrono::seconds(2))
        .credentials(std::move(credentials))
        .build();
    auto pending = authenticating.connect();
    co_await WaitForConnectWorker{pending};
    auto stopped = co_await authenticating.close();
    auto late = pending.await_resume();
    if (!stopped || !*stopped || late || late.error().type() != EtcdErrorType::kNotConnected ||
        authenticating.connected()) {
        std::cerr << "close did not invalidate a completed async connect before adoption\n";
        co_return false;
    }

    auto client = AsyncEtcdClientBuilder()
        .scheduler(scheduler)
        .endpoint("http://127.0.0.1:" + std::to_string(port))
        .request_timeout(std::chrono::seconds(2))
        .build();
    auto deferred_close = client.close();
    auto connected = co_await client.connect();
    if (!connected || !*connected) {
        co_return false;
    }
    auto closed = co_await std::move(deferred_close);
    const bool deferred_ok = closed && *closed && !client.connected();
    if (!deferred_ok) {
        std::cerr << "delayed close used the connection state at construction\n";
    }

    galay::kernel::AsyncWaiter<bool> checked;
    bool rejected_during_drain = false;
    EtcdWatchOptions options;
    options.auto_reconnect = false;
    auto started = client.watch("/p0/watch", options, AsyncEtcdClient::WatchTaskHandler(
        [&](EtcdWatchResponse) {
            return close_from_watch_handler(client, checked, rejected_during_drain);
        }));
    if (!started || !*started) {
        co_return false;
    }
    auto rejected = co_await checked.wait().timeout(std::chrono::seconds(2));
    if (!rejected || !*rejected) {
        std::cerr << "watch callback must reject waiting for its own completion\n";
    }
    auto drained = co_await client.close();
    if (!rejected_during_drain) {
        std::cerr << "close during watch drain bypassed the in-flight close\n";
    }
    co_return deferred_ok && rejected && *rejected && drained && *drained && rejected_during_drain;
}

bool test_p0_async_dns_connect_cancel_and_task_watch_close_race()
{
    int listen_fd = -1;
    uint16_t port = 0;
    if (!create_loopback_listener(listen_fd, port)) {
        return false;
    }

    std::atomic<bool> stop_server{false};
    const std::string key_b64 = internal::encode_base64("/p0/watch");
    const std::string val_b64 = internal::encode_base64("v1");

    std::thread server_thread([&] {
        while (!stop_server.load(std::memory_order_acquire)) {
            pollfd pfd{};
            pfd.fd = listen_fd;
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 30) <= 0) {
                continue;
            }
            const int fd = ::accept(listen_fd, nullptr, nullptr);
            if (fd < 0) {
                break;
            }
            auto req = read_http_request_message(fd, 500);
            if (req.has_value() && req->find("/watch") != std::string::npos) {
                const std::string headers =
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n";
                const std::string line =
                    R"({"result":{"header":{"revision":"1"},"events":[{"type":"PUT","kv":{"key":")" +
                    key_b64 + R"(","value":")" + val_b64 + R"("}}]}})" "\n";
                (void)send_all_bytes(fd, headers + encode_chunk(line));
                // Keep stream open briefly while client closes concurrently!
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            } else if (req.has_value() && req->find("/auth/authenticate") != std::string::npos) {
                // Delay auth response so connect().timeout(10ms) cancels in-flight async connect_coro!
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
                (void)send_all_bytes(fd, build_http_json_response(200, "OK", R"({"token":"tok-late"})"));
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
    auto* scheduler = runtime.get_io_scheduler(0);

    auto run_coro = [&]() -> galay::kernel::Task<bool> {
        // P0-46: Hostname ("localhost") + password auth triggers start_async_connect_task();
        // cancel via .timeout(10ms) and immediately close & destroy client while connect_coro finishes!
        {
            EtcdCredentialConfig creds;
            creds.username = "root";
            creds.password = "secret";
            auto ephemeral = std::make_unique<AsyncEtcdClient>(
                scheduler,
                AsyncEtcdClientBuilder()
                    .endpoint("http://localhost:" + std::to_string(port))
                    .request_timeout(std::chrono::milliseconds(15))
                    .credentials(std::move(creds))
                    .build_config());
            auto timed = co_await ephemeral->connect();
            if (timed.has_value()) {
                co_return false;
            }
            auto closed = co_await ephemeral->close();
            if (!closed.has_value()) {
                co_return false;
            }
        } // ephemeral destroyed here; connect_coro must hold zero raw `this`!

        // P0-45: watch(..., WatchTaskHandler) callback dispatching a Task concurrently with close() & destroy!
        std::atomic<int> task_events{0};
        std::atomic<int> task_completed{0};
        galay::kernel::AsyncWaiter<void> handler_entered;
        {
            auto watch_client = std::make_unique<AsyncEtcdClient>(
                scheduler,
                AsyncEtcdClientBuilder()
                    .endpoint("http://localhost:" + std::to_string(port))
                    .request_timeout(std::chrono::seconds(2))
                    .build_config());
            auto started = watch_client->watch(
                "/p0/watch",
                AsyncEtcdClient::WatchTaskHandler(
                    [&task_events, &task_completed, &handler_entered](EtcdWatchResponse resp)
                        -> galay::kernel::Task<void> {
                        if (!resp.events.empty()) {
                            task_events.fetch_add(1, std::memory_order_acq_rel);
                            (void)handler_entered.notify();
                        }
                        co_await galay::kernel::sleep(std::chrono::milliseconds(25));
                        task_completed.fetch_add(1, std::memory_order_acq_rel);
                    }));
            if (!started.has_value() || !*started) {
                co_return false;
            }
            auto entered = co_await handler_entered.wait().timeout(std::chrono::seconds(2));
            if (!entered.has_value()) {
                co_return false;
            }
            // Close & destroy watch_client WHILE WatchTaskHandler is suspended in sleep(25ms)!
            auto closed = co_await watch_client->close();
            if (!closed.has_value()) {
                co_return false;
            }
        }
        co_return task_events.load(std::memory_order_acquire) >= 1 &&
                  task_completed.load(std::memory_order_acquire) >= 1;
    };

    bool ok = false;
    if (auto join = runtime.spawn_io(run_coro()); join.has_value()) {
        auto res = join->join();
        ok = res.has_value() && *res;
    }
    auto close_check = runtime.spawn_io(check_watch_close(scheduler, port));
    if (close_check) {
        auto res = close_check->join();
        ok = ok && res && *res;
    } else {
        ok = false;
    }
    runtime.stop();
    stop_server.store(true, std::memory_order_release);
    (void)::shutdown(listen_fd, SHUT_RDWR);
    ::close(listen_fd);
    server_thread.join();
    return ok;
}

bool test_p1_watch_empty_put_probe_stale_conn_and_sync_chunk_framing_cap()
{
    // 1. P1-72: proto3 JSON watch event omitting default "type" (PUT=0) and empty "value" ("")
    // MUST parse as EtcdWatchEventType::Put, NOT Delete; integer 0/1 and string PUT/DELETE supported.
    {
        const std::string key_b64 = internal::encode_base64("/cfg/empty_flag");
        const std::string body =
            R"({"result":{"header":{"revision":"42"},"events":[)"
            R"({"kv":{"key":")" + key_b64 + R"("}},)"
            R"({"type":0,"kv":{"key":")" + key_b64 + R"("}},)"
            R"({"type":1,"kv":{"key":")" + key_b64 + R"("}},)"
            R"({"type":"DELETE","kv":{"key":")" + key_b64 + R"("}})"
            R"(]}})";
        auto parsed = internal::parse_watch_response(body);
        if (!parsed.has_value() ||
            parsed->events.size() != 4 ||
            parsed->events[0].type != EtcdWatchEventType::Put ||
            !parsed->events[0].kv.value.empty() ||
            parsed->events[1].type != EtcdWatchEventType::Put ||
            parsed->events[2].type != EtcdWatchEventType::Delete ||
            parsed->events[3].type != EtcdWatchEventType::Delete) {
            std::cerr << "P1-72 proto3 empty-value watch PUT parsed as DELETE\n";
            return false;
        }
    }

    // 2. P1-73: Cluster health probe with connections_per_endpoint = 2 must NOT falsely mark a crashed
    // endpoint Healthy by short-circuiting on a second idle slot's stale m_connected == true!
    {
        int ep0_fd = -1;
        uint16_t ep0_port = 0;
        int ep1_fd = -1;
        uint16_t ep1_port = 0;
        if (!create_loopback_listener(ep0_fd, ep0_port) ||
            !create_loopback_listener(ep1_fd, ep1_port)) {
            if (ep0_fd >= 0) ::close(ep0_fd);
            if (ep1_fd >= 0) ::close(ep1_fd);
            return false;
        }

        std::atomic<bool> stop_ep0{false};
        std::atomic<bool> stop_ep1{false};
        const std::string key_b64 = internal::encode_base64("k");
        const std::string val_b64 = internal::encode_base64("v");
        const std::string ok_json =
            R"({"header":{"revision":"1"},"kvs":[{"key":")" + key_b64 +
            R"(","value":")" + val_b64 + R"("}],"count":"1"})";

        auto serve_http_keepalive = [&](int lfd, std::atomic<bool>& stop_flag) {
            std::vector<std::thread> conns;
            while (!stop_flag.load(std::memory_order_acquire)) {
                pollfd pfd{lfd, POLLIN, 0};
                if (::poll(&pfd, 1, 15) <= 0) {
                    continue;
                }
                const int cfd = ::accept(lfd, nullptr, nullptr);
                if (cfd < 0) {
                    break;
                }
                conns.emplace_back([cfd, &stop_flag, &ok_json] {
                    while (!stop_flag.load(std::memory_order_acquire)) {
                        auto req = read_http_request_message(cfd, 50);
                        if (!req.has_value()) {
                            continue;
                        }
                        // Keep-alive HTTP response so pooled client stays connected() == true!
                        const std::string resp = build_http_json_response(200, "OK", ok_json, false);
                        if (!send_all_bytes(cfd, resp)) {
                            break;
                        }
                    }
                    ::close(cfd);
                });
            }
            for (auto& t : conns) {
                if (t.joinable()) {
                    t.join();
                }
            }
        };

        std::thread ep0_thread([&] { serve_http_keepalive(ep0_fd, stop_ep0); });
        std::thread ep1_thread([&] { serve_http_keepalive(ep1_fd, stop_ep1); });

        EtcdProductionConfig prod;
        prod.endpoints = {
            "http://127.0.0.1:" + std::to_string(ep0_port),
            "http://127.0.0.1:" + std::to_string(ep1_port),
        };
        prod.connections_per_endpoint = 2;
        prod.health_interval = std::chrono::milliseconds(25);
        prod.retry.attempts = 2;
        prod.retry.initial_backoff = std::chrono::milliseconds(1);
        prod.retry.max_backoff = std::chrono::milliseconds(2);

        // Sync cluster + Async cluster both warm 2 connections on ep0 BEFORE ep0 crashes!
        EtcdClusterClient sync_cluster = EtcdClusterClientBuilder()
            .production_config(prod)
            .request_timeout(std::chrono::milliseconds(300))
            .build();
        auto s_w1 = sync_cluster.get("k");
        auto s_w2 = sync_cluster.get("k");

        galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        bool rt_started = static_cast<bool>(rt.start());
        bool sync_probe_ok = false;
        bool async_probe_ok = false;

        if (rt_started && s_w1.has_value() && s_w2.has_value()) {
            auto* sched = rt.get_io_scheduler(0);
            AsyncEtcdClusterClient async_cluster = AsyncEtcdClusterClientBuilder()
                .scheduler(sched)
                .production_config(prod)
                .request_timeout(std::chrono::milliseconds(300))
                .build();

            auto warm_async = [&]() -> galay::kernel::Task<bool> {
                auto a1 = co_await async_cluster.get("k");
                auto a2 = co_await async_cluster.get("k");
                co_return a1.has_value() && a1->has_value() && a2.has_value() && a2->has_value();
            };
            bool warmed = false;
            if (auto j = rt.spawn_io(warm_async()); j.has_value()) {
                auto r = j->join();
                warmed = r.has_value() && *r;
            }

            // Now crash Endpoint 0 completely!
            stop_ep0.store(true, std::memory_order_release);
            (void)::shutdown(ep0_fd, SHUT_RDWR);
            ::close(ep0_fd);
            ep0_fd = -1;
            ep0_thread.join();

            if (warmed) {
                // Failover request 1 marks ep0 Unhealthy (closing slot 0, leaving slot 1 with stale connected()==true!)
                auto sf1 = sync_cluster.get("k");
                std::this_thread::sleep_for(std::chrono::milliseconds(40)); // exceed 25ms health_interval
                // Request 2 triggers probe_due_endpoints() -> MUST close stale slot 1 and see ECONNREFUSED!
                auto sf2 = sync_cluster.get("k");
                const auto s_snaps = sync_cluster.get_endpoint_snapshots();
                sync_probe_ok = sf1.has_value() && sf2.has_value() &&
                                s_snaps.size() == 2 &&
                                s_snaps[0].state == EtcdEndpointHealthState::Unhealthy;

                auto verify_async = [&]() -> galay::kernel::Task<bool> {
                    auto af1 = co_await async_cluster.get("k");
                    co_await galay::kernel::sleep(std::chrono::milliseconds(40));
                    auto af2 = co_await async_cluster.get("k");
                    const auto a_snaps = async_cluster.get_endpoint_snapshots();
                    co_return af1.has_value() && af1->has_value() &&
                              af2.has_value() && af2->has_value() &&
                              a_snaps.size() == 2 &&
                              a_snaps[0].state == EtcdEndpointHealthState::Unhealthy;
                };
                if (auto j2 = rt.spawn_io(verify_async()); j2.has_value()) {
                    auto r2 = j2->join();
                    async_probe_ok = r2.has_value() && *r2;
                }
            }
        }

        if (rt_started) {
            rt.stop();
        }
        if (ep0_fd >= 0) {
            stop_ep0.store(true, std::memory_order_release);
            (void)::shutdown(ep0_fd, SHUT_RDWR);
            ::close(ep0_fd);
            ep0_thread.join();
        }
        stop_ep1.store(true, std::memory_order_release);
        (void)::shutdown(ep1_fd, SHUT_RDWR);
        ::close(ep1_fd);
        ep1_thread.join();

        if (!sync_probe_ok || !async_probe_ok) {
            std::cerr << "P1-73 stale connection health probe false-positive (sync="
                      << sync_probe_ok << ", async=" << async_probe_ok << ")\n";
            return false;
        }
    }

    // 3. P1-74: Sync EtcdClient streaming chunk-extension amplification flood (>8 MiB framing overhead
    // with tiny 1-byte chunks) must abort deterministically with kParse instead of growing raw unboundedly.
    {
        int flood_fd = -1;
        uint16_t flood_port = 0;
        if (!create_loopback_listener(flood_fd, flood_port)) {
            return false;
        }

        std::thread flood_srv([&] {
            const int cfd = ::accept(flood_fd, nullptr, nullptr);
            if (cfd < 0) {
                return;
            }
            (void)read_http_request_message(cfd, 500);
            const std::string hdr =
                "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n";
            if (send_all_bytes(cfd, hdr)) {
                // Each chunk has 1 byte payload + 32 KiB chunk extension -> 260 chunks > 8 MiB framing limit!
                std::string ext_chunk = "1;";
                ext_chunk.append(32 * 1024, 'x');
                ext_chunk += "\r\n{\r\n";
                for (int i = 0; i < 300; ++i) {
                    if (!send_all_bytes(cfd, ext_chunk)) {
                        break;
                    }
                }
            }
            ::close(cfd);
        });

        EtcdClient sync_cli = EtcdClientBuilder()
            .endpoint("http://127.0.0.1:" + std::to_string(flood_port))
            .request_timeout(std::chrono::seconds(2))
            .build();
        const auto connected = sync_cli.connect();
        auto get_res = sync_cli.get("k");
        ::close(flood_fd);
        flood_srv.join();

        if (!connected.has_value() || get_res.has_value() ||
            get_res.error().type() != EtcdErrorType::kParse) {
            std::cerr << "P1-74 sync chunk-extension flood did not fail with kParse\n";
            return false;
        }
    }

    return true;
}

bool test_p2_watch_split_auth_error_no_infinite_reauth_loop()
{
    // P2-45: A chunked watch response carrying a split "unauthenticated" JSON line across two chunks
    // must refresh auth token AT MOST ONCE per cycle (total /auth/authenticate calls <= 2: initial + 1 refresh)
    // and emit a terminal canceled error response instead of looping forever!
    int listen_fd = -1;
    uint16_t port = 0;
    if (!create_loopback_listener(listen_fd, port)) {
        return false;
    }

    std::atomic<bool> stop_srv{false};
    std::atomic<int> auth_hits{0};
    std::atomic<int> watch_hits{0};
    std::thread srv([&] {
        while (!stop_srv.load(std::memory_order_acquire)) {
            pollfd pfd{listen_fd, POLLIN, 0};
            if (::poll(&pfd, 1, 20) <= 0) continue;
            const int cfd = ::accept(listen_fd, nullptr, nullptr);
            if (cfd < 0) break;
            auto req = read_http_request_message(cfd, 500);
            if (req.has_value() && req->find("/auth/authenticate") != std::string::npos) {
                const int n = auth_hits.fetch_add(1, std::memory_order_acq_rel) + 1;
                (void)send_all_bytes(
                    cfd, build_http_json_response(200, "OK", R"({"token":"tok-)" + std::to_string(n) + R"("})"));
            } else if (req.has_value() && req->find("/watch") != std::string::npos) {
                watch_hits.fetch_add(1, std::memory_order_acq_rel);
                const std::string hdr =
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n";
                const std::string part1 = R"({"error":{"grpc_code":16,"message":"etcdserver: )";
                const std::string part2 = "invalid auth token\"}}\n";
                (void)send_all_bytes(cfd, hdr + encode_chunk(part1));
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                (void)send_all_bytes(cfd, encode_chunk(part2) + "0\r\n\r\n");
            }
            ::close(cfd);
        }
    });

    galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    bool ok = false;
    if (rt.start()) {
        auto* sched = rt.get_io_scheduler(0);
        auto coro = [&]() -> galay::kernel::Task<bool> {
            EtcdCredentialConfig creds;
            creds.username = "root";
            creds.password = "bad-server-token";
            auto cli = AsyncEtcdClientBuilder()
                .scheduler(sched)
                .endpoint("http://127.0.0.1:" + std::to_string(port))
                .request_timeout(std::chrono::milliseconds(500))
                .credentials(std::move(creds))
                .build();
            auto c = co_await cli.connect();
            if (!c.has_value() || !*c) co_return false;

            galay::kernel::AsyncWaiter<bool> terminal_cancel;
            auto w = cli.watch("/p2/auth_split", [&](EtcdWatchResponse resp) {
                if (resp.canceled) {
                    (void)terminal_cancel.notify(true);
                }
            });
            if (!w.has_value() || !*w) co_return false;

            auto canceled = co_await terminal_cancel.wait().timeout(std::chrono::seconds(2));
            (void)co_await cli.close();
            co_return canceled.has_value() && *canceled &&
                      auth_hits.load(std::memory_order_acquire) == 2 &&
                      watch_hits.load(std::memory_order_acquire) == 2;
        };
        if (auto j = rt.spawn_io(coro()); j.has_value()) {
            auto r = j->join();
            ok = r.has_value() && *r;
        }
        rt.stop();
    }

    stop_srv.store(true, std::memory_order_release);
    (void)::shutdown(listen_fd, SHUT_RDWR);
    ::close(listen_fd);
    srv.join();
    return ok;
}

bool test_perf_cluster_o1_lease_and_direct_awaitable_with_client()
{
    int listen_fd = -1;
    uint16_t port = 0;
    if (!create_loopback_listener(listen_fd, port)) {
        return false;
    }
    std::atomic<bool> stop_srv{false};
    const std::string k_b64 = internal::encode_base64("perf_k");
    const std::string v_b64 = internal::encode_base64("perf_v");

    std::thread srv([&] {
        while (!stop_srv.load(std::memory_order_acquire)) {
            pollfd pfd{listen_fd, POLLIN, 0};
            if (::poll(&pfd, 1, 20) <= 0) {
                continue;
            }
            const int cfd = ::accept(listen_fd, nullptr, nullptr);
            if (cfd < 0) {
                continue;
            }
            while (!stop_srv.load(std::memory_order_acquire)) {
                auto req = read_http_request_message(cfd, 200);
                if (!req.has_value()) {
                    break;
                }
                if (req->find("/kv/put") != std::string::npos) {
                    (void)send_all_bytes(cfd, build_http_json_response(200, "OK", R"({"header":{"revision":"1"}})", true));
                } else {
                    const std::string body =
                        R"({"kvs":[{"key":")" + k_b64 + R"(","value":")" + v_b64 + R"(","version":"1"}],"count":"1"})";
                    (void)send_all_bytes(cfd, build_http_json_response(200, "OK", body, true));
                }
            }
            ::close(cfd);
        }
    });

    galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    bool ok = false;
    if (rt.start()) {
        auto* sched = rt.get_io_scheduler(0);
        auto coro = [&]() -> galay::kernel::Task<bool> {
            EtcdProductionConfig prod;
            prod.endpoints = {"http://127.0.0.1:" + std::to_string(port)};
            prod.connections_per_endpoint = 2;
            auto cluster = AsyncEtcdClusterClientBuilder()
                .scheduler(sched)
                .production_config(std::move(prod))
                .request_timeout(std::chrono::milliseconds(1000))
                .build();

            // 1) Verify O(1) slot lease acquire/move/release restores idle_count accurately
            if (cluster.idle_count() != 2) {
                co_return false;
            }
            {
                auto l1 = cluster.try_acquire();
                auto l2 = cluster.try_acquire();
                if (!l1.has_value() || !l2.has_value() || cluster.idle_count() != 0) {
                    co_return false;
                }
                AsyncEtcdClientLease moved_lease = std::move(*l1);
                moved_lease.release();
                if (cluster.idle_count() != 1) {
                    co_return false;
                }
            }
            if (cluster.idle_count() != 2) {
                co_return false;
            }

            // 2) Verify direct awaitable with_client + Task-returning with_client both work cleanly
            auto p = co_await cluster.put("perf_k", "perf_v");
            auto g = co_await cluster.get("perf_k");
            auto custom = co_await cluster.with_client(
                [](AsyncEtcdClient& cli) -> galay::kernel::Task<EtcdGetResult> {
                    co_return co_await cli.get("perf_k");
                });
            co_return p.has_value() && p->has_value() && p->value() &&
                      g.has_value() && g->has_value() && (*g)->size() == 1 &&
                      (**g)[0].value == "perf_v" &&
                      custom.has_value() && custom->has_value() && (*custom)->size() == 1 &&
                      cluster.idle_count() == 2;
        };
        if (auto j = rt.spawn_io(coro()); j.has_value()) {
            auto r = j->join();
            ok = r.has_value() && *r;
        }
        rt.stop();
    }
    stop_srv.store(true, std::memory_order_release);
    (void)::shutdown(listen_fd, SHUT_RDWR);
    ::close(listen_fd);
    srv.join();
    return ok;
}

bool test_r1_watch_reconnect_and_compaction_stats_and_static_token_fast_path()
{
    int listen_fd = -1;
    uint16_t port = 0;
    if (!create_loopback_listener(listen_fd, port)) {
        return false;
    }

    std::atomic<bool> stop_srv{false};
    std::atomic<int> watch_conns{0};
    std::string put_req;
    std::string watch_req_1;
    std::string watch_req_2;
    const std::string k_b64 = internal::encode_base64("/r1/compact");
    const std::string v_b64 = internal::encode_base64("v25");

    std::thread srv([&] {
        // Conn 1: static token PUT over lock-free static_auth_token_view() fast-path
        int put_fd = ::accept(listen_fd, nullptr, nullptr);
        if (put_fd >= 0) {
            auto req = read_http_request_message(put_fd, 1500);
            if (req.has_value()) {
                put_req = *req;
            }
            (void)send_all_bytes(
                put_fd,
                build_http_json_response(200, "OK", R"({"header":{"revision":"24"}})", false));
            ::close(put_fd);
        }

        // Conn 2: Watch #1 -> returns recoverable compaction (compact_revision=25, canceled=true)
        int wfd1 = ::accept(listen_fd, nullptr, nullptr);
        if (wfd1 >= 0) {
            watch_conns.fetch_add(1, std::memory_order_acq_rel);
            auto req = read_http_request_message(wfd1, 1500);
            if (req.has_value()) {
                watch_req_1 = *req;
            }
            const std::string body =
                R"({"result":{"header":{"revision":"30"},"watch_id":"1","compact_revision":"25","canceled":true}})" "\n";
            (void)send_all_bytes(wfd1, build_http_json_response(200, "OK", body, false));
            ::close(wfd1);
        }

        // Conn 3: Watch #2 (reconnected at start_revision=25) -> event at mod_revision=25 + repeated compact_revision=25 (unrecoverable)
        int wfd2 = ::accept(listen_fd, nullptr, nullptr);
        if (wfd2 >= 0) {
            watch_conns.fetch_add(1, std::memory_order_acq_rel);
            auto req = read_http_request_message(wfd2, 1500);
            if (req.has_value()) {
                watch_req_2 = *req;
            }
            const std::string body =
                R"({"result":{"header":{"revision":"31"},"watch_id":"1","events":[{"type":"PUT","kv":{"key":")" +
                k_b64 + R"(","value":")" + v_b64 + R"(","mod_revision":"25"}}]}})" "\n"
                R"({"result":{"header":{"revision":"31"},"watch_id":"1","compact_revision":"25","canceled":true}})" "\n";
            (void)send_all_bytes(wfd2, build_http_json_response(200, "OK", body, false));
            ::close(wfd2);
        }
    });

    galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    bool ok = false;
    if (rt.start()) {
        auto* sched = rt.get_io_scheduler(0);
        auto coro = [&]() -> galay::kernel::Task<bool> {
            EtcdCredentialConfig creds;
            creds.auth_token = "static-watch-tok";
            auto cli = AsyncEtcdClientBuilder()
                .scheduler(sched)
                .endpoint("http://127.0.0.1:" + std::to_string(port))
                .request_timeout(std::chrono::seconds(2))
                .credentials(std::move(creds))
                .build();

            auto connected = co_await cli.connect();
            if (!connected.has_value() || !*connected) {
                co_return false;
            }
            auto put_ok = co_await cli.put("/r1/compact", "v25");
            if (!put_ok.has_value() || !*put_ok) {
                (void)co_await cli.close();
                co_return false;
            }

            std::atomic<int> compactions_seen{0};
            std::atomic<bool> event_25_seen{false};
            galay::kernel::AsyncWaiter<void> done;
            EtcdWatchOptions opts;
            opts.start_revision = 10;
            opts.auto_reconnect = true;
            opts.reconnect_backoff = std::chrono::milliseconds(10);
            auto started = cli.watch("/r1/compact", opts, [&](EtcdWatchResponse resp) {
                if (!resp.events.empty() && resp.events[0].kv.mod_revision == 25) {
                    event_25_seen.store(true, std::memory_order_release);
                }
                if (resp.compact_revision > 0) {
                    if (compactions_seen.fetch_add(1, std::memory_order_acq_rel) + 1 >= 2) {
                        (void)done.notify();
                    }
                }
            });
            if (!started.has_value() || !*started) {
                (void)co_await cli.close();
                co_return false;
            }

            auto waited = co_await done.wait().timeout(std::chrono::seconds(2));
            co_await galay::kernel::sleep(std::chrono::milliseconds(30));
            auto closed = co_await cli.close();
            const EtcdClientStats stats = cli.get_stats();
            co_return waited.has_value() &&
                      closed.has_value() &&
                      *closed &&
                      event_25_seen.load(std::memory_order_acquire) &&
                      stats.watch_compactions == 2 &&
                      stats.watch_reconnects == 1 &&
                      stats.requests == 1 &&
                      stats.request_failures == 0;
        };
        if (auto j = rt.spawn_io(coro()); j.has_value()) {
            auto r = j->join();
            ok = r.has_value() && *r;
        }
        rt.stop();
    }

    stop_srv.store(true, std::memory_order_release);
    (void)::shutdown(listen_fd, SHUT_RDWR);
    ::close(listen_fd);
    srv.join();

    if (!ok ||
        watch_conns.load(std::memory_order_acquire) != 2 ||
        put_req.find("Authorization: static-watch-tok\r\n") == std::string::npos ||
        watch_req_1.find("Authorization: static-watch-tok\r\n") == std::string::npos ||
        watch_req_1.find("\"start_revision\":\"10\"") == std::string::npos ||
        watch_req_2.find("Authorization: static-watch-tok\r\n") == std::string::npos ||
        watch_req_2.find("\"start_revision\":\"25\"") == std::string::npos) {
        std::cerr << "R1-54/R1-71 watch compaction/reconnect stats or static token fast-path failed\n";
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
    if (!test_p0_async_dns_connect_cancel_and_task_watch_close_race()) {
        std::cerr << "test_p0_async_dns_connect_cancel_and_task_watch_close_race failed\n";
        return 1;
    }
    if (!test_p1_watch_empty_put_probe_stale_conn_and_sync_chunk_framing_cap()) {
        std::cerr << "test_p1_watch_empty_put_probe_stale_conn_and_sync_chunk_framing_cap failed\n";
        return 1;
    }
    if (!test_p2_watch_split_auth_error_no_infinite_reauth_loop()) {
        std::cerr << "test_p2_watch_split_auth_error_no_infinite_reauth_loop failed\n";
        return 1;
    }
    if (!test_perf_cluster_o1_lease_and_direct_awaitable_with_client()) {
        std::cerr << "test_perf_cluster_o1_lease_and_direct_awaitable_with_client failed\n";
        return 1;
    }
    if (!test_r1_watch_reconnect_and_compaction_stats_and_static_token_fast_path()) {
        std::cerr << "test_r1_watch_reconnect_and_compaction_stats_and_static_token_fast_path failed\n";
        return 1;
    }
    std::cout << "t22_bugfix_regressions passed\n";
    return 0;
}
