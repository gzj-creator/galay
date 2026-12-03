#include "mongo_error.h"

namespace galay::mongo
{

MongoError::MongoError(MongoErrorType type)
    : m_type(type)
{
}

MongoError::MongoError(MongoErrorType type, std::string extra_msg)
    : m_type(type)
    , m_extra_msg(std::move(extra_msg))
{
}

MongoError::MongoError(MongoErrorType type, int32_t server_code, std::string server_msg)
    : m_type(type)
    , m_server_code(server_code)
    , m_extra_msg(std::move(server_msg))
{
}

MongoErrorType MongoError::type() const
{
    return m_type;
}

int32_t MongoError::server_code() const
{
    return m_server_code;
}

std::string MongoError::message() const
{
    std::string base;
    switch (m_type) {
    case MongoErrorType::kSuccess:           base = "Success"; break;
    case MongoErrorType::kConnection:        base = "Connection error"; break;
    case MongoErrorType::kAuth:              base = "Authentication error"; break;
    case MongoErrorType::kCommand:           base = "Command error"; break;
    case MongoErrorType::kProtocol:          base = "Protocol error"; break;
    case MongoErrorType::kTimeout:           base = "Timeout"; break;
    case MongoErrorType::kSend:              base = "Send error"; break;
    case MongoErrorType::kRecv:              base = "Receive error"; break;
    case MongoErrorType::kConnectionClosed: base = "Connection closed"; break;
    case MongoErrorType::kServer:            base = "Server error"; break;
    case MongoErrorType::kInternal:          base = "Internal error"; break;
    case MongoErrorType::kBufferOverflow:   base = "Buffer overflow"; break;
    case MongoErrorType::kInvalidParam:     base = "Invalid parameter"; break;
    case MongoErrorType::kUnsupported:       base = "Unsupported feature"; break;
    default:                            base = "Unknown error"; break;
    }

    if (m_server_code != 0) {
        base += " (code=" + std::to_string(m_server_code) + ")";
    }

    if (!m_extra_msg.empty()) {
        base += ": " + m_extra_msg;
    }

    return base;
}

} // namespace galay::mongo
