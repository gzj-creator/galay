#include <galay/cpp/galay-http/plugin/blacklist/blacklist.hpp>
#include <galay/cpp/galay-http/server/http_server.h>
#include <galay/cpp/galay-http/builder/http_builder.h>

#include <arpa/inet.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <iostream>
#include <cstdlib>
#include <memory>
#include <netinet/in.h>
#include <new>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace galay::async;
using namespace galay::http;
using namespace galay::http::plugin;
using namespace galay::kernel;
using namespace std::chrono_literals;

namespace {
thread_local int g_tls_fail_alloc_countdown = 0;
} // namespace

void* operator new(std::size_t size)
{
    if (g_tls_fail_alloc_countdown > 0) {
        if (--g_tls_fail_alloc_countdown == 0) {
            throw std::bad_alloc();
        }
    }
    if (size == 0) {
        size = 1;
    }
    if (void* ptr = std::malloc(size)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void operator delete(void* ptr) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

namespace {

struct TestState {
    std::atomic<int> conn_count{0};
};

class CountingTcpPlugin final : public AcceptPlugin<AsyncTcpSocket> {
public:
    explicit CountingTcpPlugin(std::atomic<int>* calls)
        : m_calls(calls) {}

    Task<bool> handle(Runtime&, AsyncTcpSocket&, const Host&) override {
        m_calls->fetch_add(1);
        co_return true;
    }

private:
    std::atomic<int>* m_calls;
};

[[noreturn]] void fail(const char* message)
{
    std::cerr << "[T83] " << message << "\n";
    std::abort();
}

void test_config_snake_setters()
{
    BlackListConfig config;
    auto& configured = config.set_client_key_mode(BlackListConfig::ClientKeyMode::IpAndPort)
        .exclude_ip("127.0.0.1")
        .set_exclude_ips({"192.0.2.1"})
        .auto_close(false);
    if (&configured != &config ||
        config.client_key_mode != BlackListConfig::ClientKeyMode::IpAndPort ||
        config.exclude_ips != std::unordered_set<std::string>{"192.0.2.1"} ||
        config.close_blocked_socket) {
        fail("snake_case setters must update fields and retain chaining");
    }
}

uint16_t pick_free_port()
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        fail("socket failed while picking a free port");
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    int pton_ok = ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (pton_ok != 1) {
        ::close(fd);
        fail("inet_pton failed while picking a free port");
    }

    int rc = ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc != 0) {
        ::close(fd);
        fail("bind failed while picking a free port");
    }

    socklen_t len = sizeof(addr);
    rc = ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    if (rc != 0) {
        ::close(fd);
        fail("getsockname failed while picking a free port");
    }

    uint16_t port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

int connect_with_retry(uint16_t port)
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    int pton_ok = ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (pton_ok != 1) {
        fail("inet_pton failed while connecting client");
    }

    for (int attempt = 0; attempt < 100; ++attempt) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            fail("socket failed while connecting client");
        }

        int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        if (rc == 0) {
            timeval timeout{};
            timeout.tv_sec = 2;
            if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
                ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
                ::close(fd);
                fail("setsockopt timeout failed while connecting client");
            }
            return fd;
        }

        int err = errno;
        ::close(fd);
        if (err == ECONNREFUSED || err == ETIMEDOUT || err == EHOSTUNREACH || err == ENETUNREACH) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }

        std::cerr << "[T83] connect failed, errno=" << err << "\n";
        std::abort();
    }

    fail("connect retry exhausted");
}

bool send_all_best_effort(int fd, const std::string& data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

std::string recv_available_until_closed(int fd)
{
    std::string response;
    char buffer[4096];
    while (true) {
        ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNRESET) {
                break;
            }
            std::cerr << "[T83] recv failed, errno=" << errno
                      << " (" << std::strerror(errno) << ")\n";
            std::abort();
        }
        response.append(buffer, static_cast<size_t>(n));
    }
    return response;
}

std::string send_raw_http_best_effort(uint16_t port)
{
    int fd = connect_with_retry(port);
    bool sent = send_all_best_effort(
        fd,
        "GET / HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Connection: close\r\n"
        "\r\n");
    std::string response;
    if (sent) {
        response = recv_available_until_closed(fd);
    }
    ::close(fd);
    return response;
}

Task<void> respond_ok(HttpConn conn, TestState* state)
{
    state->conn_count.fetch_add(1);

    HttpRequest request;
    auto reader = conn.get_reader();
    auto read_result = co_await reader.get_request(request);
    if (!read_result) {
        co_await conn.close();
        co_return;
    }

    auto response = Http1_1ResponseBuilder()
        .status(HttpStatusCode::OK_200)
        .header("Connection", "close")
        .text("ok")
        .build_move();

    auto writer = conn.get_writer();
    (void) co_await writer.send_response(response);
    co_await conn.close();
    co_return;
}

void wait_for_count(const std::atomic<int>& value, int expected, const char* message)
{
    for (int i = 0; i < 100; ++i) {
        if (value.load() >= expected) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    fail(message);
}

bool contains_ok_response(const std::string& response)
{
    return response.find("HTTP/1.1 200 OK") != std::string::npos;
}

struct ScenarioResult {
    std::vector<std::string> responses;
    int handled_count = 0;
};

ScenarioResult run_scenario(std::unique_ptr<AcceptPlugin<AsyncTcpSocket>> plugin,
                           std::vector<std::chrono::milliseconds> delays,
                           int expected_handled_count)
{
    TestState state;

    uint16_t port = pick_free_port();
    HttpServer server(HttpServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(1)
        .build_config());

    bool registered_blacklist = server.add_accept_plugin(std::move(plugin));
    if (!registered_blacklist) {
        fail("blacklist plugin should register before start");
    }

    server.start([&state](HttpConn conn) {
        return respond_ok(std::move(conn), &state);
    });

    ScenarioResult result;
    result.responses.reserve(delays.size());
    for (std::chrono::milliseconds delay : delays) {
        if (delay > 0ms) {
            std::this_thread::sleep_for(delay);
        }
        result.responses.push_back(send_raw_http_best_effort(port));
    }

    if (expected_handled_count > 0) {
        wait_for_count(state.conn_count, expected_handled_count,
                     "expected allowed connections did not reach handler");
    }

    server.stop();
    result.handled_count = state.conn_count.load();
    return result;
}

ScenarioResult run_concurrent_scenario(std::unique_ptr<AcceptPlugin<AsyncTcpSocket>> plugin,
                                     int client_count,
                                     int io_scheduler_count,
                                     int expected_handled_count)
{
    TestState state;

    uint16_t port = pick_free_port();
    HttpServer server(HttpServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(static_cast<size_t>(io_scheduler_count))
        .parallel_scheduler_count(1)
        .build_config());

    bool registered_blacklist = server.add_accept_plugin(std::move(plugin));
    if (!registered_blacklist) {
        fail("blacklist plugin should register before concurrent scenario");
    }

    server.start([&state](HttpConn conn) {
        return respond_ok(std::move(conn), &state);
    });

    ScenarioResult result;
    result.responses.resize(static_cast<size_t>(client_count));

    std::atomic<int> ready_count{0};
    std::atomic<bool> start_clients{false};
    std::vector<std::thread> clients;
    clients.reserve(static_cast<size_t>(client_count));
    for (int i = 0; i < client_count; ++i) {
        clients.emplace_back([&, i]() {
            ready_count.fetch_add(1);
            while (!start_clients.load()) {
                std::this_thread::yield();
            }
            result.responses[static_cast<size_t>(i)] = send_raw_http_best_effort(port);
        });
    }

    while (ready_count.load() < client_count) {
        std::this_thread::yield();
    }
    start_clients.store(true);

    for (std::thread& client : clients) {
        client.join();
    }

    if (expected_handled_count > 0) {
        wait_for_count(state.conn_count, expected_handled_count,
                     "expected concurrent allowed connections did not reach handler");
    }

    server.stop();
    result.handled_count = state.conn_count.load();
    return result;
}

void expect_response_ok(const std::string& response, const char* message)
{
    if (!contains_ok_response(response)) {
        fail(message);
    }
}

void expect_response_blocked(const std::string& response, const char* message)
{
    if (contains_ok_response(response)) {
        fail(message);
    }
}

void test_global_tracking_capacity()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();
    BlackListConfig config;
    BlackListConfig::IntervalBlockPolicy policy;
    policy.max_attempts_per_interval = 1;
    policy.interval = 30s;
    config.policy = policy;
    config.set_max_tracked_entries(1).auto_close(false);
    BlackList<AsyncTcpSocket> plugin(config);
    auto runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!runtime.start()) fail("tracking capacity runtime start failed");
    AsyncTcpSocket socket(IPType::IPV4);
    const Host first(IPType::IPV4, "192.0.2.1", 1000);
    const Host second(IPType::IPV4, "192.0.2.2", 1000);
    for (const auto& host : {first, second, first}) {
        const auto allowed = runtime.block_on_io(plugin.handle(runtime, socket, host));
        if (!allowed || !*allowed) fail("global tracking capacity did not evict the previous address");
    }
    const auto repeated = runtime.block_on_io(plugin.handle(runtime, socket, first));
    runtime.stop();
    if (!repeated || *repeated) fail("tracking capacity must retain the most recent address");
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

void test_count_limit_compatibility()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();
    ScenarioResult result = run_scenario(
        std::make_unique<BlackList<AsyncTcpSocket>>(2),
        {0ms, 0ms, 0ms},
        2);

    expect_response_ok(result.responses[0], "first connection should be allowed");
    expect_response_ok(result.responses[1], "second connection should be allowed");
    expect_response_blocked(result.responses[2],
                          "third connection should be blocked after the count limit");
    if (result.handled_count != 2) {
        fail("blocked count-limit connection should not reach the handler");
    }
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

void test_interval_block_policy_unblocks_and_resets_counter()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();
    BlackListConfig config;
    BlackListConfig::IntervalBlockPolicy policy;
    policy.max_attempts_per_interval = 1;
    policy.interval = 5s;
    policy.block_duration = 120ms;
    policy.reset_counter_after_unblock = true;
    config.policy = policy;

    ScenarioResult result = run_scenario(
        std::make_unique<BlackList<AsyncTcpSocket>>(config),
        {0ms, 0ms, 180ms},
        2);

    expect_response_ok(result.responses[0], "first interval-policy connection should be allowed");
    expect_response_blocked(result.responses[1],
                          "second interval-policy connection should trigger the temporary block");
    expect_response_ok(result.responses[2],
                     "connection after block_duration should be allowed after counter reset");
    if (result.handled_count != 2) {
        fail("interval policy should only deliver allowed connections to the handler");
    }
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

void test_interval_block_policy_blocks_all_when_limit_is_zero()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();
    BlackListConfig config;
    BlackListConfig::IntervalBlockPolicy policy;
    policy.max_attempts_per_interval = 0;
    policy.interval = 5s;
    policy.block_duration = 80ms;
    config.policy = policy;

    ScenarioResult result = run_scenario(
        std::make_unique<BlackList<AsyncTcpSocket>>(config),
        {0ms, 120ms},
        0);

    expect_response_blocked(result.responses[0],
                          "zero interval-policy limit should block the first connection");
    expect_response_blocked(result.responses[1],
                          "zero interval-policy limit should still block after block_duration");
    if (result.handled_count != 0) {
        fail("zero interval-policy limit should not reach the handler");
    }
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

void test_interval_block_policy_expires_window_without_blocking()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();
    BlackListConfig config;
    BlackListConfig::IntervalBlockPolicy policy;
    policy.max_attempts_per_interval = 1;
    policy.interval = 80ms;
    policy.block_duration = 5s;
    config.policy = policy;

    ScenarioResult result = run_scenario(
        std::make_unique<BlackList<AsyncTcpSocket>>(config),
        {0ms, 140ms},
        2);

    expect_response_ok(result.responses[0],
                     "first connection in an interval window should be allowed");
    expect_response_ok(result.responses[1],
                     "connection after interval expiry should start a new window");
    if (result.handled_count != 2) {
        fail("expired interval window should allow the second connection");
    }
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

void test_decay_counter_policy_restores_access_after_decay()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();
    BlackListConfig config;
    BlackListConfig::DecayCounterPolicy policy;
    policy.max_attempts = 2;
    policy.decay_interval = 80ms;
    policy.decay_step = 2;
    policy.max_counter_value = 8;
    config.policy = policy;

    ScenarioResult result = run_scenario(
        std::make_unique<BlackList<AsyncTcpSocket>>(config),
        {0ms, 0ms, 0ms, 140ms},
        3);

    expect_response_ok(result.responses[0], "first decay-policy connection should be allowed");
    expect_response_ok(result.responses[1], "second decay-policy connection should be allowed");
    expect_response_blocked(result.responses[2],
                          "third decay-policy connection should be blocked before decay");
    expect_response_ok(result.responses[3],
                     "connection after enough decay should be allowed again");
    if (result.handled_count != 3) {
        fail("decay policy should only deliver allowed connections to the handler");
    }
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

void test_decay_counter_policy_does_not_decay_before_full_interval()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();
    BlackListConfig config;
    BlackListConfig::DecayCounterPolicy policy;
    policy.max_attempts = 1;
    policy.decay_interval = 160ms;
    policy.decay_step = 1;
    policy.max_counter_value = 4;
    config.policy = policy;

    ScenarioResult result = run_scenario(
        std::make_unique<BlackList<AsyncTcpSocket>>(config),
        {0ms, 70ms},
        1);

    expect_response_ok(result.responses[0],
                     "first decay boundary connection should be allowed");
    expect_response_blocked(result.responses[1],
                          "decay should not restore access before a full decay interval");
    if (result.handled_count != 1) {
        fail("pre-interval decay boundary should only deliver one connection");
    }
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

void test_separate_plugin_instances_share_blacklist_state()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();

    BlackListConfig config;
    BlackListConfig::IntervalBlockPolicy policy;
    policy.max_attempts_per_interval = 1;
    policy.interval = 5s;
    policy.block_duration = 5s;
    config.policy = policy;

    ScenarioResult first = run_scenario(
        std::make_unique<BlackList<AsyncTcpSocket>>(config),
        {0ms},
        1);
    ScenarioResult second = run_scenario(
        std::make_unique<BlackList<AsyncTcpSocket>>(config),
        {0ms},
        0);

    expect_response_ok(first.responses[0],
                     "first plugin instance should allow the first connection");
    expect_response_blocked(second.responses[0],
                          "second plugin instance should share blacklist state and block");
    if (first.handled_count != 1 || second.handled_count != 0) {
        fail("shared blacklist state should only deliver the first connection");
    }
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

void test_concurrent_pressure_shares_limit_across_server_loops()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();

    constexpr int allowed_limit = 8;
    constexpr int client_count = 32;

    BlackListConfig config;
    BlackListConfig::IntervalBlockPolicy policy;
    policy.max_attempts_per_interval = allowed_limit;
    policy.interval = 30s;
    policy.block_duration = 30s;
    config.policy = policy;

    ScenarioResult result = run_concurrent_scenario(
        std::make_unique<BlackList<AsyncTcpSocket>>(config),
        client_count,
        4,
        allowed_limit);

    int ok_count = static_cast<int>(std::count_if(
        result.responses.begin(), result.responses.end(), contains_ok_response));
    if (ok_count != allowed_limit) {
        fail("concurrent pressure should allow exactly the configured limit");
    }
    if (result.handled_count != allowed_limit) {
        fail("concurrent pressure should deliver exactly the allowed connections");
    }
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

void test_decay_counter_policy_concurrent_pressure_shares_limit_across_server_loops()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();

    constexpr int allowed_limit = 8;
    constexpr int client_count = 32;

    BlackListConfig config;
    BlackListConfig::DecayCounterPolicy policy;
    policy.max_attempts = allowed_limit;
    policy.decay_interval = 30s;
    policy.decay_step = 1;
    policy.max_counter_value = allowed_limit + 1;
    config.policy = policy;

    ScenarioResult result = run_concurrent_scenario(
        std::make_unique<BlackList<AsyncTcpSocket>>(config),
        client_count,
        4,
        allowed_limit);

    int ok_count = static_cast<int>(std::count_if(
        result.responses.begin(), result.responses.end(), contains_ok_response));
    if (ok_count != allowed_limit) {
        fail("concurrent decay policy should allow exactly the configured limit");
    }
    if (result.handled_count != allowed_limit) {
        fail("concurrent decay policy should deliver exactly the allowed connections");
    }
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

void test_excluded_ip_bypasses_blacklist_but_continues_plugin_chain()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();

    TestState state;
    std::atomic<int> downstream_count{0};

    BlackListConfig config;
    BlackListConfig::IntervalBlockPolicy policy;
    policy.max_attempts_per_interval = 0;
    policy.interval = 5s;
    policy.block_duration = 5s;
    config.policy = policy;
    config.exclude_ips.insert("127.0.0.1");

    uint16_t port = pick_free_port();
    HttpServer server(HttpServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(1)
        .build_config());

    bool registered_blacklist = server.add_accept_plugin(std::make_unique<BlackList<AsyncTcpSocket>>(config));
    bool registered_downstream = server.add_accept_plugin(
        std::make_unique<CountingTcpPlugin>(&downstream_count));
    if (!registered_blacklist || !registered_downstream) {
        fail("excluded-ip blacklist and downstream plugins should register before start");
    }

    server.start([&state](HttpConn conn) {
        return respond_ok(std::move(conn), &state);
    });

    std::string first_response = send_raw_http_best_effort(port);
    std::string second_response = send_raw_http_best_effort(port);

    wait_for_count(state.conn_count, 2,
                 "excluded IP connections should both reach handler");
    server.stop();

    expect_response_ok(first_response,
                     "excluded IP should bypass zero-limit blacklist on first connection");
    expect_response_ok(second_response,
                     "excluded IP should bypass zero-limit blacklist on repeated connection");
    if (downstream_count.load() != 2) {
        fail("excluded IP should continue downstream accept plugins");
    }
    if (state.conn_count.load() != 2) {
        fail("excluded IP should continue business handling");
    }
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

void test_blacklist_stops_downstream_accept_plugin_and_handler()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();

    TestState state;
    std::atomic<int> downstream_count{0};

    BlackListConfig config;
    BlackListConfig::IntervalBlockPolicy policy;
    policy.max_attempts_per_interval = 1;
    policy.interval = 5s;
    policy.block_duration = 5s;
    config.policy = policy;

    uint16_t port = pick_free_port();
    HttpServer server(HttpServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .parallel_scheduler_count(1)
        .build_config());

    bool registered_blacklist = server.add_accept_plugin(std::make_unique<BlackList<AsyncTcpSocket>>(config));
    bool registered_downstream = server.add_accept_plugin(
        std::make_unique<CountingTcpPlugin>(&downstream_count));
    if (!registered_blacklist || !registered_downstream) {
        fail("blacklist and downstream accept plugins should register before start");
    }

    server.start([&state](HttpConn conn) {
        return respond_ok(std::move(conn), &state);
    });

    std::string first_response = send_raw_http_best_effort(port);
    std::string second_response = send_raw_http_best_effort(port);

    wait_for_count(state.conn_count, 1, "first plugin-chain connection should reach handler");
    server.stop();

    expect_response_ok(first_response, "first plugin-chain connection should be allowed");
    expect_response_blocked(second_response,
                          "second plugin-chain connection should be blocked by blacklist");
    if (downstream_count.load() != 1) {
        fail("blacklist should stop downstream accept plugins after blocking");
    }
    if (state.conn_count.load() != 1) {
        fail("blacklist should stop handler after blocking");
    }
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

void test_sharded_multi_ip_and_heterogeneous_capacity_no_thrash()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();

    // R1-51 (5) & R1-56: Coexisting BlackList instances with heterogeneous max_tracked_entries
    // (small=2 vs large=65536) must not thrash set_max_entries or evict tracked entries on accept,
    // and distinct IPs across 64 shards must enforce per-IP limits concurrently.
    BlackListConfig small_cfg;
    BlackListConfig::IntervalBlockPolicy policy;
    policy.max_attempts_per_interval = 1;
    policy.interval = 30s;
    policy.block_duration = 30s;
    small_cfg.policy = policy;
    small_cfg.set_max_tracked_entries(2).auto_close(false);

    BlackListConfig large_cfg = small_cfg;
    large_cfg.set_max_tracked_entries(65536);

    BlackList<AsyncTcpSocket> small_plugin(small_cfg);
    BlackList<AsyncTcpSocket> large_plugin(large_cfg);

    auto runtime = RuntimeBuilder().io_scheduler_count(4).parallel_scheduler_count(0).build();
    if (!runtime.start()) {
        fail("sharded blacklist runtime start failed");
    }

    constexpr int kIpCount = 48;
    std::vector<Host> hosts;
    hosts.reserve(kIpCount);
    for (int i = 1; i <= kIpCount; ++i) {
        hosts.emplace_back(IPType::IPV4, "198.51.100." + std::to_string(i), 2000 + i);
    }

    // Alternate between large_plugin and small_plugin across 48 distinct IPs:
    // if small_plugin thrashed set_max_entries(2) on every accept, earlier blocked IPs would be evicted!
    for (int i = 0; i < kIpCount; ++i) {
        AsyncTcpSocket sock(IPType::IPV4);
        auto& active = (i % 2 == 0) ? large_plugin : small_plugin;
        const auto first_try = runtime.block_on_io(active.handle(runtime, sock, hosts[static_cast<size_t>(i)]));
        if (!first_try || !*first_try) {
            runtime.stop();
            fail("first connection per distinct sharded IP must be allowed");
        }
    }

    // Now probe all 48 IPs concurrently across 8 threads: every single IP must remain blocked (0 evictions).
    std::atomic<int> unexpectedly_allowed{0};
    std::vector<std::thread> workers;
    workers.reserve(8);
    for (int t = 0; t < 8; ++t) {
        workers.emplace_back([&, t]() {
            AsyncTcpSocket sock(IPType::IPV4);
            for (int i = t; i < kIpCount; i += 8) {
                auto& active = (i % 2 == 0) ? small_plugin : large_plugin;
                const auto again = runtime.block_on_io(
                    active.handle(runtime, sock, hosts[static_cast<size_t>(i)]));
                if (!again || *again) {
                    unexpectedly_allowed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    runtime.stop();

    if (unexpectedly_allowed.load(std::memory_order_relaxed) != 0) {
        fail("R1-51/R1-56: sharded BlackList evicted or misrouted blocked IPs under heterogeneous capacities");
    }
    BlackList<AsyncTcpSocket>::clear_conn_info();
}

Task<bool> run_blacklist_handle_with_oom(
    BlackList<AsyncTcpSocket>* plugin,
    Runtime* runtime,
    AsyncTcpSocket* socket,
    Host host,
    int fail_on_nth_alloc)
{
    auto task = plugin->handle(*runtime, *socket, host);
    g_tls_fail_alloc_countdown = fail_on_nth_alloc;
    const auto allowed = co_await std::move(task);
    g_tls_fail_alloc_countdown = 0;
    co_return allowed.value_or(false);
}

void test_handle_oom_unlocks_shard_and_closes_socket()
{
    BlackList<AsyncTcpSocket>::clear_conn_info();

    BlackListConfig config;
    BlackListConfig::IntervalBlockPolicy policy;
    policy.max_attempts_per_interval = 2;
    policy.interval = 30s;
    policy.block_duration = 30s;
    config.policy = policy;
    config.auto_close(true);

    BlackList<AsyncTcpSocket> plugin(config);
    auto runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!runtime.start()) {
        fail("HTTP-R2-001: OOM blacklist runtime start failed");
    }

    const Host target_host(IPType::IPV4, "203.0.113.77", 4567);

    int raw_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (raw_fd < 0) {
        runtime.stop();
        fail("HTTP-R2-001: socket creation failed");
    }
    AsyncTcpSocket oom_socket(GHandle{raw_fd});
    (void)oom_socket.option().handle_non_block();

    // Fail the 2nd allocation inside shard.storage.get_or_create_conn_info()
    // (1st = m_lru.push_front, 2nd = m_conn_info.emplace) so both LRU rollback and shard unlock are exercised.
    const auto oom_result = runtime.block_on_io(
        run_blacklist_handle_with_oom(&plugin, &runtime, &oom_socket, target_host, 2));
    if (!oom_result || *oom_result) {
        runtime.stop();
        fail("HTTP-R2-001: BlackList::handle() must return false on storage OOM without escaping");
    }
    if (oom_socket.handle() != GHandle::invalid()) {
        runtime.stop();
        fail("HTTP-R2-001: BlackList::handle() must close blocked socket when close_blocked_socket is true");
    }

    // Subsequent call on the same shard must acquire shard.mutex immediately and return true.
    AsyncTcpSocket ok_socket(IPType::IPV4);
    const auto retry_result = runtime.block_on_io(plugin.handle(runtime, ok_socket, target_host));
    runtime.stop();
    if (!retry_result || !*retry_result) {
        fail("HTTP-R2-001: shard mutex must be released on OOM so subsequent handle() succeeds");
    }

    BlackList<AsyncTcpSocket>::clear_conn_info();
}

} // namespace

int main()
{
    test_config_snake_setters();
    test_global_tracking_capacity();
    test_count_limit_compatibility();
    test_interval_block_policy_unblocks_and_resets_counter();
    test_interval_block_policy_blocks_all_when_limit_is_zero();
    test_interval_block_policy_expires_window_without_blocking();
    test_decay_counter_policy_restores_access_after_decay();
    test_decay_counter_policy_does_not_decay_before_full_interval();
    test_separate_plugin_instances_share_blacklist_state();
    test_concurrent_pressure_shares_limit_across_server_loops();
    test_decay_counter_policy_concurrent_pressure_shares_limit_across_server_loops();
    test_excluded_ip_bypasses_blacklist_but_continues_plugin_chain();
    test_blacklist_stops_downstream_accept_plugin_and_handler();
    test_sharded_multi_ip_and_heterogeneous_capacity_no_thrash();
    test_handle_oom_unlocks_shard_and_closes_socket();

    std::cout << "T83-BlackList PASS\n";
    return 0;
}
