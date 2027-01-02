#ifndef GALAY_REDIS_SYNC_SESSION_INL
#define GALAY_REDIS_SYNC_SESSION_INL

#include "redis_session.h"
#include <charconv>
#include <type_traits>

namespace galay::redis
{

template<typename... Args>
inline std::expected<RedisValue, RedisError> RedisSession::execute_command_args(
    std::string_view cmd, const Args&... args)
{
    try {
        constexpr size_t parts = (1u + ... + (KVPair<Args> || ScoreValType<Args> ? 2u : 1u));
        m_send_buffer.clear();
        m_send_buffer.push_back('*');
        protocol::RespEncoder::append_unsigned_decimal(m_send_buffer, parts);
        m_send_buffer.append("\r\n", 2);
        protocol::RespEncoder::append_bulk_string(m_send_buffer, cmd);

        const auto append = [this]<typename Value>(const Value& value) {
            if constexpr (std::is_arithmetic_v<Value>) {
                char buffer[64];
                const auto [end, error] = std::to_chars(buffer, buffer + sizeof(buffer), value);
                if (error != std::errc{}) return false;
                protocol::RespEncoder::append_bulk_string(m_send_buffer, std::string_view(buffer, end));
            } else {
                protocol::RespEncoder::append_bulk_string(m_send_buffer, value);
            }
            return true;
        };
        const auto append_arg = [&]<typename Arg>(const Arg& arg) {
            if constexpr (KVPair<Arg> || ScoreValType<Arg>) {
                return append(arg.first) && append(arg.second);
            } else {
                return append(arg);
            }
        };
        if (!(append_arg(args) && ...)) {
            return std::unexpected(RedisError(RedisErrorType::kBufferOverflow, "Numeric Redis argument too long"));
        }
        return execute_prepared_send_buffer();
    } catch (...) {
        m_send_buffer.clear();
        return std::unexpected(RedisError(RedisErrorType::kInternal));
    }
}

template <KVPair... KV>
inline std::expected<RedisValue, RedisError> RedisSession::mset(KV... pairs)
{
    return execute_command_args("MSET", pairs...);
}

template<KeyType... Key>
inline std::expected<RedisValue, RedisError> RedisSession::mget(Key... keys)
{
    return execute_command_args("MGET", keys...);
}

template <KeyType... Key>
inline std::expected<RedisValue, RedisError> RedisSession::hdel(const std::string& key, Key... fields)
{
    return execute_command_args("HDEL", key, fields...);
}

template <KeyType... Key>
inline std::expected<RedisValue, RedisError> RedisSession::hmget(const std::string &key, Key... field)
{
    return execute_command_args("HMGET", key, field...);
}

template <KVPair... KV>
inline std::expected<RedisValue, RedisError> RedisSession::hmset(const std::string& key, KV... pairs)
{
    return execute_command_args("HMSET", key, pairs...);
}

template <ValType... Val>
inline std::expected<RedisValue, RedisError> RedisSession::lpush(const std::string& key, Val... values)
{
    return execute_command_args("LPUSH", key, values...);
}

template <ValType... Val>
inline std::expected<RedisValue, RedisError> RedisSession::rpush(const std::string& key, Val... values)
{
    return execute_command_args("RPUSH", key, values...);
}

template <ValType... Val>
inline std::expected<RedisValue, RedisError> RedisSession::sadd(const std::string &key, Val... members)
{
    return execute_command_args("SADD", key, members...);
}

template <ValType... Val>
inline std::expected<RedisValue, RedisError> RedisSession::srem(const std::string &key, Val... members)
{
    return execute_command_args("SREM", key, members...);
}

template <KeyType... Key>
inline std::expected<RedisValue, RedisError> RedisSession::sinter(Key... keys)
{
    return execute_command_args("SINTER", keys...);
}

template <KeyType... Key>
inline std::expected<RedisValue, RedisError> RedisSession::sunion(Key... keys)
{
    return execute_command_args("SUNION", keys...);
}

template <ScoreValType... KV>
inline std::expected<RedisValue, RedisError> RedisSession::zadd(const std::string &key, KV... values)
{
    return execute_command_args("ZADD", key, values...);
}

template <KeyType... Key>
inline std::expected<RedisValue, RedisError> RedisSession::zrem(const std::string &key, Key... members)
{
    return execute_command_args("ZREM", key, members...);
}

}


#endif
