#include "mysql_error.h"

namespace galay::mysql
{

MysqlError::MysqlError(MysqlErrorType type)
    : m_type(type)
{
}

MysqlError::MysqlError(MysqlErrorType type, std::string extra_msg)
    : m_extra_msg(std::move(extra_msg)), m_type(type)
{
}

MysqlError::MysqlError(MysqlErrorType type, uint16_t server_errno, std::string server_msg)
    : m_extra_msg(std::move(server_msg)), m_type(type), m_server_errno(server_errno)
{
}

MysqlErrorType MysqlError::type() const
{
    return m_type;
}

uint16_t MysqlError::server_errno() const
{
    return m_server_errno;
}

std::string MysqlError::message() const
{
    std::string base;
    switch (m_type) {
    case MysqlErrorType::kSuccess:          base = "Success"; break;
    case MysqlErrorType::kConnection:       base = "Connection error"; break;
    case MysqlErrorType::kAuth:             base = "Authentication error"; break;
    case MysqlErrorType::kQuery:            base = "Query error"; break;
    case MysqlErrorType::kProtocol:         base = "Protocol error"; break;
    case MysqlErrorType::kTimeout:          base = "Timeout"; break;
    case MysqlErrorType::kSend:             base = "Send error"; break;
    case MysqlErrorType::kRecv:             base = "Receive error"; break;
    case MysqlErrorType::kConnectionClosed:base = "Connection closed"; break;
    case MysqlErrorType::kPreparedStmt:    base = "Prepared statement error"; break;
    case MysqlErrorType::kTransaction:      base = "Transaction error"; break;
    case MysqlErrorType::kServer:           base = "Server error"; break;
    case MysqlErrorType::kInternal:         base = "Internal error"; break;
    case MysqlErrorType::kBufferOverflow:  base = "Buffer overflow"; break;
    case MysqlErrorType::kInvalidParam:    base = "Invalid parameter"; break;
    default:                           base = "unknown error"; break;
    }
    if (m_server_errno != 0) {
        base += " (errno=" + std::to_string(m_server_errno) + ")";
    }
    if (!m_extra_msg.empty()) {
        base += ": " + m_extra_msg;
    }
    return base;
}

} // namespace galay::mysql
