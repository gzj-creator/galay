#include <galay/cpp/galay-redis/async/conn_pool.h>
#include <galay/cpp/galay-redis/async/client.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

using namespace galay::kernel;
using namespace galay::redis;
using namespace std::chrono_literals;

namespace {

struct TestState {
    std::atomic<bool> done{false};
    bool ok = true;
    std::string error;
    bool live_case_skipped = false;
};

struct ParsedRedissUrl {
    std::string host;
    int32_t port = 6380;
};

void fail(TestState* state, std::string message)
{
    state->ok = false;
    state->error = std::move(message);
}

std::optional<bool> parse_bool_env(const char* value)
{
    if (value == nullptr) {
        return std::nullopt;
    }
    const std::string_view text(value);
    if (text == "1" || text == "true" || text == "TRUE") {
        return true;
    }
    if (text == "0" || text == "false" || text == "FALSE") {
        return false;
    }
    return std::nullopt;
}

bool parse_port(std::string_view text, int32_t* out_port)
{
    if (text.empty() || out_port == nullptr) {
        return false;
    }
    int parsed = 0;
    const auto* begin = text.data();
    const auto* end = text.data() + text.size();
    const auto result = std::from_chars(begin, end, parsed);
    if (result.ec != std::errc{} || result.ptr != end || parsed <= 0 || parsed > 65535) {
        return false;
    }
    *out_port = static_cast<int32_t>(parsed);
    return true;
}

std::optional<ParsedRedissUrl> parse_rediss_url(std::string_view url)
{
    constexpr std::string_view prefix = "rediss://";
    if (!url.starts_with(prefix)) {
        return std::nullopt;
    }

    std::string_view rest = url.substr(prefix.size());
    const size_t slash = rest.find('/');
    if (slash != std::string_view::npos) {
        rest = rest.substr(0, slash);
    }
    const size_t at = rest.rfind('@');
    if (at != std::string_view::npos) {
        rest = rest.substr(at + 1);
    }
    if (rest.empty()) {
        return std::nullopt;
    }

    ParsedRedissUrl parsed;
    if (rest.front() == '[') {
        const size_t close = rest.find(']');
        if (close == std::string_view::npos || close == 1) {
            return std::nullopt;
        }
        parsed.host = std::string(rest.substr(1, close - 1));
        if (close + 1 < rest.size()) {
            if (rest[close + 1] != ':') {
                return std::nullopt;
            }
            if (!parse_port(rest.substr(close + 2), &parsed.port)) {
                return std::nullopt;
            }
        }
        return parsed;
    }

    const size_t colon = rest.rfind(':');
    if (colon != std::string_view::npos) {
        if (rest.find(':') != colon) {
            return std::nullopt;
        }
        parsed.host = std::string(rest.substr(0, colon));
        if (parsed.host.empty() || !parse_port(rest.substr(colon + 1), &parsed.port)) {
            return std::nullopt;
        }
        return parsed;
    }

    parsed.host = std::string(rest);
    return parsed.host.empty() ? std::nullopt : std::optional<ParsedRedissUrl>(std::move(parsed));
}

RedissClientConfig tls_config_from_env()
{
    RedissClientConfig tls_config;
    if (const char* ca_path = std::getenv("GALAY_REDIS_TLS_CA")) {
        tls_config.ca_path = ca_path;
    }
    if (const auto verify_peer = parse_bool_env(std::getenv("GALAY_REDIS_TLS_VERIFY_PEER"))) {
        tls_config.verify_peer = *verify_peer;
    }
    if (const char* server_name = std::getenv("GALAY_REDIS_TLS_SERVER_NAME")) {
        tls_config.server_name = server_name;
    }
    return tls_config;
}

Task<bool> run_closed_port_leak_case(IOScheduler* scheduler, TestState* state)
{
    RedissConnectionPoolConfig config = RedissConnectionPoolConfig::create("127.0.0.1", 1, 0, 1);
    config.initial_connections = 0;
    config.connect_timeout = 50ms;
    config.acquire_timeout = 200ms;
    config.tls_config.verify_peer = false;

    RedissConnectionPool pool(scheduler, config);
    auto init = co_await pool.initialize().timeout(500ms);
    if (!init) {
        fail(state, "closed-port Rediss pool init failed: " + init.error().message());
        co_return false;
    }

    auto acquired = co_await pool.acquire().timeout(500ms);
    if (acquired) {
        pool.release(acquired.value());
        pool.shutdown();
        fail(state, "closed-port Rediss acquire unexpectedly returned a connection");
        co_return false;
    }

    const auto stats = pool.get_stats();
    if (stats.total_connections != 0 ||
        stats.available_connections != 0 ||
        stats.active_connections != 0 ||
        stats.waiting_requests != 0) {
        pool.shutdown();
        fail(state, "closed-port Rediss acquire leaked pool stats");
        co_return false;
    }

    pool.shutdown();
    co_return true;
}

Task<bool> run_live_acquire_connected_case(IOScheduler* scheduler, TestState* state)
{
    const char* url_value = std::getenv("GALAY_REDIS_TLS_URL");
    if (url_value == nullptr || std::string_view(url_value).empty()) {
        state->live_case_skipped = true;
        co_return true;
    }

    auto parsed = parse_rediss_url(url_value);
    if (!parsed.has_value()) {
        fail(state, "invalid GALAY_REDIS_TLS_URL");
        co_return false;
    }

    RedissConnectionPoolConfig config = RedissConnectionPoolConfig::create(parsed->host, parsed->port, 0, 1);
    config.initial_connections = 0;
    config.connect_timeout = 5s;
    config.acquire_timeout = 5s;
    config.tls_config = tls_config_from_env();

    RedissConnectionPool pool(scheduler, config);
    auto init = co_await pool.initialize().timeout(5s);
    if (!init) {
        fail(state, "live Rediss pool init failed: " + init.error().message());
        co_return false;
    }

    auto acquired = co_await pool.acquire().timeout(5s);
    if (!acquired) {
        pool.shutdown();
        fail(state, "live Rediss acquire failed: " + acquired.error().message());
        co_return false;
    }

    RedisCommandBuilder builder;
    auto conn = acquired.value();
    auto ping = co_await conn->get()->command(builder.ping()).timeout(5s);
    if (!ping || !ping.value().has_value() || ping.value()->empty()) {
        pool.release(conn);
        pool.shutdown();
        fail(state, "live Rediss PING failed after pool.acquire without reconnect");
        co_return false;
    }

    pool.release(conn);
    pool.shutdown();
    co_return true;
}

Task<bool> run_rediss_three_state_and_warmup_case(IOScheduler* scheduler, TestState* state)
{
    // REDIS-R1-02: Verify 3-state atomic state machine on RedissClient
    {
        RedissClient client(scheduler);
        if (client.is_closed() || client.is_connected()) {
            fail(state, "fresh RedissClient must start in kIdle (!is_closed && !is_connected)");
            co_return false;
        }
        client.set_closed(false);
        if (client.is_closed() || client.is_connected()) {
            fail(state, "RedissClient::set_closed(false) without socket must stay !is_connected");
            co_return false;
        }

        RedisCommandBuilder builder;
        auto cmd_res = co_await client.command(builder.ping());
        if (cmd_res || cmd_res.error().type() != RedisErrorType::kConnectionClosed) {
            fail(state, "unconnected RedissClient::command must return kConnectionClosed");
            co_return false;
        }
        auto recv_res = co_await client.receive(1);
        if (recv_res || recv_res.error().type() != RedisErrorType::kConnectionClosed) {
            fail(state, "unconnected RedissClient::receive must return kConnectionClosed");
            co_return false;
        }
        const std::array<RedisCommandView, 1> batch_cmds{
            RedisCommandView{"PING", {}, "*1\r\n$4\r\nPING\r\n"}
        };
        auto batch_res = co_await client.batch(batch_cmds);
        if (batch_res || batch_res.error().type() != RedisErrorType::kConnectionClosed) {
            fail(state, "unconnected RedissClient::batch must return kConnectionClosed");
            co_return false;
        }

        client.shutdown_socket();
        if (!client.is_closed() || client.is_connected()) {
            fail(state, "RedissClient::shutdown_socket must transition to kClosed");
            co_return false;
        }
    }

    // Boot error (invalid ca_path) early-fail must mark client closed
    {
        RedissClientConfig bad_tls;
        bad_tls.verify_peer = true;
        bad_tls.ca_path = "/nonexistent/galay-redis-ca.pem";
        RedissClient bad_client(scheduler, AsyncRedisConfig::no_timeout(), bad_tls);
        auto conn_res = co_await bad_client.connect("127.0.0.1", 6380);
        if (conn_res || !bad_client.is_closed() || bad_client.is_connected()) {
            fail(state, "RedissClient boot_error connect must fail and set_closed(true)");
            co_return false;
        }
    }

    // RedissConnectionPool warmup / expand / cleanup_unhealthy / trigger_health_check
    {
        RedissConnectionPoolConfig cfg = RedissConnectionPoolConfig::create("127.0.0.1", 6380, 2, 4);
        cfg.initial_connections = 2;
        cfg.enable_health_check = true;
        cfg.tls_config.verify_peer = false;

        RedissConnectionPool pool(scheduler, cfg);
        pool.warmup();
        const size_t expanded = pool.expand_pool(1);
        const size_t removed = pool.cleanup_unhealthy_connections();
        pool.trigger_health_check();

        const auto stats = pool.get_stats();
        pool.shutdown();

        if (expanded != 1 || removed != 0 ||
            stats.total_connections != 3 ||
            stats.available_connections != 3 ||
            stats.health_check_failures != 0) {
            fail(state, "RedissConnectionPool warmup/expand/health-check destroyed valid idle slots");
            co_return false;
        }
    }

    co_return true;
}

Task<void> run_rediss_pool_acquire_connected(IOScheduler* scheduler, TestState* state)
{
    if (!co_await run_rediss_three_state_and_warmup_case(scheduler, state)) {
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    if (!co_await run_closed_port_leak_case(scheduler, state)) {
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    if (!co_await run_live_acquire_connected_case(scheduler, state)) {
        state->done.store(true, std::memory_order_release);
        co_return;
    }
    state->done.store(true, std::memory_order_release);
}

} // namespace

int main()
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(1).build();
    runtime.start();

    auto* scheduler = runtime.get_next_io_scheduler();
    if (scheduler == nullptr) {
        runtime.stop();
        std::cerr << "Failed to get IO scheduler\n";
        return 1;
    }

    TestState state;
    if (!schedule_task(scheduler, run_rediss_pool_acquire_connected(scheduler, &state))) {
        runtime.stop();
        std::cerr << "failed to schedule Rediss pool acquire test\n";
        return 1;
    }

    for (int i = 0; i < 1000 && !state.done.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(10ms);
    }

    runtime.stop();

    if (!state.done.load(std::memory_order_acquire)) {
        std::cerr << "T25 timed out\n";
        return 1;
    }
    if (!state.ok) {
        std::cerr << state.error << "\n";
        return 1;
    }

    if (state.live_case_skipped) {
        std::cout << "T25-RedissPoolAcquireConnected PASS (live TLS case skipped: GALAY_REDIS_TLS_URL not set)\n";
    } else {
        std::cout << "T25-RedissPoolAcquireConnected PASS\n";
    }
    return 0;
}
