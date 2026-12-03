#include "postgres_error.h"

#include <utility>

namespace galay::postgres
{

PostgresError::PostgresError(PostgresErrorType type)
    : m_type(type)
{
}

PostgresError::PostgresError(PostgresErrorType type, std::string extra_message)
    : m_extra_message(std::move(extra_message))
    , m_type(type)
{
}

PostgresError::PostgresError(PostgresErrorType type,
                             std::string sql_state,
                             std::string severity,
                             std::string server_message)
    : m_extra_message(std::move(server_message))
    , m_sql_state(std::move(sql_state))
    , m_severity(std::move(severity))
    , m_type(type)
{
}

PostgresErrorType PostgresError::type() const noexcept
{
    return m_type;
}

const std::string& PostgresError::sql_state() const noexcept
{
    return m_sql_state;
}

const std::string& PostgresError::severity() const noexcept
{
    return m_severity;
}

std::string PostgresError::message() const
{
    std::string output;
    switch (m_type) {
    case PostgresErrorType::kSuccess:           output = "Success"; break;
    case PostgresErrorType::kConnection:        output = "Connection error"; break;
    case PostgresErrorType::kAuth:              output = "Authentication error"; break;
    case PostgresErrorType::kQuery:             output = "Query error"; break;
    case PostgresErrorType::kProtocol:          output = "Protocol error"; break;
    case PostgresErrorType::kTimeout:           output = "Timeout"; break;
    case PostgresErrorType::kSend:              output = "Send error"; break;
    case PostgresErrorType::kRecv:              output = "Receive error"; break;
    case PostgresErrorType::kConnectionClosed: output = "Connection closed"; break;
    case PostgresErrorType::kPreparedStmt:      output = "Prepared statement error"; break;
    case PostgresErrorType::kTransaction:        output = "Transaction error"; break;
    case PostgresErrorType::kServer:             output = "Server error"; break;
    case PostgresErrorType::kInternal:           output = "Internal error"; break;
    case PostgresErrorType::kBufferOverflow:    output = "Buffer overflow"; break;
    case PostgresErrorType::kInvalidParam:      output = "Invalid parameter"; break;
    default:                                output = "Unknown error"; break;
    }

    if (!m_severity.empty()) {
        output += " (severity=" + m_severity + ")";
    }
    if (!m_sql_state.empty()) {
        output += " (SQLSTATE=" + m_sql_state + ")";
    }
    if (!m_extra_message.empty()) {
        output += ": " + m_extra_message;
    }
    return output;
}

} // namespace galay::postgres
