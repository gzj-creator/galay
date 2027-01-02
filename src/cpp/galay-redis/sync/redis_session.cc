#include "redis_session.h"
#include "../base/redis_log.h"
#include "../base/redis_url.h"

#include <array>
#include <utility>

namespace galay::redis
{
    namespace
    {
        [[nodiscard]] constexpr bool is_valid_sync_client_name(std::string_view name) noexcept
        {
            for (const unsigned char ch : name) {
                if (ch <= 0x20U || ch == 0x7FU) {
                    return false;
                }
            }
            return true;
        }
    } // namespace

    RedisSession::RedisSession(RedisSessionConfig config)
        : m_config(std::move(config))
    {
        try {
            m_connection = std::make_unique<protocol::Connection>();
        } catch (...) {
        }
    }

    RedisSession::RedisSession(RedisSession&& other) noexcept = default;

    RedisSession& RedisSession::operator=(RedisSession&& other) noexcept = default;

    std::expected<void, RedisError> RedisSession::connect()
    {
        return connect(m_config.host,
                       m_config.port,
                       m_config.username,
                       m_config.password,
                       m_config.db_index,
                       m_config.version,
                       m_config.client_name);
    }

    // redis://[username:password@]host[:port][/db_index][?version=3&client_name=app]
    std::expected<void, RedisError> RedisSession::connect(const std::string& url)
    {
        try {
            auto parsed = detail::parse_redis_url(url, "redis", 6379);
            if (!parsed) {
                REDIS_LOG_ERROR("[client]", "[Redis url is invalid: {}]", parsed.error().message());
                return std::unexpected(parsed.error());
            }

            const int version = parsed->has_version ? parsed->version : m_config.version;
            const std::string_view client_name = !parsed->client_name.empty()
                ? std::string_view(parsed->client_name)
                : std::string_view(m_config.client_name);
            return connect(parsed->host,
                           parsed->port,
                           parsed->username,
                           parsed->password,
                           parsed->db_index,
                           version,
                           client_name);
        } catch (...) {
            if (m_connection) {
                m_connection->disconnect();
            }
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    std::expected<void, RedisError> RedisSession::connect(const std::string& ip,
                                                          int32_t port,
                                                          const std::string& username,
                                                          const std::string& password)
    {
        return connect(ip, port, username, password, 0, m_config.version, m_config.client_name);
    }

    std::expected<void, RedisError> RedisSession::connect(const std::string& ip,
                                                          int32_t port,
                                                          const std::string& username,
                                                          const std::string& password,
                                                          int32_t db_index)
    {
        return connect(ip, port, username, password, db_index, m_config.version, m_config.client_name);
    }

    std::expected<void, RedisError> RedisSession::connect(const std::string& ip,
                                                          int32_t port,
                                                          const std::string& username,
                                                          const std::string& password,
                                                          int32_t db_index,
                                                          int version,
                                                          std::string_view client_name)
    {
        try {
        if (ip.empty()) {
            return std::unexpected(RedisError(RedisErrorType::kHostInvalid, "Redis host is empty"));
        }
        if (port <= 0 || port > 65535) {
            return std::unexpected(RedisError(RedisErrorType::kPortInvalid, "Redis port out of range"));
        }
        if (db_index < 0) {
            return std::unexpected(RedisError(RedisErrorType::kDbIndexInvalid, "Redis db_index cannot be negative"));
        }
        if (version != 2 && version != 3) {
            return std::unexpected(RedisError(RedisErrorType::kVersionInvalid, "Unsupported RESP version"));
        }
        if (!is_valid_sync_client_name(client_name)) {
            return std::unexpected(RedisError(
                RedisErrorType::kInvalid,
                "Redis client_name must not contain whitespace or control characters"));
        }
        if (!m_connection) {
            m_connection = std::make_unique<protocol::Connection>();
        }

        const uint32_t timeout_ms = m_config.connect_timeout_ms;
        auto connect_result = m_connection->connect(ip, port, timeout_ms, m_config.tcp_no_delay);
        if (!connect_result) {
            REDIS_LOG_ERROR("[client]",
                            "[Redis connect to {}:{} failed, error is {}]",
                            ip.c_str(),
                            port,
                            connect_result.error().message());
            return connect_result;
        }

        if (m_config.send_timeout_ms > 0 || m_config.recv_timeout_ms > 0) {
            auto timeout_result = m_connection->set_io_timeouts(
                m_config.send_timeout_ms,
                m_config.recv_timeout_ms);
            if (!timeout_result) {
                m_connection->disconnect();
                return timeout_result;
            }
        }

        REDIS_LOG_INFO("[client]", "[Redis connect to {}:{}]", ip.c_str(), port);

        // Protocol negotiation & authentication
        if (version == 3) {
            std::string hello_cmd;
            const bool has_credentials = !username.empty() || !password.empty();
            if (has_credentials && !client_name.empty()) {
                const std::string_view user = username.empty()
                    ? std::string_view("default")
                    : std::string_view(username);
                const std::array<std::string_view, 6> args{
                    "3", "AUTH", user, password, "SETNAME", client_name};
                m_encoder.append_command_fast(hello_cmd, "HELLO", std::span<const std::string_view>(args));
            } else if (has_credentials) {
                const std::string_view user = username.empty()
                    ? std::string_view("default")
                    : std::string_view(username);
                const std::array<std::string_view, 4> args{"3", "AUTH", user, password};
                m_encoder.append_command_fast(hello_cmd, "HELLO", std::span<const std::string_view>(args));
            } else if (!client_name.empty()) {
                const std::array<std::string_view, 3> args{"3", "SETNAME", client_name};
                m_encoder.append_command_fast(hello_cmd, "HELLO", std::span<const std::string_view>(args));
            } else {
                const std::array<std::string_view, 1> args{"3"};
                m_encoder.append_command_fast(hello_cmd, "HELLO", std::span<const std::string_view>(args));
            }

            auto hello_reply = redis_command(hello_cmd);
            if (!hello_reply || hello_reply->is_error()) {
                const std::string error_msg = hello_reply
                    ? hello_reply->to_error()
                    : hello_reply.error().message();
                REDIS_LOG_ERROR("[client]", "[HELLO 3 handshake failure, error is {}]", error_msg);
                m_connection->disconnect();
                if (has_credentials) {
                    return std::unexpected(RedisError(RedisErrorType::kAuth, error_msg));
                }
                if (!hello_reply) {
                    return std::unexpected(hello_reply.error());
                }
                return std::unexpected(RedisError(RedisErrorType::kInvalid, error_msg));
            }
        } else {
            if (!username.empty() || !password.empty()) {
                std::string auth_cmd;
                if (username.empty()) {
                    const std::array<std::string_view, 1> args{password};
                    m_encoder.append_command_fast(auth_cmd, "AUTH", std::span<const std::string_view>(args));
                } else {
                    const std::array<std::string_view, 2> args{username, password};
                    m_encoder.append_command_fast(auth_cmd, "AUTH", std::span<const std::string_view>(args));
                }

                auto auth_reply = redis_command(auth_cmd);
                if (!auth_reply || auth_reply->is_error()) {
                    const std::string error_msg = auth_reply
                        ? auth_reply->to_error()
                        : auth_reply.error().message();
                    REDIS_LOG_ERROR("[client]", "[Authentication failure, error is {}]", error_msg);
                    m_connection->disconnect();
                    return std::unexpected(RedisError(RedisErrorType::kAuth, error_msg));
                }
                REDIS_LOG_INFO("[client]", "[Authentication success]");
            }

            if (!client_name.empty()) {
                std::string setname_cmd;
                const std::array<std::string_view, 2> args{"SETNAME", client_name};
                m_encoder.append_command_fast(
                    setname_cmd, "CLIENT", std::span<const std::string_view>(args));
                auto setname_reply = redis_command(setname_cmd);
                if (!setname_reply) {
                    m_connection->disconnect();
                    return std::unexpected(setname_reply.error());
                }
                if (setname_reply->is_error()) {
                    const std::string error_msg = setname_reply->to_error();
                    m_connection->disconnect();
                    return std::unexpected(RedisError(RedisErrorType::kInvalid, error_msg));
                }
                if (setname_reply->is_null() || !setname_reply->is_status()) {
                    m_connection->disconnect();
                    return std::unexpected(
                        RedisError(RedisErrorType::kParse, "Unexpected CLIENT SETNAME response"));
                }
            }
        }

        // Database selection
        if (db_index != 0) {
            auto select_reply = select_db(db_index);
            if (!select_reply) {
                m_connection->disconnect();
                auto error = select_reply.error();
                return std::unexpected(std::move(error));
            }
            if (select_reply->is_error()) {
                const std::string error_msg = select_reply->to_error();
                m_connection->disconnect();
                return std::unexpected(RedisError(RedisErrorType::kInvalid, error_msg));
            }
            if (select_reply->is_null() || !select_reply->is_status()) {
                m_connection->disconnect();
                return std::unexpected(RedisError(
                    RedisErrorType::kParse,
                    "Unexpected SELECT response"));
            }
        }

        return {};
        } catch (...) {
            if (m_connection) {
                m_connection->disconnect();
            }
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    std::expected<void, RedisError> RedisSession::disconnect()
    {
        try {
            if (m_connection) {
                m_connection->disconnect();
                return {};
            }
            return std::unexpected(RedisError(RedisErrorType::kFreeRedisObj, "Redis release connection failed"));
        } catch (...) {
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    bool RedisSession::is_connected() const noexcept
    {
        return m_connection != nullptr && m_connection->is_connected();
    }

    std::expected<RedisValue, RedisError> RedisSession::execute_prepared_send_buffer()
    {
        auto res = redis_command(m_send_buffer);
        static constexpr size_t kMaxRetainedSendBufferCapacity = 64 * 1024;
        if (m_send_buffer.capacity() > kMaxRetainedSendBufferCapacity) {
            std::string().swap(m_send_buffer);
        } else {
            m_send_buffer.clear();
        }
        return res;
    }

    std::expected<RedisValue, RedisError> RedisSession::execute_command_views(
        std::string_view cmd,
        std::span<const std::string_view> args)
    {
        try {
            m_send_buffer.clear();
            const size_t needed = m_encoder.estimate_command_bytes(cmd, args);
            if (m_send_buffer.capacity() < needed) {
                m_send_buffer.reserve(needed);
            }
            m_encoder.append_command_fast(m_send_buffer, cmd, args);
            return execute_prepared_send_buffer();
        } catch (...) {
            m_send_buffer.clear();
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    std::expected<RedisValue, RedisError> RedisSession::select_db(int32_t db_index)
    {
        return execute_command_args("SELECT", db_index);
    }

    std::expected<RedisValue, RedisError> RedisSession::flush_db()
    {
        return execute_command_views("FLUSHDB");
    }

    std::expected<RedisValue, RedisError> RedisSession::switch_version(int version)
    {
        try {
            if (version != 2 && version != 3) {
                return std::unexpected(RedisError(RedisErrorType::kVersionInvalid, "Unsupported RESP version"));
            }
            return execute_command_args("HELLO", version);
        } catch (...) {
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    std::expected<RedisValue, RedisError> RedisSession::exist(const std::string& key)
    {
        const std::array<std::string_view, 1> args{key};
        return execute_command_views("EXISTS", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::get(const std::string& key)
    {
        const std::array<std::string_view, 1> args{key};
        return execute_command_views("GET", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::set(const std::string& key, const std::string& value)
    {
        const std::array<std::string_view, 2> args{key, value};
        return execute_command_views("SET", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::del(const std::string& key)
    {
        const std::array<std::string_view, 1> args{key};
        return execute_command_views("DEL", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::set_ex(const std::string& key, int64_t seconds, const std::string& value)
    {
        return execute_command_args("SETEX", key, seconds, value);
    }

    std::expected<RedisValue, RedisError> RedisSession::pset_ex(const std::string& key, int64_t milliseconds, const std::string& value)
    {
        return execute_command_args("PSETEX", key, milliseconds, value);
    }

    std::expected<RedisValue, RedisError> RedisSession::incr(const std::string& key)
    {
        const std::array<std::string_view, 1> args{key};
        return execute_command_views("INCR", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::incr_by(std::string key, int64_t value)
    {
        return execute_command_args("INCRBY", key, value);
    }

    std::expected<RedisValue, RedisError> RedisSession::decr(const std::string& key)
    {
        const std::array<std::string_view, 1> args{key};
        return execute_command_views("DECR", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::hget(const std::string& key, const std::string& field)
    {
        const std::array<std::string_view, 2> args{key, field};
        return execute_command_views("HGET", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::hset(const std::string& key, const std::string& field, const std::string& value)
    {
        const std::array<std::string_view, 3> args{key, field, value};
        return execute_command_views("HSET", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::hget_all(const std::string& key)
    {
        const std::array<std::string_view, 1> args{key};
        return execute_command_views("HGETALL", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::hincr_by(const std::string& key, std::string field, int64_t value)
    {
        return execute_command_args("HINCRBY", key, field, value);
    }

    std::expected<RedisValue, RedisError> RedisSession::l_len(const std::string& key)
    {
        const std::array<std::string_view, 1> args{key};
        return execute_command_views("LLEN", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::lrange(const std::string& key, int64_t start, int64_t end)
    {
        return execute_command_args("LRANGE", key, start, end);
    }

    std::expected<RedisValue, RedisError> RedisSession::lrem(const std::string& key, const std::string& value, int64_t count)
    {
        return execute_command_args("LREM", key, count, value);
    }

    std::expected<RedisValue, RedisError> RedisSession::smembers(const std::string& key)
    {
        const std::array<std::string_view, 1> args{key};
        return execute_command_views("SMEMBERS", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::smove(const std::string& source, const std::string& destination, const std::string& member)
    {
        const std::array<std::string_view, 3> args{source, destination, member};
        return execute_command_views("SMOVE", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::scard(const std::string& key)
    {
        const std::array<std::string_view, 1> args{key};
        return execute_command_views("SCARD", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::zrange(const std::string& key, uint32_t beg, uint32_t end)
    {
        return execute_command_args("ZRANGE", key, beg, end);
    }

    std::expected<RedisValue, RedisError> RedisSession::zscore(const std::string& key, const std::string& member)
    {
        const std::array<std::string_view, 2> args{key, member};
        return execute_command_views("ZSCORE", args);
    }

    std::expected<RedisValue, RedisError> RedisSession::redis_command(const std::string& encoded_cmd)
    {
        try {
            REDIS_LOG_TRACE("[client]", "[redisCommand]");

            if (!m_connection || !m_connection->is_connected()) {
                REDIS_LOG_ERROR("[client]", "[redisCommand failed, not connected]");
                return std::unexpected(RedisError(RedisErrorType::kConnection, "Not connected"));
            }

            auto reply_result = m_connection->execute(encoded_cmd);
            if (!reply_result) {
                REDIS_LOG_ERROR("[client]", "[redisCommand failed, error is {}]", reply_result.error().message());
                return std::unexpected(reply_result.error());
            }

            return RedisValue(std::move(reply_result.value()));
        } catch (...) {
            if (m_connection) {
                m_connection->disconnect();
            }
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    std::expected<RedisValue, RedisError> RedisSession::receive_reply()
    {
        try {
            if (!m_connection || !m_connection->is_connected()) {
                return std::unexpected(RedisError(RedisErrorType::kConnection, "Not connected"));
            }

            auto reply_result = m_connection->receive_reply();
            if (!reply_result) {
                return std::unexpected(reply_result.error());
            }
            return RedisValue(std::move(reply_result.value()));
        } catch (...) {
            if (m_connection) {
                m_connection->disconnect();
            }
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    std::expected<std::vector<RedisValue>, RedisError> RedisSession::pipeline(
        std::string_view encoded_commands,
        size_t expected_replies)
    {
        try {
            if (!m_connection || !m_connection->is_connected()) {
                return std::unexpected(RedisError(RedisErrorType::kConnection, "Not connected"));
            }
            if (expected_replies == 0 && encoded_commands.empty()) {
                return std::vector<RedisValue>{};
            }
            if (!encoded_commands.empty()) {
                auto send_result = m_connection->send(encoded_commands);
                if (!send_result) {
                    return std::unexpected(send_result.error());
                }
            }

            std::vector<RedisValue> replies;
            replies.reserve(expected_replies);
            for (size_t i = 0; i < expected_replies; ++i) {
                auto reply = m_connection->receive_reply();
                if (!reply) {
                    return std::unexpected(reply.error());
                }
                replies.emplace_back(std::move(*reply));
            }
            return replies;
        } catch (...) {
            if (m_connection) {
                m_connection->disconnect();
            }
            return std::unexpected(RedisError(RedisErrorType::kInternal));
        }
    }

    RedisSession::~RedisSession()
    {
        if (m_connection) {
            m_connection->disconnect();
        }
    }
}
