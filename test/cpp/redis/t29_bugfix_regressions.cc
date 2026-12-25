#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-redis/async/client.h>
#include <galay/cpp/galay-redis/async/conn_pool.h>
#include <galay/cpp/galay-redis/async/topology_client.h>
#include <galay/cpp/galay-redis/base/redis_error.h>
#include <galay/cpp/galay-redis/base/redis_url.h>
#include <galay/cpp/galay-redis/base/redis_value.h>
#include <galay/cpp/galay-redis/protoc/builder.h>
#include <galay/cpp/galay-redis/protoc/redis_protocol.h>
#include <galay/cpp/galay-redis/sync/redis_session.h>
#include <galay/cpp/galay-utils/buffer/ring_buffer.hpp>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace
{
    static_assert(galay::redis::RedisExchangeOperation::kSupportsPostSuspendTimeoutBind,
                  "RedisExchangeOperation must support zero-alloc InlineIoTimeoutTimer");
    static_assert(galay::redis::PoolAcquireAwaitable::kSupportsPostSuspendTimeoutBind,
                  "PoolAcquireAwaitable must support zero-alloc InlineIoTimeoutTimer");
#ifdef GALAY_SSL_FEATURE_ENABLED
    static_assert(galay::redis::detail::RedissExchangeOperation::kSupportsPostSuspendTimeoutBind,
                  "RedissExchangeOperation must support zero-alloc InlineIoTimeoutTimer");
    static_assert(galay::redis::RedissPoolAcquireAwaitable::kSupportsPostSuspendTimeoutBind,
                  "RedissPoolAcquireAwaitable must support zero-alloc InlineIoTimeoutTimer");
#endif

    std::pair<int, uint16_t> create_loopback_listener()
    {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            return {-1, 0};
        }
        int opt = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(fd, 32) != 0) {
            ::close(fd);
            return {-1, 0};
        }

        socklen_t len = sizeof(addr);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            ::close(fd);
            return {-1, 0};
        }
        return {fd, ntohs(addr.sin_port)};
    }

    int accept_with_timeout(int listen_fd, int timeout_ms = 3000)
    {
        pollfd pfd{};
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, timeout_ms) <= 0) {
            return -1;
        }
        return ::accept(listen_fd, nullptr, nullptr);
    }

    bool send_all(int fd, std::string_view data)
    {
        size_t offset = 0;
        while (offset < data.size()) {
            const ssize_t n = ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
            if (n <= 0) {
                return false;
            }
            offset += static_cast<size_t>(n);
        }
        return true;
    }

    std::string recv_some(int fd, int timeout_ms = 2000)
    {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, timeout_ms) <= 0) {
            return {};
        }
        char buf[4096];
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            return {};
        }
        return std::string(buf, static_cast<size_t>(n));
    }

    bool feed_ring_buffer_incremental(std::string_view wire,
                                      size_t chunk_step,
                                      galay::redis::protocol::RedisReply* out_reply)
    {
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(65536);
        galay::redis::protocol::RespParser parser;

        size_t offset = 0;
        while (offset < wire.size()) {
            const size_t writable = rb.writable();
            if (writable == 0) {
                return false;
            }
            const size_t to_write = std::min({chunk_step, writable, wire.size() - offset});
            if (rb.try_write_batch(wire.substr(offset, to_write)) != to_write) {
                return false;
            }
            offset += to_write;

            struct iovec rvecs[2];
            const size_t count = rb.get_read_iovecs(rvecs, 2);
            if (count == 0) {
                return false;
            }
            for (size_t idx = 0; idx < count; ++idx) {
                auto res = parser.parse_incremental(
                    static_cast<const char*>(rvecs[idx].iov_base), rvecs[idx].iov_len, out_reply);
                if (res.consumed > 0) {
                    rb.consume(res.consumed);
                }
                if (res.state == galay::redis::protocol::IncrementalParseState::kError) {
                    return false;
                }
                if (res.state == galay::redis::protocol::IncrementalParseState::kComplete) {
                    return offset == wire.size() && rb.readable() == 0 && !parser.has_pending_state();
                }
            }
        }
        return false;
    }

    // 1. Stateful incremental RespParser, >64 KiB payloads over 64 KiB RingBuffer,
    //    RESP3 streamed frames ($?, *?, %?, ~?), VerbatimString, and std::from_chars doubles.
    bool test_incremental_resp_and_resp3_streaming()
    {
        // A) 256 KiB BulkString streamed through a 64 KiB RingBuffer in prime-sized chunks
        std::string large_payload(262144, '\0');
        for (size_t i = 0; i < large_payload.size(); ++i) {
            large_payload[i] = static_cast<char>('a' + (i % 26));
        }
        const std::string large_wire =
            "$" + std::to_string(large_payload.size()) + "\r\n" + large_payload + "\r\n";

        for (const size_t step : {size_t(7), size_t(4093), size_t(32768)}) {
            galay::redis::protocol::RedisReply reply;
            if (!feed_ring_buffer_incremental(large_wire, step, &reply) ||
                !reply.is_bulk_string() ||
                reply.as_string_view() != large_payload) {
                std::cerr << "[FAIL] incremental 256 KiB bulk string failed for step=" << step << "\n";
                return false;
            }
        }

        // B) RESP3 streamed bulk string ($? ... ;0\r\n) split 1 byte at a time
        {
            const std::string_view streamed_bulk =
                "$?\r\n;5\r\nhello\r\n;6\r\n world\r\n;1\r\n!\r\n;0\r\n";
            galay::redis::protocol::RedisReply reply;
            if (!feed_ring_buffer_incremental(streamed_bulk, 1, &reply) ||
                !reply.is_bulk_string() ||
                reply.as_string_view() != "hello world!") {
                std::cerr << "[FAIL] RESP3 streamed bulk string ($?) failed\n";
                return false;
            }
        }

        // C) RESP3 streamed array (*?), map (%?), and set (~?) terminated by .\r\n
        {
            const std::string_view streamed_agg =
                "*?\r\n"
                "+alpha\r\n"
                "$?\r\n;3\r\nfoo\r\n;3\r\nbar\r\n;0\r\n"
                "%?\r\n+k1\r\n:42\r\n+k2\r\n#t\r\n.\r\n"
                "~?\r\n:7\r\n:8\r\n.\r\n"
                ".\r\n";
            galay::redis::protocol::RedisReply reply;
            if (!feed_ring_buffer_incremental(streamed_agg, 3, &reply) || !reply.is_array()) {
                std::cerr << "[FAIL] RESP3 streamed aggregates (*?/%?/~?) failed\n";
                return false;
            }
            galay::redis::RedisValue root(std::move(reply));
            const auto arr = root.to_array(); // Zero-copy RedisArrayView
            if (arr.size() != 4 ||
                arr[0].to_status_view() != "alpha" ||
                arr[1].to_string_view() != "foobar" ||
                !arr[2].is_map() ||
                !arr[3].is_set()) {
                std::cerr << "[FAIL] RESP3 streamed aggregate contents mismatch\n";
                return false;
            }
            const auto map_val = arr[2].to_map();
            const auto set_val = arr[3].to_set();
            if (map_val.size() != 2 || map_val.at("k1").to_integer() != 42 ||
                !map_val.at("k2").to_bool() || set_val.size() != 2 ||
                set_val[0].to_integer() != 7 || set_val[1].to_integer() != 8) {
                std::cerr << "[FAIL] RESP3 streamed map/set contents mismatch\n";
                return false;
            }
        }

        // D) VerbatimString (=) 4-byte format prefix validation & extraction
        {
            galay::redis::protocol::RedisReply txt_reply;
            if (!feed_ring_buffer_incremental("=15\r\ntxt:Some string\r\n", 2, &txt_reply) ||
                !txt_reply.is_verbatim_string()) {
                std::cerr << "[FAIL] VerbatimString txt: parse failed\n";
                return false;
            }
            galay::redis::RedisValue verb_val(std::move(txt_reply));
            if (!verb_val.is_verb() ||
                verb_val.verb_format() != "txt" ||
                verb_val.verb_payload() != "Some string" ||
                verb_val.to_verb() != "txt:Some string") {
                std::cerr << "[FAIL] VerbatimString format/payload accessor mismatch\n";
                return false;
            }

            galay::redis::protocol::RedisReply bad_verb;
            if (feed_ring_buffer_incremental("=3\r\ntxt\r\n", 16, &bad_verb) ||
                feed_ring_buffer_incremental("=6\r\ntxtabc\r\n", 16, &bad_verb)) {
                std::cerr << "[FAIL] malformed VerbatimString without fmt: prefix must fail\n";
                return false;
            }
        }

        // E) Locale-independent std::from_chars double parsing (inf, -inf, nan, subnormal underflow)
        {
            galay::redis::protocol::RedisReply r_inf;
            galay::redis::protocol::RedisReply r_ninf;
            galay::redis::protocol::RedisReply r_nan;
            galay::redis::protocol::RedisReply r_subnormal;
            galay::redis::protocol::RedisReply r_overflow;
            if (!feed_ring_buffer_incremental(",inf\r\n", 2, &r_inf) || !std::isinf(r_inf.as_double()) || r_inf.as_double() < 0 ||
                !feed_ring_buffer_incremental(",-inf\r\n", 2, &r_ninf) || !std::isinf(r_ninf.as_double()) || r_ninf.as_double() > 0 ||
                !feed_ring_buffer_incremental(",nan\r\n", 2, &r_nan) || !std::isnan(r_nan.as_double()) ||
                !feed_ring_buffer_incremental(",1e-400\r\n", 3, &r_subnormal) || r_subnormal.as_double() != 0.0 ||
                feed_ring_buffer_incremental(",1e400\r\n", 8, &r_overflow)) {
                std::cerr << "[FAIL] RESP3 double boundary parsing failed\n";
                return false;
            }
        }

        // F) Direct builder encoding into m_encoded
        {
            galay::redis::RedisCommandBuilder builder;
            auto cmd = builder.setex("cache:1", int64_t{9876543210LL}, "val");
            if (cmd.encoded != "*4\r\n$5\r\nSETEX\r\n$7\r\ncache:1\r\n$10\r\n9876543210\r\n$3\r\nval\r\n") {
                std::cerr << "[FAIL] RedisCommandBuilder direct int64 encoding mismatch\n";
                return false;
            }
        }

        return true;
    }

    // 2. Deterministic zero-regex URL parser (IPv6 + version separation + kUrlInvalid)
    bool test_url_parser_and_ipv6_resp_version()
    {
        struct InvalidUrlCase
        {
            std::string_view url;
            galay::redis::RedisErrorType expected_error;
        };
        for (const auto& tc : {
                 InvalidUrlCase{"", galay::redis::RedisErrorType::kUrlInvalid},
                 InvalidUrlCase{"http://127.0.0.1:6379", galay::redis::RedisErrorType::kUrlInvalid},
                 InvalidUrlCase{"redis://", galay::redis::RedisErrorType::kUrlInvalid},
                 InvalidUrlCase{"redis://[::1:6379", galay::redis::RedisErrorType::kUrlInvalid},
                 InvalidUrlCase{"redis://127.0.0.1:0", galay::redis::RedisErrorType::kPortInvalid},
                 InvalidUrlCase{"redis://127.0.0.1:70000", galay::redis::RedisErrorType::kPortInvalid},
                 InvalidUrlCase{"redis://127.0.0.1:abc", galay::redis::RedisErrorType::kUrlInvalid},
                 InvalidUrlCase{"redis://127.0.0.1/not_a_db", galay::redis::RedisErrorType::kUrlInvalid},
                 InvalidUrlCase{"redis://127.0.0.1/?version=5", galay::redis::RedisErrorType::kVersionInvalid},
             }) {
            auto res = galay::redis::detail::parse_redis_url(tc.url);
            if (res.has_value() || res.error().type() != tc.expected_error) {
                std::cerr << "[FAIL] unexpected URL parse result for: " << tc.url << "\n";
                return false;
            }
        }

        auto v6_resp3 = galay::redis::detail::parse_redis_url(
            "redis://alice:s%3Acret@[::1]:6385/4?version=3&client_name=svc");
        if (!v6_resp3.has_value() ||
            v6_resp3->scheme != "redis" ||
            v6_resp3->ip_type != galay::kernel::IPType::IPV6 ||
            v6_resp3->host != "::1" ||
            v6_resp3->port != 6385 ||
            v6_resp3->username != "alice" ||
            v6_resp3->password != "s:cret" ||
            v6_resp3->db_index != 4 ||
            !v6_resp3->has_version ||
            v6_resp3->version != 3 ||
            v6_resp3->client_name != "svc") {
            std::cerr << "[FAIL] IPv6 + RESP3 URL parse mismatch\n";
            return false;
        }

        auto v6_default = galay::redis::detail::parse_redis_url("rediss://[::1]/2");
        if (!v6_default.has_value() ||
            v6_default->scheme != "rediss" ||
            v6_default->ip_type != galay::kernel::IPType::IPV6 ||
            v6_default->port != 6380 ||
            v6_default->db_index != 2 ||
            v6_default->has_version ||
            v6_default->version != 2) {
            std::cerr << "[FAIL] IPv6 default version must stay 2 (not overwritten by IPV6 enum)\n";
            return false;
        }

        return true;
    }

    // 3. Sync Connection & RedisSession: persistent unread TCP bytes across receive_reply(),
    //    HELLO 3 without password, localhost DNS, and disconnect on AUTH/SELECT failure.
    bool test_sync_session_buffering_hello3_and_auth_cleanup()
    {
        auto [listen_fd, port] = create_loopback_listener();
        if (listen_fd < 0) {
            return false;
        }

        std::atomic<bool> server_ok{true};
        std::string hello3_wire;

        std::thread server_thread([&]() {
            // Conn 1: RESP3 HELLO 3 with empty password + 2 pipelined replies sent in ONE send()
            {
                const int c = accept_with_timeout(listen_fd);
                if (c < 0) {
                    server_ok = false;
                    return;
                }
                hello3_wire = recv_some(c);
                if (!send_all(c, "%1\r\n$5\r\nproto\r\n:3\r\n")) {
                    server_ok = false;
                }
                if (recv_some(c).empty() || !send_all(c, "+PONG\r\n$9\r\nframe-two\r\n")) {
                    server_ok = false;
                }
                ::close(c);
            }

            // Conn 2: AUTH failure must disconnect client fd
            {
                const int c = accept_with_timeout(listen_fd);
                if (c < 0) {
                    server_ok = false;
                    return;
                }
                if (recv_some(c).empty() || !send_all(c, "-WRONGPASS bad secret\r\n")) {
                    server_ok = false;
                }
                ::close(c);
            }

            // Conn 3: SELECT failure must disconnect client fd
            {
                const int c = accept_with_timeout(listen_fd);
                if (c < 0) {
                    server_ok = false;
                    return;
                }
                if (recv_some(c).empty() || !send_all(c, "-ERR invalid DB index\r\n")) {
                    server_ok = false;
                }
                ::close(c);
            }
        });

        bool ok = true;
        {
            galay::redis::RedisSessionConfig cfg;
            cfg.version = 3;
            cfg.connect_timeout_ms = 2000;
            cfg.send_timeout_ms = 2000;
            cfg.recv_timeout_ms = 2000;
            galay::redis::RedisSession session(cfg);

            auto c1 = session.connect("localhost", port, "", "", 0, 3);
            if (!c1.has_value()) {
                std::cerr << "[FAIL] sync session HELLO 3 connect failed: " << c1.error().message() << "\n";
                ok = false;
            } else {
                galay::redis::RedisCommandBuilder pipe_builder;
                pipe_builder.append("PING").append("GET", std::array<std::string_view, 1>{"k"});
                auto p_res = session.pipeline(pipe_builder.encoded(), pipe_builder.size());
                if (!p_res.has_value() || p_res->size() != 2 ||
                    (*p_res)[0].to_status() != "PONG" ||
                    (*p_res)[1].to_string() != "frame-two") {
                    std::cerr << "[FAIL] sync session lost buffered second frame in single TCP packet\n";
                    ok = false;
                }
            }

            // Reconnect on same session with wrong password -> must fail AND close fd
            auto c2 = session.connect("127.0.0.1", port, "", "badpw", 0, 2);
            if (c2.has_value() ||
                c2.error().type() != galay::redis::RedisErrorType::kAuth ||
                session.is_connected()) {
                std::cerr << "[FAIL] sync session left fd open after AUTH failure\n";
                ok = false;
            }

            // Connect with failing SELECT -> must fail AND close fd
            auto c3 = session.connect("127.0.0.1", port, "", "", 99, 2);
            if (c3.has_value() || session.is_connected()) {
                std::cerr << "[FAIL] sync session left fd open after SELECT failure\n";
                ok = false;
            }
        }

        server_thread.join();
        ::close(listen_fd);

        if (!ok || !server_ok ||
            hello3_wire.find("HELLO\r\n$1\r\n3\r\n") == std::string::npos ||
            hello3_wire.find("AUTH") != std::string::npos) {
            std::cerr << "[FAIL] sync HELLO 3 empty-password wire mismatch\n";
            return false;
        }
        return true;
    }

    // 4. Async >64 KiB reply, 0-arg UNSUBSCRIBE/PUNSUBSCRIBE tracking, and ConnectionPool
    //    (Owner-Scheduler LIFO, version=3, dirty PubSub eviction, waiter wakeup on slot destroy).
    bool test_async_large_reply_pubsub_and_pool()
    {
        auto [client_listen_fd, client_port] = create_loopback_listener();
        auto [pool_listen_fd, pool_port] = create_loopback_listener();
        if (client_listen_fd < 0 || pool_listen_fd < 0) {
            if (client_listen_fd >= 0) ::close(client_listen_fd);
            if (pool_listen_fd >= 0) ::close(pool_listen_fd);
            return false;
        }

        std::string expected_big(180000, 'Z');
        for (size_t i = 0; i < expected_big.size(); i += 17) {
            expected_big[i] = static_cast<char>('0' + (i % 10));
        }

        std::atomic<bool> server_ok{true};
        std::atomic<int> pool_accept_count{0};
        std::atomic<int> pool_hello3_count{0};

        std::thread client_server([&]() {
            const int c = accept_with_timeout(client_listen_fd);
            if (c < 0) {
                server_ok = false;
                return;
            }
            // 1) GET big -> 180 KiB bulk string sent in chunks
            if (recv_some(c).empty()) {
                server_ok = false;
                ::close(c);
                return;
            }
            const std::string header = "$" + std::to_string(expected_big.size()) + "\r\n";
            if (!send_all(c, header) ||
                !send_all(c, std::string_view(expected_big).substr(0, 70000)) ||
                !send_all(c, std::string_view(expected_big).substr(70000)) ||
                !send_all(c, "\r\n")) {
                server_ok = false;
                ::close(c);
                return;
            }

            // 2) SUBSCRIBE ch1 ch2 -> 2 frames
            if (recv_some(c).empty() ||
                !send_all(c,
                          "*3\r\n$9\r\nsubscribe\r\n$3\r\nch1\r\n:1\r\n"
                          "*3\r\n$9\r\nsubscribe\r\n$3\r\nch2\r\n:2\r\n")) {
                server_ok = false;
                ::close(c);
                return;
            }

            // 3) 0-arg UNSUBSCRIBE while subscribed to 2 channels -> 2 frames!
            if (recv_some(c).empty() ||
                !send_all(c,
                          "*3\r\n$11\r\nunsubscribe\r\n$3\r\nch1\r\n:1\r\n"
                          "*3\r\n$11\r\nunsubscribe\r\n$3\r\nch2\r\n:0\r\n")) {
                server_ok = false;
                ::close(c);
                return;
            }

            // 4) 0-arg UNSUBSCRIBE while subscribed to 0 channels -> 1 frame!
            if (recv_some(c).empty() ||
                !send_all(c, "*3\r\n$11\r\nunsubscribe\r\n$-1\r\n:0\r\n")) {
                server_ok = false;
                ::close(c);
                return;
            }

            ::close(c);
        });

        std::thread pool_server([&]() {
            // Serve 2 sequential connections for max_connections=1 pool:
            // Conn 1: HELLO 3 -> PING (fast path) -> SUBSCRIBE dirty -> evicted on release!
            // Conn 2: woken waiter creates replacement connection -> HELLO 3 -> PING!
            for (int idx = 0; idx < 2; ++idx) {
                const int c = accept_with_timeout(pool_listen_fd);
                if (c < 0) {
                    server_ok = false;
                    return;
                }
                ++pool_accept_count;
                const std::string hello = recv_some(c);
                if (hello.find("HELLO\r\n$1\r\n3\r\n") != std::string::npos) {
                    ++pool_hello3_count;
                }
                if (!send_all(c, "%1\r\n$5\r\nproto\r\n:3\r\n")) {
                    server_ok = false;
                    ::close(c);
                    return;
                }

                while (true) {
                    const std::string req = recv_some(c, 1500);
                    if (req.empty()) {
                        break;
                    }
                    if (req.find("SUBSCRIBE") != std::string::npos) {
                        (void)send_all(c, ">3\r\n$9\r\nsubscribe\r\n$4\r\ndirt\r\n:1\r\n");
                    } else {
                        (void)send_all(c, "+PONG\r\n");
                    }
                }
                ::close(c);
            }
        });

        galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(1)
            .build();
        if (!runtime.start()) {
            ::close(client_listen_fd);
            ::close(pool_listen_fd);
            client_server.join();
            pool_server.join();
            return false;
        }

        auto* scheduler = runtime.get_io_scheduler(0);
        auto task_fn = [&]() -> galay::kernel::Task<bool> {
            galay::redis::RedisCommandBuilder builder;

            // Part A: Async 180 KiB bulk string & 0-arg UNSUBSCRIBE tracking
            {
                auto client = galay::redis::RedisClientBuilder()
                    .scheduler(scheduler)
                    .buffer_size(65536)
                    .send_timeout(1500ms)
                    .recv_timeout(1500ms)
                    .build();

                auto conn = co_await client.connect("localhost", client_port).timeout(1500ms);
                if (!conn) {
                    co_return false;
                }

                auto big_res = co_await client.command(builder.get("big")).timeout(2000ms);
                if (!big_res || !big_res->has_value() || big_res->value().size() != 1 ||
                    big_res->value()[0].to_string_view() != expected_big) {
                    co_return false;
                }

                auto sub_res = co_await client.command(
                    builder.subscribe(std::vector<std::string>{"ch1", "ch2"})).timeout(1500ms);
                if (!sub_res || !sub_res->has_value() || sub_res->value().size() != 2 ||
                    !client.is_subscribed() || client.subscribed_channel_count() != 2 ||
                    !client.is_dirty()) {
                    co_return false;
                }

                auto unsub_all = co_await client.command(builder.unsubscribe()).timeout(1500ms);
                if (!unsub_all || !unsub_all->has_value() || unsub_all->value().size() != 2 ||
                    client.is_subscribed() || client.subscribed_channel_count() != 0) {
                    co_return false;
                }

                auto unsub_zero = co_await client.command(builder.unsubscribe()).timeout(1500ms);
                if (!unsub_zero || !unsub_zero->has_value() || unsub_zero->value().size() != 1) {
                    co_return false;
                }

                (void)co_await client.close();
            }

            // Part B: Pool version=3, Owner-Scheduler LIFO reuse, dirty eviction + waiter wakeup
            {
                auto pool_cfg = galay::redis::ConnectionPoolConfig::create("localhost", pool_port, 1, 1);
                pool_cfg.initial_connections = 1;
                pool_cfg.version = 3;
                pool_cfg.connect_timeout = 1500ms;
                pool_cfg.acquire_timeout = 2000ms;

                galay::redis::RedisConnectionPool pool(scheduler, pool_cfg);
                auto init_res = co_await pool.initialize().timeout(1500ms);
                if (!init_res) {
                    co_return false;
                }

                auto acq1 = co_await pool.acquire().timeout(1500ms);
                if (!acq1) {
                    co_return false;
                }
                auto* first_client_ptr = acq1.value()->get();
                auto p1 = co_await first_client_ptr->command(builder.ping()).timeout(1500ms);
                if (!p1 || !p1->has_value() || p1->value()[0].to_status() != "PONG") {
                    co_return false;
                }
                pool.release(std::move(acq1.value()));

                // Owner-Scheduler LIFO must hand back the exact same live client without reconnecting!
                auto acq2 = co_await pool.acquire().timeout(1500ms);
                if (!acq2 || acq2.value()->get() != first_client_ptr || pool_accept_count.load() != 1) {
                    co_return false;
                }

                // Spawn a waiter while max_connections=1 is saturated
                std::atomic<bool> waiter_done{false};
                std::atomic<bool> waiter_ok{false};
                auto waiter_task = [&]() -> galay::kernel::Task<void> {
                    auto waited = co_await pool.acquire().timeout(2000ms);
                    if (waited && waited.value() && waited.value()->get() != nullptr) {
                        galay::redis::RedisCommandBuilder wb;
                        auto wp = co_await waited.value()->get()->command(wb.ping()).timeout(1500ms);
                        if (wp && wp->has_value() && wp->value()[0].to_status() == "PONG") {
                            waiter_ok.store(true, std::memory_order_release);
                        }
                        pool.release(std::move(waited.value()));
                    }
                    waiter_done.store(true, std::memory_order_release);
                };
                galay::kernel::schedule_task(scheduler, waiter_task());
                co_await galay::kernel::sleep(15ms);

                // Taint acq2 with SUBSCRIBE, then release -> pool must evict dirty slot AND wake waiter!
                auto sub_dirty = co_await acq2.value()->get()->command(builder.subscribe("dirt")).timeout(1500ms);
                if (!sub_dirty || !acq2.value()->get()->is_dirty()) {
                    co_return false;
                }
                pool.release(std::move(acq2.value()));

                for (int i = 0; i < 100 && !waiter_done.load(std::memory_order_acquire); ++i) {
                    co_await galay::kernel::sleep(10ms);
                }
                pool.shutdown();
                if (!waiter_done.load(std::memory_order_acquire) || !waiter_ok.load(std::memory_order_acquire)) {
                    co_return false;
                }
            }

            co_return true;
        };

        auto join = runtime.spawn_io(task_fn());
        bool ok = false;
        if (join) {
            auto joined = join->join();
            ok = joined.has_value() && *joined;
        }
        runtime.stop();
        client_server.join();
        pool_server.join();
        ::close(client_listen_fd);
        ::close(pool_listen_fd);

        if (!ok || !server_ok || pool_accept_count.load() != 2 || pool_hello3_count.load() != 2) {
            std::cerr << "[FAIL] async large reply / pubsub / pool regression failed (accepts="
                      << pool_accept_count.load() << " hello3=" << pool_hello3_count.load() << ")\n";
            return false;
        }
        return true;
    }

    // 5. Topology: concurrent AsyncMutex socket serialization, dynamic node UAF immunity,
    //    Singleflight refresh_slots, replica READONLY + master fallback, and max_attempts.
    bool test_topology_concurrency_singleflight_and_readonly()
    {
        auto [master_fd, master_port] = create_loopback_listener();
        auto [replica_fd, replica_port] = create_loopback_listener();
        auto [loop_fd, loop_port] = create_loopback_listener();
        if (master_fd < 0 || replica_fd < 0 || loop_fd < 0) {
            if (master_fd >= 0) ::close(master_fd);
            if (replica_fd >= 0) ::close(replica_fd);
            if (loop_fd >= 0) ::close(loop_fd);
            return false;
        }

        // Closed port for dead replica fallback test
        uint16_t dead_replica_port = 0;
        {
            auto [dead_fd, dp] = create_loopback_listener();
            dead_replica_port = dp;
            if (dead_fd >= 0) ::close(dead_fd);
        }

        std::atomic<bool> stop_servers{false};
        std::atomic<int> slots_query_count{0};
        std::atomic<int> replica_readonly_count{0};
        std::atomic<int> replica_get_count{0};
        std::atomic<int> master_get_count{0};
        std::atomic<int> loop_set_count{0};
        std::atomic<bool> close_replica_after_two_gets{false};

        std::thread master_thread([&]() {
            std::vector<int> clients;
            while (!stop_servers.load(std::memory_order_acquire)) {
                std::vector<pollfd> pfds;
                pfds.reserve(1 + clients.size());
                pfds.push_back(pollfd{master_fd, POLLIN, 0});
                for (int cfd : clients) {
                    pfds.push_back(pollfd{cfd, POLLIN, 0});
                }
                if (::poll(pfds.data(), pfds.size(), 50) <= 0) {
                    continue;
                }
                if ((pfds[0].revents & POLLIN) != 0) {
                    const int accepted = ::accept(master_fd, nullptr, nullptr);
                    if (accepted >= 0) {
                        clients.push_back(accepted);
                    }
                }
                for (size_t idx = 0; idx < clients.size();) {
                    const int c = clients[idx];
                    if (idx + 1 >= pfds.size() || (pfds[idx + 1].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                        ++idx;
                        continue;
                    }
                    char buf[4096];
                    const ssize_t n = ::recv(c, buf, sizeof(buf), 0);
                    if (n <= 0) {
                        ::close(c);
                        clients.erase(clients.begin() + static_cast<std::ptrdiff_t>(idx));
                        continue;
                    }
                    const std::string_view req(buf, static_cast<size_t>(n));
                    if (req.find("SLOTS") != std::string_view::npos) {
                        ++slots_query_count;
                        std::this_thread::sleep_for(25ms);
                        const std::string mp = std::to_string(master_port);
                        const std::string dp = std::to_string(dead_replica_port);
                        const std::string rp = std::to_string(replica_port);
                        const std::string slots_resp =
                            "*1\r\n*5\r\n:0\r\n:16383\r\n"
                            "*2\r\n$9\r\n127.0.0.1\r\n$" + std::to_string(mp.size()) + "\r\n" + mp + "\r\n"
                            "*2\r\n$9\r\n127.0.0.1\r\n$" + std::to_string(dp.size()) + "\r\n" + dp + "\r\n"
                            "*2\r\n$9\r\n127.0.0.1\r\n$" + std::to_string(rp.size()) + "\r\n" + rp + "\r\n";
                        (void)send_all(c, slots_resp);
                    } else if (req.find("SET") != std::string_view::npos) {
                        (void)send_all(c, "+OK\r\n");
                    } else if (req.find("GET") != std::string_view::npos) {
                        ++master_get_count;
                        (void)send_all(c, "$11\r\nfrom-master\r\n");
                    } else {
                        (void)send_all(c, "+PONG\r\n");
                    }
                    ++idx;
                }
            }
            for (int cfd : clients) {
                ::close(cfd);
            }
        });

        std::thread replica_thread([&]() {
            const int c = accept_with_timeout(replica_fd);
            if (c < 0) {
                return;
            }
            bool ro_mode = false;
            while (!stop_servers.load(std::memory_order_acquire)) {
                const std::string req = recv_some(c, 100);
                if (req.empty()) {
                    continue;
                }
                // Handle sequential commands even if READONLY and GET arrive close together
                size_t pos = 0;
                while (pos < req.size()) {
                    if (req.compare(pos, 18, "*1\r\n$8\r\nREADONLY\r\n") == 0) {
                        ro_mode = true;
                        ++replica_readonly_count;
                        (void)send_all(c, "+OK\r\n");
                        pos += 18;
                        continue;
                    }
                    if (!ro_mode) {
                        const std::string moved =
                            "-MOVED 12182 127.0.0.1:" + std::to_string(master_port) + "\r\n";
                        (void)send_all(c, moved);
                    } else {
                        const int gets = ++replica_get_count;
                        (void)send_all(c, "$12\r\nfrom-replica\r\n");
                        if (close_replica_after_two_gets.load(std::memory_order_acquire) && gets >= 2) {
                            ::close(c);
                            if (replica_fd >= 0) {
                                ::close(replica_fd);
                                replica_fd = -1;
                            }
                            return;
                        }
                    }
                    break;
                }
            }
            ::close(c);
        });

        std::thread loop_thread([&]() {
            const int c = accept_with_timeout(loop_fd, 2000);
            if (c < 0) {
                return;
            }
            while (!stop_servers.load(std::memory_order_acquire)) {
                const std::string req = recv_some(c, 100);
                if (req.empty()) {
                    continue;
                }
                if (req.find("SET") != std::string::npos) {
                    ++loop_set_count;
                }
                const std::string moved =
                    "-MOVED 12182 127.0.0.1:" + std::to_string(loop_port) + "\r\n";
                (void)send_all(c, moved);
            }
            ::close(c);
        });

        galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        if (!runtime.start()) {
            stop_servers.store(true, std::memory_order_release);
            ::close(master_fd);
            ::close(replica_fd);
            ::close(loop_fd);
            master_thread.join();
            replica_thread.join();
            loop_thread.join();
            return false;
        }

        auto* scheduler = runtime.get_io_scheduler(0);
        auto topo_fn = [&]() -> galay::kernel::Task<bool> {
            auto cluster = galay::redis::RedisClusterClientBuilder()
                .scheduler(scheduler)
                .refresh_config({60000ms})
                .retry_config({2})
                .read_policy(galay::redis::RedisReadPolicy::PreferReplica)
                .build();

            galay::redis::RedisClusterNodeAddress seed;
            seed.host = "localhost";
            seed.port = master_port;
            seed.slot_start = 0;
            seed.slot_end = 16383;
            if (auto c = co_await cluster.add_node(seed).timeout(1500ms); !c) {
                co_return false;
            }

            // A) Singleflight: 6 concurrent refresh_slots() calls must coalesce into 1 server query!
            std::atomic<int> refresh_done{0};
            std::atomic<int> refresh_ok{0};
            for (int i = 0; i < 6; ++i) {
                galay::kernel::schedule_task(
                    scheduler,
                    [](galay::redis::RedisClusterClient* cli,
                       std::atomic<int>* ok_cnt,
                       std::atomic<int>* done_cnt) -> galay::kernel::Task<void> {
                        auto r = co_await cli->refresh_slots();
                        if (r && r->has_value()) {
                            ok_cnt->fetch_add(1, std::memory_order_relaxed);
                        }
                        done_cnt->fetch_add(1, std::memory_order_release);
                    }(&cluster, &refresh_ok, &refresh_done));
            }
            while (refresh_done.load(std::memory_order_acquire) < 6) {
                co_await galay::kernel::sleep(5ms);
            }
            if (refresh_ok.load() != 6 || slots_query_count.load() != 1) {
                std::cerr << "[FAIL] singleflight expected 1 query for 6 concurrent callers, got "
                          << slots_query_count.load() << "\n";
                co_return false;
            }

            // Sequential call after completion MUST perform a fresh query (#2)
            auto seq_rf = co_await cluster.refresh_slots();
            if (!seq_rf || !seq_rf->has_value() || slots_query_count.load() != 2) {
                co_return false;
            }

            // B) Replica READONLY + dead replica 1 skipped -> live replica 2 serves GET!
            close_replica_after_two_gets.store(true, std::memory_order_release);
            auto rget1 = co_await cluster.execute("GET", {"foo"}, "foo", true);
            auto rget2 = co_await cluster.execute("GET", {"foo"}, "foo", true);
            if (!rget1 || !rget1->has_value() || rget1->value()[0].to_string() != "from-replica" ||
                !rget2 || !rget2->has_value() || rget2->value()[0].to_string() != "from-replica" ||
                replica_readonly_count.load() != 1 || replica_get_count.load() != 2) {
                std::cerr << "[FAIL] cluster replica READONLY routing mismatch (ro="
                          << replica_readonly_count.load() << " rgets=" << replica_get_count.load() << ")\n";
                co_return false;
            }

            // Replica closed after 2nd GET -> PreferReplica must fall back to Master seamlessly!
            co_await galay::kernel::sleep(10ms);
            auto mget_fallback = co_await cluster.execute("GET", {"foo"}, "foo", true);
            if (!mget_fallback || !mget_fallback->has_value() ||
                mget_fallback->value()[0].to_string() != "from-master" ||
                master_get_count.load() != 1) {
                std::cerr << "[FAIL] cluster replica -> master fallback failed\n";
                co_return false;
            }

            // C) Concurrent writes on same master socket must serialize via AsyncMutex without frame corruption
            std::atomic<int> conc_done{0};
            std::atomic<int> conc_ok{0};
            for (int i = 0; i < 8; ++i) {
                auto writer = [](auto* client, int index, auto* ok, auto* done) -> galay::kernel::Task<void> {
                    auto w = co_await client->execute("SET", {"k" + std::to_string(index), "v"}, "k0", true);
                    if (w && w->has_value() && w->value()[0].to_status() == "OK") {
                        ok->fetch_add(1, std::memory_order_relaxed);
                    }
                    done->fetch_add(1, std::memory_order_release);
                };
                galay::kernel::schedule_task(scheduler, writer(&cluster, i, &conc_ok, &conc_done));
            }
            while (conc_done.load(std::memory_order_acquire) < 8) {
                co_await galay::kernel::sleep(5ms);
            }
            if (conc_ok.load() != 8) {
                std::cerr << "[FAIL] concurrent cluster writes failed (" << conc_ok.load() << "/8)\n";
                co_return false;
            }

            // D) m_retry_config.max_attempts (=2) honored instead of hardcoded 5
            auto loop_cluster = galay::redis::RedisClusterClientBuilder()
                .scheduler(scheduler)
                .retry_config({2})
                .build();
            galay::redis::RedisClusterNodeAddress loop_seed;
            loop_seed.host = "127.0.0.1";
            loop_seed.port = loop_port;
            loop_seed.slot_start = 0;
            loop_seed.slot_end = 16383;
            if (auto lc = co_await loop_cluster.add_node(loop_seed).timeout(1500ms); !lc) {
                co_return false;
            }
            auto loop_res = co_await loop_cluster.execute("SET", {"foo", "bar"}, "foo", false);
            auto loop_retry_res = co_await loop_cluster.execute("SET", {"foo", "bar"}, "foo", true);
            if (!loop_res.has_value() || loop_res->has_value() ||
                !loop_retry_res.has_value() || loop_retry_res->has_value() ||
                loop_set_count.load() != 3) {
                std::cerr << "[FAIL] expected 1 + 2 = 3 SET attempts, got " << loop_set_count.load() << "\n";
                co_return false;
            }

            for (size_t i = 0; i < cluster.node_count(); ++i) {
                if (auto n = cluster.node(i); n.has_value()) {
                    (void)co_await n->get().close();
                }
            }
            for (size_t i = 0; i < loop_cluster.node_count(); ++i) {
                if (auto n = loop_cluster.node(i); n.has_value()) {
                    (void)co_await n->get().close();
                }
            }
            co_return true;
        };

        auto join = runtime.spawn_io(topo_fn());
        bool ok = false;
        if (join) {
            auto joined = join->join();
            ok = joined.has_value() && *joined;
        }

        stop_servers.store(true, std::memory_order_release);
        runtime.stop();
        master_thread.join();
        replica_thread.join();
        loop_thread.join();
        if (master_fd >= 0) ::close(master_fd);
        if (replica_fd >= 0) ::close(replica_fd);
        if (loop_fd >= 0) ::close(loop_fd);

        if (!ok) {
            return false;
        }
        return true;
    }

    // 6. P0-37..P0-39: Off-owner RedisConnectionPool::shutdown(), multi-scheduler owner LIFO flush wakeup,
    //    and immediate 0ms/1ms acquire timeout vs concurrent release race safety.
    bool test_p0_pool_off_owner_shutdown_multischedule_lifo_and_timeout_race()
    {
        auto [listen_fd, port] = create_loopback_listener();
        if (listen_fd < 0) {
            return false;
        }
        std::atomic<bool> stop_srv{false};
        std::thread srv([&]() {
            std::vector<int> fds;
            while (!stop_srv.load(std::memory_order_acquire)) {
                std::vector<pollfd> pfds;
                pfds.push_back(pollfd{listen_fd, POLLIN, 0});
                for (int c : fds) {
                    pfds.push_back(pollfd{c, POLLIN, 0});
                }
                if (::poll(pfds.data(), pfds.size(), 20) <= 0) {
                    continue;
                }
                if ((pfds[0].revents & POLLIN) != 0) {
                    const int c = ::accept(listen_fd, nullptr, nullptr);
                    if (c >= 0) {
                        fds.push_back(c);
                    }
                }
                for (size_t i = 0; i < fds.size();) {
                    if (i + 1 >= pfds.size() || (pfds[i + 1].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                        ++i;
                        continue;
                    }
                    char buf[512];
                    const ssize_t n = ::recv(fds[i], buf, sizeof(buf), 0);
                    if (n <= 0) {
                        ::close(fds[i]);
                        fds.erase(fds.begin() + static_cast<std::ptrdiff_t>(i));
                        continue;
                    }
                    (void)send_all(fds[i], "+PONG\r\n");
                    ++i;
                }
            }
            for (int c : fds) {
                ::close(c);
            }
        });

        galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(2)
            .parallel_scheduler_count(0)
            .build();
        if (!rt.start()) {
            stop_srv.store(true, std::memory_order_release);
            srv.join();
            ::close(listen_fd);
            return false;
        }
        auto* sched0 = rt.get_io_scheduler(0);
        auto* sched1 = rt.get_io_scheduler(1);

        auto cfg = galay::redis::ConnectionPoolConfig::create("127.0.0.1", port, 1, 1);
        cfg.initial_connections = 1;
        cfg.acquire_timeout = 1000ms;
        auto pool = std::make_unique<galay::redis::RedisConnectionPool>(sched0, cfg);

        // Initialize on owner sched0 and hold sole connection
        std::atomic<bool> init_done{false};
        std::atomic<bool> init_ok{false};
        std::shared_ptr<galay::redis::PooledConnection> held_on_sched0;
        galay::kernel::schedule_task(
            sched0,
            [](galay::redis::RedisConnectionPool* p,
               std::shared_ptr<galay::redis::PooledConnection>* held_out,
               std::atomic<bool>* ok_out,
               std::atomic<bool>* done_out) -> galay::kernel::Task<void> {
                auto ir = co_await p->initialize();
                if (ir) {
                    auto a = co_await p->acquire();
                    if (a) {
                        *held_out = std::move(*a);
                        ok_out->store(true, std::memory_order_release);
                    }
                }
                done_out->store(true, std::memory_order_release);
            }(pool.get(), &held_on_sched0, &init_ok, &init_done));
        for (int i = 0; i < 200 && !init_done.load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(5ms);
        }

        // P0-38 & P0-39: Off-owner sched1 first tests immediate 2ms timeout while saturated,
        // then waits while sched0 releases into owner LIFO -> must flush & wake sched1 waiter!
        std::atomic<bool> sched1_parked{false};
        std::atomic<bool> sched1_done{false};
        std::atomic<bool> sched1_ok{false};
        if (init_ok.load(std::memory_order_acquire)) {
            galay::kernel::schedule_task(
                sched1,
                [](galay::redis::RedisConnectionPool* p,
                   std::atomic<bool>* parked_out,
                   std::atomic<bool>* ok_out,
                   std::atomic<bool>* done_out) -> galay::kernel::Task<void> {
                    auto fast_to = co_await p->acquire().timeout(2ms);
                    if (fast_to.has_value()) {
                        done_out->store(true, std::memory_order_release);
                        co_return;
                    }
                    parked_out->store(true, std::memory_order_release);
                    auto cross = co_await p->acquire().timeout(1500ms);
                    if (cross && *cross && (*cross)->get() != nullptr) {
                        p->release(std::move(*cross));
                        ok_out->store(true, std::memory_order_release);
                    }
                    done_out->store(true, std::memory_order_release);
                }(pool.get(), &sched1_parked, &sched1_ok, &sched1_done));

            for (int i = 0; i < 200 && !sched1_parked.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(2ms);
            }
            std::this_thread::sleep_for(5ms);

            // Release on owner sched0 while sched1 waiter is parked
            galay::kernel::schedule_task(
                sched0,
                [](galay::redis::RedisConnectionPool* p,
                   std::shared_ptr<galay::redis::PooledConnection> conn) -> galay::kernel::Task<void> {
                    p->release(std::move(conn));
                    co_return;
                }(pool.get(), std::move(held_on_sched0)));

            for (int i = 0; i < 300 && !sched1_done.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(5ms);
            }
        }

        // P0-37: Re-park connection in sched0 owner LIFO, then call shutdown() from foreign sched1!
        std::atomic<bool> off_shutdown_done{false};
        if (sched1_ok.load(std::memory_order_acquire)) {
            std::atomic<bool> reparked{false};
            galay::kernel::schedule_task(
                sched0,
                [](galay::redis::RedisConnectionPool* p,
                   std::atomic<bool>* reparked_out) -> galay::kernel::Task<void> {
                    auto a = co_await p->acquire().timeout(1000ms);
                    if (a && *a) {
                        p->release(std::move(*a));
                    }
                    reparked_out->store(true, std::memory_order_release);
                }(pool.get(), &reparked));
            for (int i = 0; i < 200 && !reparked.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(5ms);
            }
            galay::kernel::schedule_task(
                sched1,
                [](galay::redis::RedisConnectionPool* p,
                   std::atomic<bool>* done_out) -> galay::kernel::Task<void> {
                    p->shutdown();
                    done_out->store(true, std::memory_order_release);
                    co_return;
                }(pool.get(), &off_shutdown_done));
            for (int i = 0; i < 200 && !off_shutdown_done.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(5ms);
            }
            std::this_thread::sleep_for(15ms);
            pool.reset();
        }

        rt.stop();
        stop_srv.store(true, std::memory_order_release);
        srv.join();
        ::close(listen_fd);
        return init_ok.load() && sched1_ok.load() && off_shutdown_done.load();
    }

    int count_open_fds_in_range(int max_fd = 512)
    {
        int count = 0;
        for (int fd = 0; fd < max_fd; ++fd) {
            if (::fcntl(fd, F_GETFD) != -1) {
                ++count;
            }
        }
        return count;
    }

    // 7. P1-60..P1-65: RespParser aggregate cap, exchange config timer cancellation on early destroy,
    //    chained ASK redirects + ASKING error validation, and lazy 0-FD idle RedissClient construction.
    bool test_p1_resp_cap_chained_ask_timer_cancel_and_lazy_rediss_fd()
    {
        // P1-60: Configurable aggregate element bound enforced on fixed & streamed arrays/sets/pushes & maps/attrs
        {
            galay::redis::protocol::RespParser parser;
            parser.set_max_aggregate_elements(4);

            const std::string bad_arr = "*5\r\n:1\r\n:2\r\n:3\r\n:4\r\n:5\r\n";
            auto r_arr = parser.parse(bad_arr.data(), bad_arr.size());
            if (r_arr.has_value() || r_arr.error() != galay::redis::protocol::ParseError::kInvalidLength) {
                std::cerr << "[FAIL] P1-60 array exceeding max_aggregate_elements was not rejected\n";
                return false;
            }

            parser.reset();
            const std::string bad_stream_arr = "*?\r\n:1\r\n:2\r\n:3\r\n:4\r\n:5\r\n.\r\n";
            auto r_sarr = parser.parse(bad_stream_arr.data(), bad_stream_arr.size());
            if (r_sarr.has_value() || r_sarr.error() != galay::redis::protocol::ParseError::kInvalidLength) {
                std::cerr << "[FAIL] P1-60 streamed *? exceeding max_aggregate_elements was not rejected\n";
                return false;
            }

            parser.reset();
            // Maps allow max_aggregate_elements / 2 pairs (= 2 pairs when max is 4)
            const std::string bad_map = "%3\r\n+a\r\n:1\r\n+b\r\n:2\r\n+c\r\n:3\r\n";
            galay::redis::protocol::RedisReply inc_reply;
            auto r_map = parser.parse_incremental(bad_map.data(), bad_map.size(), &inc_reply);
            if (r_map.state != galay::redis::protocol::IncrementalParseState::kError ||
                r_map.error != galay::redis::protocol::ParseError::kInvalidLength) {
                std::cerr << "[FAIL] P1-60 map exceeding max_aggregate_elements/2 was not rejected\n";
                return false;
            }

            parser.reset();
            const std::string ok_map = "%2\r\n+a\r\n:1\r\n+b\r\n:2\r\n";
            auto r_ok = parser.parse(ok_map.data(), ok_map.size());
            if (!r_ok.has_value()) {
                std::cerr << "[FAIL] P1-60 valid map within max_aggregate_elements/2 failed\n";
                return false;
            }
        }

        // P1-63, P1-64, P1-65 under live IO runtime
        auto [silent_fd, silent_port] = create_loopback_listener();
        auto [ask1_fd, ask1_port] = create_loopback_listener();
        auto [ask2_fd, ask2_port] = create_loopback_listener();
        auto [ask3_fd, ask3_port] = create_loopback_listener();
        if (silent_fd < 0 || ask1_fd < 0 || ask2_fd < 0 || ask3_fd < 0) {
            if (silent_fd >= 0) ::close(silent_fd);
            if (ask1_fd >= 0) ::close(ask1_fd);
            if (ask2_fd >= 0) ::close(ask2_fd);
            if (ask3_fd >= 0) ::close(ask3_fd);
            return false;
        }

        std::atomic<bool> stop_all{false};
        std::thread silent_srv([&]() {
            const int c = accept_with_timeout(silent_fd, 1500);
            while (!stop_all.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(10ms);
            }
            if (c >= 0) ::close(c);
        });

        // Node 1 redirects GET k -> ASK Node 2
        std::thread ask1_srv([&]() {
            const int c = accept_with_timeout(ask1_fd, 2000);
            if (c < 0) return;
            while (!stop_all.load(std::memory_order_acquire)) {
                const std::string req = recv_some(c, 50);
                if (req.empty()) continue;
                const std::string resp = "-ASK 12182 127.0.0.1:" + std::to_string(ask2_port) + "\r\n";
                (void)send_all(c, resp);
            }
            ::close(c);
        });

        // Node 2 first accepts ASKING (+OK) and redirects GET -> ASK Node 3 (chained ASK!);
        // on second call (when fail_asking == true), returns -ERR on ASKING itself!
        std::atomic<bool> fail_asking_on_node2{false};
        std::thread ask2_srv([&]() {
            const int c = accept_with_timeout(ask2_fd, 2000);
            if (c < 0) return;
            while (!stop_all.load(std::memory_order_acquire)) {
                const std::string req = recv_some(c, 50);
                if (req.empty()) continue;
                size_t pos = 0;
                while (pos < req.size()) {
                    if (req.compare(pos, 16, "*1\r\n$6\r\nASKING\r\n") == 0) {
                        if (fail_asking_on_node2.load(std::memory_order_acquire)) {
                            (void)send_all(c, "-ERR ASKING denied\r\n");
                        } else {
                            (void)send_all(c, "+OK\r\n");
                        }
                        pos += 16;
                        continue;
                    }
                    const std::string resp = "-ASK 12182 127.0.0.1:" + std::to_string(ask3_port) + "\r\n";
                    (void)send_all(c, resp);
                    break;
                }
            }
            ::close(c);
        });

        // Node 3 expects ASKING (+OK) followed by GET -> returns $11\r\nchained-ok!\r\n
        std::atomic<int> node3_asking_count{0};
        std::thread ask3_srv([&]() {
            const int c = accept_with_timeout(ask3_fd, 2000);
            if (c < 0) return;
            bool armed = false;
            while (!stop_all.load(std::memory_order_acquire)) {
                const std::string req = recv_some(c, 50);
                if (req.empty()) continue;
                size_t pos = 0;
                while (pos < req.size()) {
                    if (req.compare(pos, 16, "*1\r\n$6\r\nASKING\r\n") == 0) {
                        armed = true;
                        node3_asking_count.fetch_add(1, std::memory_order_acq_rel);
                        (void)send_all(c, "+OK\r\n");
                        pos += 16;
                        continue;
                    }
                    if (armed) {
                        armed = false;
                        (void)send_all(c, "$11\r\nchained-ok!\r\n");
                    } else {
                        (void)send_all(c, "-ERR missing ASKING\r\n");
                    }
                    break;
                }
            }
            ::close(c);
        });

        galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        if (!rt.start()) {
            stop_all.store(true, std::memory_order_release);
            silent_srv.join();
            ask1_srv.join();
            ask2_srv.join();
            ask3_srv.join();
            ::close(silent_fd);
            ::close(ask1_fd);
            ::close(ask2_fd);
            ::close(ask3_fd);
            return false;
        }
        auto* sched = rt.get_io_scheduler(0);

        auto test_coro = [&]() -> galay::kernel::Task<bool> {
#ifdef GALAY_SSL_FEATURE_ENABLED
            // P1-65: Constructing 16 idle RedissClient instances must allocate 0 socket FDs!
            const int fds_before = count_open_fds_in_range();
            std::vector<galay::redis::RedissClient> idle_tls_clients;
            idle_tls_clients.reserve(16);
            for (int i = 0; i < 16; ++i) {
                idle_tls_clients.push_back(
                    galay::redis::RedissClientBuilder().scheduler(sched).build());
            }
            const int fds_after = count_open_fds_in_range();
            if (fds_after != fds_before) {
                std::cerr << "[FAIL] P1-65 idle RedissClient leaked FDs: before=" << fds_before
                          << " after=" << fds_after << "\n";
                co_return false;
            }
            for (auto& c : idle_tls_clients) {
                (void)co_await c.close();
            }
            idle_tls_clients.clear();
#endif

            // P1-63: Armed config recv_timeout (40ms) cancelled cleanly when outer .timeout(10ms) destroys op early,
            // then sleep(60ms) past the 40ms config deadline to prove no dangling timer callback fires!
            {
                auto cli = galay::redis::RedisClientBuilder()
                    .scheduler(sched)
                    .send_timeout(40ms)
                    .recv_timeout(40ms)
                    .build();
                auto conn = co_await cli.connect("127.0.0.1", silent_port).timeout(500ms);
                if (!conn.has_value()) {
                    co_return false;
                }
                galay::redis::RedisCommandBuilder b;
                auto timed = co_await cli.command(b.ping()).timeout(10ms);
                if (timed.has_value()) {
                    co_return false;
                }
                (void)co_await cli.close();
                co_await galay::kernel::sleep(60ms);
            }

            // P1-64: Chained ASK redirect (Node 1 -> ASK Node 2 -> ASK Node 3) + ASKING error handling
            {
                auto cluster = galay::redis::RedisClusterClientBuilder()
                    .scheduler(sched)
                    .retry_config({4})
                    .build();
                galay::redis::RedisClusterNodeAddress seed;
                seed.host = "127.0.0.1";
                seed.port = ask1_port;
                seed.slot_start = 0;
                seed.slot_end = 16383;
                if (auto c = co_await cluster.add_node(seed).timeout(1000ms); !c) {
                    co_return false;
                }
                auto chained = co_await cluster.execute("GET", {"foo"}, "foo", true);
                if (!chained || !chained->has_value() ||
                    chained->value().empty() ||
                    chained->value()[0].to_string() != "chained-ok!" ||
                    node3_asking_count.load(std::memory_order_acquire) != 1) {
                    std::cerr << "[FAIL] P1-64 chained ASK redirect failed\n";
                    co_return false;
                }

                fail_asking_on_node2.store(true, std::memory_order_release);
                auto failed_ask = co_await cluster.execute("GET", {"foo"}, "foo", true);
                if (!failed_ask || failed_ask->has_value()) {
                    std::cerr << "[FAIL] P1-64 ASKING error reply was not surfaced as RedisError\n";
                    co_return false;
                }

                for (size_t i = 0; i < cluster.node_count(); ++i) {
                    if (auto n = cluster.node(i); n.has_value()) {
                        (void)co_await n->get().close();
                    }
                }
            }

            co_return true;
        };

        bool ok = false;
        if (auto j = rt.spawn_io(test_coro()); j) {
            auto r = j->join();
            ok = r.has_value() && *r;
        }
        stop_all.store(true, std::memory_order_release);
        rt.stop();
        silent_srv.join();
        ask1_srv.join();
        ask2_srv.join();
        ask3_srv.join();
        ::close(silent_fd);
        ::close(ask1_fd);
        ::close(ask2_fd);
        ::close(ask3_fd);
        return ok;
    }

    bool test_lockfree_topology_snapshot_and_awaitable_move_safety()
    {
        // A reader observes complete, monotonic snapshots from both publishers.
        {
            struct DummySnap
            {
                int generation = 0;
                mutable std::atomic<size_t> refs{1};
            };
            galay::redis::detail::LockFreeSnapshotCell<DummySnap> cell;
            std::atomic<bool> stop_readers{false};
            std::atomic<bool> reader_ok{true};
            std::thread reader([&]() {
                int last_gen = 0;
                while (!stop_readers.load(std::memory_order_acquire)) {
                    auto lease = cell.load();
                    if (!lease || lease->generation < last_gen) {
                        reader_ok.store(false, std::memory_order_release);
                        break;
                    }
                    last_gen = lease->generation;
                }
            });
            for (int g = 1; g <= 256; ++g) {
                auto* next = new DummySnap();
                next->generation = g;
                cell.publish(next);
            }
            stop_readers.store(true, std::memory_order_release);
            reader.join();
            auto final_lease = cell.load();
            if (!reader_ok.load(std::memory_order_acquire) || !final_lease || final_lease->generation != 256) {
                std::cerr << "[FAIL] LockFreeSnapshotCell concurrent read/publish check failed\n";
                return false;
            }
        }

        // 2. RedisExchangeOperation & PoolAcquireAwaitable move construction/assignment safety with config timeouts
        auto [listen_fd, port] = create_loopback_listener();
        if (listen_fd < 0) {
            return false;
        }
        std::thread srv([&]() {
            const int c = accept_with_timeout(listen_fd, 1500);
            if (c >= 0) {
                if (!recv_some(c, 1000).empty()) {
                    (void)send_all(c, "+PONG\r\n");
                }
                ::close(c);
            }
        });

        galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        if (!rt.start()) {
            srv.join();
            ::close(listen_fd);
            return false;
        }
        auto* sched = rt.get_io_scheduler(0);
        auto coro = [&]() -> galay::kernel::Task<bool> {
            auto cli = galay::redis::RedisClientBuilder()
                .scheduler(sched)
                .send_timeout(200ms)
                .recv_timeout(200ms)
                .build();
            if (auto c = co_await cli.connect("127.0.0.1", port).timeout(500ms); !c) {
                co_return false;
            }
            galay::redis::RedisCommandBuilder b;
            auto op1 = cli.command(b.ping());
            auto op2 = std::move(op1);
            op1 = std::move(op2);
            auto reply = co_await std::move(op1);
            (void)co_await cli.close();
            if (!reply || !reply->has_value() || (*reply)->empty() || (*reply)->front().to_status() != "PONG") {
                co_return false;
            }

            auto cfg = galay::redis::ConnectionPoolConfig::create("127.0.0.1", port, 0, 1);
            cfg.initial_connections = 0;
            galay::redis::RedisConnectionPool pool(sched, cfg);
            (void)co_await pool.initialize();
            auto acq1 = pool.acquire();
            auto acq2 = std::move(acq1);
            acq1 = std::move(acq2);
            pool.shutdown();
            co_return true;
        };

        bool ok = false;
        if (auto j = rt.spawn_io(coro()); j) {
            auto r = j->join();
            ok = r.has_value() && *r;
        }
        rt.stop();
        srv.join();
        ::close(listen_fd);
        return ok;
    }

    bool test_sync_io_timeout_defaults()
    {
        auto [listener, port] = create_loopback_listener();
        if (listener < 0) return false;
        bool ok = true;
        for (const bool override_send : {false, true}) {
            galay::redis::protocol::Connection connection;
            if (!connection.connect("127.0.0.1", port, 50) ||
                (override_send && (!connection.set_io_timeouts(50, 50) ||
                                   !connection.set_io_timeouts(100, 0)))) {
                ok = false;
                break;
            }
            const int peer = accept_with_timeout(listener);
            if (peer < 0) {
                ok = false;
                break;
            }
            std::thread server([peer] {
                pollfd event{peer, POLLIN, 0};
                const int ready = ::poll(&event, 1, 500);
                if (::close(peer) != 0 || ready < 0) std::abort();
            });
            auto reply = connection.receive_reply();
            connection.disconnect();
            server.join();
            if (reply || reply.error().type() != galay::redis::RedisErrorType::kTimeout) ok = false;
        }
        return ::close(listener) == 0 && ok;
    }

    bool test_p2_sync_zero_timeout_numeric_valtype_and_sentinel_replica_reuse()
    {
        // P2-38 & P2-39: Connection::connect(..., timeout_ms=0) + set_io_timeouts(0, 0) + numeric ValType lpush/rpush/sadd/srem
        {
            auto [lfd, port] = create_loopback_listener();
            if (lfd < 0) return false;
            constexpr std::array<std::string_view, 6> commands{
                "*4\r\n$5\r\nLPUSH\r\n$8\r\nnum:list\r\n$2\r\n42\r\n$3\r\n3.5\r\n",
                "*4\r\n$5\r\nRPUSH\r\n$8\r\nnum:list\r\n$2\r\n-7\r\n$2\r\nok\r\n",
                "*4\r\n$4\r\nSADD\r\n$7\r\nnum:set\r\n$3\r\n100\r\n$4\r\n2.25\r\n",
                "*4\r\n$4\r\nSREM\r\n$7\r\nnum:set\r\n$3\r\n100\r\n$4\r\n2.25\r\n",
                "*4\r\n$6\r\nLRANGE\r\n$8\r\nnum:list\r\n$20\r\n-9223372036854775808\r\n$19\r\n9223372036854775807\r\n",
                "*4\r\n$4\r\nZADD\r\n$7\r\nnum:set\r\n$23\r\n1.7976931348623157e+308\r\n$2\r\nok\r\n"};
            std::atomic<bool> stop_sync{false};
            size_t cmd_seen = 0;
            std::thread sync_srv([&]() {
                while (cmd_seen < commands.size() && !stop_sync.load(std::memory_order_acquire)) {
                    const int peer = accept_with_timeout(lfd, 200);
                    if (peer < 0) continue;
                    std::string request;
                    while (cmd_seen < commands.size()) {
                        const auto part = recv_some(peer, 1000);
                        if (part.empty()) break;
                        request += part;
                        if (!commands[cmd_seen].starts_with(request)) break;
                        if (request.size() < commands[cmd_seen].size()) continue;
                        if (!send_all(peer, ":2\r\n")) break;
                        ++cmd_seen;
                        request.clear();
                    }
                    if (::close(peer) != 0) std::abort();
                }
            });

            galay::redis::protocol::Connection raw_conn;
            auto c0 = raw_conn.connect("127.0.0.1", port, /*timeout_ms=*/0);
            const bool conn_ok = c0.has_value() &&
                                 raw_conn.set_io_timeouts(50, 50).has_value() &&
                                 raw_conn.set_io_timeouts(0, 0).has_value();
            raw_conn.disconnect();

            galay::redis::RedisSessionConfig s_cfg;
            s_cfg.host = "127.0.0.1";
            s_cfg.port = port;
            s_cfg.connect_timeout_ms = 0;
            galay::redis::RedisSession sess(s_cfg);
            bool num_ok = false;
            if (sess.connect().has_value()) {
                auto r1 = sess.lpush("num:list", int64_t{42}, 3.5);
                auto r2 = sess.rpush("num:list", int64_t{-7}, std::string("ok"));
                auto r3 = sess.sadd("num:set", int64_t{100}, 2.25);
                auto r4 = sess.srem("num:set", int64_t{100}, 2.25);
                auto range = sess.lrange("num:list", std::numeric_limits<int64_t>::min(),
                                         std::numeric_limits<int64_t>::max());
                auto score = sess.zadd("num:set", std::pair{std::numeric_limits<double>::max(), std::string("ok")});
                const auto closed = sess.disconnect();
                num_ok = r1 && r2 && r3 && r4 && range && score && closed;
            }

            stop_sync.store(true, std::memory_order_release);
            sync_srv.join();
            if (::close(lfd) != 0 || !conn_ok || !num_ok || cmd_seen != commands.size()) {
                std::cerr << "[FAIL] P2-38/P2-39 sync timeout_ms=0 or numeric ValType failed\n";
                return false;
            }
        }

        // P2-41: Sentinel refresh reuses unchanged replica connection and closes retired replica
        {
            auto [sent_fd, sent_port] = create_loopback_listener();
            auto [master_fd, master_port] = create_loopback_listener();
            auto [rep1_fd, rep1_port] = create_loopback_listener();
            auto [rep2_fd, rep2_port] = create_loopback_listener();
            if (sent_fd < 0 || master_fd < 0 || rep1_fd < 0 || rep2_fd < 0) {
                if (sent_fd >= 0) ::close(sent_fd);
                if (master_fd >= 0) ::close(master_fd);
                if (rep1_fd >= 0) ::close(rep1_fd);
                if (rep2_fd >= 0) ::close(rep2_fd);
                return false;
            }

            std::atomic<bool> stop_topo{false};
            std::atomic<int> sentinel_phase{1};
            std::atomic<int> rep1_accepts{0};
            std::atomic<int> rep2_accepts{0};
            std::atomic<bool> rep2_closed_seen{false};

            auto serve_node = [&](int lfd, std::atomic<int>* accepts, std::atomic<bool>* closed_flag) {
                std::vector<int> fds;
                while (!stop_topo.load(std::memory_order_acquire)) {
                    std::vector<pollfd> pfds{{lfd, POLLIN, 0}};
                    for (int fd : fds) pfds.push_back(pollfd{fd, POLLIN, 0});
                    if (::poll(pfds.data(), pfds.size(), 15) <= 0) continue;
                    if ((pfds[0].revents & POLLIN) != 0) {
                        const int c = ::accept(lfd, nullptr, nullptr);
                        if (c >= 0) {
                            if (accepts) accepts->fetch_add(1, std::memory_order_acq_rel);
                            fds.push_back(c);
                        }
                    }
                    for (size_t index = pfds.size() - 1; index > 0; --index) {
                        if ((pfds[index].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                            continue;
                        }
                        char buf[256];
                        const ssize_t received = ::recv(pfds[index].fd, buf, sizeof(buf), 0);
                        if (received <= 0) {
                            if (closed_flag) closed_flag->store(true, std::memory_order_release);
                            if (::close(pfds[index].fd) != 0) std::abort();
                            fds.erase(fds.begin() + static_cast<std::ptrdiff_t>(index - 1));
                            continue;
                        }
                        if (!send_all(pfds[index].fd, "+PONG\r\n")) std::abort();
                    }
                }
                for (int fd : fds) ::close(fd);
            };

            auto bulk = [](std::string_view s) {
                return "$" + std::to_string(s.size()) + "\r\n" + std::string(s) + "\r\n";
            };
            std::thread sent_srv([&]() {
                const int c = accept_with_timeout(sent_fd, 2000);
                if (c < 0) return;
                while (!stop_topo.load(std::memory_order_acquire)) {
                    const std::string req = recv_some(c, 30);
                    if (req.empty()) continue;
                    if (req.find("get-master-addr-by-name") != std::string::npos) {
                        const std::string mp = std::to_string(master_port);
                        (void)send_all(c, "*2\r\n" + bulk("127.0.0.1") + bulk(mp));
                    } else if (req.find("replicas") != std::string::npos) {
                        const std::string rp1 = std::to_string(rep1_port);
                        const std::string rp2 = std::to_string(rep2_port);
                        const std::string r1_entry =
                            "*4\r\n" + bulk("ip") + bulk("127.0.0.1") + bulk("port") + bulk(rp1);
                        const std::string r2_entry =
                            "*4\r\n" + bulk("ip") + bulk("127.0.0.1") + bulk("port") + bulk(rp2);
                        if (sentinel_phase.load(std::memory_order_acquire) == 1) {
                            (void)send_all(c, "*2\r\n" + r1_entry + r2_entry);
                        } else {
                            (void)send_all(c, "*1\r\n" + r1_entry);
                        }
                    }
                }
                ::close(c);
            });
            std::thread master_srv([&]() { serve_node(master_fd, nullptr, nullptr); });
            std::thread rep1_srv([&]() { serve_node(rep1_fd, &rep1_accepts, nullptr); });
            std::thread rep2_srv([&]() { serve_node(rep2_fd, &rep2_accepts, &rep2_closed_seen); });

            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(1)
                .parallel_scheduler_count(0)
                .build();
            bool ok = false;
            if (rt.start()) {
                auto* sched = rt.get_io_scheduler(0);
                auto coro = [&]() -> galay::kernel::Task<bool> {
                    auto ms = galay::redis::RedisMasterSlaveClientBuilder()
                        .scheduler(sched)
                        .build();
                    ms.set_sentinel_master_name("mymaster");
                    galay::redis::RedisNodeAddress saddr;
                    saddr.host = "127.0.0.1";
                    saddr.port = sent_port;
                    if (auto sc = co_await ms.add_sentinel(saddr).timeout(1000ms); !sc) {
                        co_return false;
                    }

                    auto rf1 = co_await ms.refresh_from_sentinel();
                    if (!rf1 || !rf1->has_value()) co_return false;

                    // Phase 2: rep1 stays, rep2 is removed -> rep1 must NOT reconnect (accepts == 1), rep2 must close!
                    sentinel_phase.store(2, std::memory_order_release);
                    auto rf2 = co_await ms.refresh_from_sentinel();
                    if (!rf2 || !rf2->has_value()) co_return false;

                    for (int i = 0; i < 40 && !rep2_closed_seen.load(std::memory_order_acquire); ++i) {
                        co_await galay::kernel::sleep(5ms);
                    }
                    auto replicas = galay::redis::RedisMasterSlaveClientBuilder()
                        .scheduler(sched)
                        .read_policy(galay::redis::RedisReadPolicy::PreferReplica)
                        .build();
                    galay::redis::RedisNodeAddress address;
                    address.port = master_port;
                    if (!(co_await replicas.add_replica(address).timeout(1000ms))) co_return false;
                    auto first = replicas.replica(0);
                    if (!first || !(co_await first->get().close())) co_return false;
                    if (!(co_await replicas.add_replica(address).timeout(1000ms))) co_return false;
                    address.port = 0;
                    for (size_t index = 2; index < 65; ++index) {
                        if (co_await replicas.add_replica(address)) co_return false;
                    }
                    if (replicas.replica_count() != 65) co_return false;
                    auto reply = co_await replicas.execute("PING", std::span<const std::string_view>{}, true, false);
                    if (!reply || !reply->has_value() || first->get().is_connected()) {
                        std::cerr << "[FAIL] PreferReplica did not use an existing connection above 64 nodes\n";
                        co_return false;
                    }
                    co_return rep1_accepts.load(std::memory_order_acquire) == 1 &&
                              rep2_accepts.load(std::memory_order_acquire) == 1 &&
                              rep2_closed_seen.load(std::memory_order_acquire);
                };
                if (auto j = rt.spawn_io(coro()); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                rt.stop();
            }

            stop_topo.store(true, std::memory_order_release);
            sent_srv.join();
            master_srv.join();
            rep1_srv.join();
            rep2_srv.join();
            ::close(sent_fd);
            ::close(master_fd);
            ::close(rep1_fd);
            ::close(rep2_fd);
            if (!ok) {
                std::cerr << "[FAIL] P2-41 sentinel replica reuse/retire close check failed\n";
                return false;
            }
        }

        return true;
    }

    bool test_perf_command_flags_fast_parse_and_topology_span_execute()
    {
        // PERF-23: Verify RedisCommandBuilder & RedisEncodedCommand state_flags transitions
        {
            galay::redis::RedisCommandBuilder b;
            auto get_cmd = b.get("k");
            if ((get_cmd.state_flags & galay::redis::kRedisCmdFlagKnown) == 0 ||
                (get_cmd.state_flags & galay::redis::kRedisCmdFlagHasPubSub) != 0 ||
                (get_cmd.state_flags & galay::redis::kRedisCmdFlagSetsTx) != 0) {
                std::cerr << "[FAIL] PERF-23 GET state_flags mismatch\n";
                return false;
            }
            auto sub_cmd = b.subscribe("ch1");
            if ((sub_cmd.state_flags & galay::redis::kRedisCmdFlagKnown) == 0 ||
                (sub_cmd.state_flags & galay::redis::kRedisCmdFlagHasPubSub) == 0) {
                std::cerr << "[FAIL] PERF-23 SUBSCRIBE state_flags mismatch\n";
                return false;
            }
            b.clear();
            b.append("WATCH", {"k1"}).append("MULTI").append("SET", {"k1", "v1"}).append("EXEC");
            auto tx_done = b.release();
            if ((tx_done.state_flags & galay::redis::kRedisCmdFlagKnown) == 0 ||
                (tx_done.state_flags & galay::redis::kRedisCmdFlagSetsTx) != 0 ||
                (tx_done.state_flags & galay::redis::kRedisCmdFlagClearsTx) == 0 ||
                (tx_done.state_flags & galay::redis::kRedisCmdFlagClearsWatch) == 0) {
                std::cerr << "[FAIL] PERF-23 WATCH/MULTI/EXEC pipeline state_flags mismatch\n";
                return false;
            }
        }

        // PERF-H16 + PERF-24: Cluster execute(string_view, span<string_view>) + fast_parse + split reply fallback
        auto [srv_fd, srv_port] = create_loopback_listener();
        if (srv_fd < 0) {
            return false;
        }
        std::atomic<bool> stop_srv{false};
        std::thread srv([&]() {
            const int c = accept_with_timeout(srv_fd, 1500);
            if (c < 0) {
                return;
            }
            while (!stop_srv.load(std::memory_order_acquire)) {
                const std::string req = recv_some(c, 50);
                if (req.empty()) {
                    continue;
                }
                if (req.find("SET") != std::string::npos) {
                    (void)send_all(c, "+OK\r\n");
                } else if (req.find("GET") != std::string::npos) {
                    // Send split across 2 TCP writes to exercise parse_fast -> kIncomplete -> parse_incremental fallback!
                    (void)send_all(c, "$14\r\nfast-and-");
                    std::this_thread::sleep_for(2ms);
                    (void)send_all(c, "split\r\n");
                }
            }
            ::close(c);
        });

        galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        bool ok = false;
        if (rt.start()) {
            auto* sched = rt.get_io_scheduler(0);
            auto coro = [&]() -> galay::kernel::Task<bool> {
                auto cluster = galay::redis::RedisClusterClientBuilder()
                    .scheduler(sched)
                    .refresh_config({60000ms})
                    .read_policy(galay::redis::RedisReadPolicy::MasterOnly)
                    .build();
                galay::redis::RedisClusterNodeAddress node;
                node.host = "127.0.0.1";
                node.port = srv_port;
                node.slot_start = 0;
                node.slot_end = 16383;
                if (auto c = co_await cluster.add_node(node).timeout(1000ms); !c) {
                    co_return false;
                }
                if (cluster.get_stats().connected_node_count != 1) co_return false;
                cluster.set_slot_range(0, 0, 16383);

                const std::array<std::string_view, 2> set_args{"{t}k", "val"};
                auto sres = co_await cluster.execute(
                    std::string_view("SET"),
                    std::span<const std::string_view>(set_args),
                    std::string_view{},
                    false);
                if (!sres || !sres->has_value() || (*sres)->empty() || !(*sres)->front().is_status()) {
                    co_return false;
                }

                const std::array<std::string_view, 1> get_args{"{t}k"};
                auto gres = co_await cluster.execute(
                    std::string_view("GET"),
                    std::span<const std::string_view>(get_args),
                    std::string_view{},
                    false);
                auto target = cluster.node(0);
                if (!target || !(co_await target->get().close()) ||
                    cluster.get_stats().connected_node_count != 0) co_return false;
                co_return gres && gres->has_value() && !(*gres)->empty() &&
                          (*gres)->front().is_string() &&
                          (*gres)->front().to_string_view() == "fast-and-split";
            };
            if (auto j = rt.spawn_io(coro()); j) {
                auto r = j->join();
                ok = r.has_value() && *r;
            }
            rt.stop();
        }
        stop_srv.store(true, std::memory_order_release);
        srv.join();
        ::close(srv_fd);
        return ok;
    }
    template <typename Client>
    galay::kernel::Task<bool> execute_ping(Client& client)
    {
        // The fixture only implements PING. Disable topology discovery and retries.
        auto command = [&] {
            if constexpr (std::same_as<Client, galay::redis::RedisClusterClient>) {
                return client.execute("PING", {}, std::string_view{}, false);
            } else {
                return client.execute("PING", {}, false, false);
            }
        }();
        auto result = co_await command;
        co_return result && *result && (*result)->size() == 1 &&
            (*result)->front().to_string() == "first";
    }

    template <typename Client>
    bool test_topology_batch_serialization()
    {
        using namespace galay::redis;
        auto [listener, port] = create_loopback_listener();
        if (listener < 0) {
            return false;
        }
        galay::kernel::RuntimeConfig config;
        config.io_scheduler_count = 1;
        config.parallel_scheduler_count = 0;
        galay::kernel::Runtime runtime(config);
        if (!runtime.start()) {
            if (::close(listener) != 0) {
                std::cerr << "failed to close Redis test listener\n";
            }
            return false;
        }

        std::atomic<bool> first_received{false};
        std::atomic<bool> batch_started{false};
        bool wire_ok = false;
        std::thread server([&] {
            const int fd = accept_with_timeout(listener);
            if (fd < 0) {
                return;
            }
            if (!recv_some(fd).empty()) {
                first_received.store(true, std::memory_order_release);
                const auto deadline = std::chrono::steady_clock::now() + 2s;
                while (!batch_started.load(std::memory_order_acquire) &&
                       std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::yield();
                }
                pollfd peer{fd, POLLIN, 0};
                wire_ok = batch_started.load(std::memory_order_acquire) &&
                    ::poll(&peer, 1, 50) == 0 && send_all(fd, "+first\r\n") &&
                    !recv_some(fd).empty() && send_all(fd, "+batch\r\n");
            }
            wire_ok = (::close(fd) == 0) && wire_ok;
        });

        auto run = [&]() -> galay::kernel::Task<bool> {
            Client client(runtime.get_next_io_scheduler());
            if constexpr (std::same_as<Client, RedisMasterSlaveClient>) {
                RedisNodeAddress address;
                address.host = "127.0.0.1";
                address.port = port;
                if (auto connected = co_await client.connect_master(address).timeout(2s); !connected) {
                    co_return false;
                }
            } else {
                RedisClusterNodeAddress address;
                address.host = "127.0.0.1";
                address.port = port;
                if (auto connected = co_await client.add_node(address).timeout(2s); !connected) {
                    co_return false;
                }
                client.set_slot_range(0, 0, 16383);
            }
            auto first = runtime.spawn_io(execute_ping(client));
            if (!first) {
                co_return false;
            }
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            while (!first_received.load(std::memory_order_acquire) &&
                   std::chrono::steady_clock::now() < deadline) {
                co_await galay::kernel::sleep(1ms);
            }
            RedisCommandBuilder commands;
            commands.append("PING");
            auto command = [&] {
                if constexpr (std::same_as<Client, RedisClusterClient>) {
                    return client.batch(commands.commands(), "", 2s);
                } else {
                    return client.batch(commands.commands(), false, 2s);
                }
            }();
            if constexpr (std::same_as<Client, RedisMasterSlaveClient>) {
                // Publish a new master while execute() still owns the old node
                // and the batch has already selected it. The listener backlog
                // accepts the replacement TCP connection without serving it.
                RedisNodeAddress replacement;
                replacement.host = "127.0.0.1";
                replacement.port = port;
                if (auto connected = co_await client.connect_master(replacement).timeout(1s); !connected) {
                    batch_started.store(true, std::memory_order_release);
                    const auto completed = co_await *first;
                    if (!completed || !*completed) {
                        std::cerr << "[FAIL] waiting for the original Redis command after reconnect failure\n";
                    }
                    co_return false;
                }
            }
            batch_started.store(true, std::memory_order_release);
            auto batch = co_await command;
            auto single = co_await *first;
            co_return first_received.load(std::memory_order_acquire) && single && *single &&
                batch && *batch && (*batch)->size() == 1 &&
                (*batch)->front().to_string() == "batch";
        };
        auto task = runtime.spawn_io(run());
        bool passed = false;
        if (task) {
            const auto result = task->join();
            passed = result && *result;
        }
        runtime.stop();
        server.join();
        const bool closed = ::close(listener) == 0;
        return closed && passed && wire_ok;
    }
} // namespace

int main()
{
    if (!test_incremental_resp_and_resp3_streaming()) {
        return 1;
    }
    if (!test_url_parser_and_ipv6_resp_version()) {
        return 1;
    }
    if (!test_sync_session_buffering_hello3_and_auth_cleanup()) {
        return 1;
    }
    if (!test_async_large_reply_pubsub_and_pool()) {
        return 1;
    }
    if (!test_topology_concurrency_singleflight_and_readonly()) {
        return 1;
    }
    if (!test_topology_batch_serialization<galay::redis::RedisMasterSlaveClient>() ||
        !test_topology_batch_serialization<galay::redis::RedisClusterClient>()) {
        std::cerr << "[FAIL] Redis topology batch did not serialize with execute\n";
        return 1;
    }
    if (!test_p0_pool_off_owner_shutdown_multischedule_lifo_and_timeout_race()) {
        std::cerr << "[FAIL] test_p0_pool_off_owner_shutdown_multischedule_lifo_and_timeout_race failed\n";
        return 1;
    }
    if (!test_p1_resp_cap_chained_ask_timer_cancel_and_lazy_rediss_fd()) {
        std::cerr << "[FAIL] test_p1_resp_cap_chained_ask_timer_cancel_and_lazy_rediss_fd failed\n";
        return 1;
    }
    if (!test_lockfree_topology_snapshot_and_awaitable_move_safety()) {
        std::cerr << "[FAIL] test_lockfree_topology_snapshot_and_awaitable_move_safety failed\n";
        return 1;
    }
    if (!test_sync_io_timeout_defaults()) {
        std::cerr << "[FAIL] synchronous Redis receive timeout was not preserved\n";
        return 1;
    }
    if (!test_p2_sync_zero_timeout_numeric_valtype_and_sentinel_replica_reuse()) {
        std::cerr << "[FAIL] test_p2_sync_zero_timeout_numeric_valtype_and_sentinel_replica_reuse failed\n";
        return 1;
    }
    if (!test_perf_command_flags_fast_parse_and_topology_span_execute()) {
        std::cerr << "[FAIL] test_perf_command_flags_fast_parse_and_topology_span_execute failed\n";
        return 1;
    }

    std::cout << "t29_bugfix_regressions PASS\n";
    return 0;
}
