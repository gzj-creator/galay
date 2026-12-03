#include <galay/cpp/galay-postgres/base/postgres_config.h>
#include <galay/cpp/galay-postgres/base/postgres_error.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string_view>

using namespace std::chrono_literals;

namespace
{

void require(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void test_defaults_and_factories()
{
    using namespace galay::postgres;

    const PostgresConfig defaults = PostgresConfig::default_config();
    require(defaults.host == "127.0.0.1", "default host mismatch");
    require(defaults.port == 5432, "default port mismatch");
    require(defaults.username.empty(), "default username must be empty");
    require(defaults.password.empty(), "default password must be empty");
    require(defaults.database.empty(), "default database must be empty");
    require(defaults.application_name.empty(), "default application name must be empty");
    require(defaults.connect_timeout_ms == 5000, "default connect timeout mismatch");
    require(defaults.tcp_no_delay, "TCP_NODELAY must be enabled by default");

    const PostgresConfig created = PostgresConfig::create(
        "db.internal", 5544, "reader", "secret", "analytics");
    require(created.host == "db.internal", "factory host mismatch");
    require(created.port == 5544, "factory port mismatch");
    require(created.username == "reader", "factory username mismatch");
    require(created.password == "secret", "factory password mismatch");
    require(created.database == "analytics", "factory database mismatch");
    require(created.connect_timeout_ms == 5000, "factory must preserve timeout default");

    const AsyncPostgresConfig async_defaults{};
    require(!async_defaults.is_send_timeout_enabled(), "send timeout must be disabled by default");
    require(!async_defaults.is_recv_timeout_enabled(), "receive timeout must be disabled by default");
    require(async_defaults.buffer_size == 16384, "default receive buffer mismatch");
    require(async_defaults.result_row_reserve_hint == 0, "default row reserve mismatch");
    require(async_defaults.tcp_no_delay, "async TCP_NODELAY must be enabled by default");

    const AsyncPostgresConfig timed = AsyncPostgresConfig::with_timeout(250ms, 750ms);
    require(timed.is_send_timeout_enabled() && timed.send_timeout == 250ms,
            "send timeout factory mismatch");
    require(timed.is_recv_timeout_enabled() && timed.recv_timeout == 750ms,
            "receive timeout factory mismatch");

    const AsyncPostgresConfig untimed = AsyncPostgresConfig::no_timeout();
    require(!untimed.is_send_timeout_enabled() && !untimed.is_recv_timeout_enabled(),
            "noTimeout must disable both directions");
}

void test_error_mapping_and_server_metadata()
{
    using namespace galay::postgres;

    constexpr std::array<PostgresErrorType, 15> kTypes{
        PostgresErrorType::kSuccess,
        PostgresErrorType::kConnection,
        PostgresErrorType::kAuth,
        PostgresErrorType::kQuery,
        PostgresErrorType::kProtocol,
        PostgresErrorType::kTimeout,
        PostgresErrorType::kSend,
        PostgresErrorType::kRecv,
        PostgresErrorType::kConnectionClosed,
        PostgresErrorType::kPreparedStmt,
        PostgresErrorType::kTransaction,
        PostgresErrorType::kServer,
        PostgresErrorType::kInternal,
        PostgresErrorType::kBufferOverflow,
        PostgresErrorType::kInvalidParam,
    };

    for (PostgresErrorType type : kTypes) {
        const PostgresError error(type);
        require(error.type() == type, "error type accessor mismatch");
        require(!error.message().empty(), "every public error type needs a message");
        require(error.sql_state().empty(), "local errors must not have SQLSTATE");
        require(error.severity().empty(), "local errors must not have severity");
    }

    const PostgresError detailed(PostgresErrorType::kProtocol, "invalid message length");
    require(detailed.message().find("invalid message length") != std::string::npos,
            "detail must be retained in formatted error message");

    const PostgresError server(PostgresErrorType::kServer,
                               "42601",
                               "ERROR",
                               "syntax error at or near SELECT");
    require(server.sql_state() == "42601", "server SQLSTATE mismatch");
    require(server.severity() == "ERROR", "server severity mismatch");
    require(server.message().find("42601") != std::string::npos,
            "formatted server error must include SQLSTATE");
    require(server.message().find("syntax error") != std::string::npos,
            "formatted server error must include server message");

    const PostgresError unknown(static_cast<PostgresErrorType>(999));
    require(unknown.message().find("Unknown") != std::string::npos,
            "unknown enum values need a deterministic message");
}

} // namespace

int main()
{
    test_defaults_and_factories();
    test_error_mapping_and_server_metadata();
    return EXIT_SUCCESS;
}
