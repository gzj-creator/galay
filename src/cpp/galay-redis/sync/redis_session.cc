#include "redis_session.h"
#include "../base/redis_log.h"
#include "../base/redis_url.h"

#include <array>
#include <charconv>
#include <utility>

namespace galay::redis
{
    namespace
    {
        template<typename IntT>
        std::string format_int_arg(IntT value)
        {
            char buf[32];
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
            if (ec != std::errc{}) {
                return {};
            }
            return std::string(buf, static_cast<size_t>(ptr - buf));
        }
    } // namespace

    RedisSession::RedisSession(RedisSessionConfig config)
        : m_config(std::move(config))
        , m_connection(std::make_unique<protocol::Connection>())
    {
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
                       m_config.version);
    }

    // redis://[username:password@]host[:port][/db_index][?version=3]
    std::expected<void, RedisError> RedisSession::connect(const std::string& url)
    {
        auto parsed = detail::parse_redis_url(url, "redis", 6379);
        if (!parsed) {
            REDIS_LOG_ERROR("[client]", "[Redis url is invalid: {}]", parsed.error().message());
            return std::unexpected(parsed.error());
        }

        const int version = parsed->has_version ? parsed->version : m_config.version;
        return connect(parsed->host,
                       parsed->port,
                       parsed->username,
                       parsed->password,
                       parsed->db_index,
                       version);
    }

    std::expected<void, RedisError> RedisSession::connect(const std::string& ip,
                                                          int32_t port,
                                                          const std::string& username,
                                                          const std::string& password)
    {
        return connect(ip, port, username, password, 0, m_config.version);
    }

    std::expected<void, RedisError> RedisSession::connect(const std::string& ip,
                                                          int32_t port,
                                                          const std::string& username,
                                                          const std::string& password,
                                                          int32_t db_index)
    {
        return connect(ip, port, username, password, db_index, m_config.version);
    }

    std::expected<void, RedisError> RedisSession::connect(const std::string& ip,
                                                          int32_t port,
                                                          const std::string& username,
                                                          const std::string& password,
                                                          int32_t db_index,
                                                          int version)
    {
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
            if (has_credentials) {
                const std::string_view user = username.empty()
                    ? std::string_view("default")
                    : std::string_view(username);
                const std::array<std::string_view, 4> args{"3", "AUTH", user, password};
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
        } else if (!username.empty() || !password.empty()) {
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
    }

    std::expected<void, RedisError> RedisSession::disconnect()
    {
        if (m_connection) {
            m_connection->disconnect();
            return {};
        }
        return std::unexpected(RedisError(RedisErrorType::kFreeRedisObj, "Redis release connection failed"));
    }

    bool RedisSession::is_connected() const noexcept
    {
        return m_connection != nullptr && m_connection->is_connected();
    }

    std::expected<RedisValue, RedisError> RedisSession::select_db(int32_t db_index)
    {
        return redis_command(m_encoder.encode_command({"SELECT", format_int_arg(db_index)}));
    }

    std::expected<RedisValue, RedisError> RedisSession::flush_db()
    {
        return redis_command(m_encoder.encode_command({"FLUSHDB"}));
    }

    std::expected<RedisValue, RedisError> RedisSession::switch_version(int version)
    {
        if (version != 2 && version != 3) {
            return std::unexpected(RedisError(RedisErrorType::kVersionInvalid, "Unsupported RESP version"));
        }
        return redis_command(m_encoder.encode_command({"HELLO", format_int_arg(version)}));
    }

    std::expected<RedisValue, RedisError> RedisSession::exist(const std::string& key)
    {
        return redis_command(m_encoder.encode_command({"EXISTS", key}));
    }

    std::expected<RedisValue, RedisError> RedisSession::get(const std::string& key)
    {
        return redis_command(m_encoder.encode_command({"GET", key}));
    }

    std::expected<RedisValue, RedisError> RedisSession::set(const std::string& key, const std::string& value)
    {
        return redis_command(m_encoder.encode_command({"SET", key, value}));
    }

    std::expected<RedisValue, RedisError> RedisSession::del(const std::string& key)
    {
        return redis_command(m_encoder.encode_command({"DEL", key}));
    }

    std::expected<RedisValue, RedisError> RedisSession::set_ex(const std::string& key, int64_t seconds, const std::string& value)
    {
        return redis_command(m_encoder.encode_command({"SETEX", key, format_int_arg(seconds), value}));
    }

    std::expected<RedisValue, RedisError> RedisSession::pset_ex(const std::string& key, int64_t milliseconds, const std::string& value)
    {
        return redis_command(m_encoder.encode_command({"PSETEX", key, format_int_arg(milliseconds), value}));
    }

    std::expected<RedisValue, RedisError> RedisSession::incr(const std::string& key)
    {
        return redis_command(m_encoder.encode_command({"INCR", key}));
    }

    std::expected<RedisValue, RedisError> RedisSession::incr_by(std::string key, int64_t value)
    {
        return redis_command(m_encoder.encode_command({"INCRBY", key, format_int_arg(value)}));
    }

    std::expected<RedisValue, RedisError> RedisSession::decr(const std::string& key)
    {
        return redis_command(m_encoder.encode_command({"DECR", key}));
    }

    std::expected<RedisValue, RedisError> RedisSession::hget(const std::string& key, const std::string& field)
    {
        return redis_command(m_encoder.encode_command({"HGET", key, field}));
    }

    std::expected<RedisValue, RedisError> RedisSession::hset(const std::string& key, const std::string& field, const std::string& value)
    {
        return redis_command(m_encoder.encode_command({"HSET", key, field, value}));
    }

    std::expected<RedisValue, RedisError> RedisSession::hget_all(const std::string& key)
    {
        return redis_command(m_encoder.encode_command({"HGETALL", key}));
    }

    std::expected<RedisValue, RedisError> RedisSession::hincr_by(const std::string& key, std::string field, int64_t value)
    {
        return redis_command(m_encoder.encode_command({"HINCRBY", key, field, format_int_arg(value)}));
    }

    std::expected<RedisValue, RedisError> RedisSession::l_len(const std::string& key)
    {
        return redis_command(m_encoder.encode_command({"LLEN", key}));
    }

    std::expected<RedisValue, RedisError> RedisSession::lrange(const std::string& key, int64_t start, int64_t end)
    {
        return redis_command(m_encoder.encode_command({"LRANGE", key, format_int_arg(start), format_int_arg(end)}));
    }

    std::expected<RedisValue, RedisError> RedisSession::lrem(const std::string& key, const std::string& value, int64_t count)
    {
        return redis_command(m_encoder.encode_command({"LREM", key, format_int_arg(count), value}));
    }

    std::expected<RedisValue, RedisError> RedisSession::smembers(const std::string& key)
    {
        return redis_command(m_encoder.encode_command({"SMEMBERS", key}));
    }

    std::expected<RedisValue, RedisError> RedisSession::smove(const std::string& source, const std::string& destination, const std::string& member)
    {
        return redis_command(m_encoder.encode_command({"SMOVE", source, destination, member}));
    }

    std::expected<RedisValue, RedisError> RedisSession::scard(const std::string& key)
    {
        return redis_command(m_encoder.encode_command({"SCARD", key}));
    }

    std::expected<RedisValue, RedisError> RedisSession::zrange(const std::string& key, uint32_t beg, uint32_t end)
    {
        return redis_command(m_encoder.encode_command({"ZRANGE", key, format_int_arg(beg), format_int_arg(end)}));
    }

    std::expected<RedisValue, RedisError> RedisSession::zscore(const std::string& key, const std::string& member)
    {
        return redis_command(m_encoder.encode_command({"ZSCORE", key, member}));
    }

    std::expected<RedisValue, RedisError> RedisSession::redis_command(const std::string& encoded_cmd)
    {
        REDIS_LOG_INFO("[client]", "[redisCommand]");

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
    }

    std::expected<RedisValue, RedisError> RedisSession::receive_reply()
    {
        if (!m_connection || !m_connection->is_connected()) {
            return std::unexpected(RedisError(RedisErrorType::kConnection, "Not connected"));
        }

        auto reply_result = m_connection->receive_reply();
        if (!reply_result) {
            return std::unexpected(reply_result.error());
        }
        return RedisValue(std::move(reply_result.value()));
    }

    std::expected<std::vector<RedisValue>, RedisError> RedisSession::pipeline(
        std::string_view encoded_commands,
        size_t expected_replies)
    {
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
    }

    RedisSession::~RedisSession()
    {
        if (m_connection) {
            m_connection->disconnect();
        }
    }
}
