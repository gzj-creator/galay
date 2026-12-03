/**
 * @file postgres_error.h
 * @brief PostgreSQL client error categories and server diagnostics.
 */

#ifndef GALAY_POSTGRES_ERROR_H
#define GALAY_POSTGRES_ERROR_H

#include <string>

namespace galay::postgres
{

enum class PostgresErrorType
{
    kSuccess,
    kConnection,
    kAuth,
    kQuery,
    kProtocol,
    kTimeout,
    kSend,
    kRecv,
    kConnectionClosed,
    kPreparedStmt,
    kTransaction,
    kServer,
    kInternal,
    kBufferOverflow,
    kInvalidParam,
};

class PostgresError
{
public:
    explicit PostgresError(PostgresErrorType type);
    PostgresError(PostgresErrorType type, std::string extra_message);
    PostgresError(PostgresErrorType type,
                  std::string sql_state,
                  std::string severity,
                  std::string server_message);

    [[nodiscard]] PostgresErrorType type() const noexcept;
    [[nodiscard]] std::string message() const;
    [[nodiscard]] const std::string& sql_state() const noexcept;
    [[nodiscard]] const std::string& severity() const noexcept;

private:
    std::string m_extra_message;
    std::string m_sql_state;
    std::string m_severity;
    PostgresErrorType m_type;
};

} // namespace galay::postgres

#endif // GALAY_POSTGRES_ERROR_H
