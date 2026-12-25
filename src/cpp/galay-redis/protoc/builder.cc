#include "builder.h"

#include <charconv>

namespace galay::redis
{
    namespace
    {
        std::string_view format_int64_buf(char (&buf)[32], int64_t value) noexcept
        {
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
            return (ec == std::errc{}) ? std::string_view(buf, static_cast<size_t>(ptr - buf))
                                       : std::string_view{"0"};
        }

        std::string_view format_double_buf(char (&buf)[64], double value) noexcept
        {
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::general);
            return (ec == std::errc{}) ? std::string_view(buf, static_cast<size_t>(ptr - buf))
                                       : std::string_view{"0"};
        }
    } // namespace

    namespace detail
    {
        RedisEncodedCommand encode_batch_command(std::span<const RedisCommandView> commands)
        {
            const protocol::RespEncoder encoder;
            size_t encoded_bytes = 0;
            for (const auto& cmd : commands) {
                encoded_bytes += cmd.encoded.empty()
                    ? encoder.estimate_command_bytes(cmd.command, cmd.args)
                    : cmd.encoded.size();
            }

            RedisEncodedCommand batch({}, commands.size(), kRedisCmdFlagKnown);
            bool all_commands_named = !commands.empty();
            batch.encoded.reserve(encoded_bytes);
            for (const auto& cmd : commands) {
                if (cmd.command.empty()) {
                    all_commands_named = false;
                } else {
                    batch.state_flags = advance_redis_command_state_flags(batch.state_flags, cmd.command);
                }
                if (cmd.encoded.empty()) {
                    encoder.append_command_fast(batch.encoded, cmd.command, cmd.args);
                } else {
                    batch.encoded.append(cmd.encoded);
                }
            }
            if (!all_commands_named) {
                batch.state_flags = 0;
            }
            return batch;
        }
    } // namespace detail

    RedisCommandBuilder::RedisCommandBuilder(RedisCommandBuilder&& other) noexcept
        : m_encoded(std::move(other.m_encoded))
        , m_arg_slices(std::move(other.m_arg_slices))
        , m_commands(std::move(other.m_commands))
        , m_views_dirty(true)
        , m_state_flags(std::exchange(other.m_state_flags, kRedisCmdFlagKnown))
    {
        other.m_arg_views.clear();
        other.m_command_views.clear();
        other.m_views_dirty = true;
    }

    RedisCommandBuilder& RedisCommandBuilder::operator=(RedisCommandBuilder&& other) noexcept
    {
        if (this != &other) {
            m_encoded = std::move(other.m_encoded);
            m_arg_slices = std::move(other.m_arg_slices);
            m_commands = std::move(other.m_commands);
            m_arg_views.clear();
            m_command_views.clear();
            m_views_dirty = true;
            m_state_flags = std::exchange(other.m_state_flags, kRedisCmdFlagKnown);
            other.m_arg_views.clear();
            other.m_command_views.clear();
            other.m_views_dirty = true;
        }
        return *this;
    }

    RedisCommandBuilder RedisCommandBuilder::clone() const
    {
        RedisCommandBuilder cloned;
        cloned.m_encoded = m_encoded;
        cloned.m_arg_slices = m_arg_slices;
        cloned.m_commands = m_commands;
        cloned.m_views_dirty = true;
        cloned.m_state_flags = m_state_flags;
        return cloned;
    }

    void RedisCommandBuilder::clear() noexcept
    {
        m_encoded.clear();
        m_arg_slices.clear();
        m_commands.clear();
        m_arg_views.clear();
        m_command_views.clear();
        m_views_dirty = true;
        m_state_flags = kRedisCmdFlagKnown;
    }

    void RedisCommandBuilder::reserve(size_t command_count, size_t arg_count, size_t storage_bytes)
    {
        m_encoded.reserve(storage_bytes + command_count * 16 + arg_count * 8);
        m_commands.reserve(command_count);
        m_command_views.reserve(command_count);
        m_arg_slices.reserve(arg_count);
        m_arg_views.reserve(arg_count);
    }

    RedisCommandBuilder& RedisCommandBuilder::append(std::string_view cmd)
    {
        return append(cmd, std::span<const std::string_view>());
    }

    RedisCommandBuilder::Slice RedisCommandBuilder::append_bulk_and_slice(std::string_view value)
    {
        m_encoded.push_back('$');
        protocol::RespEncoder::append_unsigned_decimal(m_encoded, value.size());
        m_encoded.append("\r\n", 2);
        const size_t offset = m_encoded.size();
        if (!value.empty()) {
            m_encoded.append(value.data(), value.size());
        }
        m_encoded.append("\r\n", 2);
        return Slice{offset, value.size()};
    }

    RedisCommandBuilder& RedisCommandBuilder::append(
        std::string_view cmd,
        std::span<const std::string_view> args)
    {
        const size_t encoded_offset = m_encoded.size();
        const size_t needed = m_encoder.estimate_command_bytes(cmd, args);
        if (m_encoded.capacity() < encoded_offset + needed) {
            m_encoded.reserve(std::max(m_encoded.capacity() * 2, encoded_offset + needed));
        }

        m_encoded.push_back('*');
        protocol::RespEncoder::append_unsigned_decimal(m_encoded, 1 + args.size());
        m_encoded.append("\r\n", 2);

        const Slice command_slice = append_bulk_and_slice(cmd);
        const size_t arg_offset = m_arg_slices.size();
        for (const auto arg : args) {
            m_arg_slices.push_back(append_bulk_and_slice(arg));
        }
        const Slice encoded_slice{encoded_offset, m_encoded.size() - encoded_offset};
        m_commands.push_back(CommandMeta{command_slice, arg_offset, args.size(), encoded_slice});
        m_state_flags = detail::advance_redis_command_state_flags(m_state_flags, cmd);
        m_views_dirty = true;
        return *this;
    }

    RedisCommandBuilder& RedisCommandBuilder::append(
        std::string_view cmd,
        std::initializer_list<std::string_view> args)
    {
        return append(cmd, std::span<const std::string_view>(args.begin(), args.size()));
    }

    std::span<const RedisCommandView> RedisCommandBuilder::commands() const
    {
        rebuild_views_if_needed();
        return std::span<const RedisCommandView>(m_command_views);
    }

    size_t RedisCommandBuilder::size() const noexcept
    {
        return m_commands.size();
    }

    const std::string& RedisCommandBuilder::encoded() const noexcept
    {
        return m_encoded;
    }

    bool RedisCommandBuilder::empty() const noexcept
    {
        return m_commands.empty();
    }

    RedisEncodedCommand RedisCommandBuilder::build() const
    {
        const size_t replies = m_commands.empty() ? 1 : m_commands.size();
        RedisEncodedCommand out;
        out.encoded = m_encoded;
        out.expected_replies = replies;
        out.state_flags = m_commands.empty() ? 0 : m_state_flags;
        return out;
    }

    RedisEncodedCommand RedisCommandBuilder::release()
    {
        const size_t replies = m_commands.empty() ? 1 : m_commands.size();
        const uint8_t flags = m_commands.empty() ? 0 : m_state_flags;
        RedisEncodedCommand out;
        out.encoded = std::move(m_encoded);
        out.expected_replies = replies;
        out.state_flags = flags;
        clear();
        return out;
    }

    size_t RedisCommandBuilder::normalize_expected_replies(size_t expected_replies) noexcept
    {
        return expected_replies == 0 ? 1 : expected_replies;
    }

    std::string_view RedisCommandBuilder::to_encoded_view(Slice slice) const noexcept
    {
        if (slice.length == 0) {
            return {};
        }
        return std::string_view(m_encoded.data() + slice.offset, slice.length);
    }

    void RedisCommandBuilder::rebuild_views_if_needed() const
    {
        if (!m_views_dirty) {
            return;
        }

        m_arg_views.resize(m_arg_slices.size());
        for (size_t i = 0; i < m_arg_slices.size(); ++i) {
            m_arg_views[i] = to_encoded_view(m_arg_slices[i]);
        }

        m_command_views.resize(m_commands.size());
        for (size_t i = 0; i < m_commands.size(); ++i) {
            const auto& meta = m_commands[i];
            const std::string_view* arg_ptr = nullptr;
            if (meta.arg_count > 0) {
                arg_ptr = m_arg_views.data() + meta.arg_offset;
            }
            m_command_views[i] = RedisCommandView{
                .command = to_encoded_view(meta.command),
                .args = std::span<const std::string_view>(arg_ptr, meta.arg_count),
                .encoded = to_encoded_view(meta.encoded)};
        }

        m_views_dirty = false;
    }

    RedisEncodedCommand RedisCommandBuilder::command(std::string_view cmd, size_t expected_replies) const
    {
        return command(cmd, std::span<const std::string_view>(), expected_replies);
    }

    RedisEncodedCommand RedisCommandBuilder::command(
        std::string_view cmd,
        std::span<const std::string_view> args,
        size_t expected_replies) const
    {
        RedisEncodedCommand result;
        result.expected_replies = normalize_expected_replies(expected_replies);
        result.state_flags = detail::advance_redis_command_state_flags(kRedisCmdFlagKnown, cmd);
        result.encoded.reserve(m_encoder.estimate_command_bytes(cmd, args));
        m_encoder.append_command_fast(result.encoded, cmd, args);
        return result;
    }

    RedisEncodedCommand RedisCommandBuilder::command(
        std::string_view cmd,
        std::initializer_list<std::string_view> args,
        size_t expected_replies) const
    {
        return command(cmd, std::span<const std::string_view>(args.begin(), args.size()), expected_replies);
    }

    RedisEncodedCommand RedisCommandBuilder::command(
        std::string_view cmd,
        const std::vector<std::string>& args,
        size_t expected_replies) const
    {
        RedisEncodedCommand result;
        result.expected_replies = normalize_expected_replies(expected_replies);
        result.state_flags = detail::advance_redis_command_state_flags(kRedisCmdFlagKnown, cmd);
        result.encoded.reserve(m_encoder.estimate_command_bytes(cmd, args));
        m_encoder.append_command_fast(result.encoded, cmd, args);
        return result;
    }

    RedisEncodedCommand RedisCommandBuilder::auth(const std::string& password) const
    {
        return command("AUTH", std::array<std::string_view, 1>{password});
    }

    RedisEncodedCommand RedisCommandBuilder::auth(const std::string& username,
                                                   const std::string& password) const
    {
        return command("AUTH", std::array<std::string_view, 2>{username, password});
    }

    RedisEncodedCommand RedisCommandBuilder::select(int32_t db_index) const
    {
        char buf[32];
        return command("SELECT", std::array<std::string_view, 1>{format_int64_buf(buf, db_index)});
    }

    RedisEncodedCommand RedisCommandBuilder::ping() const
    {
        return command("PING");
    }

    RedisEncodedCommand RedisCommandBuilder::echo(const std::string& message) const
    {
        return command("ECHO", std::array<std::string_view, 1>{message});
    }

    RedisEncodedCommand RedisCommandBuilder::publish(const std::string& channel,
                                                      const std::string& message) const
    {
        return command("PUBLISH", std::array<std::string_view, 2>{channel, message});
    }

    RedisEncodedCommand RedisCommandBuilder::subscribe(const std::string& channel) const
    {
        return command("SUBSCRIBE", std::array<std::string_view, 1>{channel});
    }

    RedisEncodedCommand RedisCommandBuilder::subscribe(const std::vector<std::string>& channels) const
    {
        return command("SUBSCRIBE", channels, channels.empty() ? 1 : channels.size());
    }

    RedisEncodedCommand RedisCommandBuilder::unsubscribe() const
    {
        return command("UNSUBSCRIBE", std::span<const std::string_view>(), 1);
    }

    RedisEncodedCommand RedisCommandBuilder::unsubscribe(const std::string& channel) const
    {
        return command("UNSUBSCRIBE", std::array<std::string_view, 1>{channel});
    }

    RedisEncodedCommand RedisCommandBuilder::unsubscribe(const std::vector<std::string>& channels) const
    {
        return command("UNSUBSCRIBE", channels, channels.empty() ? 1 : channels.size());
    }

    RedisEncodedCommand RedisCommandBuilder::psubscribe(const std::string& pattern) const
    {
        return command("PSUBSCRIBE", std::array<std::string_view, 1>{pattern});
    }

    RedisEncodedCommand RedisCommandBuilder::psubscribe(const std::vector<std::string>& patterns) const
    {
        return command("PSUBSCRIBE", patterns, patterns.empty() ? 1 : patterns.size());
    }

    RedisEncodedCommand RedisCommandBuilder::punsubscribe() const
    {
        return command("PUNSUBSCRIBE", std::span<const std::string_view>(), 1);
    }

    RedisEncodedCommand RedisCommandBuilder::punsubscribe(const std::string& pattern) const
    {
        return command("PUNSUBSCRIBE", std::array<std::string_view, 1>{pattern});
    }

    RedisEncodedCommand RedisCommandBuilder::punsubscribe(const std::vector<std::string>& patterns) const
    {
        return command("PUNSUBSCRIBE", patterns, patterns.empty() ? 1 : patterns.size());
    }

    RedisEncodedCommand RedisCommandBuilder::role() const
    {
        return command("ROLE");
    }

    RedisEncodedCommand RedisCommandBuilder::replicaof(const std::string& host, int32_t port) const
    {
        char port_buf[32];
        return command("REPLICAOF",
                       std::array<std::string_view, 2>{host, format_int64_buf(port_buf, port)});
    }

    RedisEncodedCommand RedisCommandBuilder::readonly() const
    {
        return command("READONLY");
    }

    RedisEncodedCommand RedisCommandBuilder::readwrite() const
    {
        return command("READWRITE");
    }

    RedisEncodedCommand RedisCommandBuilder::cluster_info() const
    {
        return command("CLUSTER", std::array<std::string_view, 1>{"INFO"});
    }

    RedisEncodedCommand RedisCommandBuilder::cluster_nodes() const
    {
        return command("CLUSTER", std::array<std::string_view, 1>{"NODES"});
    }

    RedisEncodedCommand RedisCommandBuilder::cluster_slots() const
    {
        return command("CLUSTER", std::array<std::string_view, 1>{"SLOTS"});
    }

    RedisEncodedCommand RedisCommandBuilder::get(const std::string& key) const
    {
        return command("GET", std::array<std::string_view, 1>{key});
    }

    RedisEncodedCommand RedisCommandBuilder::set(const std::string& key, const std::string& value) const
    {
        return command("SET", std::array<std::string_view, 2>{key, value});
    }

    RedisEncodedCommand RedisCommandBuilder::setex(const std::string& key,
                                                    int64_t seconds,
                                                    const std::string& value) const
    {
        char sec_buf[32];
        return command("SETEX",
                       std::array<std::string_view, 3>{key, format_int64_buf(sec_buf, seconds), value});
    }

    RedisEncodedCommand RedisCommandBuilder::del(const std::string& key) const
    {
        return command("DEL", std::array<std::string_view, 1>{key});
    }

    RedisEncodedCommand RedisCommandBuilder::exists(const std::string& key) const
    {
        return command("EXISTS", std::array<std::string_view, 1>{key});
    }

    RedisEncodedCommand RedisCommandBuilder::incr(const std::string& key) const
    {
        return command("INCR", std::array<std::string_view, 1>{key});
    }

    RedisEncodedCommand RedisCommandBuilder::decr(const std::string& key) const
    {
        return command("DECR", std::array<std::string_view, 1>{key});
    }

    RedisEncodedCommand RedisCommandBuilder::hget(const std::string& key, const std::string& field) const
    {
        return command("HGET", std::array<std::string_view, 2>{key, field});
    }

    RedisEncodedCommand RedisCommandBuilder::hset(const std::string& key,
                                                   const std::string& field,
                                                   const std::string& value) const
    {
        return command("HSET", std::array<std::string_view, 3>{key, field, value});
    }

    RedisEncodedCommand RedisCommandBuilder::hdel(const std::string& key, const std::string& field) const
    {
        return command("HDEL", std::array<std::string_view, 2>{key, field});
    }

    RedisEncodedCommand RedisCommandBuilder::hget_all(const std::string& key) const
    {
        return command("HGETALL", std::array<std::string_view, 1>{key});
    }

    RedisEncodedCommand RedisCommandBuilder::lpush(const std::string& key, const std::string& value) const
    {
        return command("LPUSH", std::array<std::string_view, 2>{key, value});
    }

    RedisEncodedCommand RedisCommandBuilder::rpush(const std::string& key, const std::string& value) const
    {
        return command("RPUSH", std::array<std::string_view, 2>{key, value});
    }

    RedisEncodedCommand RedisCommandBuilder::lpop(const std::string& key) const
    {
        return command("LPOP", std::array<std::string_view, 1>{key});
    }

    RedisEncodedCommand RedisCommandBuilder::rpop(const std::string& key) const
    {
        return command("RPOP", std::array<std::string_view, 1>{key});
    }

    RedisEncodedCommand RedisCommandBuilder::llen(const std::string& key) const
    {
        return command("LLEN", std::array<std::string_view, 1>{key});
    }

    RedisEncodedCommand RedisCommandBuilder::lrange(const std::string& key,
                                                     int64_t start,
                                                     int64_t stop) const
    {
        char start_buf[32];
        char stop_buf[32];
        return command("LRANGE",
                       std::array<std::string_view, 3>{
                           key, format_int64_buf(start_buf, start), format_int64_buf(stop_buf, stop)});
    }

    RedisEncodedCommand RedisCommandBuilder::sadd(const std::string& key, const std::string& member) const
    {
        return command("SADD", std::array<std::string_view, 2>{key, member});
    }

    RedisEncodedCommand RedisCommandBuilder::srem(const std::string& key, const std::string& member) const
    {
        return command("SREM", std::array<std::string_view, 2>{key, member});
    }

    RedisEncodedCommand RedisCommandBuilder::smembers(const std::string& key) const
    {
        return command("SMEMBERS", std::array<std::string_view, 1>{key});
    }

    RedisEncodedCommand RedisCommandBuilder::scard(const std::string& key) const
    {
        return command("SCARD", std::array<std::string_view, 1>{key});
    }

    RedisEncodedCommand RedisCommandBuilder::zadd(const std::string& key,
                                                   double score,
                                                   const std::string& member) const
    {
        char score_buf[64];
        return command("ZADD",
                       std::array<std::string_view, 3>{key, format_double_buf(score_buf, score), member});
    }

    RedisEncodedCommand RedisCommandBuilder::zrem(const std::string& key, const std::string& member) const
    {
        return command("ZREM", std::array<std::string_view, 2>{key, member});
    }

    RedisEncodedCommand RedisCommandBuilder::zrange(const std::string& key,
                                                     int64_t start,
                                                     int64_t stop) const
    {
        char start_buf[32];
        char stop_buf[32];
        return command("ZRANGE",
                       std::array<std::string_view, 3>{
                           key, format_int64_buf(start_buf, start), format_int64_buf(stop_buf, stop)});
    }

    RedisEncodedCommand RedisCommandBuilder::zscore(const std::string& key,
                                                     const std::string& member) const
    {
        return command("ZSCORE", std::array<std::string_view, 2>{key, member});
    }
} // namespace galay::redis
