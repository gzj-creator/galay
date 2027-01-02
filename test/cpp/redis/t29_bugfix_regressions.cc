#include <galay/cpp/galay-kernel/async/async_dns.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-redis/async/client.h>
#include <galay/cpp/galay-redis/async/conn_pool.h>
#include <galay/cpp/galay-redis/async/topology_client.h>
#include <galay/cpp/galay-redis/base/redis_error.h>
#include <galay/cpp/galay-redis/base/redis_url.h>
#include <galay/cpp/galay-redis/base/redis_value.h>
#include <galay/cpp/galay-redis/protoc/builder.h>
#include <galay/cpp/galay-redis/protoc/connection.h>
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
#include <stdexcept>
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
    struct PoolWaiterOutcome
    {
        std::atomic<bool> done{false};
        std::atomic<bool> ok{false};
    };

    galay::kernel::Task<void> run_pool_waiter_ping_task(
        std::shared_ptr<galay::redis::RedisConnectionPool> pool,
        std::shared_ptr<PoolWaiterOutcome> outcome)
    {
        auto waited = co_await pool->acquire().timeout(2000ms);
        if (waited && waited.value() && waited.value()->get() != nullptr) {
            galay::redis::RedisCommandBuilder wb;
            auto wp = co_await waited.value()->get()->command(wb.ping()).timeout(1500ms);
            if (wp && wp->has_value() && wp->value()[0].to_status() == "PONG") {
                outcome->ok.store(true, std::memory_order_release);
            }
            pool->release(std::move(waited.value()));
        }
        outcome->done.store(true, std::memory_order_release);
        co_return;
    }

    galay::kernel::Task<bool> run_async_large_reply_pubsub_and_pool_task(
        galay::kernel::IOScheduler* scheduler,
        uint16_t client_port,
        uint16_t pool_port,
        std::string expected_big,
        std::atomic<int>* pool_accept_count)
    {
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

            auto pool = std::make_shared<galay::redis::RedisConnectionPool>(scheduler, pool_cfg);
            auto init_res = co_await pool->initialize().timeout(1500ms);
            if (!init_res) {
                pool->shutdown();
                co_return false;
            }

            auto acq1 = co_await pool->acquire().timeout(1500ms);
            if (!acq1) {
                pool->shutdown();
                co_return false;
            }
            auto* first_client_ptr = acq1.value()->get();
            auto p1 = co_await first_client_ptr->command(builder.ping()).timeout(1500ms);
            if (!p1 || !p1->has_value() || p1->value()[0].to_status() != "PONG") {
                pool->release(std::move(acq1.value()));
                pool->shutdown();
                co_return false;
            }
            pool->release(std::move(acq1.value()));

            // Owner-Scheduler LIFO must hand back the exact same live client without reconnecting!
            auto acq2 = co_await pool->acquire().timeout(1500ms);
            if (!acq2 || acq2.value()->get() != first_client_ptr || pool_accept_count->load() != 1) {
                if (acq2) {
                    pool->release(std::move(acq2.value()));
                }
                pool->shutdown();
                co_return false;
            }

            // Spawn a waiter while max_connections=1 is saturated (shared ownership prevents UAF)
            auto outcome = std::make_shared<PoolWaiterOutcome>();
            galay::kernel::schedule_task(scheduler, run_pool_waiter_ping_task(pool, outcome));
            co_await galay::kernel::sleep(15ms);

            // Taint acq2 with SUBSCRIBE, then release -> pool must evict dirty slot AND wake waiter!
            auto sub_dirty = co_await acq2.value()->get()->command(builder.subscribe("dirt")).timeout(1500ms);
            if (!sub_dirty || !acq2.value()->get()->is_dirty()) {
                pool->release(std::move(acq2.value()));
                pool->shutdown();
                co_return false;
            }
            pool->release(std::move(acq2.value()));

            for (int i = 0; i < 100 && !outcome->done.load(std::memory_order_acquire); ++i) {
                co_await galay::kernel::sleep(10ms);
            }
            pool->shutdown();
            if (!outcome->done.load(std::memory_order_acquire) || !outcome->ok.load(std::memory_order_acquire)) {
                co_return false;
            }
        }

        co_return true;
    }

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
        auto join = runtime.spawn_io(run_async_large_reply_pubsub_and_pool_task(
            scheduler, client_port, pool_port, expected_big, &pool_accept_count));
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
    galay::kernel::Task<void> run_singleflight_refresh_caller_task(
        galay::redis::RedisClusterClient* cli,
        std::atomic<int>* ok_cnt,
        std::atomic<int>* done_cnt)
    {
        auto r = co_await cli->refresh_slots();
        if (r && r->has_value()) {
            ok_cnt->fetch_add(1, std::memory_order_relaxed);
        }
        done_cnt->fetch_add(1, std::memory_order_release);
        co_return;
    }

    galay::kernel::Task<void> run_concurrent_cluster_write_task(
        galay::redis::RedisClusterClient* client,
        int index,
        std::atomic<int>* ok,
        std::atomic<int>* done)
    {
        auto w = co_await client->execute("SET", {"k" + std::to_string(index), "v"}, "k0", true);
        if (w && w->has_value() && w->value()[0].to_status() == "OK") {
            ok->fetch_add(1, std::memory_order_relaxed);
        }
        done->fetch_add(1, std::memory_order_release);
        co_return;
    }

    galay::kernel::Task<bool> run_topology_concurrency_singleflight_task(
        galay::kernel::IOScheduler* scheduler,
        uint16_t master_port,
        uint16_t loop_port,
        std::atomic<int>* slots_query_count,
        std::atomic<bool>* close_replica_after_two_gets,
        std::atomic<int>* replica_readonly_count,
        std::atomic<int>* replica_get_count,
        std::atomic<int>* master_get_count,
        std::atomic<int>* loop_set_count)
    {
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
                run_singleflight_refresh_caller_task(&cluster, &refresh_ok, &refresh_done));
        }
        while (refresh_done.load(std::memory_order_acquire) < 6) {
            co_await galay::kernel::sleep(5ms);
        }
        if (refresh_ok.load() != 6 || slots_query_count->load() != 1) {
            std::cerr << "[FAIL] singleflight expected 1 query for 6 concurrent callers, got "
                      << slots_query_count->load() << "\n";
            co_return false;
        }

        // Sequential call after completion MUST perform a fresh query (#2)
        auto seq_rf = co_await cluster.refresh_slots();
        if (!seq_rf || !seq_rf->has_value() || slots_query_count->load() != 2) {
            co_return false;
        }

        // B) Replica READONLY + dead replica 1 skipped -> live replica 2 serves GET!
        close_replica_after_two_gets->store(true, std::memory_order_release);
        auto rget1 = co_await cluster.execute("GET", {"foo"}, "foo", true);
        auto rget2 = co_await cluster.execute("GET", {"foo"}, "foo", true);
        if (!rget1 || !rget1->has_value() || rget1->value()[0].to_string() != "from-replica" ||
            !rget2 || !rget2->has_value() || rget2->value()[0].to_string() != "from-replica" ||
            replica_readonly_count->load() != 1 || replica_get_count->load() != 2) {
            std::cerr << "[FAIL] cluster replica READONLY routing mismatch (ro="
                      << replica_readonly_count->load() << " rgets=" << replica_get_count->load() << ")\n";
            co_return false;
        }

        // Replica closed after 2nd GET -> PreferReplica must fall back to Master seamlessly!
        co_await galay::kernel::sleep(10ms);
        auto mget_fallback = co_await cluster.execute("GET", {"foo"}, "foo", true);
        if (!mget_fallback || !mget_fallback->has_value() ||
            mget_fallback->value()[0].to_string() != "from-master" ||
            master_get_count->load() != 1) {
            std::cerr << "[FAIL] cluster replica -> master fallback failed\n";
            co_return false;
        }

        // C) Concurrent writes on same master socket must serialize via AsyncMutex without frame corruption
        std::atomic<int> conc_done{0};
        std::atomic<int> conc_ok{0};
        for (int i = 0; i < 8; ++i) {
            galay::kernel::schedule_task(
                scheduler,
                run_concurrent_cluster_write_task(&cluster, i, &conc_ok, &conc_done));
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
            loop_set_count->load() != 3) {
            std::cerr << "[FAIL] expected 1 + 2 = 3 SET attempts, got " << loop_set_count->load() << "\n";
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
    }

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
        auto join = runtime.spawn_io(run_topology_concurrency_singleflight_task(
            scheduler,
            master_port,
            loop_port,
            &slots_query_count,
            &close_replica_after_two_gets,
            &replica_readonly_count,
            &replica_get_count,
            &master_get_count,
            &loop_set_count));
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
    galay::kernel::Task<void> p0_init_and_hold_pool_task(
        galay::redis::RedisConnectionPool* p,
        std::shared_ptr<galay::redis::PooledConnection>* held_out,
        std::atomic<bool>* ok_out,
        std::atomic<bool>* done_out)
    {
        auto ir = co_await p->initialize();
        if (ir) {
            auto a = co_await p->acquire();
            if (a) {
                *held_out = std::move(*a);
                ok_out->store(true, std::memory_order_release);
            }
        }
        done_out->store(true, std::memory_order_release);
        co_return;
    }

    galay::kernel::Task<void> p0_off_owner_timeout_and_wait_task(
        galay::redis::RedisConnectionPool* p,
        std::atomic<bool>* parked_out,
        std::atomic<bool>* ok_out,
        std::atomic<bool>* done_out)
    {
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
        co_return;
    }

    galay::kernel::Task<void> p0_release_conn_task(
        galay::redis::RedisConnectionPool* p,
        std::shared_ptr<galay::redis::PooledConnection> conn)
    {
        p->release(std::move(conn));
        co_return;
    }

    galay::kernel::Task<void> p0_repark_owner_lifo_task(
        galay::redis::RedisConnectionPool* p,
        std::atomic<bool>* reparked_out)
    {
        auto a = co_await p->acquire().timeout(1000ms);
        if (a && *a) {
            p->release(std::move(*a));
        }
        reparked_out->store(true, std::memory_order_release);
        co_return;
    }

    galay::kernel::Task<void> p0_shutdown_pool_task(
        galay::redis::RedisConnectionPool* p,
        std::atomic<bool>* done_out)
    {
        p->shutdown();
        done_out->store(true, std::memory_order_release);
        co_return;
    }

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
            p0_init_and_hold_pool_task(pool.get(), &held_on_sched0, &init_ok, &init_done));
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
                p0_off_owner_timeout_and_wait_task(pool.get(), &sched1_parked, &sched1_ok, &sched1_done));

            for (int i = 0; i < 200 && !sched1_parked.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(2ms);
            }
            std::this_thread::sleep_for(5ms);

            // Release on owner sched0 while sched1 waiter is parked
            galay::kernel::schedule_task(
                sched0,
                p0_release_conn_task(pool.get(), std::move(held_on_sched0)));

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
                p0_repark_owner_lifo_task(pool.get(), &reparked));
            for (int i = 0; i < 200 && !reparked.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(5ms);
            }
            galay::kernel::schedule_task(
                sched1,
                p0_shutdown_pool_task(pool.get(), &off_shutdown_done));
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
    galay::kernel::Task<bool> run_p1_chained_ask_timer_and_lazy_fd_task(
        galay::kernel::IOScheduler* sched,
        uint16_t silent_port,
        uint16_t ask1_port,
        std::atomic<int>* node3_asking_count,
        std::atomic<bool>* fail_asking_on_node2)
    {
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
                node3_asking_count->load(std::memory_order_acquire) != 1) {
                std::cerr << "[FAIL] P1-64 chained ASK redirect failed\n";
                co_return false;
            }

            fail_asking_on_node2->store(true, std::memory_order_release);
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
    }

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

        bool ok = false;
        if (auto j = rt.spawn_io(run_p1_chained_ask_timer_and_lazy_fd_task(
                sched, silent_port, ask1_port, &node3_asking_count, &fail_asking_on_node2)); j) {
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

    galay::kernel::Task<bool> run_awaitable_move_safety_task(
        galay::kernel::IOScheduler* sched,
        uint16_t port)
    {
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
    }

    bool test_lockfree_topology_snapshot_and_awaitable_move_safety()
    {
        // A reader observes complete, monotonic snapshots from concurrent CAS publishers with 0 leaks.
        {
            static std::atomic<int> live_dummy_snaps{0};
            struct DummySnap
            {
                DummySnap() noexcept { live_dummy_snaps.fetch_add(1, std::memory_order_relaxed); }
                DummySnap(const DummySnap& other) noexcept
                    : generation(other.generation)
                    , refs(1)
                    , retired_next(nullptr)
                {
                    live_dummy_snaps.fetch_add(1, std::memory_order_relaxed);
                }
                ~DummySnap() noexcept { live_dummy_snaps.fetch_sub(1, std::memory_order_relaxed); }

                int generation = 0;
                mutable std::atomic<size_t> refs{1};
                mutable const DummySnap* retired_next = nullptr;
            };
            {
                galay::redis::detail::LockFreeSnapshotCell<DummySnap> cell;
                std::atomic<bool> stop_readers{false};
                std::atomic<bool> reader_ok{true};
                std::vector<std::thread> readers;
                for (int r = 0; r < 3; ++r) {
                    readers.emplace_back([&]() {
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
                }

                // Multi-writer optimistic COW compare_and_publish contention + direct publish
                std::vector<std::thread> writers;
                for (int w = 0; w < 2; ++w) {
                    writers.emplace_back([&]() {
                        for (int step = 0; step < 128; ++step) {
                            for (;;) {
                                auto cur = cell.load();
                                auto next = std::make_unique<DummySnap>(*cur);
                                next->generation = cur->generation + 1;
                                if (cell.compare_and_publish(cur.get(), next.get())) {
                                    (void)next.release();
                                    break;
                                }
                            }
                        }
                    });
                }
                for (auto& w : writers) {
                    w.join();
                }
                stop_readers.store(true, std::memory_order_release);
                for (auto& r : readers) {
                    r.join();
                }
                auto final_lease = cell.load();
                if (!reader_ok.load(std::memory_order_acquire) || !final_lease || final_lease->generation != 256) {
                    std::cerr << "[FAIL] LockFreeSnapshotCell concurrent read/compare_and_publish check failed\n";
                    return false;
                }
            }
            if (live_dummy_snaps.load(std::memory_order_acquire) != 0) {
                std::cerr << "[FAIL] LockFreeSnapshotCell leaked retired snapshots: live="
                          << live_dummy_snaps.load() << "\n";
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
        bool ok = false;
        if (auto j = rt.spawn_io(run_awaitable_move_safety_task(sched, port)); j) {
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

    galay::kernel::Task<bool> run_sentinel_replica_reuse_task(
        galay::kernel::IOScheduler* sched,
        uint16_t sent_port,
        uint16_t master_port,
        std::atomic<int>* sentinel_phase,
        std::atomic<int>* rep1_accepts,
        std::atomic<int>* rep2_accepts,
        std::atomic<bool>* rep2_closed_seen)
    {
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
        sentinel_phase->store(2, std::memory_order_release);
        auto rf2 = co_await ms.refresh_from_sentinel();
        if (!rf2 || !rf2->has_value()) co_return false;

        for (int i = 0; i < 40 && !rep2_closed_seen->load(std::memory_order_acquire); ++i) {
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
        co_return rep1_accepts->load(std::memory_order_acquire) == 1 &&
                  rep2_accepts->load(std::memory_order_acquire) == 1 &&
                  rep2_closed_seen->load(std::memory_order_acquire);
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
                if (auto j = rt.spawn_io(run_sentinel_replica_reuse_task(
                        sched, sent_port, master_port, &sentinel_phase,
                        &rep1_accepts, &rep2_accepts, &rep2_closed_seen)); j) {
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

    galay::kernel::Task<bool> run_perf_topology_span_execute_task(
        galay::kernel::IOScheduler* sched,
        uint16_t srv_port)
    {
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
            if (auto j = rt.spawn_io(run_perf_topology_span_execute_task(sched, srv_port)); j) {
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
    galay::kernel::Task<bool> run_topology_batch_serialization_task(
        galay::kernel::Runtime* runtime,
        uint16_t port,
        std::atomic<bool>* first_received,
        std::atomic<bool>* batch_started)
    {
        using namespace galay::redis;
        Client client(runtime->get_next_io_scheduler());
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
        auto first = runtime->spawn_io(execute_ping(client));
        if (!first) {
            co_return false;
        }
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!first_received->load(std::memory_order_acquire) &&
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
                batch_started->store(true, std::memory_order_release);
                const auto completed = co_await *first;
                if (!completed || !*completed) {
                    std::cerr << "[FAIL] waiting for the original Redis command after reconnect failure\n";
                }
                co_return false;
            }
        }
        batch_started->store(true, std::memory_order_release);
        auto batch = co_await command;
        auto single = co_await *first;
        co_return first_received->load(std::memory_order_acquire) && single && *single &&
            batch && *batch && (*batch)->size() == 1 &&
            (*batch)->front().to_string() == "batch";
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

        auto task = runtime.spawn_io(run_topology_batch_serialization_task<Client>(
            &runtime, port, &first_received, &batch_started));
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

    template<typename Client>
    galay::kernel::Task<bool> connect_via_slow_dns(Client& client, uint16_t port)
    {
        // Abbreviated loopback goes through getaddrinfo without an external DNS server.
        auto result = co_await client.connect("127.1", port).timeout(2s);
        co_return !result && result.error().type() == galay::redis::RedisErrorType::kConnectionClosed;
    }

    template<typename Operation>
    galay::kernel::Task<bool> wait_for_dns_timeout(Operation& operation)
    {
        auto result = co_await operation;
        co_return !result && result.error().type() == galay::redis::RedisErrorType::kTimeout;
    }

    template<typename Client>
    galay::kernel::Task<bool> close_while_dns_owner_busy(Client& client, std::atomic<bool>& done)
    {
        using namespace galay::kernel;
        auto result = co_await client.close().timeout(10ms);
        done.store(true, std::memory_order_release);
        co_return !result && IOError::contains(result.error().code(), kTimeout);
    }

    template<typename Client>
    galay::kernel::Task<bool> check_close_during_dns(galay::kernel::Runtime& runtime,
                                                   Client& client,
                                                   uint16_t port)
    {
        using namespace galay::kernel;
        auto* owner = static_cast<IOScheduler*>(detail::current_scheduler());
        detail::clear_dns_cache();
        auto first = client.connect("127.1", port);
        auto prior = detail::TaskAccess::detach_task(wait_for_dns_timeout(first));
        if (!owner->schedule_immediately(prior)) {
            co_return false;
        }
        auto previous_close = co_await client.close();
        if (!previous_close && !IOError::contains(previous_close.error().code(), kClosed)) {
            co_return false;
        }
        auto task = detail::TaskAccess::detach_task(connect_via_slow_dns(client, port));
        // Stop exactly between DNS submission and its owner-side callback.
        if (!owner->schedule_immediately(task)) {
            co_return false;
        }
        // Deliver the old timer after the retry has registered its own DNS owner.
        first.mark_timeout();
        if (!owner->schedule_immediately(prior)) {
            co_return false;
        }
        // A close sent to the constructor's scheduler would beat the CPU
        // deadline while the scheduler running this DNS callback is busy.
        std::atomic<bool> done{false};
        auto closing = runtime.spawn_cpu(close_while_dns_owner_busy(client, done));
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (closing && !done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        auto closed = co_await client.close();
        auto expired = co_await JoinHandle<bool>(std::move(prior));
        auto cancelled = co_await JoinHandle<bool>(std::move(task));
        if (!closing) {
            co_return false;
        }
        auto timed_out = co_await std::move(*closing);
        co_return expired && *expired && timed_out && *timed_out &&
                  (closed || IOError::contains(closed.error().code(), kClosed)) &&
                  cancelled && *cancelled && client.is_closed() && !client.has_active_socket();
    }

    galay::kernel::Task<bool> r1_07_cpu_close_redis_task(
        galay::redis::RedisClient* c,
        galay::redis::RedisClient::CloseAwaitable aw)
    {
        auto res = co_await std::move(aw);
        co_return res.has_value() &&
                  c->is_closed() &&
                  c->ring_buffer().readable() == 0 &&
                  c->socket().handle() == GHandle::invalid();
    }

    galay::kernel::Task<void> r1_07_io_close_redis_task(
        galay::redis::RedisClient* c,
        std::atomic<bool>* ok_out,
        std::atomic<bool>* done_out)
    {
        auto res = co_await c->close();
        ok_out->store(
            res.has_value() && c->is_closed() &&
                c->socket().handle() == GHandle::invalid(),
            std::memory_order_release);
        done_out->store(true, std::memory_order_release);
        co_return;
    }

    galay::kernel::Task<bool> r1_07_cpu_close_destroy_redis_task(
        std::unique_ptr<galay::redis::RedisClient> c)
    {
        auto r = co_await c->close().timeout(0ms);
        const bool ok = r.has_value() ||
            galay::kernel::IOError::contains(
                r.error().code(), galay::kernel::kTimeout);
        c.reset();
        co_return ok;
    }

    galay::kernel::Task<bool> r1_07_cpu_close_move_redis_task(
        galay::redis::RedisClient* c,
        galay::kernel::IOScheduler* s)
    {
        auto r = co_await c->close().timeout(0ms);
        const bool ok = r.has_value() ||
            galay::kernel::IOError::contains(
                r.error().code(), galay::kernel::kTimeout);
        *c = galay::redis::RedisClient(s);
        co_return ok;
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    galay::kernel::Task<bool> r1_07_cpu_close_rediss_task(
        galay::redis::RedissClient* c,
        galay::redis::RedissClient::CloseAwaitable aw)
    {
        auto res = co_await std::move(aw);
        co_return !res.has_value() && c->is_closed();
    }

    galay::kernel::Task<bool> r1_07_cpu_close_destroy_rediss_task(
        std::unique_ptr<galay::redis::RedissClient> c)
    {
        auto r = co_await c->close().timeout(0ms);
        const bool ok = !r.has_value() &&
            (galay::kernel::IOError::contains(
                 r.error().code(), galay::kernel::kTimeout) ||
             galay::kernel::IOError::contains(
                 r.error().code(), galay::kernel::kClosed));
        c.reset();
        co_return ok;
    }
#endif

    galay::kernel::Task<bool> run_r1_07_scheduler_affine_close_task(
        galay::kernel::Runtime* runtime,
        galay::kernel::IOScheduler* sched0,
        galay::kernel::IOScheduler* sched1,
        uint16_t port)
    {
        auto* configured = galay::kernel::detail::current_scheduler() == sched0 ? sched1 : sched0;
        galay::redis::RedisClient client(configured);
        auto dns_close = co_await check_close_during_dns(*runtime, client, port);
        if (!dns_close || !*dns_close) {
            std::cerr << "[FAIL] late DNS connect restored a closed Redis session\n";
            co_return false;
        }
#ifdef GALAY_SSL_FEATURE_ENABLED
        galay::redis::RedissClient resolving_tls(configured);
        auto tls_dns_close = co_await check_close_during_dns(*runtime, resolving_tls, port);
        if (!tls_dns_close || !*tls_dns_close) {
            std::cerr << "[FAIL] late DNS connect restored a closed Redis TLS session\n";
            co_return false;
        }
#endif
        // A fresh DNS attempt on the same client must still be able to connect.
        galay::kernel::detail::clear_dns_cache();
        auto conn = co_await client.connect("127.1", port).timeout(2s);
        if (!conn) {
            co_return false;
        }
        galay::redis::RedisCommandBuilder builder;
        auto ping_res = co_await client.command(builder.ping()).timeout(2s);
        if (!ping_res || !ping_res->has_value()) {
            co_return false;
        }
        // 1) RedisClient: zero mutation before co_await + off-owner close from CPU scheduler
        (void)client.ring_buffer().try_write_batch("+EXTRA\r\n");
        auto close_aw = client.close();
        if (client.is_closed() ||
            client.ring_buffer().readable() == 0 ||
            client.socket().handle() == GHandle::invalid()) {
            co_return false;
        }

        auto cpu_close = runtime->spawn_cpu(
            r1_07_cpu_close_redis_task(&client, std::move(close_aw)));
        if (!cpu_close) {
            co_return false;
        }
        auto cpu_ok = co_await std::move(*cpu_close);
        if (!cpu_ok || !*cpu_ok) {
            co_return false;
        }

        // 2) RedisClient: off-owner close from second IOScheduler (sched1)
        galay::redis::RedisClient client2(sched0);
        auto conn2 = co_await client2.connect("127.0.0.1", port).timeout(2s);
        if (!conn2) {
            co_return false;
        }
        std::atomic<bool> sched1_ok{false};
        std::atomic<bool> sched1_done{false};
        if (!galay::kernel::schedule_task(
                sched1,
                r1_07_io_close_redis_task(&client2, &sched1_ok, &sched1_done))) {
            co_return false;
        }
        while (!sched1_done.load(std::memory_order_acquire)) {
            co_await galay::kernel::sleep(5ms);
        }
        if (!sched1_ok.load(std::memory_order_acquire)) {
            co_return false;
        }

        // 3) R2-03: Stopped-owner off-owner close on RedisClient must keep Runtime alive and
        // return kClosed / ESHUTDOWN without closing socket on the wrong thread.
        {
            galay::kernel::Runtime tmp_rt =
                galay::kernel::RuntimeBuilder()
                    .io_scheduler_count(1)
                    .parallel_scheduler_count(0)
                    .build();
            if (!tmp_rt.start()) {
                co_return false;
            }
            galay::redis::RedisClient stopped_cli(tmp_rt.get_io_scheduler(0));
            constexpr std::string_view pending = "+OK\r\n";
            if (stopped_cli.ring_buffer().try_write_batch(pending) != pending.size()) {
                co_return false;
            }
            tmp_rt.stop();
            auto stopped_res = co_await stopped_cli.close();
            if (stopped_res.has_value() ||
                !galay::kernel::IOError::contains(
                    stopped_res.error().code(), galay::kernel::kClosed) ||
                static_cast<uint32_t>(stopped_res.error().code() >> 32) !=
                    static_cast<uint32_t>(ESHUTDOWN) ||
                stopped_cli.is_closed() ||
                stopped_cli.ring_buffer().readable() != pending.size() ||
                stopped_cli.socket().handle() == GHandle::invalid()) {
                co_return false;
            }
        }

        // 3b) R2-03: Off-owner RedisClient::close().timeout(0ms) + immediate destroy/move-assign
        {
            auto cli_destroy = std::make_unique<galay::redis::RedisClient>(sched0);
            auto c1 = co_await cli_destroy->connect("127.0.0.1", port).timeout(2s);
            if (!c1) {
                co_return false;
            }
            auto cpu_destroy = runtime->spawn_cpu(
                r1_07_cpu_close_destroy_redis_task(std::move(cli_destroy)));
            if (!cpu_destroy) {
                co_return false;
            }
            auto d_ok = co_await std::move(*cpu_destroy);
            if (!d_ok || !*d_ok) {
                co_return false;
            }

            galay::redis::RedisClient cli_move(sched0);
            auto c2 = co_await cli_move.connect("127.0.0.1", port).timeout(2s);
            if (!c2) {
                co_return false;
            }
            auto cpu_move = runtime->spawn_cpu(
                r1_07_cpu_close_move_redis_task(&cli_move, sched0));
            if (!cpu_move) {
                co_return false;
            }
            auto m_ok = co_await std::move(*cpu_move);
            if (!m_ok || !*m_ok) {
                co_return false;
            }
            co_await galay::kernel::sleep(20ms);
            (void)co_await cli_move.close();
        }

#ifdef GALAY_SSL_FEATURE_ENABLED
        // 4) RedissClient: zero mutation before co_await + off-owner close from CPU scheduler
        galay::redis::RedissClient tls_cli(sched0);
        tls_cli.set_closed(false);
        auto tls_close_aw = tls_cli.close();
        if (tls_cli.is_closed()) {
            co_return false;
        }
        auto tls_cpu_close = runtime->spawn_cpu(
            r1_07_cpu_close_rediss_task(&tls_cli, std::move(tls_close_aw)));
        if (!tls_cpu_close) {
            co_return false;
        }
        auto tls_ok = co_await std::move(*tls_cpu_close);
        if (!tls_ok || !*tls_ok) {
            co_return false;
        }

        // 4b) R2-03: Off-owner RedissClient::close().timeout(0ms) + immediate destroy
        {
            auto tls_destroy = std::make_unique<galay::redis::RedissClient>(sched0);
            tls_destroy->set_closed(false);
            auto tls_cpu_destroy = runtime->spawn_cpu(
                r1_07_cpu_close_destroy_rediss_task(std::move(tls_destroy)));
            if (!tls_cpu_destroy) {
                co_return false;
            }
            auto td_ok = co_await std::move(*tls_cpu_destroy);
            if (!td_ok || !*td_ok) {
                co_return false;
            }
            co_await galay::kernel::sleep(20ms);
        }
#endif
        co_return true;
    }

    bool test_r1_07_scheduler_affine_close_and_deferred_reset()
    {
        auto [listen_fd, port] = create_loopback_listener();
        if (listen_fd < 0) {
            return false;
        }

        std::thread server([listen_fd]() {
            for (int i = 0; i < 4; ++i) {
                const int c = accept_with_timeout(listen_fd);
                if (c < 0) {
                    return;
                }
                if (!recv_some(c).empty()) {
                    (void)send_all(c, "+PONG\r\n");
                }
                // Wait until peer closes
                char drain[64];
                while (::recv(c, drain, sizeof(drain), 0) > 0) {
                }
                ::close(c);
            }
        });

        galay::kernel::Runtime runtime =
            galay::kernel::RuntimeBuilder()
                .io_scheduler_count(2)
                .parallel_scheduler_count(1)
                .build();
        if (!runtime.start()) {
            ::close(listen_fd);
            server.join();
            return false;
        }

        auto* sched0 = runtime.get_io_scheduler(0);
        auto* sched1 = runtime.get_io_scheduler(1);

        auto checked = runtime.block_on_io(
            run_r1_07_scheduler_affine_close_task(&runtime, sched0, sched1, port));
        runtime.stop();
        ::close(listen_fd);
        server.join();
        return checked.has_value() && *checked;
    }

    galay::kernel::Task<bool> run_r1_49_50_async_check_task(
        galay::kernel::IOScheduler* sched,
        uint16_t port)
    {
        // Invalid client_name rejected upfront on RedisClient and RedissClient
        {
            galay::redis::RedisClient bad_cli(sched);
            auto bad_url_res = co_await bad_cli.connect(
                "redis://127.0.0.1:" + std::to_string(port) + "/?client_name=bad%20space");
            if (bad_url_res.has_value() ||
                bad_url_res.error().type() != galay::redis::RedisErrorType::kInvalid) {
                co_return false;
            }
            galay::redis::RedisConnectOptions bad_opts;
            bad_opts.client_name = "ctrl\x7fname";
            auto bad_opt_res = co_await bad_cli.connect("127.0.0.1", port, bad_opts);
            if (bad_opt_res.has_value() ||
                bad_opt_res.error().type() != galay::redis::RedisErrorType::kInvalid) {
                co_return false;
            }
#ifdef GALAY_SSL_FEATURE_ENABLED
            galay::redis::RedissClient bad_tls_cli(sched);
            auto bad_tls_res = co_await bad_tls_cli.connect(
                "rediss://127.0.0.1:" + std::to_string(port) + "/?client_name=bad%09tab");
            if (bad_tls_res.has_value() ||
                bad_tls_res.error().type() != galay::redis::RedisErrorType::kInvalid) {
                co_return false;
            }
#endif
        }

        // Async RESP3 URL with client_name
        {
            galay::redis::RedisClient cli_v3(sched);
            auto res = co_await cli_v3.connect(
                "redis://127.0.0.1:" + std::to_string(port) +
                "/?version=3&client_name=async_v3_app");
            if (!res.has_value()) {
                co_return false;
            }
            (void)co_await cli_v3.close();
        }

        // Async RESP2 URL with client_name + db_index
        {
            galay::redis::RedisClient cli_v2(sched);
            auto res = co_await cli_v2.connect(
                "redis://127.0.0.1:" + std::to_string(port) +
                "/3?client_name=async_v2_app");
            if (!res.has_value()) {
                co_return false;
            }
            (void)co_await cli_v2.close();
        }

        // R1-50: initialize() stays lazy (0 connections), warmup() honors initial_connections
        {
            auto pool_cfg = galay::redis::ConnectionPoolConfig::create("127.0.0.1", port, 1, 6);
            pool_cfg.initial_connections = 4;
            galay::redis::RedisConnectionPool pool(sched, pool_cfg);

            auto init_res = co_await pool.initialize();
            if (!init_res.has_value()) {
                co_return false;
            }
            const auto lazy_stats = pool.get_stats();
            if (lazy_stats.total_connections != 0 || lazy_stats.available_connections != 0) {
                co_return false;
            }

            pool.warmup();
            const auto warm_stats = pool.get_stats();
            pool.shutdown();
            if (warm_stats.total_connections != 4 || warm_stats.available_connections != 4) {
                co_return false;
            }
        }
        co_return true;
    }

    bool test_r1_49_50_client_name_handshake_and_pool_warmup()
    {
        // Upfront rejection of whitespace / control characters in client_name across sync & async
        {
            galay::redis::RedisSession bad_sync;
            auto r1 = bad_sync.connect("redis://127.0.0.1:6379/?client_name=bad%20name");
            if (r1.has_value() || r1.error().type() != galay::redis::RedisErrorType::kInvalid) {
                return false;
            }
            galay::redis::RedisSessionConfig bad_cfg;
            bad_cfg.client_name = "bad\nname";
            galay::redis::RedisSession bad_sync2(bad_cfg);
            auto r2 = bad_sync2.connect();
            if (r2.has_value() || r2.error().type() != galay::redis::RedisErrorType::kInvalid) {
                return false;
            }
        }

        auto [listen_fd, port] = create_loopback_listener();
        if (listen_fd < 0) {
            return false;
        }

        std::atomic<bool> server_wire_ok{true};
        std::thread server([listen_fd, &server_wire_ok]() {
            // Connection 1: Sync RESP3 URL with AUTH + SETNAME + SELECT 2
            {
                const int cfd = accept_with_timeout(listen_fd);
                if (cfd < 0) {
                    server_wire_ok.store(false, std::memory_order_release);
                    return;
                }
                const std::string hello = recv_some(cfd);
                if (hello.find("$5\r\nHELLO\r\n$1\r\n3\r\n$4\r\nAUTH\r\n$7\r\ndefault\r\n$6\r\nsecret\r\n$7\r\nSETNAME\r\n$11\r\nsync_v3_app\r\n") == std::string::npos ||
                    !send_all(cfd, "%1\r\n$5\r\nproto\r\n:3\r\n")) {
                    server_wire_ok.store(false, std::memory_order_release);
                    ::close(cfd);
                    return;
                }
                const std::string sel = recv_some(cfd);
                if (sel.find("$6\r\nSELECT\r\n$1\r\n2\r\n") == std::string::npos ||
                    !send_all(cfd, "+OK\r\n")) {
                    server_wire_ok.store(false, std::memory_order_release);
                }
                ::close(cfd);
            }
            // Connection 2: Sync RESP2 URL with AUTH + CLIENT SETNAME + SELECT 1
            {
                const int cfd = accept_with_timeout(listen_fd);
                if (cfd < 0) {
                    server_wire_ok.store(false, std::memory_order_release);
                    return;
                }
                const std::string auth = recv_some(cfd);
                if (auth.find("$4\r\nAUTH\r\n$6\r\nsecret\r\n") == std::string::npos ||
                    !send_all(cfd, "+OK\r\n")) {
                    server_wire_ok.store(false, std::memory_order_release);
                    ::close(cfd);
                    return;
                }
                const std::string setname = recv_some(cfd);
                if (setname.find("*3\r\n$6\r\nCLIENT\r\n$7\r\nSETNAME\r\n$11\r\nsync_v2_app\r\n") == std::string::npos ||
                    !send_all(cfd, "+OK\r\n")) {
                    server_wire_ok.store(false, std::memory_order_release);
                    ::close(cfd);
                    return;
                }
                const std::string sel = recv_some(cfd);
                if (sel.find("$6\r\nSELECT\r\n$1\r\n1\r\n") == std::string::npos ||
                    !send_all(cfd, "+OK\r\n")) {
                    server_wire_ok.store(false, std::memory_order_release);
                }
                ::close(cfd);
            }
            // Connection 3: Async RESP3 URL with SETNAME
            {
                const int cfd = accept_with_timeout(listen_fd);
                if (cfd < 0) {
                    server_wire_ok.store(false, std::memory_order_release);
                    return;
                }
                const std::string hello = recv_some(cfd);
                if (hello.find("*4\r\n$5\r\nHELLO\r\n$1\r\n3\r\n$7\r\nSETNAME\r\n$12\r\nasync_v3_app\r\n") == std::string::npos ||
                    !send_all(cfd, "%1\r\n$5\r\nproto\r\n:3\r\n")) {
                    server_wire_ok.store(false, std::memory_order_release);
                }
                (void)recv_some(cfd, 100);
                ::close(cfd);
            }
            // Connection 4: Async RESP2 URL with CLIENT SETNAME + SELECT 3
            {
                const int cfd = accept_with_timeout(listen_fd);
                if (cfd < 0) {
                    server_wire_ok.store(false, std::memory_order_release);
                    return;
                }
                const std::string setname = recv_some(cfd);
                if (setname.find("*3\r\n$6\r\nCLIENT\r\n$7\r\nSETNAME\r\n$12\r\nasync_v2_app\r\n") == std::string::npos ||
                    !send_all(cfd, "+OK\r\n")) {
                    server_wire_ok.store(false, std::memory_order_release);
                    ::close(cfd);
                    return;
                }
                const std::string sel = recv_some(cfd);
                if (sel.find("$6\r\nSELECT\r\n$1\r\n3\r\n") == std::string::npos ||
                    !send_all(cfd, "+OK\r\n")) {
                    server_wire_ok.store(false, std::memory_order_release);
                }
                (void)recv_some(cfd, 100);
                ::close(cfd);
            }
        });

        // Sync RESP3 + RESP2 connect(url)
        {
            galay::redis::RedisSession s_v3;
            const std::string url_v3 =
                "redis://:secret@127.0.0.1:" + std::to_string(port) +
                "/2?version=3&client_name=sync_v3_app";
            if (!s_v3.connect(url_v3).has_value()) {
                ::close(listen_fd);
                server.join();
                return false;
            }
            (void)s_v3.disconnect();

            galay::redis::RedisSession s_v2;
            const std::string url_v2 =
                "redis://:secret@127.0.0.1:" + std::to_string(port) +
                "/1?client_name=sync_v2_app";
            if (!s_v2.connect(url_v2).has_value()) {
                ::close(listen_fd);
                server.join();
                return false;
            }
            (void)s_v2.disconnect();
        }

        galay::kernel::Runtime runtime =
            galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        runtime.start();
        auto* sched = runtime.get_io_scheduler(0);

        auto checked = runtime.block_on_io(run_r1_49_50_async_check_task(sched, port));
        runtime.stop();
        ::close(listen_fd);
        server.join();
        return checked.has_value() && *checked && server_wire_ok.load(std::memory_order_acquire);
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    galay::kernel::Task<void> start_tls_tcp_connect_task(
        galay::redis::RedissClient* c,
        int32_t port)
    {
        (void)co_await c->connect("127.0.0.1", port);
        co_return;
    }
#endif

    galay::kernel::Task<bool> run_r1_46_47_topology_batch_task(
        galay::kernel::IOScheduler* sched,
        uint16_t sent_port,
        uint16_t cl_master_port,
        uint16_t stall_port,
        std::atomic<int>* ms_master_accepts,
        std::atomic<int>* cl_rep_readonly_count,
        std::atomic<int>* cl_rep_get_count,
        std::atomic<int>* cl_master_set_count)
    {
        // A) MasterSlave::batch() on Sentinel-discovered unconnected master must lazily connect!
        auto ms = galay::redis::RedisMasterSlaveClientBuilder()
            .scheduler(sched)
            .build();
        galay::redis::RedisNodeAddress saddr;
        saddr.host = "127.0.0.1";
        saddr.port = sent_port;
        if (!(co_await ms.add_sentinel(saddr).timeout(1000ms))) {
            co_return false;
        }
        auto rf = co_await ms.refresh_from_sentinel();
        if (!rf || !rf->has_value() || ms.master().is_connected()) {
            co_return false;
        }
        galay::redis::RedisCommandBuilder mb;
        mb.append("PING").append("GET", std::array<std::string_view, 1>{"k"});
        auto ms_batch = co_await ms.batch(mb.commands(), false, 1500ms);
        if (!ms_batch || !ms_batch->has_value() || ms_batch->value().size() != 2 ||
            ms_batch->value()[0].to_status() != "PONG" ||
            ms_batch->value()[1].to_string() != "lazy-ok" ||
            ms_master_accepts->load(std::memory_order_acquire) != 1) {
            std::cerr << "[FAIL] R1-46 MasterSlave::batch lazy connect failed\n";
            co_return false;
        }
        (void)co_await ms.master().close();

        // B) Cluster::batch() read-only replica routing + lazy connect + READONLY handshake once
        auto cluster = galay::redis::RedisClusterClientBuilder()
            .scheduler(sched)
            .refresh_config({60000ms})
            .read_policy(galay::redis::RedisReadPolicy::PreferReplica)
            .build();
        galay::redis::RedisClusterNodeAddress seed;
        seed.host = "127.0.0.1";
        seed.port = cl_master_port;
        seed.slot_start = 0;
        seed.slot_end = 16383;
        if (!(co_await cluster.add_node(seed).timeout(1000ms))) {
            co_return false;
        }
        auto crf = co_await cluster.refresh_slots();
        if (!crf || !crf->has_value() || cluster.node_count() != 2) {
            co_return false;
        }

        galay::redis::RedisCommandBuilder ro_builder;
        ro_builder.append("GET", std::array<std::string_view, 1>{"{t}a"})
                  .append("GET", std::array<std::string_view, 1>{"{t}b"});
        auto ro_b1 = co_await cluster.batch(ro_builder.commands(), "{t}a", 1500ms);
        auto ro_b2 = co_await cluster.batch(ro_builder.commands(), "{t}a", 1500ms);
        if (!ro_b1 || !ro_b1->has_value() || ro_b1->value().size() != 2 ||
            ro_b1->value()[0].to_string() != "rep-ok" ||
            ro_b1->value()[1].to_string() != "rep-ok" ||
            !ro_b2 || !ro_b2->has_value() || ro_b2->value().size() != 2 ||
            cl_rep_readonly_count->load(std::memory_order_acquire) != 1 ||
            cl_rep_get_count->load(std::memory_order_acquire) != 4) {
            std::cerr << "[FAIL] R1-46 Cluster::batch replica READONLY failed (ro="
                      << cl_rep_readonly_count->load() << " gets=" << cl_rep_get_count->load() << ")\n";
            co_return false;
        }

        // Mixed write+read batch MUST route to master, not replica
        galay::redis::RedisCommandBuilder rw_builder;
        rw_builder.append("SET", std::array<std::string_view, 2>{"{t}a", "v1"})
                  .append("GET", std::array<std::string_view, 1>{"{t}a"});
        auto rw_b = co_await cluster.batch(rw_builder.commands(), "{t}a", 1500ms);
        if (!rw_b || !rw_b->has_value() || rw_b->value().size() != 2 ||
            rw_b->value()[0].to_status() != "OK" ||
            rw_b->value()[1].to_string() != "master-v1" ||
            cl_master_set_count->load(std::memory_order_acquire) != 1) {
            std::cerr << "[FAIL] R1-46 Cluster::batch mixed write+read routing failed\n";
            co_return false;
        }

        // ReplicaOnly with 0 replicas in Cluster::batch rejects read-only batch with kConnection
        auto ro_only_cluster = galay::redis::RedisClusterClientBuilder()
            .scheduler(sched)
            .read_policy(galay::redis::RedisReadPolicy::ReplicaOnly)
            .build();
        if (!(co_await ro_only_cluster.add_node(seed).timeout(1000ms))) {
            co_return false;
        }
        auto no_rep_batch = co_await ro_only_cluster.batch(ro_builder.commands(), "{t}a", 500ms);
        if (!no_rep_batch || no_rep_batch->has_value() ||
            no_rep_batch->error().type() != galay::redis::RedisErrorType::kConnection) {
            std::cerr << "[FAIL] R1-46 ReplicaOnly Cluster::batch with 0 replicas did not fail with kConnection\n";
            co_return false;
        }

        // Timeout budget honored across lazy connect + batch exchange against stalled server
        auto stall_ms = galay::redis::RedisMasterSlaveClientBuilder()
            .scheduler(sched)
            .build();
        galay::redis::RedisNodeAddress stall_addr;
        stall_addr.host = "127.0.0.1";
        stall_addr.port = stall_port;
        (void)co_await stall_ms.connect_master(stall_addr).timeout(500ms);
        (void)co_await stall_ms.master().close();
        auto stalled_batch = co_await stall_ms.batch(ro_builder.commands(), false, 30ms);
        if (!stalled_batch || stalled_batch->has_value() ||
            stalled_batch->error().type() != galay::redis::RedisErrorType::kTimeout) {
            std::cerr << "[FAIL] R1-46 batch timeout budget after lazy connect was not honored\n";
            co_return false;
        }
        (void)co_await stall_ms.master().close();

        // R1-47: Concurrent set_slot_range across threads with lock-free slot_publish_epoch
        std::vector<std::thread> range_threads;
        for (int t = 0; t < 4; ++t) {
            range_threads.emplace_back([&, t]() {
                for (int iter = 0; iter < 32; ++iter) {
                    const uint16_t s = static_cast<uint16_t>(t * 4096);
                    const uint16_t e = static_cast<uint16_t>(s + 4095);
                    cluster.set_slot_range(0, s, e);
                    (void)cluster.get_stats();
                }
            });
        }
        for (auto& th : range_threads) {
            th.join();
        }

        for (size_t i = 0; i < cluster.node_count(); ++i) {
            if (auto n = cluster.node(i); n.has_value()) {
                (void)co_await n->get().close();
            }
        }
        for (size_t i = 0; i < ro_only_cluster.node_count(); ++i) {
            if (auto n = ro_only_cluster.node(i); n.has_value()) {
                (void)co_await n->get().close();
            }
        }
        co_return true;
    }

    bool test_r1_46_47_48_80_batch_readonly_epoch_stopped_rediss_and_protocol_core()
    {
        // 1) R1-80: Exercise shared RedisHandshakeProtocolState & RedisExchangeProtocolCore directly
        {
            galay::redis::RedisConnectOptions opts;
            opts.username = "alice";
            opts.password = "pw";
            opts.client_name = "core_app";
            opts.db_index = 2;
            opts.version = 3;
            galay::redis::detail::RedisHandshakeProtocolState hs(std::move(opts));
            if (!hs.prepare_next_command() ||
                hs.pending_command != galay::redis::detail::RedisHandshakeProtocolState::PendingCommand::Hello ||
                hs.encoded_cmd.find("HELLO\r\n$1\r\n3\r\n$4\r\nAUTH\r\n$5\r\nalice\r\n$2\r\npw\r\n$7\r\nSETNAME\r\n$8\r\ncore_app\r\n") == std::string::npos) {
                std::cerr << "[FAIL] R1-80 RedisHandshakeProtocolState HELLO 3 command mismatch\n";
                return false;
            }
            galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(1024);
            galay::redis::protocol::RespParser parser;
            galay::redis::detail::RedisConnectionStateTracker tracker;
            std::function<void(galay::redis::RedisValue)> push_cb;
            const std::string_view ok_hello = "%1\r\n$5\r\nproto\r\n:3\r\n";
            (void)rb.try_write_batch(ok_hello);
            bool complete = false;
            auto r1 = hs.try_parse_reply(rb, parser, tracker, push_cb, complete);
            if (!r1 || !*r1 || complete ||
                hs.pending_command != galay::redis::detail::RedisHandshakeProtocolState::PendingCommand::Select ||
                hs.encoded_cmd.find("SELECT\r\n$1\r\n2\r\n") == std::string::npos) {
                std::cerr << "[FAIL] R1-80 RedisHandshakeProtocolState transition to SELECT failed\n";
                return false;
            }
            (void)rb.try_write_batch("+OK\r\n");
            auto r2 = hs.try_parse_reply(rb, parser, tracker, push_cb, complete);
            if (!r2 || !*r2 || !complete) {
                std::cerr << "[FAIL] R1-80 RedisHandshakeProtocolState completion failed\n";
                return false;
            }

            galay::redis::RedisCommandBuilder b;
            b.append("WATCH", {"k"}).append("MULTI");
            auto tx_open = b.release();
            galay::redis::detail::RedisExchangeProtocolCore<galay::redis::detail::RedisExchangeResult> core(
                &tracker, std::move(tx_open.encoded), tx_open.expected_replies, false, nullptr, tx_open.state_flags);
            core.enter_initial_phase(tracker);
            if (core.phase != galay::redis::detail::RedisExchangePhase::Send ||
                !tracker.in_transaction || !tracker.watched) {
                std::cerr << "[FAIL] R1-80 RedisExchangeProtocolCore transaction/watch tracking failed\n";
                return false;
            }
        }

        // 2) R1-46 & R1-47: Lazy MasterSlave::batch() connect (after Sentinel discovery) +
        //    Cluster::batch() replica READONLY routing + remaining timeout budget + concurrent COW slot_publish_epoch
        auto [sent_fd, sent_port] = create_loopback_listener();
        auto [ms_master_fd, ms_master_port] = create_loopback_listener();
        auto [cl_master_fd, cl_master_port] = create_loopback_listener();
        auto [cl_rep_fd, cl_rep_port] = create_loopback_listener();
        auto [stall_fd, stall_port] = create_loopback_listener();
        if (sent_fd < 0 || ms_master_fd < 0 || cl_master_fd < 0 || cl_rep_fd < 0 || stall_fd < 0) {
            if (sent_fd >= 0) ::close(sent_fd);
            if (ms_master_fd >= 0) ::close(ms_master_fd);
            if (cl_master_fd >= 0) ::close(cl_master_fd);
            if (cl_rep_fd >= 0) ::close(cl_rep_fd);
            if (stall_fd >= 0) ::close(stall_fd);
            return false;
        }

        std::atomic<bool> stop_servers{false};
        std::atomic<int> ms_master_accepts{0};
        std::atomic<int> cl_rep_readonly_count{0};
        std::atomic<int> cl_rep_get_count{0};
        std::atomic<int> cl_master_set_count{0};

        auto bulk = [](std::string_view s) {
            return "$" + std::to_string(s.size()) + "\r\n" + std::string(s) + "\r\n";
        };

        std::thread sent_srv([&]() {
            const int c = accept_with_timeout(sent_fd, 2000);
            if (c < 0) return;
            while (!stop_servers.load(std::memory_order_acquire)) {
                const std::string req = recv_some(c, 50);
                if (req.empty()) continue;
                if (req.find("get-master-addr-by-name") != std::string::npos) {
                    const std::string mp = std::to_string(ms_master_port);
                    (void)send_all(c, "*2\r\n" + bulk("127.0.0.1") + bulk(mp));
                } else if (req.find("replicas") != std::string::npos) {
                    (void)send_all(c, "*0\r\n");
                }
            }
            ::close(c);
        });

        std::thread ms_master_srv([&]() {
            const int c = accept_with_timeout(ms_master_fd, 2000);
            if (c < 0) return;
            ms_master_accepts.fetch_add(1, std::memory_order_acq_rel);
            if (!recv_some(c, 1500).empty()) {
                (void)send_all(c, "+PONG\r\n$7\r\nlazy-ok\r\n");
            }
            ::close(c);
        });

        std::thread cl_master_srv([&]() {
            const int c = accept_with_timeout(cl_master_fd, 2000);
            if (c < 0) return;
            while (!stop_servers.load(std::memory_order_acquire)) {
                const std::string req = recv_some(c, 50);
                if (req.empty()) continue;
                if (req.find("SLOTS") != std::string::npos) {
                    const std::string mp = std::to_string(cl_master_port);
                    const std::string rp = std::to_string(cl_rep_port);
                    const std::string resp =
                        "*1\r\n*4\r\n:0\r\n:16383\r\n"
                        "*2\r\n$9\r\n127.0.0.1\r\n$" + std::to_string(mp.size()) + "\r\n" + mp + "\r\n"
                        "*2\r\n$9\r\n127.0.0.1\r\n$" + std::to_string(rp.size()) + "\r\n" + rp + "\r\n";
                    (void)send_all(c, resp);
                } else if (req.find("SET") != std::string::npos) {
                    cl_master_set_count.fetch_add(1, std::memory_order_acq_rel);
                    (void)send_all(c, "+OK\r\n$9\r\nmaster-v1\r\n");
                }
            }
            ::close(c);
        });

        std::thread cl_rep_srv([&]() {
            const int c = accept_with_timeout(cl_rep_fd, 2000);
            if (c < 0) return;
            bool ro_enabled = false;
            while (!stop_servers.load(std::memory_order_acquire)) {
                const std::string req = recv_some(c, 50);
                if (req.empty()) continue;
                size_t pos = 0;
                while (pos < req.size()) {
                    if (req.compare(pos, 18, "*1\r\n$8\r\nREADONLY\r\n") == 0) {
                        ro_enabled = true;
                        cl_rep_readonly_count.fetch_add(1, std::memory_order_acq_rel);
                        (void)send_all(c, "+OK\r\n");
                        pos += 18;
                        continue;
                    }
                    if (!ro_enabled) {
                        const std::string moved =
                            "-MOVED 12182 127.0.0.1:" + std::to_string(cl_master_port) + "\r\n";
                        (void)send_all(c, moved);
                        break;
                    }
                    // Count pipelined GET commands in this batch
                    size_t get_hits = 0;
                    size_t scan = pos;
                    while ((scan = req.find("$3\r\nGET\r\n", scan)) != std::string::npos) {
                        ++get_hits;
                        scan += 9;
                    }
                    std::string out;
                    for (size_t g = 0; g < get_hits; ++g) {
                        cl_rep_get_count.fetch_add(1, std::memory_order_acq_rel);
                        out += "$6\r\nrep-ok\r\n";
                    }
                    if (!out.empty()) {
                        (void)send_all(c, out);
                    }
                    break;
                }
            }
            ::close(c);
        });

        std::thread stall_srv([&]() {
            const int c = accept_with_timeout(stall_fd, 2000);
            while (!stop_servers.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(10ms);
            }
            if (c >= 0) ::close(c);
        });

        galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        bool topo_ok = false;
        if (rt.start()) {
            auto* sched = rt.get_io_scheduler(0);
            if (auto j = rt.spawn_io(run_r1_46_47_topology_batch_task(
                    sched, sent_port, cl_master_port, stall_port,
                    &ms_master_accepts, &cl_rep_readonly_count,
                    &cl_rep_get_count, &cl_master_set_count)); j) {
                auto r = j->join();
                topo_ok = r.has_value() && *r;
            }
            rt.stop();
        }

        stop_servers.store(true, std::memory_order_release);
        sent_srv.join();
        ms_master_srv.join();
        cl_master_srv.join();
        cl_rep_srv.join();
        stall_srv.join();
        ::close(sent_fd);
        ::close(ms_master_fd);
        ::close(cl_master_fd);
        ::close(cl_rep_fd);
        ::close(stall_fd);
        if (!topo_ok) {
            return false;
        }

#ifdef GALAY_SSL_FEATURE_ENABLED
        // 3) R1-48: Stopped-scheduler RedissClient::shutdown_socket() fallback delivers SHUT_RDWR to peer!
        {
            auto [tls_lfd, tls_port] = create_loopback_listener();
            if (tls_lfd < 0) {
                return false;
            }
            std::atomic<int> accepted_peer_fd{-1};
            std::thread accept_thr([&]() {
                const int pfd = accept_with_timeout(tls_lfd, 2000);
                if (pfd >= 0) {
                    (void)recv_some(pfd, 1000);
                }
                accepted_peer_fd.store(pfd, std::memory_order_release);
            });

            std::unique_ptr<galay::redis::RedissClient> live_tls_client;
            {
                galay::kernel::Runtime tmp_rt = galay::kernel::RuntimeBuilder()
                    .io_scheduler_count(1)
                    .parallel_scheduler_count(0)
                    .build();
                if (!tmp_rt.start()) {
                    accept_thr.join();
                    ::close(tls_lfd);
                    return false;
                }
                auto* tmp_sched = tmp_rt.get_io_scheduler(0);
                live_tls_client = std::make_unique<galay::redis::RedissClient>(tmp_sched);
                // Start connect against raw TCP listener (will suspend in TLS handshake after TCP accept!)
                (void)tmp_rt.spawn_io(start_tls_tcp_connect_task(live_tls_client.get(), tls_port));
                accept_thr.join();
                tmp_rt.stop();
                if (!live_tls_client->has_active_socket()) {
                    if (int pfd = accepted_peer_fd.load(); pfd >= 0) ::close(pfd);
                    ::close(tls_lfd);
                    std::cerr << "[FAIL] R1-48 RedissClient did not retain active socket for stopped-scheduler test\n";
                    return false;
                }
            }
            const int peer_fd = accepted_peer_fd.load(std::memory_order_acquire);
            if (peer_fd < 0) {
                ::close(tls_lfd);
                return false;
            }

            // Drain TLS ClientHello bytes sent during handshake attempt, then verify peer_fd is still open (no EOF yet)
            char drain_buf[1024];
            for (;;) {
                pollfd pre_pfd{peer_fd, POLLIN, 0};
                if (::poll(&pre_pfd, 1, 20) <= 0) {
                    break;
                }
                const ssize_t n = ::recv(peer_fd, drain_buf, sizeof(drain_buf), MSG_DONTWAIT);
                if (n <= 0) {
                    break;
                }
            }
            pollfd still_open_pfd{peer_fd, POLLIN, 0};
            const int pre_shutdown_poll = ::poll(&still_open_pfd, 1, 20);

            // Owner scheduler is now STOPPED and live_tls_client is still alive in memory (simulating held shared_ptr).
            // Calling shutdown_socket() MUST issue ::shutdown(fd, SHUT_RDWR) so peer immediately observes EOF,
            // BEFORE ~RedissClient() closes the fd!
            live_tls_client->shutdown_socket();
            pollfd pfd{peer_fd, POLLIN, 0};
            const int poll_rc = ::poll(&pfd, 1, 500);
            char eof_buf[16];
            const ssize_t recv_rc = poll_rc > 0 ? ::recv(peer_fd, eof_buf, sizeof(eof_buf), MSG_DONTWAIT) : -1;
            const bool closed_marked = live_tls_client->is_closed();
            live_tls_client.reset();
            ::close(peer_fd);
            ::close(tls_lfd);
            if (pre_shutdown_poll != 0 || !closed_marked || poll_rc <= 0 || recv_rc != 0) {
                std::cerr << "[FAIL] R1-48 RedissClient::shutdown_socket() did not deliver SHUT_RDWR EOF (pre="
                          << pre_shutdown_poll << " poll=" << poll_rc << " recv=" << recv_rc << ")\n";
                return false;
            }
        }
#endif
        return true;
    }
    // ==================== Round-1 Audit Regressions (REDIS-R1-03..14) ====================

    static_assert(noexcept(galay::redis::detail::parse_redis_url("")),
                  "parse_redis_url must remain noexcept");

    galay::kernel::Task<bool> run_r1_03_ready_error_exchange_task(
        galay::kernel::IOScheduler* sched)
    {
        using namespace galay::redis;

        // 1) RedisClient after close() & move preserves original RedisError in make_error_exchange*
        {
            RedisClient c1(sched);
            (void)co_await c1.close();
            auto e1 = co_await c1.make_error_exchange(
                RedisError(RedisErrorType::kInvalid, "custom-closed-err"));
            auto e2 = co_await c1.make_error_buffer_exchange(
                RedisError(RedisErrorType::kInvalid, "custom-closed-buf"));
            if (e1 || e1.error().type() != RedisErrorType::kInvalid ||
                e1.error().message().find("custom-closed-err") == std::string::npos ||
                e2 || e2.error().type() != RedisErrorType::kInvalid ||
                e2.error().message().find("custom-closed-buf") == std::string::npos) {
                std::cerr << "[FAIL] REDIS-R1-03 RedisClient make_error_exchange after close lost error\n";
                co_return false;
            }

            RedisClient moved_to(std::move(c1));
            (void)moved_to;
            auto e3 = co_await c1.make_error_exchange(
                RedisError(RedisErrorType::kInvalid, "custom-moved-err"));
            auto e4 = co_await c1.make_error_buffer_exchange(
                RedisError(RedisErrorType::kInvalid, "custom-moved-buf"));
            if (e3 || e3.error().type() != RedisErrorType::kInvalid ||
                e3.error().message().find("custom-moved-err") == std::string::npos ||
                e4 || e4.error().type() != RedisErrorType::kInvalid ||
                e4.error().message().find("custom-moved-buf") == std::string::npos) {
                std::cerr << "[FAIL] REDIS-R1-03 RedisClient make_error_exchange after move lost error\n";
                co_return false;
            }
        }

#ifdef GALAY_SSL_FEATURE_ENABLED
        // 2) RedissClient after close() & move preserves original RedisError in make_error_exchange*
        {
            RedissClient rc1(sched);
            (void)co_await rc1.close();
            auto e1 = co_await rc1.make_error_exchange(
                RedisError(RedisErrorType::kInvalid, "tls-closed-err"));
            auto e2 = co_await rc1.make_error_buffer_exchange(
                RedisError(RedisErrorType::kInvalid, "tls-closed-buf"));
            if (e1 || e1.error().type() != RedisErrorType::kInvalid ||
                e1.error().message().find("tls-closed-err") == std::string::npos ||
                e2 || e2.error().type() != RedisErrorType::kInvalid ||
                e2.error().message().find("tls-closed-buf") == std::string::npos) {
                std::cerr << "[FAIL] REDIS-R1-03 RedissClient make_error_exchange after close lost error\n";
                co_return false;
            }

            RedissClient moved_to(std::move(rc1));
            (void)moved_to;
            auto e3 = co_await rc1.make_error_exchange(
                RedisError(RedisErrorType::kInvalid, "tls-moved-err"));
            auto e4 = co_await rc1.make_error_buffer_exchange(
                RedisError(RedisErrorType::kInvalid, "tls-moved-buf"));
            if (e3 || e3.error().type() != RedisErrorType::kInvalid ||
                e3.error().message().find("tls-moved-err") == std::string::npos ||
                e4 || e4.error().type() != RedisErrorType::kInvalid ||
                e4.error().message().find("tls-moved-buf") == std::string::npos) {
                std::cerr << "[FAIL] REDIS-R1-03 RedissClient make_error_exchange after move lost error\n";
                co_return false;
            }
        }
#endif
        co_return true;
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    galay::kernel::Task<void> run_r1_03_concurrent_unconnected_rediss_task(
        galay::redis::RedissClient* client,
        std::atomic<int>* ok_count,
        std::atomic<int>* done_count)
    {
        galay::redis::RedisCommandBuilder b;
        bool all_ok = true;
        for (int i = 0; i < 16; ++i) {
            auto r = co_await client->command(b.ping());
            if (r || r.error().type() != galay::redis::RedisErrorType::kConnectionClosed) {
                all_ok = false;
                break;
            }
        }
        if (all_ok) {
            ok_count->fetch_add(1, std::memory_order_relaxed);
        }
        done_count->fetch_add(1, std::memory_order_release);
        co_return;
    }
#endif

    galay::kernel::Task<bool> run_r1_10_zero_timeout_race_task(
        galay::kernel::IOScheduler* sched,
        uint16_t port)
    {
        using namespace galay::redis;
        for (int iter = 0; iter < 8; ++iter) {
            auto cli = RedisClientBuilder()
                .scheduler(sched)
                .send_timeout(0ms)
                .recv_timeout(0ms)
                .build();
            auto c = co_await cli.connect("127.0.0.1", port).timeout(1000ms);
            if (!c) {
                co_return false;
            }
            RedisCommandBuilder b;
            auto r = co_await cli.command(b.ping());
            // Either immediate PONG or immediate kTimeout is valid; must complete exactly once without UAF
            if (r && (!r->has_value() || r->value().empty())) {
                co_return false;
            }
            if (!r && r.error().type() != RedisErrorType::kTimeout &&
                r.error().type() != RedisErrorType::kConnectionClosed) {
                co_return false;
            }
            (void)co_await cli.close();
        }
        co_return true;
    }

    galay::kernel::Task<bool> run_r1_12_add_node_task(
        galay::redis::RedisClusterClient* cluster,
        galay::redis::RedisClusterNodeAddress seed)
    {
        auto res = co_await cluster->add_node(seed).timeout(1500ms);
        co_return res.has_value();
    }

    galay::kernel::Task<void> run_r1_12_singleflight_caller_task(
        galay::redis::RedisClusterClient* cluster,
        std::atomic<int>* ok_count,
        std::atomic<int>* done_count)
    {
        auto r = co_await cluster->refresh_slots();
        if (r && r->has_value() && !r->value().empty()) {
            ok_count->fetch_add(1, std::memory_order_relaxed);
        }
        done_count->fetch_add(1, std::memory_order_release);
        co_return;
    }

    galay::kernel::Task<bool> run_r1_13_cluster_topology_regressions_task(
        galay::kernel::IOScheduler* sched,
        uint16_t seed_removed_port,
        uint16_t active_master_port,
        uint16_t demoted_replica_port,
        uint16_t moved_target_port,
        uint16_t ask_multi_port,
        uint16_t ask_trunc_port,
        std::atomic<int>* removed_seed_gets,
        std::atomic<int>* active_master_gets,
        std::atomic<int>* demoted_rep_gets,
        std::atomic<int>* moved_target_accepts,
        std::atomic<int>* slots_queries_after_moved)
    {
        using namespace galay::redis;

        // A) Removing routes[0] & demoting routes[2] -> uncovered slot 12000 must fall back to active master routes[1]
        {
            auto cluster = RedisClusterClientBuilder()
                .scheduler(sched)
                .refresh_config({60000ms})
                .read_policy(RedisReadPolicy::MasterOnly)
                .build();

            RedisClusterNodeAddress n0;
            n0.host = "127.0.0.1";
            n0.port = seed_removed_port;
            n0.slot_start = 0;
            n0.slot_end = 16383;

            RedisClusterNodeAddress n1;
            n1.host = "127.0.0.1";
            n1.port = active_master_port;
            n1.slot_start = 0;
            n1.slot_end = 8191;

            RedisClusterNodeAddress n2;
            n2.host = "127.0.0.1";
            n2.port = demoted_replica_port;
            n2.slot_start = 8192;
            n2.slot_end = 16383;

            if (!(co_await cluster.add_node(n0).timeout(1000ms)) ||
                !(co_await cluster.add_node(n1).timeout(1000ms)) ||
                !(co_await cluster.add_node(n2).timeout(1000ms))) {
                co_return false;
            }

            // refresh_slots queries n0 which returns CLUSTER SLOTS with ONLY n1 [0..8191] + replica n2 (n0 removed!)
            auto rf = co_await cluster.refresh_slots();
            if (!rf || !rf->has_value()) {
                std::cerr << "[FAIL] REDIS-R1-13 refresh_slots failed\n";
                co_return false;
            }

            // Find a key whose slot is >= 8192 (uncovered by [0..8191])
            std::string uncovered_key = "k0";
            for (int i = 0; i < 1000; ++i) {
                std::string cand = "uncovered_" + std::to_string(i);
                if (cluster.key_slot(cand) >= 8192) {
                    uncovered_key = std::move(cand);
                    break;
                }
            }
            auto res = co_await cluster.execute("GET", {uncovered_key}, uncovered_key, false);
            if (!res || !res->has_value() || res->value().empty() ||
                res->value()[0].to_string() != "from-active-master" ||
                removed_seed_gets->load(std::memory_order_acquire) != 0 ||
                demoted_rep_gets->load(std::memory_order_acquire) != 0 ||
                active_master_gets->load(std::memory_order_acquire) != 1) {
                std::cerr << "[FAIL] REDIS-R1-13 uncovered slot fallback hit wrong node (removed="
                          << removed_seed_gets->load() << " active=" << active_master_gets->load()
                          << " demoted=" << demoted_rep_gets->load() << ")\n";
                co_return false;
            }

            for (size_t i = 0; i < cluster.node_count(); ++i) {
                if (auto n = cluster.node(i); n.has_value()) {
                    (void)co_await n->get().close();
                }
            }
        }

        // B) MOVED with empty routing_key: auto_retry=false must NOT connect to redirect target or refresh slots;
        //    auto_retry=true must update target_slot and succeed on moved_target_port.
        {
            auto cluster = RedisClusterClientBuilder()
                .scheduler(sched)
                .refresh_config({60000ms})
                .retry_config({3})
                .build();
            RedisClusterNodeAddress seed;
            seed.host = "127.0.0.1";
            seed.port = active_master_port;
            seed.slot_start = 0;
            seed.slot_end = 16383;
            if (!(co_await cluster.add_node(seed).timeout(1000ms))) {
                co_return false;
            }

            // Trigger MOVED 4242 127.0.0.1:<moved_target_port> with auto_retry=false and empty routing_key
            auto no_retry = co_await cluster.execute("GET", {"trigger_moved"}, "", false);
            if (!no_retry || no_retry->has_value() ||
                moved_target_accepts->load(std::memory_order_acquire) != 0 ||
                slots_queries_after_moved->load(std::memory_order_acquire) != 0) {
                std::cerr << "[FAIL] REDIS-R1-13 MOVED with auto_retry=false connected or refreshed unexpectedly (accepts="
                          << moved_target_accepts->load() << " slots=" << slots_queries_after_moved->load() << ")\n";
                co_return false;
            }

            // Now with auto_retry=true and empty routing_key -> target_slot updated to 4242 -> hits moved_target_port!
            auto with_retry = co_await cluster.execute("GET", {"trigger_moved"}, "", true);
            if (!with_retry || !with_retry->has_value() || with_retry->value().empty() ||
                with_retry->value()[0].to_string() != "moved-ok" ||
                moved_target_accepts->load(std::memory_order_acquire) != 1) {
                std::cerr << "[FAIL] REDIS-R1-13 MOVED with auto_retry=true failed to route to updated slot\n";
                co_return false;
            }

            for (size_t i = 0; i < cluster.node_count(); ++i) {
                if (auto n = cluster.node(i); n.has_value()) {
                    (void)co_await n->get().close();
                }
            }
        }

        // C) ASK multi-reply (SUBSCRIBE a b -> expected_replies==2) preserves all frames; truncated ASK returns kParse
        {
            auto cluster = RedisClusterClientBuilder()
                .scheduler(sched)
                .refresh_config({60000ms})
                .retry_config({2})
                .build();
            RedisClusterNodeAddress seed;
            seed.host = "127.0.0.1";
            seed.port = ask_multi_port;
            seed.slot_start = 0;
            seed.slot_end = 16383;
            if (!(co_await cluster.add_node(seed).timeout(1000ms))) {
                co_return false;
            }

            auto multi_ask = co_await cluster.execute("SUBSCRIBE", {"a", "b"}, "a", true);
            if (!multi_ask || !multi_ask->has_value() || multi_ask->value().size() != 2) {
                std::cerr << "[FAIL] REDIS-R1-13 ASK multi-reply truncated frames\n";
                co_return false;
            }
            for (size_t i = 0; i < cluster.node_count(); ++i) {
                if (auto n = cluster.node(i); n.has_value()) {
                    (void)co_await n->get().close();
                }
            }
        }
        {
            auto cluster = RedisClusterClientBuilder()
                .scheduler(sched)
                .refresh_config({60000ms})
                .retry_config({2})
                .build();
            RedisClusterNodeAddress seed;
            seed.host = "127.0.0.1";
            seed.port = ask_trunc_port;
            seed.slot_start = 0;
            seed.slot_end = 16383;
            if (!(co_await cluster.add_node(seed).timeout(1000ms))) {
                co_return false;
            }
            auto trunc_ask = co_await cluster.execute("GET", {"k"}, "k", true);
            if (!trunc_ask || trunc_ask->has_value() ||
                (trunc_ask->error().type() != RedisErrorType::kParse &&
                 trunc_ask->error().type() != RedisErrorType::kConnectionClosed)) {
                std::cerr << "[FAIL] REDIS-R1-13 truncated ASK did not fail cleanly\n";
                co_return false;
            }
            for (size_t i = 0; i < cluster.node_count(); ++i) {
                if (auto n = cluster.node(i); n.has_value()) {
                    (void)co_await n->get().close();
                }
            }
        }

        co_return true;
    }

    galay::kernel::Task<bool> run_r1_14_pubsub_batch_projection_task(
        galay::kernel::IOScheduler* sched,
        uint16_t port)
    {
        using namespace galay::redis;
        RedisClient client(sched);
        if (!(co_await client.connect("127.0.0.1", port).timeout(1000ms))) {
            co_return false;
        }

        // Batch 1: SUBSCRIBE a, SUBSCRIBE a (duplicate), UNSUBSCRIBE (0-arg) -> 1 + 1 + 1 = 3 replies
        {
            RedisCommandBuilder b;
            b.append("SUBSCRIBE", std::array<std::string_view, 1>{"a"})
             .append("SUBSCRIBE", std::array<std::string_view, 1>{"a"})
             .append("UNSUBSCRIBE");
            auto r = co_await client.batch(b.commands()).timeout(1000ms);
            if (!r || !r->has_value() || r->value().size() != 3 || client.is_subscribed()) {
                std::cerr << "[FAIL] REDIS-R1-14 duplicate SUBSCRIBE + 0-arg UNSUBSCRIBE mismatch\n";
                co_return false;
            }
        }

        // Batch 2: SUBSCRIBE x y, UNSUBSCRIBE nonexistent, UNSUBSCRIBE (0-arg) -> 2 + 1 + 2 = 5 replies
        {
            RedisCommandBuilder b;
            b.append("SUBSCRIBE", std::array<std::string_view, 2>{"x", "y"})
             .append("UNSUBSCRIBE", std::array<std::string_view, 1>{"nonexistent"})
             .append("UNSUBSCRIBE");
            auto r = co_await client.batch(b.commands()).timeout(1000ms);
            if (!r || !r->has_value() || r->value().size() != 5 || client.is_subscribed()) {
                std::cerr << "[FAIL] REDIS-R1-14 UNSUBSCRIBE nonexistent + 0-arg UNSUBSCRIBE mismatch\n";
                co_return false;
            }
        }

        // Batch 3: malformed 0-arg SUBSCRIBE (-ERR) + 0-arg UNSUBSCRIBE -> 1 + 1 = 2 replies
        {
            RedisCommandBuilder b;
            b.append("SUBSCRIBE")
             .append("UNSUBSCRIBE");
            auto r = co_await client.batch(b.commands()).timeout(1000ms);
            if (!r || !r->has_value() || r->value().size() != 2 || !r->value()[0].is_error()) {
                std::cerr << "[FAIL] REDIS-R1-14 malformed 0-arg SUBSCRIBE + 0-arg UNSUBSCRIBE mismatch\n";
                co_return false;
            }
        }

        // Follow-up PING must receive clean PONG with zero residual bytes
        {
            RedisCommandBuilder b;
            auto p = co_await client.command(b.ping()).timeout(1000ms);
            if (!p || !p->has_value() || p->value().size() != 1 ||
                p->value()[0].to_status() != "PONG") {
                std::cerr << "[FAIL] REDIS-R1-14 follow-up PING polluted by leftover Pub/Sub frames\n";
                co_return false;
            }
        }

        (void)co_await client.close();
        co_return true;
    }

    bool test_r1_03_04_08_10_11_12_13_14_regressions()
    {
        using namespace galay::redis;

        // 1) REDIS-R1-04: RedisError(IOError(kClosed / kOutOfMemory))
        {
            RedisError err_closed(galay::kernel::IOError(galay::kernel::kClosed, 0));
            RedisError err_oom(galay::kernel::IOError(galay::kernel::kOutOfMemory, ENOMEM));
            if (err_closed.type() != RedisErrorType::kConnectionClosed ||
                err_oom.type() != RedisErrorType::kInternal) {
                std::cerr << "[FAIL] REDIS-R1-04 IOError mapping mismatch\n";
                return false;
            }
        }

        // 2) REDIS-R1-08: parse_redis_url rejects scheme_sep > 6 cleanly without throwing
        {
            auto long_scheme = detail::parse_redis_url("redisss://127.0.0.1:6379");
            if (long_scheme || long_scheme.error().type() != RedisErrorType::kUrlInvalid) {
                std::cerr << "[FAIL] REDIS-R1-08 long scheme was not rejected as kUrlInvalid\n";
                return false;
            }
        }

        // 3) REDIS-R1-11: Connection / RedisSession / RespParser boundary contracts without exceptions
        {
            protocol::Connection conn;
            if (conn.send(std::string_view("PING")).has_value() || conn.receive_reply().has_value()) {
                std::cerr << "[FAIL] REDIS-R1-11 unconnected Connection unexpectedly succeeded\n";
                return false;
            }
            RedisSession session;
            if (!session.disconnect().has_value()) {
                std::cerr << "[FAIL] REDIS-R1-11 unconnected RedisSession::disconnect must succeed\n";
                return false;
            }
            RedisSession moved_session(std::move(session));
            (void)moved_session;
            auto disc_moved = session.disconnect();
            if (disc_moved || disc_moved.error().type() != RedisErrorType::kFreeRedisObj) {
                std::cerr << "[FAIL] REDIS-R1-11 moved-from RedisSession::disconnect must return kFreeRedisObj\n";
                return false;
            }
            protocol::RespParser parser;
            const std::string bad = "$999999999999\r\n";
            if (parser.parse(bad.data(), bad.size()).has_value()) {
                std::cerr << "[FAIL] REDIS-R1-11 oversized bulk length should fail cleanly\n";
                return false;
            }
        }

        // 4) REDIS-R1-03 & REDIS-R1-REDUND-02: ready error exchange + concurrent unconnected RedissClient
        {
            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(2)
                .parallel_scheduler_count(0)
                .build();
            if (!rt.start()) {
                return false;
            }
            auto* s0 = rt.get_io_scheduler(0);
            auto* s1 = rt.get_io_scheduler(1);
            bool ok = false;
            if (auto j = rt.spawn_io(run_r1_03_ready_error_exchange_task(s0)); j) {
                auto r = j->join();
                ok = r.has_value() && *r;
            }
#ifdef GALAY_SSL_FEATURE_ENABLED
            if (ok) {
                RedissClient shared_unconnected(s0);
                std::atomic<int> conc_ok{0};
                std::atomic<int> conc_done{0};
                for (int i = 0; i < 4; ++i) {
                    auto* target_sched = (i % 2 == 0) ? s0 : s1;
                    (void)galay::kernel::schedule_task(
                        target_sched,
                        run_r1_03_concurrent_unconnected_rediss_task(
                            &shared_unconnected, &conc_ok, &conc_done));
                }
                for (int i = 0; i < 400 && conc_done.load(std::memory_order_acquire) < 4; ++i) {
                    std::this_thread::sleep_for(5ms);
                }
                if (conc_done.load(std::memory_order_acquire) != 4 ||
                    conc_ok.load(std::memory_order_acquire) != 4) {
                    std::cerr << "[FAIL] REDIS-R1-03 concurrent unconnected RedissClient failed\n";
                    ok = false;
                }
            }
#endif
            rt.stop();
            if (!ok) {
                return false;
            }
        }

        // 5) REDIS-R1-10: 0ms config timeout vs immediate PONG race
        {
            auto [lfd, port] = create_loopback_listener();
            if (lfd < 0) return false;
            std::atomic<bool> stop_srv{false};
            std::thread srv([&]() {
                while (!stop_srv.load(std::memory_order_acquire)) {
                    const int c = accept_with_timeout(lfd, 50);
                    if (c < 0) continue;
                    if (!recv_some(c, 500).empty()) {
                        (void)send_all(c, "+PONG\r\n");
                    }
                    ::close(c);
                }
            });
            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(1)
                .parallel_scheduler_count(0)
                .build();
            bool ok = false;
            if (rt.start()) {
                if (auto j = rt.spawn_io(run_r1_10_zero_timeout_race_task(rt.get_io_scheduler(0), port)); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                rt.stop();
            }
            stop_srv.store(true, std::memory_order_release);
            srv.join();
            ::close(lfd);
            if (!ok) {
                std::cerr << "[FAIL] REDIS-R1-10 zero timeout race failed\n";
                return false;
            }
        }

        // 6) REDIS-R1-12: 4-thread IOScheduler singleflight stress test
        {
            auto [lfd, port] = create_loopback_listener();
            if (lfd < 0) return false;
            std::atomic<bool> stop_srv{false};
            std::thread srv([&]() {
                while (!stop_srv.load(std::memory_order_acquire)) {
                    const int c = accept_with_timeout(lfd, 50);
                    if (c < 0) continue;
                    while (!stop_srv.load(std::memory_order_acquire)) {
                        const std::string req = recv_some(c, 50);
                        if (req.empty()) break;
                        const std::string slots_resp =
                            "*1\r\n*3\r\n:0\r\n:16383\r\n*2\r\n$9\r\n127.0.0.1\r\n:" +
                            std::to_string(port) + "\r\n";
                        if (!send_all(c, slots_resp)) break;
                    }
                    ::close(c);
                }
            });

            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(4)
                .parallel_scheduler_count(0)
                .build();
            bool ok = false;
            if (rt.start()) {
                auto cluster = RedisClusterClientBuilder()
                    .scheduler(rt.get_io_scheduler(0))
                    .refresh_config({60000ms})
                    .build();
                RedisClusterNodeAddress seed;
                seed.host = "127.0.0.1";
                seed.port = port;
                seed.slot_start = 0;
                seed.slot_end = 16383;
                auto add_ok = rt.block_on_io(run_r1_12_add_node_task(&cluster, seed));
                ok = add_ok.has_value() && *add_ok;

                for (int round = 0; ok && round < 40; ++round) {
                    std::atomic<int> round_ok{0};
                    std::atomic<int> round_done{0};
                    for (int t = 0; t < 4; ++t) {
                        (void)galay::kernel::schedule_task(
                            rt.get_io_scheduler(static_cast<size_t>(t)),
                            run_r1_12_singleflight_caller_task(&cluster, &round_ok, &round_done));
                    }
                    for (int wait = 0; wait < 400 && round_done.load(std::memory_order_acquire) < 4; ++wait) {
                        std::this_thread::sleep_for(2ms);
                    }
                    if (round_done.load(std::memory_order_acquire) != 4 ||
                        round_ok.load(std::memory_order_acquire) != 4) {
                        ok = false;
                    }
                }
                rt.stop();
            }
            stop_srv.store(true, std::memory_order_release);
            srv.join();
            ::close(lfd);
            if (!ok) {
                std::cerr << "[FAIL] REDIS-R1-12 multi-scheduler singleflight stress failed\n";
                return false;
            }
        }

        // 7) REDIS-R1-13: removed routes[0] fallback + MOVED target_slot/auto_retry=false + ASK multi-reply
        {
            auto [removed_fd, removed_port] = create_loopback_listener();
            auto [active_fd, active_port] = create_loopback_listener();
            auto [demoted_fd, demoted_port] = create_loopback_listener();
            auto [moved_fd, moved_port] = create_loopback_listener();
            auto [ask_multi_fd, ask_multi_port] = create_loopback_listener();
            auto [ask_multi_dst_fd, ask_multi_dst_port] = create_loopback_listener();
            auto [ask_trunc_fd, ask_trunc_port] = create_loopback_listener();
            auto [ask_trunc_dst_fd, ask_trunc_dst_port] = create_loopback_listener();
            if (removed_fd < 0 || active_fd < 0 || demoted_fd < 0 || moved_fd < 0 ||
                ask_multi_fd < 0 || ask_multi_dst_fd < 0 || ask_trunc_fd < 0 || ask_trunc_dst_fd < 0) {
                return false;
            }

            std::atomic<bool> stop_srv{false};
            std::atomic<int> removed_gets{0};
            std::atomic<int> active_gets{0};
            std::atomic<int> demoted_gets{0};
            std::atomic<int> moved_accepts{0};
            std::atomic<int> slots_after_moved{0};
            std::atomic<bool> moved_phase{false};

            std::thread removed_srv([&]() {
                while (!stop_srv.load(std::memory_order_acquire)) {
                    const int c = accept_with_timeout(removed_fd, 50);
                    if (c < 0) continue;
                    while (!stop_srv.load(std::memory_order_acquire)) {
                        const std::string req = recv_some(c, 50);
                        if (req.empty()) break;
                        if (req.find("SLOTS") != std::string::npos) {
                            const std::string resp =
                                "*1\r\n*4\r\n:0\r\n:8191\r\n"
                                "*2\r\n$9\r\n127.0.0.1\r\n:" + std::to_string(active_port) + "\r\n"
                                "*2\r\n$9\r\n127.0.0.1\r\n:" + std::to_string(demoted_port) + "\r\n";
                            if (!send_all(c, resp)) break;
                        } else {
                            removed_gets.fetch_add(1, std::memory_order_relaxed);
                            if (!send_all(c, "$12\r\nfrom-removed\r\n")) break;
                        }
                    }
                    ::close(c);
                }
            });

            std::thread active_srv([&]() {
                while (!stop_srv.load(std::memory_order_acquire)) {
                    const int c = accept_with_timeout(active_fd, 50);
                    if (c < 0) continue;
                    while (!stop_srv.load(std::memory_order_acquire)) {
                        const std::string req = recv_some(c, 50);
                        if (req.empty()) break;
                        if (req.find("SLOTS") != std::string::npos) {
                            if (moved_phase.load(std::memory_order_acquire)) {
                                slots_after_moved.fetch_add(1, std::memory_order_relaxed);
                            }
                            if (!send_all(c, "*0\r\n")) break;
                        } else if (req.find("trigger_moved") != std::string::npos) {
                            moved_phase.store(true, std::memory_order_release);
                            const std::string m = "-MOVED 4242 127.0.0.1:" + std::to_string(moved_port) + "\r\n";
                            if (!send_all(c, m)) break;
                        } else {
                            active_gets.fetch_add(1, std::memory_order_relaxed);
                            if (!send_all(c, "$18\r\nfrom-active-master\r\n")) break;
                        }
                    }
                    ::close(c);
                }
            });

            std::thread demoted_srv([&]() {
                while (!stop_srv.load(std::memory_order_acquire)) {
                    const int c = accept_with_timeout(demoted_fd, 50);
                    if (c < 0) continue;
                    while (!stop_srv.load(std::memory_order_acquire)) {
                        const std::string req = recv_some(c, 50);
                        if (req.empty()) break;
                        demoted_gets.fetch_add(1, std::memory_order_relaxed);
                        if (!send_all(c, "$12\r\nfrom-demoted\r\n")) break;
                    }
                    ::close(c);
                }
            });

            std::thread moved_srv([&]() {
                while (!stop_srv.load(std::memory_order_acquire)) {
                    const int c = accept_with_timeout(moved_fd, 50);
                    if (c < 0) continue;
                    moved_accepts.fetch_add(1, std::memory_order_relaxed);
                    while (!stop_srv.load(std::memory_order_acquire)) {
                        const std::string req = recv_some(c, 50);
                        if (req.empty()) break;
                        if (req.find("SLOTS") != std::string::npos) {
                            if (!send_all(c, "*0\r\n")) break;
                        } else {
                            if (!send_all(c, "$8\r\nmoved-ok\r\n")) break;
                        }
                    }
                    ::close(c);
                }
            });

            std::thread ask_multi_srv([&]() {
                while (!stop_srv.load(std::memory_order_acquire)) {
                    const int c = accept_with_timeout(ask_multi_fd, 50);
                    if (c < 0) continue;
                    while (!stop_srv.load(std::memory_order_acquire)) {
                        const std::string req = recv_some(c, 50);
                        if (req.empty()) break;
                        const std::string ask = "-ASK 15495 127.0.0.1:" + std::to_string(ask_multi_dst_port) + "\r\n";
                        // SUBSCRIBE a b expects 2 replies; return ASK on first frame + dummy second frame
                        if (!send_all(c, ask + "+OK\r\n")) break;
                    }
                    ::close(c);
                }
            });

            std::thread ask_multi_dst_srv([&]() {
                while (!stop_srv.load(std::memory_order_acquire)) {
                    const int c = accept_with_timeout(ask_multi_dst_fd, 50);
                    if (c < 0) continue;
                    while (!stop_srv.load(std::memory_order_acquire)) {
                        const std::string req = recv_some(c, 50);
                        if (req.empty()) break;
                        if (req.find("ASKING") != std::string::npos) {
                            const std::string resp =
                                "+OK\r\n"
                                "*3\r\n$9\r\nsubscribe\r\n$1\r\na\r\n:1\r\n"
                                "*3\r\n$9\r\nsubscribe\r\n$1\r\nb\r\n:2\r\n";
                            if (!send_all(c, resp)) break;
                        }
                    }
                    ::close(c);
                }
            });

            std::thread ask_trunc_srv([&]() {
                while (!stop_srv.load(std::memory_order_acquire)) {
                    const int c = accept_with_timeout(ask_trunc_fd, 50);
                    if (c < 0) continue;
                    while (!stop_srv.load(std::memory_order_acquire)) {
                        const std::string req = recv_some(c, 50);
                        if (req.empty()) break;
                        const std::string ask = "-ASK 7629 127.0.0.1:" + std::to_string(ask_trunc_dst_port) + "\r\n";
                        if (!send_all(c, ask)) break;
                    }
                    ::close(c);
                }
            });

            std::thread ask_trunc_dst_srv([&]() {
                while (!stop_srv.load(std::memory_order_acquire)) {
                    const int c = accept_with_timeout(ask_trunc_dst_fd, 50);
                    if (c < 0) continue;
                    const std::string req = recv_some(c, 200);
                    if (!req.empty()) {
                        // Send only +OK for ASKING then close connection before command reply!
                        (void)send_all(c, "+OK\r\n");
                    }
                    ::close(c);
                }
            });

            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(1)
                .parallel_scheduler_count(0)
                .build();
            bool ok = false;
            if (rt.start()) {
                if (auto j = rt.spawn_io(run_r1_13_cluster_topology_regressions_task(
                        rt.get_io_scheduler(0),
                        removed_port, active_port, demoted_port, moved_port,
                        ask_multi_port, ask_trunc_port,
                        &removed_gets, &active_gets, &demoted_gets,
                        &moved_accepts, &slots_after_moved)); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                rt.stop();
            }

            stop_srv.store(true, std::memory_order_release);
            removed_srv.join();
            active_srv.join();
            demoted_srv.join();
            moved_srv.join();
            ask_multi_srv.join();
            ask_multi_dst_srv.join();
            ask_trunc_srv.join();
            ask_trunc_dst_srv.join();
            ::close(removed_fd);
            ::close(active_fd);
            ::close(demoted_fd);
            ::close(moved_fd);
            ::close(ask_multi_fd);
            ::close(ask_multi_dst_fd);
            ::close(ask_trunc_fd);
            ::close(ask_trunc_dst_fd);
            if (!ok) {
                return false;
            }
        }

        // 8) REDIS-R1-14: in-batch Pub/Sub set projection (dup SUBSCRIBE, nonexistent UNSUBSCRIBE, 0-arg SUBSCRIBE)
        {
            auto [lfd, port] = create_loopback_listener();
            if (lfd < 0) return false;
            std::thread srv([&]() {
                const int c = accept_with_timeout(lfd, 2000);
                if (c < 0) return;

                // Batch 1: SUBSCRIBE a, SUBSCRIBE a, UNSUBSCRIBE -> 3 frames
                if (!recv_some(c, 1000).empty()) {
                    const std::string r1 =
                        "*3\r\n$9\r\nsubscribe\r\n$1\r\na\r\n:1\r\n"
                        "*3\r\n$9\r\nsubscribe\r\n$1\r\na\r\n:1\r\n"
                        "*3\r\n$11\r\nunsubscribe\r\n$1\r\na\r\n:0\r\n";
                    (void)send_all(c, r1);
                }
                // Batch 2: SUBSCRIBE x y, UNSUBSCRIBE nonexistent, UNSUBSCRIBE -> 5 frames
                if (!recv_some(c, 1000).empty()) {
                    const std::string r2 =
                        "*3\r\n$9\r\nsubscribe\r\n$1\r\nx\r\n:1\r\n"
                        "*3\r\n$9\r\nsubscribe\r\n$1\r\ny\r\n:2\r\n"
                        "*3\r\n$11\r\nunsubscribe\r\n$11\r\nnonexistent\r\n:2\r\n"
                        "*3\r\n$11\r\nunsubscribe\r\n$1\r\nx\r\n:1\r\n"
                        "*3\r\n$11\r\nunsubscribe\r\n$1\r\ny\r\n:0\r\n";
                    (void)send_all(c, r2);
                }
                // Batch 3: 0-arg SUBSCRIBE (-ERR) + 0-arg UNSUBSCRIBE -> 2 frames
                if (!recv_some(c, 1000).empty()) {
                    const std::string r3 =
                        "-ERR wrong number of arguments for 'subscribe' command\r\n"
                        "*3\r\n$11\r\nunsubscribe\r\n$-1\r\n:0\r\n";
                    (void)send_all(c, r3);
                }
                // Follow-up PING -> +PONG
                if (!recv_some(c, 1000).empty()) {
                    (void)send_all(c, "+PONG\r\n");
                }
                ::close(c);
            });

            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(1)
                .parallel_scheduler_count(0)
                .build();
            bool ok = false;
            if (rt.start()) {
                if (auto j = rt.spawn_io(run_r1_14_pubsub_batch_projection_task(rt.get_io_scheduler(0), port)); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                rt.stop();
            }
            srv.join();
            ::close(lfd);
            if (!ok) {
                return false;
            }
        }

        return true;
    }

    // =========================================================================
    // Round 2 regressions (REDIS-R2-01..08)
    // =========================================================================

    galay::kernel::Task<bool> run_r2_01_malformed_resp_overflow_task(
        galay::kernel::IOScheduler* scheduler,
        uint16_t port)
    {
        galay::redis::RedisClient client(scheduler);
        auto conn = co_await client.connect("127.0.0.1", port);
        if (!conn) {
            std::cerr << "[FAIL] REDIS-R2-01 connect failed\n";
            co_return false;
        }

        // Malformed bulk lengths >= SIZE_MAX - 1 must not wrap around or read OOB.
        const std::string max_len_cmd = "*1\r\n$18446744073709551615\r\nab\r\n";
        auto r1 = co_await client.batch(max_len_cmd, 1).timeout(2000ms);
        if (!r1 || !r1->has_value() || r1->value().size() != 1) {
            std::cerr << "[FAIL] REDIS-R2-01 SIZE_MAX bulk_len failed\n";
            co_await client.close();
            co_return false;
        }

        const std::string max_minus_1_cmd = "*1\r\n$18446744073709551614\r\nab\r\n";
        auto r2 = co_await client.batch(max_minus_1_cmd, 1).timeout(2000ms);
        if (!r2 || !r2->has_value() || r2->value().size() != 1) {
            std::cerr << "[FAIL] REDIS-R2-01 SIZE_MAX-1 bulk_len failed\n";
            co_await client.close();
            co_return false;
        }

        co_await client.close();
        co_return true;
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    galay::kernel::Task<void> run_r2_02_rediss_connect_on_sched1_task(
        galay::redis::RedissClient* client,
        uint16_t port,
        std::atomic<bool>* connect_started,
        std::atomic<bool>* connect_done)
    {
        connect_started->store(true, std::memory_order_release);
        auto res = co_await client->connect("127.0.0.1", port).timeout(2000ms);
        (void)res;
        connect_done->store(true, std::memory_order_release);
        co_return;
    }

    galay::kernel::Task<void> run_r2_02_rediss_cross_sched_close_task(
        galay::redis::RedissClient* client,
        std::atomic<bool>* ok_out,
        std::atomic<bool>* done_out)
    {
        co_await client->close();
        ok_out->store(client->is_closed(), std::memory_order_release);
        done_out->store(true, std::memory_order_release);
        co_return;
    }
#endif

    galay::kernel::Task<bool> run_r2_03_04_pool_creating_failure_and_maintenance_task(
        galay::kernel::IOScheduler* scheduler,
        uint16_t closed_port,
        uint16_t live_port)
    {
        // A) Acquire failure in Creating state must release m_live_connections slot (no leak).
        {
            galay::redis::ConnectionPoolConfig cfg;
            cfg.host = "127.0.0.1";
            cfg.port = closed_port;
            cfg.min_connections = 0;
            cfg.initial_connections = 0;
            cfg.max_connections = 1;
            cfg.enable_health_check = true;
            galay::redis::RedisConnectionPool pool(scheduler, cfg);
            auto init_res = co_await pool.initialize();
            if (!init_res) {
                std::cerr << "[FAIL] REDIS-R2-03 pool initialize failed\n";
                co_return false;
            }

            auto acq1 = co_await pool.acquire().timeout(1500ms);
            if (acq1.has_value()) {
                pool.release(std::move(*acq1));
                std::cerr << "[FAIL] REDIS-R2-03 expected connect failure against closed port\n";
                pool.shutdown();
                co_return false;
            }

            const auto stats = pool.get_stats();
            if (stats.total_connections != 0) {
                std::cerr << "[FAIL] REDIS-R2-03 leaked connection slot after Creating failure: total="
                          << stats.total_connections << "\n";
                pool.shutdown();
                co_return false;
            }
            pool.shutdown();
        }

        // B) Exercise all 6 maintenance methods against a live loopback server.
        {
            galay::redis::ConnectionPoolConfig cfg;
            cfg.host = "127.0.0.1";
            cfg.port = live_port;
            cfg.min_connections = 1;
            cfg.initial_connections = 2;
            cfg.max_connections = 4;
            cfg.idle_timeout = 0ms;
            cfg.enable_health_check = true;
            galay::redis::RedisConnectionPool pool(scheduler, cfg);
            auto init_res = co_await pool.initialize();
            if (!init_res) {
                std::cerr << "[FAIL] REDIS-R2-04 live pool initialize failed\n";
                co_return false;
            }

            pool.warmup();
            const size_t expanded = pool.expand_pool(2);
            (void)expanded;
            const size_t unhealthy_removed = pool.cleanup_unhealthy_connections();
            (void)unhealthy_removed;
            pool.trigger_health_check();
            pool.trigger_idle_cleanup();
            const size_t shrunk = pool.shrink_pool(1);
            (void)shrunk;

            auto acq = co_await pool.acquire().timeout(1500ms);
            if (!acq || !*acq) {
                std::cerr << "[FAIL] REDIS-R2-04 acquire after maintenance failed\n";
                pool.shutdown();
                co_return false;
            }
            pool.release(std::move(*acq));
            pool.shutdown();
        }

        co_return true;
    }

    galay::kernel::Task<bool> run_r2_05_06_cluster_slot_reclaim_and_boundaries_task(
        galay::kernel::IOScheduler* scheduler,
        uint16_t port0,
        uint16_t port1)
    {
        galay::redis::RedisClusterClient cluster(scheduler);

        galay::redis::RedisClusterNodeAddress n0;
        n0.host = "127.0.0.1";
        n0.port = port0;
        n0.slot_start = 0;
        n0.slot_end = 8191;

        galay::redis::RedisClusterNodeAddress n1;
        n1.host = "127.0.0.1";
        n1.port = port1;
        n1.slot_start = 8192;
        n1.slot_end = 16383;

        auto c0 = co_await cluster.add_node(n0);
        auto c1 = co_await cluster.add_node(n1);
        if (!c0 || !c1) {
            std::cerr << "[FAIL] REDIS-R2-06 add_node failed\n";
            co_return false;
        }

        // Find keys in [0, 100], [101, 8191], and [8192, 16383].
        std::string key_low;
        std::string key_mid;
        std::string key_high;
        for (int i = 0; i < 100000 && (key_low.empty() || key_mid.empty() || key_high.empty()); ++i) {
            std::string candidate = "r2k_" + std::to_string(i);
            const uint16_t s = cluster.key_slot(candidate);
            if (key_low.empty() && s <= 100) {
                key_low = std::move(candidate);
            } else if (key_mid.empty() && s >= 101 && s <= 8191) {
                key_mid = std::move(candidate);
            } else if (key_high.empty() && s >= 8192 && s <= 16383) {
                key_high = std::move(candidate);
            }
        }
        if (key_low.empty() || key_mid.empty() || key_high.empty()) {
            std::cerr << "[FAIL] REDIS-R2-06 failed to synthesize routing keys\n";
            co_return false;
        }

        // Before shrink: key_mid routes to node 0 ("NODE0").
        auto before = co_await cluster.execute("GET", {key_mid}, key_mid, false);
        if (!before || !*before || (*before)->empty() || (*before)->front().to_string_view() != "NODE0") {
            std::cerr << "[FAIL] REDIS-R2-06 key_mid did not route to node 0 initially\n";
            co_return false;
        }

        // Shrink node 0 to [0, 100] and expand node 1 to [101, 16383].
        cluster.set_slot_range(1, 101, 16383);
        cluster.set_slot_range(0, 0, 100);

        // key_mid (in [101, 8191]) must now route to node 1 ("NODE1"), not stale node 0!
        auto after_shrink = co_await cluster.execute("GET", {key_mid}, key_mid, false);
        if (!after_shrink || !*after_shrink || (*after_shrink)->empty() || (*after_shrink)->front().to_string_view() != "NODE1") {
            std::cerr << "[FAIL] REDIS-R2-06 stale slot_owner routed key_mid to wrong node after shrink\n";
            co_return false;
        }

        // key_high (owned by node 1) must still route to node 1.
        auto check_high = co_await cluster.execute("GET", {key_high}, key_high, false);
        if (!check_high || !*check_high || (*check_high)->empty() || (*check_high)->front().to_string_view() != "NODE1") {
            std::cerr << "[FAIL] REDIS-R2-06 node 1 slot was clobbered\n";
            co_return false;
        }

        // Clear node 0 completely (slot_start > slot_end) and ensure key_low no longer routes to node 0.
        cluster.set_slot_range(0, 16383, 0);
        auto after_clear = co_await cluster.execute("GET", {key_low}, key_low, false);
        if (!after_clear || !*after_clear || (*after_clear)->empty() || (*after_clear)->front().to_string_view() != "NODE1") {
            std::cerr << "[FAIL] REDIS-R2-06 cleared node 0 still received key_low\n";
            co_return false;
        }

        // REDIS-R2-05: verify moved-from cluster & master-slave execute/batch/setters never throw.
        galay::redis::RedisClusterClient moved_cluster(std::move(cluster));
        cluster.set_slot_range(0, 0, 100);
        auto moved_exec = co_await cluster.execute("PING", {}, "", false);
        if (moved_exec.has_value() && moved_exec->has_value()) {
            std::cerr << "[FAIL] REDIS-R2-05 moved-from cluster execute should fail cleanly\n";
            co_return false;
        }
        std::array<galay::redis::RedisCommandView, 1> cmds{{{"PING", {}}}};
        auto moved_batch = co_await cluster.batch(cmds, "", 500ms);
        if (moved_batch.has_value() && moved_batch->has_value()) {
            std::cerr << "[FAIL] REDIS-R2-05 moved-from cluster batch should fail cleanly\n";
            co_return false;
        }

        galay::redis::RedisMasterSlaveClient ms(scheduler);
        ms.set_sentinel_master_name("mymaster");
        galay::redis::RedisMasterSlaveClient moved_ms(std::move(ms));
        ms.set_sentinel_master_name("other");
        auto moved_ms_exec = co_await ms.execute("PING", {}, false, false);
        auto moved_ms_batch = co_await ms.batch(cmds, false, 500ms);
        if ((moved_ms_exec.has_value() && moved_ms_exec->has_value()) ||
            (moved_ms_batch.has_value() && moved_ms_batch->has_value())) {
            std::cerr << "[FAIL] REDIS-R2-05 moved-from master-slave should fail cleanly\n";
            co_return false;
        }
        (void)moved_cluster;
        (void)moved_ms;

        co_return true;
    }

    galay::kernel::Task<bool> run_r2_08_cold_dns_move_cancel_task(
        galay::kernel::IOScheduler* scheduler)
    {
        galay::redis::RedisClient client(scheduler);
        // Exercise cold-DNS RedisConnectOperation move & destruction without awaiting (null m_cold_params safety).
        {
            auto op1 = client.connect("nonexistent.invalid", 6379);
            auto op2 = std::move(op1);
            (void)op2;
        }
        co_await client.close();
        co_return true;
    }

    bool test_r2_01_to_08_regressions()
    {
        // 1) REDIS-R2-01: inspect_encoded_commands overflow-safe bounds check
        {
            auto [lfd, port] = create_loopback_listener();
            if (lfd < 0) {
                return false;
            }
            std::thread srv([lfd]() {
                const int c = accept_with_timeout(lfd, 2000);
                if (c < 0) {
                    return;
                }
                for (int i = 0; i < 2; ++i) {
                    if (!recv_some(c, 1500).empty()) {
                        (void)send_all(c, "+OK\r\n");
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
                if (auto j = rt.spawn_io(run_r2_01_malformed_resp_overflow_task(rt.get_io_scheduler(0), port)); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                rt.stop();
            }
            srv.join();
            ::close(lfd);
            if (!ok) {
                return false;
            }
        }

#ifdef GALAY_SSL_FEATURE_ENABLED
        // 2) REDIS-R2-02: RedissClient cross-scheduler close with m_track_owner_scheduler
        {
            auto [lfd, port] = create_loopback_listener();
            if (lfd < 0) {
                return false;
            }
            std::atomic<bool> stop_srv{false};
            std::thread srv([lfd, &stop_srv]() {
                const int c = accept_with_timeout(lfd, 2000);
                if (c < 0) {
                    return;
                }
                // Hold TCP socket open without completing TLS handshake until client closes.
                while (!stop_srv.load(std::memory_order_acquire)) {
                    pollfd pfd{c, POLLIN, 0};
                    if (::poll(&pfd, 1, 20) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLIN)) != 0) {
                        char buf[64];
                        if (::recv(c, buf, sizeof(buf), 0) <= 0) {
                            break;
                        }
                    }
                }
                ::close(c);
            });

            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(2)
                .parallel_scheduler_count(0)
                .build();
            bool ok = false;
            if (rt.start()) {
                auto* sched0 = rt.get_io_scheduler(0);
                auto* sched1 = rt.get_io_scheduler(1);
                galay::redis::RedissClientConfig tls_cfg;
                tls_cfg.verify_peer = false;
                galay::redis::RedissClient client(sched0, galay::redis::AsyncRedisConfig::no_timeout(), tls_cfg);

                std::atomic<bool> connect_started{false};
                std::atomic<bool> connect_done{false};
                galay::kernel::schedule_task(
                    sched1,
                    run_r2_02_rediss_connect_on_sched1_task(
                        &client, port, &connect_started, &connect_done));

                const auto deadline = std::chrono::steady_clock::now() + 1000ms;
                while (!connect_started.load(std::memory_order_acquire) &&
                       std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(5ms);
                }
                std::this_thread::sleep_for(30ms);

                std::atomic<bool> close_ok{false};
                std::atomic<bool> close_done{false};
                galay::kernel::schedule_task(
                    sched0,
                    run_r2_02_rediss_cross_sched_close_task(&client, &close_ok, &close_done));

                const auto join_deadline = std::chrono::steady_clock::now() + 2000ms;
                while ((!close_done.load(std::memory_order_acquire) ||
                        !connect_done.load(std::memory_order_acquire)) &&
                       std::chrono::steady_clock::now() < join_deadline) {
                    std::this_thread::sleep_for(5ms);
                }
                ok = close_done.load(std::memory_order_acquire) &&
                     close_ok.load(std::memory_order_acquire) &&
                     connect_done.load(std::memory_order_acquire);
                stop_srv.store(true, std::memory_order_release);
                rt.stop();
            } else {
                stop_srv.store(true, std::memory_order_release);
            }
            srv.join();
            ::close(lfd);
            if (!ok) {
                std::cerr << "[FAIL] REDIS-R2-02 RedissClient cross-scheduler close failed\n";
                return false;
            }
        }
#endif

        // 3) REDIS-R2-03 & REDIS-R2-04: pool Creating failure slot cleanup & 6 maintenance methods
        {
            auto [closed_fd, closed_port] = create_loopback_listener();
            if (closed_fd < 0) {
                return false;
            }
            ::close(closed_fd);

            auto [live_fd, live_port] = create_loopback_listener();
            if (live_fd < 0) {
                return false;
            }
            std::atomic<bool> stop_srv{false};
            std::thread srv([live_fd, &stop_srv]() {
                std::vector<int> fds;
                while (!stop_srv.load(std::memory_order_acquire)) {
                    std::vector<pollfd> pfds;
                    pfds.push_back(pollfd{live_fd, POLLIN, 0});
                    for (int c : fds) {
                        pfds.push_back(pollfd{c, POLLIN, 0});
                    }
                    if (::poll(pfds.data(), pfds.size(), 20) <= 0) {
                        continue;
                    }
                    if ((pfds[0].revents & POLLIN) != 0) {
                        const int c = ::accept(live_fd, nullptr, nullptr);
                        if (c >= 0) {
                            fds.push_back(c);
                        }
                    }
                    for (size_t i = 0; i < fds.size();) {
                        if (i + 1 >= pfds.size() || (pfds[i + 1].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                            ++i;
                            continue;
                        }
                        char buf[256];
                        if (::recv(fds[i], buf, sizeof(buf), 0) <= 0) {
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
                .io_scheduler_count(1)
                .parallel_scheduler_count(0)
                .build();
            bool ok = false;
            if (rt.start()) {
                if (auto j = rt.spawn_io(run_r2_03_04_pool_creating_failure_and_maintenance_task(
                        rt.get_io_scheduler(0), closed_port, live_port)); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                rt.stop();
            }
            stop_srv.store(true, std::memory_order_release);
            srv.join();
            ::close(live_fd);
            if (!ok) {
                return false;
            }
        }

        // 4) REDIS-R2-05 & REDIS-R2-06: cluster set_slot_range cleanup & topology try/catch boundaries
        {
            auto [fd0, port0] = create_loopback_listener();
            auto [fd1, port1] = create_loopback_listener();
            if (fd0 < 0 || fd1 < 0) {
                if (fd0 >= 0) ::close(fd0);
                if (fd1 >= 0) ::close(fd1);
                return false;
            }
            std::atomic<bool> stop_srv{false};
            auto run_mock_node = [&stop_srv](int lfd, const char* reply_wire) {
                std::vector<int> fds;
                while (!stop_srv.load(std::memory_order_acquire)) {
                    std::vector<pollfd> pfds;
                    pfds.push_back(pollfd{lfd, POLLIN, 0});
                    for (int c : fds) {
                        pfds.push_back(pollfd{c, POLLIN, 0});
                    }
                    if (::poll(pfds.data(), pfds.size(), 20) <= 0) {
                        continue;
                    }
                    if ((pfds[0].revents & POLLIN) != 0) {
                        const int c = ::accept(lfd, nullptr, nullptr);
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
                        if (::recv(fds[i], buf, sizeof(buf), 0) <= 0) {
                            ::close(fds[i]);
                            fds.erase(fds.begin() + static_cast<std::ptrdiff_t>(i));
                            continue;
                        }
                        (void)send_all(fds[i], reply_wire);
                        ++i;
                    }
                }
                for (int c : fds) {
                    ::close(c);
                }
            };
            std::thread t0(run_mock_node, fd0, "$5\r\nNODE0\r\n");
            std::thread t1(run_mock_node, fd1, "$5\r\nNODE1\r\n");

            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(1)
                .parallel_scheduler_count(0)
                .build();
            bool ok = false;
            if (rt.start()) {
                if (auto j = rt.spawn_io(run_r2_05_06_cluster_slot_reclaim_and_boundaries_task(
                        rt.get_io_scheduler(0), port0, port1)); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                rt.stop();
            }
            stop_srv.store(true, std::memory_order_release);
            t0.join();
            t1.join();
            ::close(fd0);
            ::close(fd1);
            if (!ok) {
                return false;
            }
        }

        // 5) REDIS-R2-08: cold-DNS connect operation move & destruction safety
        {
            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(1)
                .parallel_scheduler_count(0)
                .build();
            bool ok = false;
            if (rt.start()) {
                if (auto j = rt.spawn_io(run_r2_08_cold_dns_move_cancel_task(rt.get_io_scheduler(0))); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                rt.stop();
            }
            if (!ok) {
                return false;
            }
        }

        return true;
    }

    // ==================== REDIS-R3-01 .. REDIS-R3-05 Regressions ====================

    struct R3ParallelWaitResult
    {
        bool ok = false;
        bool acquired = false;
        bool timed_out = false;
        int resume_count = 0;
    };

    galay::kernel::Task<void> r3_01_parallel_wait_acquire_task(
        galay::redis::RedisConnectionPool* pool,
        std::shared_ptr<std::atomic<int>> resume_counter,
        std::shared_ptr<galay::kernel::AsyncWaiter<R3ParallelWaitResult>> waiter)
    {
        R3ParallelWaitResult out{};
        auto res = co_await pool->acquire().timeout(1ms);
        out.resume_count = resume_counter->fetch_add(1, std::memory_order_acq_rel) + 1;
        if (res.has_value()) {
            out.acquired = true;
            out.ok = (*res != nullptr && !(*res)->is_closed());
            pool->release(std::move(*res));
        } else if (res.error().type() == galay::redis::RedisErrorType::kTimeout) {
            out.timed_out = true;
            out.ok = true;
        }
        (void)waiter->notify(out);
        co_return;
    }

    galay::kernel::Task<bool> r3_01_init_pool_task(
        galay::redis::RedisConnectionPool* pool)
    {
        auto init = co_await pool->initialize();
        co_return init.has_value();
    }

    galay::kernel::Task<bool> r3_01_owner_acquire_and_release_race_task(
        galay::kernel::Runtime* rt,
        galay::redis::RedisConnectionPool* pool)
    {
        auto init = co_await pool->initialize();
        if (!init) {
            std::cerr << "[FAIL] REDIS-R3-01 pool initialize failed\n";
            co_return false;
        }

        auto initial_acq = co_await pool->acquire().timeout(1000ms);
        if (!initial_acq) {
            std::cerr << "[FAIL] REDIS-R3-01 initial owner acquire failed: "
                      << initial_acq.error().message() << "\n";
            co_return false;
        }
        auto held = std::move(*initial_acq);

        // Verify owner IOScheduler InlineIoTimeoutTimer wait timeout still works cleanly
        {
            auto owner_wait_res = co_await pool->acquire().timeout(15ms);
            if (owner_wait_res.has_value() ||
                owner_wait_res.error().type() != galay::redis::RedisErrorType::kTimeout) {
                std::cerr << "[FAIL] REDIS-R3-01 owner IOScheduler wait timeout failed\n";
                pool->release(std::move(held));
                co_return false;
            }
        }

        // Run 60 concurrent rounds racing ParallelScheduler fallback PoolWaitTimeoutTimer vs release()
        for (int iter = 0; iter < 60; ++iter) {
            auto resume_counter = std::make_shared<std::atomic<int>>(0);
            auto done_waiter = std::make_shared<galay::kernel::AsyncWaiter<R3ParallelWaitResult>>();
            auto parallel_jh = rt->spawn_cpu(
                r3_01_parallel_wait_acquire_task(pool, resume_counter, done_waiter));
            if (!parallel_jh) {
                std::cerr << "[FAIL] REDIS-R3-01 spawn_cpu failed on iter " << iter << "\n";
                pool->release(std::move(held));
                co_return false;
            }
            if ((iter % 3) == 1) {
                (void)co_await galay::kernel::sleep(1ms);
            } else if ((iter % 3) == 2) {
                (void)co_await galay::kernel::sleep(2ms);
            }
            pool->release(std::move(held));
            auto parallel_res = co_await done_waiter->wait().timeout(2000ms);
            if (!parallel_res || !parallel_res->ok ||
                parallel_res->resume_count != 1 ||
                resume_counter->load(std::memory_order_acquire) != 1) {
                std::cerr << "[FAIL] REDIS-R3-01 parallel wait race failed on iter " << iter
                          << " resumes=" << resume_counter->load(std::memory_order_acquire) << "\n";
                co_return false;
            }

            auto re_acq = co_await pool->acquire().timeout(1000ms);
            if (!re_acq) {
                std::cerr << "[FAIL] REDIS-R3-01 re-acquire failed on iter " << iter << "\n";
                co_return false;
            }
            held = std::move(*re_acq);
        }

        pool->release(std::move(held));
        const auto stats = pool->get_stats();
        if (stats.active_connections != 0 || stats.waiting_requests != 0) {
            std::cerr << "[FAIL] REDIS-R3-01 pool stats did not converge: active="
                      << stats.active_connections << " waiting=" << stats.waiting_requests << "\n";
            co_return false;
        }
        co_return true;
    }

    galay::kernel::Task<bool> r3_01_parallel_connect_timeout_task(
        galay::redis::RedisConnectionPool* pool,
        std::atomic<int>* resume_counter)
    {
        auto res = co_await pool->acquire().timeout(15ms);
        const int count = resume_counter->fetch_add(1, std::memory_order_acq_rel) + 1;
        co_return count == 1 &&
                  !res.has_value() &&
                  res.error().type() == galay::redis::RedisErrorType::kTimeout;
    }

    galay::kernel::Task<bool> r3_02_parallel_exchange_timeout_task(
        galay::redis::RedisClient* client)
    {
        galay::redis::RedisCommandBuilder builder;
        auto res = co_await client->command(builder.get("stalled_key"));
        co_return !res.has_value() &&
                  res.error().type() == galay::redis::RedisErrorType::kTimeout;
    }

    galay::kernel::Task<bool> r3_02_connect_on_io_task(
        galay::redis::RedisClient* client,
        uint16_t port)
    {
        auto res = co_await client->connect("127.0.0.1", port).timeout(1000ms);
        co_return res.has_value();
    }

    galay::kernel::Task<bool> r3_03_and_05_exchange_exception_and_dns_task(
        galay::kernel::IOScheduler* sched,
        uint16_t push_port)
    {
        // 1) REDIS-R3-03: direct RedisClient throwing push_handler closes client and prevents reuse
        {
            galay::redis::RedisClient client(sched);
            auto conn_res = co_await client.connect("127.0.0.1", push_port).timeout(1000ms);
            if (!conn_res) {
                std::cerr << "[FAIL] REDIS-R3-03 connect failed: " << conn_res.error().message() << "\n";
                co_return false;
            }
            client.set_push_handler([](galay::redis::RedisValue) {
                throw std::runtime_error("simulated push_handler failure");
            });

            galay::redis::RedisCommandBuilder builder;
            auto cmd_res = co_await client.command(builder.get("k1")).timeout(1000ms);
            if (cmd_res.has_value() ||
                cmd_res.error().type() != galay::redis::RedisErrorType::kInternal) {
                std::cerr << "[FAIL] REDIS-R3-03 expected kInternal from throwing push_handler\n";
                co_return false;
            }
            if (!client.is_closed()) {
                std::cerr << "[FAIL] REDIS-R3-03 client was not marked closed after advance() exception\n";
                co_return false;
            }

            auto follow_up = co_await client.command(builder.get("k2")).timeout(1000ms);
            if (follow_up.has_value() ||
                follow_up.error().type() != galay::redis::RedisErrorType::kConnectionClosed) {
                std::cerr << "[FAIL] REDIS-R3-03 follow-up command did not fail with kConnectionClosed\n";
                co_return false;
            }
        }

        // 2) REDIS-R3-03: pooled connection in this state is destroyed on release instead of reused
        {
            auto pool_cfg = galay::redis::ConnectionPoolConfig::create("127.0.0.1", push_port, 0, 2);
            pool_cfg.initial_connections = 0;
            pool_cfg.enable_health_check = false;
            galay::redis::RedisConnectionPool pool(sched, pool_cfg);
            if (!(co_await pool.initialize())) {
                std::cerr << "[FAIL] REDIS-R3-03 pool initialize failed\n";
                co_return false;
            }
            auto acq = co_await pool.acquire().timeout(1000ms);
            if (!acq) {
                std::cerr << "[FAIL] REDIS-R3-03 pool acquire failed\n";
                pool.shutdown();
                co_return false;
            }
            auto conn = std::move(*acq);
            conn->get()->set_push_handler([](galay::redis::RedisValue) {
                throw std::runtime_error("simulated pooled push_handler failure");
            });

            galay::redis::RedisCommandBuilder builder;
            auto cmd_res = co_await conn->get()->command(builder.get("pk1")).timeout(1000ms);
            if (cmd_res.has_value() ||
                cmd_res.error().type() != galay::redis::RedisErrorType::kInternal ||
                !conn->is_closed()) {
                std::cerr << "[FAIL] REDIS-R3-03 pooled connection not closed on kInternal\n";
                pool.release(std::move(conn));
                pool.shutdown();
                co_return false;
            }
            pool.release(std::move(conn));
            const auto stats = pool.get_stats();
            pool.shutdown();
            if (stats.total_connections != 0 || stats.total_destroyed < 1) {
                std::cerr << "[FAIL] REDIS-R3-03 closed pooled connection was not destroyed on release: total="
                          << stats.total_connections << " destroyed=" << stats.total_destroyed << "\n";
                co_return false;
            }
        }

        // 3) REDIS-R3-05: fast-path DNS error in BasicRedisConnectOperation::await_ready()
        {
            galay::redis::RedisClient client(sched);
            auto bad_conn = co_await client.connect("", 6379);
            if (bad_conn.has_value() ||
                bad_conn.error().type() != galay::redis::RedisErrorType::kHostInvalid ||
                !client.is_closed()) {
                std::cerr << "[FAIL] REDIS-R3-05 empty host did not return kHostInvalid cleanly\n";
                co_return false;
            }
        }

        co_return true;
    }

    bool test_r3_01_to_05_regressions()
    {
        // 1) REDIS-R3-01 Wait path (ParallelScheduler fallback PoolWaitTimeoutTimer + IOScheduler fast path)
        {
            auto [lfd, port] = create_loopback_listener();
            if (lfd < 0) {
                return false;
            }
            std::atomic<bool> stop_srv{false};
            std::thread srv([&stop_srv, lfd]() {
                std::vector<int> fds;
                while (!stop_srv.load(std::memory_order_acquire)) {
                    std::vector<pollfd> pfds;
                    pfds.push_back(pollfd{lfd, POLLIN, 0});
                    for (int c : fds) {
                        pfds.push_back(pollfd{c, POLLIN, 0});
                    }
                    if (::poll(pfds.data(), pfds.size(), 20) <= 0) {
                        continue;
                    }
                    if ((pfds[0].revents & POLLIN) != 0) {
                        const int c = ::accept(lfd, nullptr, nullptr);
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
                        if (::recv(fds[i], buf, sizeof(buf), 0) <= 0) {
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
                .io_scheduler_count(1)
                .parallel_scheduler_count(1)
                .build();
            bool ok = false;
            if (rt.start()) {
                auto cfg = galay::redis::ConnectionPoolConfig::create("127.0.0.1", port, 0, 1);
                cfg.initial_connections = 0;
                cfg.enable_health_check = false;
                galay::redis::RedisConnectionPool pool(rt.get_io_scheduler(0), cfg);
                if (auto j = rt.spawn_io(r3_01_owner_acquire_and_release_race_task(&rt, &pool)); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                pool.shutdown();
                rt.stop();
            }
            stop_srv.store(true, std::memory_order_release);
            srv.join();
            ::close(lfd);
            if (!ok) {
                return false;
            }
        }

        // 2) REDIS-R3-01 Connect path + REDIS-R3-02 Exchange path (ParallelScheduler fallback TimeoutTimer)
        {
            auto [lfd, stalled_port] = create_loopback_listener();
            if (lfd < 0) {
                return false;
            }
            std::atomic<bool> stop_srv{false};
            std::thread srv([&stop_srv, lfd]() {
                std::vector<int> fds;
                while (!stop_srv.load(std::memory_order_acquire)) {
                    pollfd pfd{lfd, POLLIN, 0};
                    if (::poll(&pfd, 1, 20) <= 0) {
                        continue;
                    }
                    if ((pfd.revents & POLLIN) != 0) {
                        const int c = ::accept(lfd, nullptr, nullptr);
                        if (c >= 0) {
                            fds.push_back(c);
                        }
                    }
                }
                for (int c : fds) {
                    ::close(c);
                }
            });

            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(1)
                .parallel_scheduler_count(1)
                .build();
            bool ok = false;
            if (rt.start()) {
                // 2a) REDIS-R3-01 Connect fallback timer on ParallelScheduler
                auto cfg = galay::redis::ConnectionPoolConfig::create("127.0.0.1", stalled_port, 0, 1);
                cfg.initial_connections = 0;
                cfg.enable_health_check = false;
                cfg.password = "stalled_auth";
                galay::redis::RedisConnectionPool pool(rt.get_io_scheduler(0), cfg);
                bool connect_ok = false;
                if (auto init_jh = rt.spawn_io(r3_01_init_pool_task(&pool)); init_jh) {
                    auto init_res = init_jh->join();
                    if (init_res && *init_res) {
                        std::atomic<int> resume_counter{0};
                        if (auto j = rt.spawn_io(r3_01_parallel_connect_timeout_task(&pool, &resume_counter)); j) {
                            auto r = j->join();
                            const auto stats = pool.get_stats();
                            connect_ok = r.has_value() && *r &&
                                         resume_counter.load(std::memory_order_acquire) == 1 &&
                                         stats.total_connections == 0;
                        }
                    }
                }
                pool.shutdown();

                // 2b) REDIS-R3-02 Exchange fallback timer on ParallelScheduler
                bool exchange_ok = false;
                if (connect_ok) {
                    galay::redis::AsyncRedisConfig client_cfg = galay::redis::AsyncRedisConfig::no_timeout();
                    client_cfg.send_timeout = 15ms;
                    client_cfg.recv_timeout = 15ms;
                    galay::redis::RedisClient client(rt.get_io_scheduler(0), client_cfg);
                    if (auto cjh = rt.spawn_io(r3_02_connect_on_io_task(&client, stalled_port)); cjh) {
                        auto cr = cjh->join();
                        if (cr && *cr) {
                            if (auto ejh = rt.spawn_io(r3_02_parallel_exchange_timeout_task(&client)); ejh) {
                                auto er = ejh->join();
                                exchange_ok = er.has_value() && *er;
                            }
                        }
                    }
                }
                ok = connect_ok && exchange_ok;
                rt.stop();
            }
            stop_srv.store(true, std::memory_order_release);
            srv.join();
            ::close(lfd);
            if (!ok) {
                std::cerr << "[FAIL] REDIS-R3-01/02 parallel fallback timer test failed\n";
                return false;
            }
        }

        // 3) REDIS-R3-03 (throwing push_handler closes client & pool slot) + REDIS-R3-05 (fast-path DNS error)
        {
            auto [lfd, push_port] = create_loopback_listener();
            if (lfd < 0) {
                return false;
            }
            std::atomic<bool> stop_srv{false};
            std::thread srv([&stop_srv, lfd]() {
                std::vector<int> fds;
                while (!stop_srv.load(std::memory_order_acquire)) {
                    std::vector<pollfd> pfds;
                    pfds.push_back(pollfd{lfd, POLLIN, 0});
                    for (int c : fds) {
                        pfds.push_back(pollfd{c, POLLIN, 0});
                    }
                    if (::poll(pfds.data(), pfds.size(), 20) <= 0) {
                        continue;
                    }
                    if ((pfds[0].revents & POLLIN) != 0) {
                        const int c = ::accept(lfd, nullptr, nullptr);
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
                        if (::recv(fds[i], buf, sizeof(buf), 0) <= 0) {
                            ::close(fds[i]);
                            fds.erase(fds.begin() + static_cast<std::ptrdiff_t>(i));
                            continue;
                        }
                        (void)send_all(fds[i], ">2\r\n+pubsub\r\n+msg\r\n+OK\r\n");
                        ++i;
                    }
                }
                for (int c : fds) {
                    ::close(c);
                }
            });

            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(1)
                .parallel_scheduler_count(0)
                .build();
            bool ok = false;
            if (rt.start()) {
                if (auto j = rt.spawn_io(r3_03_and_05_exchange_exception_and_dns_task(
                        rt.get_io_scheduler(0), push_port)); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                rt.stop();
            }
            stop_srv.store(true, std::memory_order_release);
            srv.join();
            ::close(lfd);
            if (!ok) {
                return false;
            }
        }

        return true;
    }

    galay::kernel::Task<void> r4_01_owner_waiter_task(
        galay::redis::RedisConnectionPool* pool,
        std::shared_ptr<std::atomic<int>> resume_counter,
        std::shared_ptr<galay::kernel::AsyncWaiter<bool>> done)
    {
        auto res = co_await pool->acquire().timeout(1ms);
        resume_counter->fetch_add(1, std::memory_order_acq_rel);
        if (res.has_value()) {
            pool->release(std::move(*res));
            (void)done->notify(true);
            co_return;
        }
        const auto err_type = res.error().type();
        (void)done->notify(err_type == galay::redis::RedisErrorType::kTimeout ||
                           err_type == galay::redis::RedisErrorType::kConnectionClosed ||
                           err_type == galay::redis::RedisErrorType::kInternal);
        co_return;
    }

    galay::kernel::Task<void> r4_01_foreign_release_task(
        galay::redis::RedisConnectionPool* pool,
        std::shared_ptr<galay::redis::PooledConnection> lease,
        std::shared_ptr<galay::kernel::AsyncWaiter<void>> done)
    {
        pool->release(std::move(lease));
        (void)done->notify();
        co_return;
    }

    galay::kernel::Task<void> r4_01_foreign_shutdown_task(
        galay::redis::RedisConnectionPool* pool,
        std::shared_ptr<galay::kernel::AsyncWaiter<void>> done)
    {
        pool->shutdown();
        (void)done->notify();
        co_return;
    }

    galay::kernel::Task<bool> r4_01_owner_wait_race_driver_task(
        galay::kernel::Runtime* rt,
        uint16_t port)
    {
        for (int iter = 0; iter < 20; ++iter) {
            auto cfg = galay::redis::ConnectionPoolConfig::create("127.0.0.1", port, 0, 1);
            cfg.initial_connections = 0;
            cfg.enable_health_check = false;
            galay::redis::RedisConnectionPool pool(rt->get_io_scheduler(0), cfg);
            if (!(co_await pool.initialize())) {
                co_return false;
            }
            auto held = co_await pool.acquire().timeout(1000ms);
            if (!held) {
                pool.shutdown();
                co_return false;
            }

            auto resume_counter = std::make_shared<std::atomic<int>>(0);
            auto waiter_done = std::make_shared<galay::kernel::AsyncWaiter<bool>>();
            auto foreign_done = std::make_shared<galay::kernel::AsyncWaiter<void>>();
            auto waiter_jh = rt->spawn_io(
                r4_01_owner_waiter_task(&pool, resume_counter, waiter_done));
            if (!waiter_jh) {
                pool.release(std::move(*held));
                pool.shutdown();
                co_return false;
            }

            const bool do_shutdown = (iter % 4 == 3);
            bool foreign_spawned = false;
            if (do_shutdown) {
                auto jh = rt->spawn_cpu(r4_01_foreign_shutdown_task(&pool, foreign_done));
                foreign_spawned = jh.has_value();
            } else {
                auto jh = rt->spawn_cpu(
                    r4_01_foreign_release_task(&pool, std::move(*held), foreign_done));
                foreign_spawned = jh.has_value();
            }
            if (!foreign_spawned) {
                if (!do_shutdown) {
                    pool.shutdown();
                }
                co_return false;
            }

            auto w_res = co_await waiter_done->wait().timeout(2s);
            auto f_res = co_await foreign_done->wait().timeout(2s);
            if (do_shutdown) {
                pool.release(std::move(*held));
            }
            const auto stats = pool.get_stats();
            pool.shutdown();
            if (!w_res || !*w_res || !f_res ||
                resume_counter->load(std::memory_order_acquire) != 1 ||
                stats.waiting_requests != 0 ||
                stats.active_connections != 0) {
                std::cerr << "[FAIL] REDIS-R4-01 race mismatch at iter=" << iter
                          << " resumes=" << resume_counter->load(std::memory_order_acquire)
                          << " waiting=" << stats.waiting_requests
                          << " active=" << stats.active_connections << "\n";
                co_return false;
            }
        }
        co_return true;
    }

    galay::kernel::Task<bool> r4_02_cold_dns_pool_timeout_task(
        galay::kernel::IOScheduler* sched,
        uint16_t stalled_port)
    {
        // Abbreviated loopback "127.1" enters the cold AsyncDns path without external DNS,
        // and the stalled AUTH port guarantees kTimeout even if local getaddrinfo finishes rapidly.
        auto cfg = galay::redis::ConnectionPoolConfig::create("127.1", stalled_port, 0, 1);
        cfg.initial_connections = 0;
        cfg.enable_health_check = false;
        cfg.password = "stalled_auth";
        galay::redis::RedisConnectionPool pool(sched, cfg);
        if (!(co_await pool.initialize())) {
            co_return false;
        }

        // 1) Immediate 0ms timeout during cold DNS (m_op empty -> BasicRedisConnectOperation::mark_timeout)
        auto res0 = co_await pool.acquire().timeout(0ms);
        if (res0.has_value() || res0.error().type() != galay::redis::RedisErrorType::kTimeout) {
            std::cerr << "[FAIL] REDIS-R4-02 expected kTimeout on 0ms cold-DNS acquire\n";
            pool.shutdown();
            co_return false;
        }

        // 2) Armed 1ms timeout during State::Creating (check_and_apply_config_timeout -> mark_timeout)
        auto res1 = co_await pool.acquire().timeout(1ms);
        if (res1.has_value() || res1.error().type() != galay::redis::RedisErrorType::kTimeout) {
            std::cerr << "[FAIL] REDIS-R4-02 expected kTimeout on 1ms cold-DNS acquire\n";
            pool.shutdown();
            co_return false;
        }

        const auto stats = pool.get_stats();
        pool.shutdown();
        if (stats.total_connections != 0 || stats.active_connections != 0) {
            std::cerr << "[FAIL] REDIS-R4-02 slot leak after Creating timeout: total="
                      << stats.total_connections << " active=" << stats.active_connections << "\n";
            co_return false;
        }
        co_return true;
    }

    galay::kernel::Task<bool> r4_03_cluster_auto_refresh_overflow_task(
        galay::kernel::IOScheduler* sched,
        uint16_t port,
        std::atomic<int>* slots_requests)
    {
        auto cluster = galay::redis::RedisClusterClientBuilder()
            .scheduler(sched)
            .refresh_config({std::chrono::milliseconds::max()})
            .retry_config({1})
            .build();

        galay::redis::RedisClusterNodeAddress seed;
        seed.host = "127.0.0.1";
        seed.port = port;
        seed.slot_start = 0;
        seed.slot_end = 16383;
        if (!(co_await cluster.add_node(seed).timeout(1000ms))) {
            std::cerr << "[FAIL] REDIS-R4-03 add_node failed\n";
            co_return false;
        }

        auto rf = co_await cluster.refresh_slots();
        if (!rf || !rf->has_value() || slots_requests->load(std::memory_order_acquire) != 1) {
            std::cerr << "[FAIL] REDIS-R4-03 initial refresh_slots failed, count="
                      << slots_requests->load(std::memory_order_acquire) << "\n";
            co_return false;
        }

        // With milliseconds::max(), commands must NOT trigger spurious auto-refresh
        for (int i = 0; i < 3; ++i) {
            auto r = co_await cluster.execute("GET", {"k" + std::to_string(i)}, "k0", true);
            if (!r || !r->has_value()) {
                std::cerr << "[FAIL] REDIS-R4-03 GET failed under max interval\n";
                co_return false;
            }
        }
        if (slots_requests->load(std::memory_order_acquire) != 1) {
            std::cerr << "[FAIL] REDIS-R4-03 milliseconds::max() overflowed and triggered extra CLUSTER SLOTS: "
                      << slots_requests->load(std::memory_order_acquire) << "\n";
            co_return false;
        }

        // Exact overflow boundary: int64_t::max() / 1'000'000LL must also not trigger spurious auto-refresh
        cluster.set_auto_refresh_interval(
            std::chrono::milliseconds(std::numeric_limits<int64_t>::max() / 1'000'000LL));
        for (int i = 0; i < 2; ++i) {
            auto r = co_await cluster.execute("GET", {"b" + std::to_string(i)}, "b0", true);
            if (!r || !r->has_value()) {
                std::cerr << "[FAIL] REDIS-R4-03 GET failed under boundary interval\n";
                co_return false;
            }
        }
        if (slots_requests->load(std::memory_order_acquire) != 1) {
            std::cerr << "[FAIL] REDIS-R4-03 boundary interval triggered extra CLUSTER SLOTS: "
                      << slots_requests->load(std::memory_order_acquire) << "\n";
            co_return false;
        }

        // Normal short interval (1ms) after sleeping 5ms must still auto-refresh
        cluster.set_auto_refresh_interval(1ms);
        co_await galay::kernel::sleep(5ms);
        auto r_after = co_await cluster.execute("GET", {"after"}, "after", true);
        if (!r_after || !r_after->has_value() ||
            slots_requests->load(std::memory_order_acquire) < 2) {
            std::cerr << "[FAIL] REDIS-R4-03 normal 1ms auto-refresh did not trigger, count="
                      << slots_requests->load(std::memory_order_acquire) << "\n";
            co_return false;
        }

        for (size_t i = 0; i < cluster.node_count(); ++i) {
            if (auto n = cluster.node(i); n.has_value()) {
                (void)co_await n->get().close();
            }
        }
        co_return true;
    }

    bool test_r4_01_to_03_regressions()
    {
        // 1) REDIS-R4-01: Owner IOScheduler State::Waiting timeout vs cross-scheduler release/shutdown race
        {
            auto [lfd, port] = create_loopback_listener();
            if (lfd < 0) {
                return false;
            }
            std::atomic<bool> stop_srv{false};
            std::thread srv([&stop_srv, lfd]() {
                std::vector<int> fds;
                while (!stop_srv.load(std::memory_order_acquire)) {
                    std::vector<pollfd> pfds;
                    pfds.push_back(pollfd{lfd, POLLIN, 0});
                    for (int c : fds) {
                        pfds.push_back(pollfd{c, POLLIN, 0});
                    }
                    if (::poll(pfds.data(), pfds.size(), 20) <= 0) {
                        continue;
                    }
                    if ((pfds[0].revents & POLLIN) != 0) {
                        const int c = ::accept(lfd, nullptr, nullptr);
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
                        if (::recv(fds[i], buf, sizeof(buf), 0) <= 0) {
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
                .io_scheduler_count(1)
                .parallel_scheduler_count(1)
                .build();
            bool ok = false;
            if (rt.start()) {
                if (auto j = rt.spawn_io(r4_01_owner_wait_race_driver_task(&rt, port)); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                rt.stop();
            }
            stop_srv.store(true, std::memory_order_release);
            srv.join();
            ::close(lfd);
            if (!ok) {
                return false;
            }
        }

        // 2) REDIS-R4-02: Cold-DNS State::Creating timeout without termination and clean slot cleanup
        {
            auto [lfd, stalled_port] = create_loopback_listener();
            if (lfd < 0) {
                return false;
            }
            std::atomic<bool> stop_srv{false};
            std::thread srv([&stop_srv, lfd]() {
                std::vector<int> fds;
                while (!stop_srv.load(std::memory_order_acquire)) {
                    pollfd pfd{lfd, POLLIN, 0};
                    if (::poll(&pfd, 1, 20) <= 0) {
                        continue;
                    }
                    if ((pfd.revents & POLLIN) != 0) {
                        const int c = ::accept(lfd, nullptr, nullptr);
                        if (c >= 0) {
                            fds.push_back(c);
                        }
                    }
                }
                for (int c : fds) {
                    ::close(c);
                }
            });

            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(1)
                .parallel_scheduler_count(0)
                .build();
            bool ok = false;
            if (rt.start()) {
                if (auto j = rt.spawn_io(r4_02_cold_dns_pool_timeout_task(
                        rt.get_io_scheduler(0), stalled_port)); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                rt.stop();
            }
            stop_srv.store(true, std::memory_order_release);
            srv.join();
            ::close(lfd);
            if (!ok) {
                return false;
            }
        }

        // 3) REDIS-R4-03: Cluster should_auto_refresh signed int64_t overflow guard
        {
            auto [lfd, port] = create_loopback_listener();
            if (lfd < 0) {
                return false;
            }
            std::atomic<bool> stop_srv{false};
            std::atomic<int> slots_requests{0};
            const std::string slots_reply =
                "*1\r\n*3\r\n:0\r\n:16383\r\n*2\r\n$9\r\n127.0.0.1\r\n:" +
                std::to_string(port) + "\r\n";
            std::thread srv([&stop_srv, &slots_requests, lfd, slots_reply]() {
                std::vector<int> fds;
                while (!stop_srv.load(std::memory_order_acquire)) {
                    std::vector<pollfd> pfds;
                    pfds.push_back(pollfd{lfd, POLLIN, 0});
                    for (int c : fds) {
                        pfds.push_back(pollfd{c, POLLIN, 0});
                    }
                    if (::poll(pfds.data(), pfds.size(), 20) <= 0) {
                        continue;
                    }
                    if ((pfds[0].revents & POLLIN) != 0) {
                        const int c = ::accept(lfd, nullptr, nullptr);
                        if (c >= 0) {
                            fds.push_back(c);
                        }
                    }
                    for (size_t i = 0; i < fds.size();) {
                        if (i + 1 >= pfds.size() || (pfds[i + 1].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                            ++i;
                            continue;
                        }
                        char buf[1024];
                        const ssize_t n = ::recv(fds[i], buf, sizeof(buf), 0);
                        if (n <= 0) {
                            ::close(fds[i]);
                            fds.erase(fds.begin() + static_cast<std::ptrdiff_t>(i));
                            continue;
                        }
                        const std::string_view req(buf, static_cast<size_t>(n));
                        if (req.find("CLUSTER") != std::string_view::npos &&
                            req.find("SLOTS") != std::string_view::npos) {
                            slots_requests.fetch_add(1, std::memory_order_acq_rel);
                            (void)send_all(fds[i], slots_reply);
                        } else {
                            (void)send_all(fds[i], "+OK\r\n");
                        }
                        ++i;
                    }
                }
                for (int c : fds) {
                    ::close(c);
                }
            });

            galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
                .io_scheduler_count(1)
                .parallel_scheduler_count(0)
                .build();
            bool ok = false;
            if (rt.start()) {
                if (auto j = rt.spawn_io(r4_03_cluster_auto_refresh_overflow_task(
                        rt.get_io_scheduler(0), port, &slots_requests)); j) {
                    auto r = j->join();
                    ok = r.has_value() && *r;
                }
                rt.stop();
            }
            stop_srv.store(true, std::memory_order_release);
            srv.join();
            ::close(lfd);
            if (!ok) {
                return false;
            }
        }

        return true;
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
    if (!test_r1_07_scheduler_affine_close_and_deferred_reset()) {
        std::cerr << "[FAIL] test_r1_07_scheduler_affine_close_and_deferred_reset failed\n";
        return 1;
    }
    if (!test_r1_49_50_client_name_handshake_and_pool_warmup()) {
        std::cerr << "[FAIL] test_r1_49_50_client_name_handshake_and_pool_warmup failed\n";
        return 1;
    }
    if (!test_r1_46_47_48_80_batch_readonly_epoch_stopped_rediss_and_protocol_core()) {
        std::cerr << "[FAIL] test_r1_46_47_48_80_batch_readonly_epoch_stopped_rediss_and_protocol_core failed\n";
        return 1;
    }
    if (!test_r1_03_04_08_10_11_12_13_14_regressions()) {
        std::cerr << "[FAIL] test_r1_03_04_08_10_11_12_13_14_regressions failed\n";
        return 1;
    }
    if (!test_r2_01_to_08_regressions()) {
        std::cerr << "[FAIL] test_r2_01_to_08_regressions failed\n";
        return 1;
    }
    if (!test_r3_01_to_05_regressions()) {
        std::cerr << "[FAIL] test_r3_01_to_05_regressions failed\n";
        return 1;
    }
    if (!test_r4_01_to_03_regressions()) {
        std::cerr << "[FAIL] test_r4_01_to_03_regressions failed\n";
        return 1;
    }

    std::cout << "t29_bugfix_regressions PASS\n";
    return 0;
}
