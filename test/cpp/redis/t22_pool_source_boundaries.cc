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

bool is_ident_char(char ch) noexcept
{
    const unsigned char u = static_cast<unsigned char>(ch);
    return std::isalnum(u) != 0 || ch == '_';
}

std::string strip_comments_and_literals(const std::string& src)
{
    std::string out;
    out.reserve(src.size());
    size_t i = 0;
    const size_t n = src.size();
    while (i < n) {
        if (src[i] == '/' && i + 1 < n && src[i + 1] == '/') {
            while (i < n && src[i] != '\n') {
                ++i;
            }
            if (i < n) {
                out.push_back('\n');
                ++i;
            }
            continue;
        }
        if (src[i] == '/' && i + 1 < n && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') {
                    out.push_back('\n');
                }
                ++i;
            }
            i = (i + 1 < n) ? (i + 2) : n;
            out.push_back(' ');
            continue;
        }
        if (src[i] == 'R' && i + 1 < n && src[i + 1] == '"' &&
            (i == 0 || !is_ident_char(src[i - 1]))) {
            const size_t delim_start = i + 2;
            const size_t paren = src.find('(', delim_start);
            if (paren != std::string::npos) {
                const std::string end_seq = ")" + src.substr(delim_start, paren - delim_start) + "\"";
                const size_t end_pos = src.find(end_seq, paren + 1);
                out.push_back(' ');
                if (end_pos == std::string::npos) {
                    break;
                }
                for (size_t k = i; k < end_pos + end_seq.size(); ++k) {
                    if (src[k] == '\n') {
                        out.push_back('\n');
                    }
                }
                i = end_pos + end_seq.size();
                continue;
            }
        }
        if (src[i] == '"' || src[i] == '\'') {
            const char quote = src[i++];
            out.push_back(' ');
            while (i < n) {
                if (src[i] == '\\' && i + 1 < n) {
                    i += 2;
                    continue;
                }
                if (src[i] == '\n') {
                    out.push_back('\n');
                }
                if (src[i] == quote) {
                    ++i;
                    break;
                }
                ++i;
            }
            continue;
        }
        out.push_back(src[i++]);
    }
    return out;
}

bool contains_coroutine_keyword_token(std::string_view body)
{
    for (const std::string_view kw : {"co_await", "co_return", "co_yield"}) {
        size_t pos = 0;
        while ((pos = body.find(kw, pos)) != std::string_view::npos) {
            const bool left_ok = (pos == 0) || !is_ident_char(body[pos - 1]);
            const size_t after = pos + kw.size();
            const bool right_ok = (after >= body.size()) || !is_ident_char(body[after]);
            if (left_ok && right_ok) {
                return true;
            }
            pos = after;
        }
    }
    return false;
}

bool find_coroutine_lambda_in_file(const std::filesystem::path& path, size_t& out_line)
{
    const std::string stripped = strip_comments_and_literals(read_file(path));
    const size_t n = stripped.size();

    auto skip_ws = [&](size_t pos) {
        while (pos < n && std::isspace(static_cast<unsigned char>(stripped[pos])) != 0) {
            ++pos;
        }
        return pos;
    };

    auto match_balanced = [&](size_t pos, char open_ch, char close_ch) -> size_t {
        if (pos >= n || stripped[pos] != open_ch) {
            return std::string::npos;
        }
        size_t depth = 0;
        for (size_t i = pos; i < n; ++i) {
            if (stripped[i] == open_ch) {
                ++depth;
            } else if (stripped[i] == close_ch) {
                --depth;
                if (depth == 0) {
                    return i + 1;
                }
            }
        }
        return std::string::npos;
    };

    for (size_t i = 0; i < n; ++i) {
        if (stripped[i] != '[') {
            continue;
        }
        // Skip C++ attributes [[...]] and array subscripts expr[...]
        if (i + 1 < n && stripped[i + 1] == '[') {
            ++i;
            continue;
        }
        size_t prev = i;
        while (prev > 0 && std::isspace(static_cast<unsigned char>(stripped[prev - 1])) != 0) {
            --prev;
        }
        if (prev > 0) {
            const char p = stripped[prev - 1];
            if (is_ident_char(p) || p == ')' || p == ']' || p == '>') {
                continue;
            }
        }

        size_t cur = match_balanced(i, '[', ']');
        if (cur == std::string::npos) {
            continue;
        }
        cur = skip_ws(cur);

        // Optional template parameter list <...>
        if (cur < n && stripped[cur] == '<') {
            cur = match_balanced(cur, '<', '>');
            if (cur == std::string::npos) {
                continue;
            }
            cur = skip_ws(cur);
        }

        // Optional parameter list (...)
        if (cur < n && stripped[cur] == '(') {
            cur = match_balanced(cur, '(', ')');
            if (cur == std::string::npos) {
                continue;
            }
            cur = skip_ws(cur);
        }

        // Scan specifiers / trailing return type until '{' or statement terminator
        size_t brace_pos = std::string::npos;
        size_t scan = cur;
        int angle_depth = 0;
        int paren_depth = 0;
        while (scan < n) {
            const char ch = stripped[scan];
            if (ch == '(') {
                ++paren_depth;
            } else if (ch == ')') {
                if (paren_depth == 0) {
                    break;
                }
                --paren_depth;
            } else if (ch == '<') {
                ++angle_depth;
            } else if (ch == '>') {
                if (scan > 0 && stripped[scan - 1] == '-') {
                    // Arrow '->'
                } else if (angle_depth > 0) {
                    --angle_depth;
                }
            } else if (ch == '{' && angle_depth == 0 && paren_depth == 0) {
                brace_pos = scan;
                break;
            } else if ((ch == ';' || ch == '}') && angle_depth == 0 && paren_depth == 0) {
                break;
            }
            ++scan;
        }
        if (brace_pos == std::string::npos) {
            continue;
        }
        const size_t body_end = match_balanced(brace_pos, '{', '}');
        if (body_end == std::string::npos) {
            continue;
        }
        const std::string_view body(stripped.data() + brace_pos, body_end - brace_pos);
        if (contains_coroutine_keyword_token(body)) {
            out_line = 1;
            for (size_t k = 0; k < i; ++k) {
                if (stripped[k] == '\n') {
                    ++out_line;
                }
            }
            return true;
        }
    }
    return false;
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

    if (contains(pool_source, "emplace_optional") ||
        contains(pool_awaitable_inline, "emplace_optional")) {
        std::cerr << "redis pool must not retain tautological emplace_optional helper\n";
        return 1;
    }

    if (!contains(pool_source, "std::string_view message) noexcept")) {
        std::cerr << "set_acquire_error must take std::string_view and be noexcept\n";
        return 1;
    }

    // REDIS-R2-02: RedissClientImpl::reset_socket must enable m_track_owner_scheduler
    const auto rediss_reset_socket_body =
        body_after(client_source, "std::expected<void, RedisError> reset_socket(IPType ip_type, std::string_view server_name)");
    if (!contains(rediss_reset_socket_body, "m_track_owner_scheduler = true")) {
        std::cerr << "RedissClientImpl::reset_socket must set ctrl->m_track_owner_scheduler = true\n";
        return 1;
    }

    // REDIS-R2-03: BasicPoolAcquireAwaitable::prepare_suspend_impl try/catch & slot cleanup
    const auto prepare_suspend_body =
        body_after(pool_awaitable_inline, "BasicPoolAcquireAwaitable<PoolT, DerivedT>::prepare_suspend_impl(");
    if (!contains(prepare_suspend_body, "try {") ||
        !contains(prepare_suspend_body, "catch (...)") ||
        !contains(prepare_suspend_body, "destroy_connection_slot(m_connection)")) {
        std::cerr << "prepare_suspend_impl must guard allocations with try/catch and destroy m_connection on failure\n";
        return 1;
    }

    // REDIS-R2-04: drain_available_connections & 6 pool maintenance methods try/catch boundaries
    for (const auto* sig : {
             "detail::RedisPoolState<ClientT, ConfigT>::drain_available_connections(",
             "detail::RedisPoolState<ClientT, ConfigT>::trigger_health_check()",
             "detail::RedisPoolState<ClientT, ConfigT>::trigger_idle_cleanup()",
             "detail::RedisPoolState<ClientT, ConfigT>::warmup()",
             "detail::RedisPoolState<ClientT, ConfigT>::cleanup_unhealthy_connections()",
             "detail::RedisPoolState<ClientT, ConfigT>::expand_pool(",
             "detail::RedisPoolState<ClientT, ConfigT>::shrink_pool(",
         }) {
        const auto fn_body = body_after(pool_source, sig);
        if (!contains(fn_body, "try {") || !contains(fn_body, "catch (...)")) {
            std::cerr << "pool method missing boundary try/catch: " << sig << "\n";
            return 1;
        }
    }

    // REDIS-R2-05: Topology client non-coroutine public runtime methods try/catch boundaries
    for (const auto* sig : {
             "BasicRedisMasterSlaveClient<ClientT>::set_sentinel_master_name(",
             "BasicRedisMasterSlaveClient<ClientT>::batch(",
             "BasicRedisClusterClient<ClientT>::set_slot_range(",
             "BasicRedisClusterClient<ClientT>::batch(",
         }) {
        const auto fn_body = body_after(topology_source, sig);
        if (!contains(fn_body, "try {") || !contains(fn_body, "catch (...)")) {
            std::cerr << "topology method missing boundary try/catch: " << sig << "\n";
            return 1;
        }
    }

    // REDIS-R2-08: start_cold_dns copies host inside try before arming token; cancel_cold_dns_token checks null
    const auto cancel_cold_dns_body =
        body_after(client_awaitable_inline, "detail::BasicRedisConnectOperation<Traits>::cancel_cold_dns_token() noexcept");
    if (!contains(cancel_cold_dns_body, "m_cold_params != nullptr")) {
        std::cerr << "cancel_cold_dns_token must guard m_cold_params != nullptr before dereferencing\n";
        return 1;
    }
    const auto start_cold_dns_body =
        body_after(client_awaitable_inline, "detail::BasicRedisConnectOperation<Traits>::start_cold_dns(");
    const auto host_copy_pos = start_cold_dns_body.find("host_copy = m_cold_params->host");
    const auto arm_token_pos = start_cold_dns_body.find("m_cold_live_token = live_token");
    if (host_copy_pos == std::string::npos || arm_token_pos == std::string::npos ||
        host_copy_pos > arm_token_pos) {
        std::cerr << "start_cold_dns must copy m_cold_params->host inside try before arming m_cold_live_token\n";
        return 1;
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

    if (contains(client_source, "ready_socket")) {
        std::cerr << "RedissClientImpl must not retain obsolete ready_socket wrapper\n";
        return 1;
    }
    const auto rediss_shutdown_body =
        body_after(client_source, "void RedissClient::shutdown_socket() noexcept");
    if (contains(rediss_shutdown_body, "set_closed(") ||
        contains(rediss_shutdown_body, "reset_protocol_state(")) {
        std::cerr << "RedissClient::shutdown_socket must not mutate non-atomic protocol state off-owner\n";
        return 1;
    }

    // REDIS-R3-01: pool await_suspend post-arm guard, PoolWaitTimeoutTimer, arm_io_waker, and OOM cleanup
    if (!contains(redis_await_suspend, "if (action == SuspendAction::Wait)") ||
        !contains(redis_await_suspend, "return finalize_wait_suspend();")) {
        std::cerr << "BasicPoolAcquireAwaitable::await_suspend must guard finalize_wait_suspend() with action == SuspendAction::Wait\n";
        return 1;
    }
    const auto pool_arm_timeout_body =
        body_after(pool_awaitable_inline, "BasicPoolAcquireAwaitable<PoolT, DerivedT>::arm_config_timeout(");
    if (contains(pool_arm_timeout_body, "arm_waker()") ||
        !contains(pool_arm_timeout_body, "arm_io_waker()") ||
        !contains(pool_arm_timeout_body, "PoolWaitTimeoutTimer")) {
        std::cerr << "BasicPoolAcquireAwaitable::arm_config_timeout must use PoolWaitTimeoutTimer on Wait and arm_io_waker() on Connect\n";
        return 1;
    }
    const auto pool_wait_timer_body =
        body_after(pool_awaitable_inline, "class PoolWaitTimeoutTimer final : public galay::kernel::Timer");
    if (!contains(pool_wait_timer_body, "std::weak_ptr<WaiterT>") ||
        !contains(pool_wait_timer_body, "cancelled()") ||
        !contains(pool_wait_timer_body, "galay::kernel::Timer::handle_timeout()") ||
        !contains(pool_wait_timer_body, "try_complete_waiter") ||
        !contains(pool_wait_timer_body, "wake_pool_waiter")) {
        std::cerr << "PoolWaitTimeoutTimer must hold weak_ptr, check cancelled(), call Timer::handle_timeout(), and arbitrate via try_complete_waiter\n";
        return 1;
    }
    const auto pool_abort_timeout_body =
        body_after(pool_awaitable_inline, "BasicPoolAcquireAwaitable<PoolT, DerivedT>::abort_for_immediate_timeout(");
    if (!contains(pool_abort_timeout_body, "try {") ||
        !contains(pool_abort_timeout_body, "catch (...)") ||
        !contains(pool_abort_timeout_body, "m_connect_awaitable.reset()") ||
        !contains(pool_abort_timeout_body, "destroy_connection_slot(m_connection)")) {
        std::cerr << "abort_for_immediate_timeout must catch mark_timeout exceptions and clean up Creating slot\n";
        return 1;
    }

    // REDIS-R3-02: TimeoutTimer allocation try/catch boundaries in exchange & pool awaitables
    const auto exchange_arm_timeout_body =
        body_after(client_awaitable_inline, "detail::BasicRedisExchangeOperation<Traits>::arm_initial_config_timeout(");
    if (!contains(exchange_arm_timeout_body, "try {") ||
        !contains(exchange_arm_timeout_body, "catch (...)") ||
        !contains(exchange_arm_timeout_body, "remove_timed_out_io_registration") ||
        !contains(exchange_arm_timeout_body, "m_op->mark_timeout()")) {
        std::cerr << "BasicRedisExchangeOperation::arm_initial_config_timeout must catch TimeoutTimer::create failures and undo IO registration\n";
        return 1;
    }
    if (!contains(pool_arm_timeout_body, "try {") ||
        !contains(pool_arm_timeout_body, "catch (...)") ||
        !contains(pool_arm_timeout_body, "abort_for_immediate_timeout(scheduler)")) {
        std::cerr << "BasicPoolAcquireAwaitable::arm_config_timeout must catch timer creation failures and abort cleanly\n";
        return 1;
    }

    // REDIS-R3-03: ExchangeMachine catch(...) blocks must close client/impl before kInternal
    const auto redis_exchange_advance_body =
        body_after(client_awaitable_inline, "detail::RedisExchangeMachine<ResultT>::advance()");
    const auto redis_exchange_catch_pos = redis_exchange_advance_body.rfind("catch (...)");
    if (redis_exchange_catch_pos == std::string::npos ||
        !contains(redis_exchange_advance_body.substr(redis_exchange_catch_pos), "m_state.client->set_closed(true)")) {
        std::cerr << "RedisExchangeMachine::advance catch(...) must call m_state.client->set_closed(true)\n";
        return 1;
    }
    const auto rediss_exchange_advance_body =
        body_after(client_source, "RedissExchangeMachineT<ResultT>::advance()");
    const auto rediss_exchange_catch_pos = rediss_exchange_advance_body.rfind("catch (...)");
    if (rediss_exchange_catch_pos == std::string::npos ||
        !contains(rediss_exchange_advance_body.substr(rediss_exchange_catch_pos), "m_state.impl->active_exchange_in_send = false") ||
        !contains(rediss_exchange_advance_body.substr(rediss_exchange_catch_pos), "m_state.impl->set_closed(true)")) {
        std::cerr << "RedissExchangeMachineT::advance catch(...) must reset active_exchange_in_send and call set_closed(true)\n";
        return 1;
    }

    // REDIS-R3-04: flush_owner_lifo_on_owner must validate popped connections before delivery/requeue
    const auto flush_lifo_body =
        body_after(pool_source, "detail::RedisPoolState<ClientT, ConfigT>::flush_owner_lifo_on_owner() noexcept");
    if (!contains(flush_lifo_body, "conn->is_closed()") ||
        !contains(flush_lifo_body, "!conn->is_healthy()") ||
        !contains(flush_lifo_body, "conn->is_dirty()") ||
        !contains(flush_lifo_body, "destroy_connection_slot(conn)")) {
        std::cerr << "flush_owner_lifo_on_owner must validate is_closed/is_healthy/is_dirty and destroy invalid slots\n";
        return 1;
    }

    // REDIS-R3-05: BasicRedisConnectOperation::await_ready fast-path DNS error try/catch boundary
    const auto connect_await_ready_body =
        body_after(client_awaitable_inline, "detail::BasicRedisConnectOperation<Traits>::await_ready()");
    if (!contains(connect_await_ready_body, "try {") ||
        !contains(connect_await_ready_body, "catch (...)") ||
        !contains(connect_await_ready_body, "RedisError(RedisErrorType::kHostInvalid)")) {
        std::cerr << "BasicRedisConnectOperation::await_ready must guard DNS error string construction with try/catch\n";
        return 1;
    }

    // REDIS-R4-01: arm_config_timeout must handle State::Waiting via PoolWaitTimeoutTimer before InlineIoTimeoutTimer
    const auto waiting_branch_pos = pool_arm_timeout_body.find("if (m_state == State::Waiting)");
    const auto inline_timer_pos = pool_arm_timeout_body.find("m_config_inline_timer");
    if (waiting_branch_pos == std::string::npos || inline_timer_pos == std::string::npos ||
        waiting_branch_pos > inline_timer_pos) {
        std::cerr << "BasicPoolAcquireAwaitable::arm_config_timeout must check State::Waiting before m_config_inline_timer\n";
        return 1;
    }

    // REDIS-R4-02: check_and_apply_config_timeout and BasicRedisConnectOperation::mark_timeout noexcept/OOM boundaries
    const auto check_timeout_body =
        body_after(pool_awaitable_inline, "BasicPoolAcquireAwaitable<PoolT, DerivedT>::check_and_apply_config_timeout() noexcept");
    if (!contains(check_timeout_body, "try {") ||
        !contains(check_timeout_body, "catch (...)") ||
        !contains(check_timeout_body, "destroy_connection_slot(m_connection)") ||
        !contains(check_timeout_body, "m_error.emplace(RedisErrorType::kTimeout)")) {
        std::cerr << "check_and_apply_config_timeout must guard mark_timeout() with try/catch, slot cleanup, and allocation-free kTimeout\n";
        return 1;
    }
    const auto connect_mark_timeout_body =
        body_after(client_awaitable_inline, "detail::BasicRedisConnectOperation<Traits>::mark_timeout()");
    if (!contains(connect_mark_timeout_body, "try {") ||
        !contains(connect_mark_timeout_body, "catch (...)") ||
        !contains(connect_mark_timeout_body, "RedisError(RedisErrorType::kTimeout)")) {
        std::cerr << "BasicRedisConnectOperation::mark_timeout must guard kTimeoutMessage construction with allocation-free kTimeout fallback\n";
        return 1;
    }

    // REDIS-R4-03: BasicRedisClusterClient::should_auto_refresh overflow guard before ns multiplication
    const auto should_auto_refresh_body =
        body_after(topology_source, "BasicRedisClusterClient<ClientT>::should_auto_refresh() const noexcept");
    const auto overflow_guard_pos = should_auto_refresh_body.find("std::numeric_limits<int64_t>::max() / 1'000'000LL");
    const auto ns_mul_pos = should_auto_refresh_body.find("* 1'000'000LL");
    if (overflow_guard_pos == std::string::npos || ns_mul_pos == std::string::npos ||
        overflow_guard_pos > ns_mul_pos) {
        std::cerr << "BasicRedisClusterClient::should_auto_refresh must guard int64_t overflow before multiplying by 1'000'000LL\n";
        return 1;
    }

    for (const auto& dir : {root / "src/cpp/galay-redis", root / "test/cpp/redis"}) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(dir)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            const auto ext = entry.path().extension();
            if (ext != ".h" && ext != ".inl" && ext != ".cc") {
                continue;
            }
            if (entry.path().filename() == "t22_pool_source_boundaries.cc") {
                continue;
            }
            size_t bad_line = 0;
            if (find_coroutine_lambda_in_file(entry.path(), bad_line)) {
                std::cerr << "forbidden coroutine lambda detected at "
                          << entry.path() << ":" << bad_line << "\n";
                return 1;
            }
        }
    }

    std::cout << "T22-RedisPoolSourceBoundaries PASS\n";
    return 0;
}
