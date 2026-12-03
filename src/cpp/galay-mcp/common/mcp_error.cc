#include "mcp_error.h"
#include "mcp_base.h"
#include <sstream>

namespace galay::mcp {

std::string McpError::to_string() const {
    std::ostringstream oss;
    oss << "McpError[" << static_cast<int>(m_code) << "]: " << m_message;
    if (!m_details.empty()) {
        oss << " (" << m_details << ")";
    }
    return oss.str();
}

int McpError::to_json_rpc_error_code() const {
    switch (m_code) {
        case McpErrorCode::kParseError:
            return ErrorCodes::PARSE_ERROR;
        case McpErrorCode::kInvalidRequest:
            return ErrorCodes::INVALID_REQUEST;
        case McpErrorCode::kMethodNotFound:
        case McpErrorCode::kInvalidMethod:
            return ErrorCodes::METHOD_NOT_FOUND;
        case McpErrorCode::kInvalidTransportMode:
            return ErrorCodes::INVALID_REQUEST;
        case McpErrorCode::kUnauthorized:
            return ErrorCodes::INVALID_REQUEST;
        case McpErrorCode::kPayloadTooLarge:
            return ErrorCodes::INVALID_REQUEST;
        case McpErrorCode::kInvalidParams:
            return ErrorCodes::INVALID_PARAMS;
        case McpErrorCode::kInternalError:
        case McpErrorCode::kToolExecutionFailed:
        case McpErrorCode::kInitializationFailed:
        case McpErrorCode::kReadError:
        case McpErrorCode::kWriteError:
        case McpErrorCode::kTimeout:
        case McpErrorCode::kCancelled:
        case McpErrorCode::kOverload:
            return ErrorCodes::INTERNAL_ERROR;
        default:
            return ErrorCodes::INTERNAL_ERROR;
    }
}

} // namespace galay::mcp
