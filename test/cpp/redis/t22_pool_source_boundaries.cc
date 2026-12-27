#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace
{

std::string read_file(const std::filesystem::path& path)
{
    std::ifstream input(path);
    if (!input) {
        std::cerr << "failed to open " << path << "\n";
        std::exit(1);
    }

    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

bool contains(const std::string& text, const std::string& needle)
{
    return text.find(needle) != std::string::npos;
}

bool has_class_definition(const std::string& text, const std::string& name)
{
    const std::string needle = "class " + name;
    size_t search_from = 0;
    for (;;) {
        const auto pos = text.find(needle, search_from);
        if (pos == std::string::npos) {
            break;
        }
        size_t after_name = pos + needle.size();
        while (after_name < text.size() &&
               std::isspace(static_cast<unsigned char>(text[after_name]))) {
            ++after_name;
        }
        if (after_name < text.size() && text[after_name] != ';') {
            return true;
        }
        search_from = pos + needle.size();
    }
    return false;
}

std::string body_after(const std::string& text, const std::string& signature)
{
    const auto signature_pos = text.find(signature);
    if (signature_pos == std::string::npos) {
        std::cerr << "missing source boundary signature: " << signature << "\n";
        std::exit(1);
    }

    const auto open_pos = text.find('{', signature_pos);
    if (open_pos == std::string::npos) {
        std::cerr << "missing source boundary body: " << signature << "\n";
        std::exit(1);
    }

    size_t depth = 0;
    for (size_t i = open_pos; i < text.size(); ++i) {
        if (text[i] == '{') {
            ++depth;
        } else if (text[i] == '}') {
            --depth;
            if (depth == 0) {
                return text.substr(open_pos, i - open_pos + 1);
            }
        }
    }

    std::cerr << "unterminated source boundary body: " << signature << "\n";
    std::exit(1);
}

std::filesystem::path repo_root()
{
    std::filesystem::path file = __FILE__;
    return file.parent_path().parent_path().parent_path().parent_path();
}

bool has_blocking_lock_token(const std::string& text)
{
    return contains(text, "std::mutex") ||
           contains(text, "std::lock_guard") ||
           contains(text, "std::unique_lock");
}

} // namespace

int main()
{
    const auto root = repo_root();
    const auto client_header = read_file(root / "src/cpp/galay-redis/async/client.h");
    const auto client_source = read_file(root / "src/cpp/galay-redis/async/client.cc");
    const auto client_awaitable_header =
        read_file(root / "src/cpp/galay-redis/details/awaitable.h");
    const auto client_awaitable_inline =
        read_file(root / "src/cpp/galay-redis/details/awaitable.inl");
    const auto pool_header = read_file(root / "src/cpp/galay-redis/async/conn_pool.h");
    const auto pool_awaitable_header =
        read_file(root / "src/cpp/galay-redis/details/pool_awaitable.h");
    const auto pool_awaitable_inline =
        read_file(root / "src/cpp/galay-redis/details/pool_awaitable.inl");
    const auto waiter_state_header = read_file(root / "src/cpp/galay-redis/async/conn_pool_waiter_state.h");
    const auto pool_source = read_file(root / "src/cpp/galay-redis/async/conn_pool.cc");
    const auto session_source = read_file(root / "src/cpp/galay-redis/sync/redis_session.cc");
    const auto topology_header = read_file(root / "src/cpp/galay-redis/async/topology_client.h");
    const auto topology_source = read_file(root / "src/cpp/galay-redis/async/topology_client.cc");

    if (contains(topology_header, "TopologyWriterLock") ||
        contains(topology_source, "TopologyWriterLock") ||
        contains(topology_header, "__builtin_ia32_pause") ||
        contains(topology_header, "asm volatile(\"yield\"")) {
        std::cerr << "topology_client must be lock-free without spin-wait loops\n";
        return 1;
    }
    if (!contains(topology_header, "compare_and_publish") ||
        !contains(topology_header, "m_retired") ||
        !contains(topology_header, "slot_publish_epoch")) {
        std::cerr << "topology_client must use retired Treiber list + compare_and_publish + slot_publish_epoch\n";
        return 1;
    }

    if (contains(client_source, "parse_buffer")) {
        std::cerr << "RedissClientImpl must not retain dead parse_buffer field\n";
        return 1;
    }
    if (!contains(client_awaitable_header, "struct RedisHandshakeProtocolState") ||
        !contains(client_awaitable_header, "struct RedisExchangeProtocolCore")) {
        std::cerr << "awaitable.h must share RedisHandshakeProtocolState and RedisExchangeProtocolCore\n";
        return 1;
    }

    for (const auto* forbidden_pool_reset : {
             "m_owner_active_delta.store(0",
             "m_shared_active_delta.store(0",
             "m_live_connections.store(0",
         }) {
        if (contains(pool_source, forbidden_pool_reset)) {
            std::cerr << "conn_pool.cc shutdown must not blindly zero active/live counters: "
                      << forbidden_pool_reset << "\n";
            return 1;
        }
    }
    const auto schedule_close_body =
        body_after(pool_source, "RedisPoolState<ClientT, ConfigT>::schedule_client_close");
    if (contains(schedule_close_body, "set_closed(") ||
        !contains(schedule_close_body, "shutdown_socket()")) {
        std::cerr << "schedule_client_close fallback must use shutdown_socket() without off-owner set_closed\n";
        return 1;
    }

    if (std::filesystem::exists(root / "src/cpp/galay-redis/async/redis_client.h") ||
        std::filesystem::exists(root / "src/cpp/galay-redis/async/redis_client.cc") ||
        std::filesystem::exists(root / "src/cpp/galay-redis/async/client_tls.cc")) {
        std::cerr << "redis async client implementation must use the unified client.h/client.cc files\n";
        return 1;
    }

    if (!contains(client_source, "#ifdef GALAY_SSL_FEATURE_ENABLED") ||
        !contains(client_source, "RedissClient::RedissClient")) {
        std::cerr << "unified redis client source must guard and define the Rediss implementation\n";
        return 1;
    }

    for (const auto* forbidden : {
             "m_pool->initialize_sync()",
             "m_pool->acquire_sync(",
             "std::condition_variable",
             "暂时创建未连接的客户端",
             "No available connections",
         }) {
        if (contains(pool_header, forbidden) || contains(pool_source, forbidden) ||
            contains(pool_awaitable_header, forbidden) ||
            contains(pool_awaitable_inline, forbidden)) {
            std::cerr << "redis pool must not use old blocking/unconnected placeholder path: "
                      << forbidden << "\n";
            return 1;
        }
    }

    if (contains(client_header, "struct RedisExchangeMachine") ||
        contains(client_header, "struct RedisConnectMachine") ||
        contains(client_source, "RedisExchangeMachine<ResultT>::advance") ||
        contains(client_source, "RedisConnectMachine::advance") ||
        !contains(client_awaitable_header, "struct RedisExchangeMachine") ||
        !contains(client_awaitable_header, "struct RedisConnectMachine") ||
        !contains(client_awaitable_inline, "RedisExchangeMachine<ResultT>::advance") ||
        !contains(client_awaitable_inline, "RedisConnectMachine::advance")) {
        std::cerr << "redis client awaitable declarations/definitions must live in details/awaitable files\n";
        return 1;
    }

    for (const auto* awaitable : {
             "PoolInitializeAwaitable",
             "PoolAcquireAwaitable",
             "RedissPoolInitializeAwaitable",
             "RedissPoolAcquireAwaitable",
    }) {
        const std::string declaration = std::string("class ") + awaitable;
        if (has_class_definition(pool_header, awaitable) ||
            !has_class_definition(pool_awaitable_header, awaitable)) {
            std::cerr << "redis pool awaitable declarations must live in details/pool_awaitable.h: "
                      << declaration << "\n";
            return 1;
        }
    }
    if (contains(pool_source, "PoolAcquireAwaitable::prepare_suspend") ||
        !contains(pool_awaitable_inline, "PoolAcquireAwaitable::prepare_suspend")) {
        std::cerr << "redis pool awaitable definitions must live in details/pool_awaitable.inl\n";
        return 1;
    }

    const auto redis_prepare_suspend =
        body_after(pool_awaitable_inline, "PoolAcquireAwaitable::prepare_suspend");
    const auto redis_await_resume =
        body_after(pool_awaitable_inline, "PoolAcquireAwaitable::await_resume");
    const auto redis_mark_timeout =
        body_after(pool_awaitable_inline, "PoolAcquireAwaitable::mark_timeout");
    const auto redis_await_suspend =
        body_after(pool_awaitable_header, "bool await_suspend(std::coroutine_handle<Promise> handle)");
    const auto rediss_prepare_suspend =
        body_after(pool_awaitable_inline, "RedissPoolAcquireAwaitable::prepare_suspend");
    const auto rediss_await_resume =
        body_after(pool_awaitable_inline, "RedissPoolAcquireAwaitable::await_resume");
    const auto rediss_mark_timeout =
        body_after(pool_awaitable_inline, "RedissPoolAcquireAwaitable::mark_timeout");

    for (const auto* forbidden : {"std::mutex", "std::lock_guard", "std::unique_lock"}) {
        if (contains(redis_prepare_suspend, forbidden) ||
            contains(redis_await_resume, forbidden) ||
            contains(redis_mark_timeout, forbidden) ||
            contains(redis_await_suspend, forbidden) ||
            contains(rediss_prepare_suspend, forbidden) ||
            contains(rediss_await_resume, forbidden) ||
            contains(rediss_mark_timeout, forbidden)) {
            std::cerr << "redis pool acquire coroutine path must not use blocking lock token: "
                      << forbidden << "\n";
            return 1;
        }
    }

    if (contains(rediss_prepare_suspend, "acquire_sync") ||
        contains(rediss_await_resume, "acquire_sync") ||
        contains(rediss_mark_timeout, "acquire_sync")) {
        std::cerr << "RedissPoolAcquireAwaitable acquire path must not call acquire_sync\n";
        return 1;
    }

    if (!contains(waiter_state_header, "try_complete_waiter") ||
        !contains(pool_source, "try_complete_waiter")) {
        std::cerr << "redis pool waiter timeout/release must use try_complete_waiter ownership transfer\n";
        return 1;
    }

    if (!contains(pool_header, "moodycamel::ConcurrentQueue")) {
        std::cerr << "redis async pool shared state must use non-blocking concurrent queues\n";
        return 1;
    }

    for (const auto* forbidden : {
             "std::queue<std::shared_ptr<PooledConnection>> m_available_connections",
             "std::queue<std::shared_ptr<detail::RedisPoolWaiter>> m_waiters",
             "std::vector<std::shared_ptr<PooledConnection>> m_all_connections",
             "std::queue<std::shared_ptr<PooledRedissConnection>> m_available_connections",
             "std::queue<std::shared_ptr<detail::RedissPoolWaiter>> m_waiters",
             "std::vector<std::shared_ptr<PooledRedissConnection>> m_all_connections",
         }) {
        if (contains(pool_header, forbidden)) {
            std::cerr << "redis async pool must not keep cross-thread shared state in blocking STL containers: "
                      << forbidden << "\n";
            return 1;
        }
    }

    for (const auto* forbidden : {
             "(void)m_pool->wake_one_waiter_from_available()",
             "(void)return_to_available",
             "(void)complete_one_waiter",
             "(void)drain_available_connections",
             "(void)wake_one_waiter_from_available",
         }) {
        if (contains(pool_source, forbidden)) {
            std::cerr << "redis pool must handle non-void state helper result explicitly: "
                      << forbidden << "\n";
            return 1;
        }
    }

    for (const auto* forbidden : {
             "m_is_initialized = true",
             "m_is_initialized = false",
             "m_is_shutting_down = true",
             "m_is_shutting_down = false",
         }) {
        if (contains(pool_source, forbidden)) {
            std::cerr << "redis pool must update atomic lifecycle flags with store(), not ignored operator=: "
                      << forbidden << "\n";
            return 1;
        }
    }

    for (const auto* forbidden : {
             "m_error.emplace(",
             "m_connect_awaitable.emplace(",
         }) {
        if (contains(pool_source, forbidden) || contains(pool_awaitable_inline, forbidden)) {
            std::cerr << "redis pool must bind and use optional emplace() return values explicitly: "
                      << forbidden << "\n";
            return 1;
        }
    }

    if (!contains(rediss_prepare_suspend, "connect(") &&
        !contains(pool_header, "RedissConnectOperation")) {
        std::cerr << "Rediss pool acquire path must run async connect before returning a new lease\n";
        return 1;
    }

    if (contains(session_source, "return std::unexpected(select_reply.error())")) {
        std::cerr << "selectDB unexpected reply shape must not read expected::error() on value path\n";
        return 1;
    }

    std::cout << "T22-RedisPoolSourceBoundaries PASS\n";
    return 0;
}
