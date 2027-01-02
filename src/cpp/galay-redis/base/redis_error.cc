#include "redis_error.h"
#include <array>
#include <utility>

namespace galay::redis
{
    static constexpr std::array<const char*, 21> msg = {{
        "success",
        "url invalid error",
        "host invalid error",
        "port invalid error",
        "db index invalid error",
        "address type invalid error",
        "version invalid error",
        "connection error",
        "free redis object error",
        "command error",
        "timeout error",
        "auth error",
        "invalid error",
        "unknown error",
        "parse error",
        "send error",
        "recv error",
        "buffer overflow error",
        "network error",
        "connection closed",
        "internal error",
    }};


    RedisError::RedisError(RedisErrorType type)
        : m_type(type)
    {
    }

    RedisError::RedisError(RedisErrorType type, std::string extra_msg)
        : m_extra_msg(std::move(extra_msg))
        , m_type(type)
    {
    }

    RedisError::RedisError(const galay::kernel::IOError& io_error)
        : m_type(RedisErrorType::kNetwork)
    {
        using galay::kernel::IOError;
        using namespace galay::kernel;

        if (IOError::contains(io_error.code(), kTimeout)) {
            m_type = RedisErrorType::kTimeout;
        } else if (IOError::contains(io_error.code(), kDisconnectError) ||
                   IOError::contains(io_error.code(), kClosed)) {
            m_type = RedisErrorType::kConnectionClosed;
        } else if (IOError::contains(io_error.code(), kNotRunningOnIOScheduler) ||
                   IOError::contains(io_error.code(), kNotReady) ||
                   IOError::contains(io_error.code(), kOutOfMemory)) {
            m_type = RedisErrorType::kInternal;
        } else {
            m_type = RedisErrorType::kConnection;
        }

        try {
            m_extra_msg = io_error.message();
        } catch (...) {
        }
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    RedisError::RedisError(const galay::ssl::SslError& ssl_error)
        : m_type(RedisErrorType::kConnection)
    {
        using galay::ssl::SslErrorCode;

        switch (ssl_error.code()) {
        case SslErrorCode::kTimeout:
        case SslErrorCode::kHandshakeTimeout:
            m_type = RedisErrorType::kTimeout;
            break;
        case SslErrorCode::kPeerClosed:
            m_type = RedisErrorType::kConnectionClosed;
            break;
        case SslErrorCode::kReadFailed:
            m_type = RedisErrorType::kRecv;
            break;
        case SslErrorCode::kWriteFailed:
            m_type = RedisErrorType::kSend;
            break;
        case SslErrorCode::kVerificationFailed:
        case SslErrorCode::kHandshakeFailed:
        case SslErrorCode::kSNISetFailed:
            m_type = RedisErrorType::kConnection;
            break;
        default:
            m_type = RedisErrorType::kConnection;
            break;
        }

        try {
            m_extra_msg = ssl_error.message();
        } catch (...) {
        }
    }
#endif

    RedisErrorType RedisError::type() const
    {
        return m_type;
    }

    std::string RedisError::message() const
    {
        auto idx = static_cast<size_t>(m_type);
        const char* base_msg = (idx < msg.size()) ? msg[idx] : "unknown error";
        try {
            if (!m_extra_msg.empty()) {
                return std::string(base_msg) + " extra:" + m_extra_msg;
            }
            return base_msg;
        } catch (...) {
            try {
                return base_msg;
            } catch (...) {
                return {};
            }
        }
    }
}
