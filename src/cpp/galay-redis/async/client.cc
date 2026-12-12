#include "client.h"

#include "../base/redis_error.h"
#include "../base/redis_log.h"
#include "../base/redis_url.h"
#include "../../galay-kernel/async/async_dns.h"

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/async/ssl_socket.h"
#include "../../galay-ssl/ssl/ssl_context.h"
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstring>
#include <memory>
#include <optional>
#include <string_view>
#include <sys/socket.h>
#include <sys/uio.h>
#include <utility>
#include <vector>

namespace galay::redis
{
    using galay::utils::RingBufferBackendStrategy;

    namespace detail
    {
        namespace
        {
            [[nodiscard]] constexpr char ascii_upper_cmd(char ch) noexcept
            {
                return (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : ch;
            }

            [[nodiscard]] bool ascii_iequals_cmd(std::string_view a, std::string_view b) noexcept
            {
                if (a.size() != b.size()) {
                    return false;
                }
                for (size_t i = 0; i < a.size(); ++i) {
                    if (ascii_upper_cmd(a[i]) != ascii_upper_cmd(b[i])) {
                        return false;
                    }
                }
                return true;
            }

            template<typename OpT>
            Task<void> run_cold_dns_lookup_task(std::string host,
                                                uint16_t port,
                                                std::shared_ptr<std::atomic<bool>> live_token,
                                                OpT* op)
            {
                auto resolved = co_await galay::kernel::async_resolve_host(host, port, IPType::AUTO);
                if (!live_token || !live_token->load(std::memory_order_acquire) || op == nullptr) {
                    co_return;
                }
                op->on_cold_dns_resolved(std::move(resolved));
                co_return;
            }
        } // namespace

        template<typename OpT>
        bool schedule_cold_dns_lookup(IOScheduler* scheduler,
                                      std::string host,
                                      uint16_t port,
                                      std::shared_ptr<std::atomic<bool>> live_token,
                                      OpT* op)
        {
            if (scheduler == nullptr || op == nullptr || !live_token) {
                return false;
            }
            return galay::kernel::schedule_task(
                scheduler,
                run_cold_dns_lookup_task(std::move(host), port, std::move(live_token), op));
        }

        RedisError map_io_error_to_redis_error(const IOError& io_error, RedisErrorType fallback)
        {
            if (IOError::contains(io_error.code(), galay::kernel::kTimeout)) {
                return RedisError(RedisErrorType::kTimeout, io_error.message());
            }
            if (IOError::contains(io_error.code(), galay::kernel::kDisconnectError)) {
                return RedisError(RedisErrorType::kConnectionClosed, io_error.message());
            }
            return RedisError(fallback, io_error.message());
        }

        template<typename SocketT>
        std::expected<void, RedisError> configure_client_socket_options(SocketT& socket, bool tcp_no_delay)
        {
            if (const auto non_block = socket.option().handle_non_block(); !non_block) {
                return std::unexpected(
                    map_io_error_to_redis_error(non_block.error(), RedisErrorType::kConnection));
            }
            if (tcp_no_delay) {
                if (const auto nodelay = socket.option().handle_tcp_no_delay(); !nodelay) {
                    return std::unexpected(
                        map_io_error_to_redis_error(nodelay.error(), RedisErrorType::kConnection));
                }
            }
            return {};
        }

        size_t decimal_digits(size_t value)
        {
            size_t digits = 1;
            while (value >= 10) {
                value /= 10;
                ++digits;
            }
            return digits;
        }

        size_t estimate_resp_command_bytes(std::string_view cmd, std::span<const std::string_view> args)
        {
            size_t total = 1 + decimal_digits(1 + args.size()) + 2;
            total += 1 + decimal_digits(cmd.size()) + 2 + cmd.size() + 2;
            for (const auto& arg : args) {
                total += 1 + decimal_digits(arg.size()) + 2 + arg.size() + 2;
            }
            return total;
        }

        inline bool invalidates_redis_connection(const IOError& io_error) noexcept
        {
            return !IOError::contains(io_error.code(), galay::kernel::kNotReady) &&
                   !IOError::contains(io_error.code(), galay::kernel::kNotRunningOnIOScheduler);
        }

        inline bool invalidates_redis_connection(const RedisError& error) noexcept
        {
            switch (error.type()) {
            case RedisErrorType::kConnection:
            case RedisErrorType::kTimeout:
            case RedisErrorType::kSend:
            case RedisErrorType::kRecv:
            case RedisErrorType::kNetwork:
            case RedisErrorType::kConnectionClosed:
            case RedisErrorType::kBufferOverflow:
            case RedisErrorType::kParse:
                return true;
            default:
                return false;
            }
        }

        struct EncodedCommandInspection
        {
            size_t expected_replies = 0;
            bool has_pubsub_command = false;
            bool sets_transaction = false;
            bool clears_transaction = false;
            bool sets_watch = false;
            bool clears_watch = false;
        };

        [[nodiscard]] bool parse_resp_unsigned_crlf(std::string_view encoded,
                                                    size_t& pos,
                                                    size_t& value_out) noexcept
        {
            const size_t n = encoded.size();
            if (pos >= n) {
                return false;
            }
            const char first = encoded[pos];
            if (first < '0' || first > '9') {
                return false;
            }
            constexpr size_t kMaxBeforeMul = std::numeric_limits<size_t>::max() / 10;
            constexpr size_t kMaxDigit = std::numeric_limits<size_t>::max() % 10;
            size_t val = static_cast<size_t>(first - '0');
            size_t p = pos + 1;
            while (p < n) {
                const char ch = encoded[p];
                if (ch < '0' || ch > '9') {
                    break;
                }
                const size_t digit = static_cast<size_t>(ch - '0');
                if (val > kMaxBeforeMul || (val == kMaxBeforeMul && digit > kMaxDigit)) {
                    return false;
                }
                val = val * 10 + digit;
                ++p;
            }
            if (p + 1 >= n || encoded[p] != '\r' || encoded[p + 1] != '\n') {
                return false;
            }
            pos = p + 2;
            value_out = val;
            return true;
        }

        EncodedCommandInspection inspect_encoded_commands(
            std::string_view encoded,
            size_t fallback_expected_replies,
            const RedisConnectionStateTracker& tracker) noexcept
        {
            EncodedCommandInspection out;
            out.expected_replies = fallback_expected_replies;
            if (encoded.empty() || fallback_expected_replies == 0 || encoded.front() != '*') {
                return out;
            }

            size_t pos = 0;
            size_t computed_replies = 0;
            size_t commands_parsed = 0;
            size_t projected_channels = tracker.subscribed_channels.size();
            size_t projected_patterns = tracker.subscribed_patterns.size();
            size_t projected_shards = tracker.subscribed_shard_channels.size();

            while (pos < encoded.size()) {
                if (encoded[pos] != '*') {
                    out.expected_replies = fallback_expected_replies;
                    return out;
                }
                ++pos;
                size_t argc = 0;
                if (!parse_resp_unsigned_crlf(encoded, pos, argc) || argc == 0) {
                    out.expected_replies = fallback_expected_replies;
                    return out;
                }

                std::string_view cmd_name;
                for (size_t i = 0; i < argc; ++i) {
                    if (pos >= encoded.size() || encoded[pos] != '$') {
                        out.expected_replies = fallback_expected_replies;
                        return out;
                    }
                    ++pos;
                    size_t bulk_len = 0;
                    if (!parse_resp_unsigned_crlf(encoded, pos, bulk_len)) {
                        out.expected_replies = fallback_expected_replies;
                        return out;
                    }
                    if (encoded.size() - pos < bulk_len + 2 ||
                        encoded[pos + bulk_len] != '\r' ||
                        encoded[pos + bulk_len + 1] != '\n') {
                        out.expected_replies = fallback_expected_replies;
                        return out;
                    }
                    if (i == 0) {
                        cmd_name = encoded.substr(pos, bulk_len);
                    }
                    pos += bulk_len + 2;
                }

                ++commands_parsed;
                switch (cmd_name.size()) {
                case 4:
                    computed_replies += 1;
                    if (ascii_iequals_cmd(cmd_name, "EXEC")) {
                        out.clears_transaction = true;
                        out.sets_transaction = false;
                        out.clears_watch = true;
                        out.sets_watch = false;
                    }
                    break;
                case 5:
                    computed_replies += 1;
                    if (ascii_iequals_cmd(cmd_name, "MULTI")) {
                        out.sets_transaction = true;
                        out.clears_transaction = false;
                    } else if (ascii_iequals_cmd(cmd_name, "WATCH")) {
                        out.sets_watch = true;
                        out.clears_watch = false;
                    }
                    break;
                case 7:
                    computed_replies += 1;
                    if (ascii_iequals_cmd(cmd_name, "DISCARD")) {
                        out.clears_transaction = true;
                        out.sets_transaction = false;
                        out.clears_watch = true;
                        out.sets_watch = false;
                    } else if (ascii_iequals_cmd(cmd_name, "UNWATCH")) {
                        out.clears_watch = true;
                        out.sets_watch = false;
                    }
                    break;
                case 9:
                    if (ascii_iequals_cmd(cmd_name, "SUBSCRIBE")) {
                        out.has_pubsub_command = true;
                        const size_t targets = argc > 1 ? (argc - 1) : 1;
                        computed_replies += targets;
                        projected_channels += (argc > 1 ? (argc - 1) : 0);
                    } else {
                        computed_replies += 1;
                    }
                    break;
                case 10:
                    if (ascii_iequals_cmd(cmd_name, "PSUBSCRIBE")) {
                        out.has_pubsub_command = true;
                        const size_t targets = argc > 1 ? (argc - 1) : 1;
                        computed_replies += targets;
                        projected_patterns += (argc > 1 ? (argc - 1) : 0);
                    } else if (ascii_iequals_cmd(cmd_name, "SSUBSCRIBE")) {
                        out.has_pubsub_command = true;
                        const size_t targets = argc > 1 ? (argc - 1) : 1;
                        computed_replies += targets;
                        projected_shards += (argc > 1 ? (argc - 1) : 0);
                    } else {
                        computed_replies += 1;
                    }
                    break;
                case 11:
                    if (ascii_iequals_cmd(cmd_name, "UNSUBSCRIBE")) {
                        out.has_pubsub_command = true;
                        if (argc == 1) {
                            computed_replies += std::max<size_t>(1, projected_channels);
                            projected_channels = 0;
                        } else {
                            computed_replies += (argc - 1);
                            projected_channels = projected_channels > (argc - 1)
                                ? (projected_channels - (argc - 1))
                                : 0;
                        }
                    } else {
                        computed_replies += 1;
                    }
                    break;
                case 12:
                    if (ascii_iequals_cmd(cmd_name, "PUNSUBSCRIBE")) {
                        out.has_pubsub_command = true;
                        if (argc == 1) {
                            computed_replies += std::max<size_t>(1, projected_patterns);
                            projected_patterns = 0;
                        } else {
                            computed_replies += (argc - 1);
                            projected_patterns = projected_patterns > (argc - 1)
                                ? (projected_patterns - (argc - 1))
                                : 0;
                        }
                    } else if (ascii_iequals_cmd(cmd_name, "SUNSUBSCRIBE")) {
                        out.has_pubsub_command = true;
                        if (argc == 1) {
                            computed_replies += std::max<size_t>(1, projected_shards);
                            projected_shards = 0;
                        } else {
                            computed_replies += (argc - 1);
                            projected_shards = projected_shards > (argc - 1)
                                ? (projected_shards - (argc - 1))
                                : 0;
                        }
                    } else {
                        computed_replies += 1;
                    }
                    break;
                default:
                    computed_replies += 1;
                    break;
                }
            }

            if (commands_parsed > 0 && out.has_pubsub_command) {
                out.expected_replies = computed_replies;
            }
            return out;
        }

        [[nodiscard]] bool is_text_reply_item(const protocol::RedisReply& item) noexcept
        {
            return item.is_bulk_string() || item.is_simple_string() || item.is_verbatim_string();
        }

        bool is_pubsub_control_reply(const protocol::RedisReply& reply) noexcept
        {
            if (!reply.is_array() && !reply.is_push()) {
                return false;
            }
            const auto& items = reply.as_array();
            if (items.size() < 3 || !is_text_reply_item(items[0])) {
                return false;
            }
            const std::string_view kind = items[0].as_string_view();
            return ascii_iequals_cmd(kind, "subscribe") ||
                   ascii_iequals_cmd(kind, "unsubscribe") ||
                   ascii_iequals_cmd(kind, "psubscribe") ||
                   ascii_iequals_cmd(kind, "punsubscribe") ||
                   ascii_iequals_cmd(kind, "ssubscribe") ||
                   ascii_iequals_cmd(kind, "sunsubscribe");
        }

        void update_subscription_tracker(RedisConnectionStateTracker& tracker,
                                         const protocol::RedisReply& reply)
        {
            if (!reply.is_array() && !reply.is_push()) {
                return;
            }
            const auto& items = reply.as_array();
            if (items.size() < 3 || !is_text_reply_item(items[0])) {
                return;
            }

            const std::string_view kind = items[0].as_string_view();
            if (ascii_iequals_cmd(kind, "subscribe")) {
                if (is_text_reply_item(items[1])) {
                    tracker.subscribed_channels.emplace(items[1].as_string_view());
                }
            } else if (ascii_iequals_cmd(kind, "unsubscribe")) {
                if (items[1].is_null()) {
                    tracker.subscribed_channels.clear();
                } else if (is_text_reply_item(items[1])) {
                    tracker.subscribed_channels.erase(std::string(items[1].as_string_view()));
                }
                if (items[2].is_integer() && items[2].as_integer() <= 0) {
                    tracker.subscribed_channels.clear();
                    tracker.subscribed_patterns.clear();
                }
            } else if (ascii_iequals_cmd(kind, "psubscribe")) {
                if (is_text_reply_item(items[1])) {
                    tracker.subscribed_patterns.emplace(items[1].as_string_view());
                }
            } else if (ascii_iequals_cmd(kind, "punsubscribe")) {
                if (items[1].is_null()) {
                    tracker.subscribed_patterns.clear();
                } else if (is_text_reply_item(items[1])) {
                    tracker.subscribed_patterns.erase(std::string(items[1].as_string_view()));
                }
                if (items[2].is_integer() && items[2].as_integer() <= 0) {
                    tracker.subscribed_channels.clear();
                    tracker.subscribed_patterns.clear();
                }
            } else if (ascii_iequals_cmd(kind, "ssubscribe")) {
                if (is_text_reply_item(items[1])) {
                    tracker.subscribed_shard_channels.emplace(items[1].as_string_view());
                }
            } else if (ascii_iequals_cmd(kind, "sunsubscribe")) {
                if (items[1].is_null()) {
                    tracker.subscribed_shard_channels.clear();
                } else if (is_text_reply_item(items[1])) {
                    tracker.subscribed_shard_channels.erase(std::string(items[1].as_string_view()));
                }
                if (items[2].is_integer() && items[2].as_integer() <= 0) {
                    tracker.subscribed_shard_channels.clear();
                }
            }
        }

        template<RingBufferBackendStrategy Strategy>
        bool parse_replies_from_ring_buffer(
            galay::utils::RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
            protocol::RespParser& parser,
            size_t expected_replies,
            std::vector<RedisValue>& values,
            bool& parse_error,
            bool allow_push = false,
            bool expect_pubsub_reply = false,
            RedisConnectionStateTracker* state_tracker = nullptr,
            const std::function<void(RedisValue)>* on_push = nullptr)
        {
            struct iovec read_iovecs[2];
            while (values.size() < expected_replies) {
                const size_t read_iovec_count = ring_buffer.get_read_iovecs(read_iovecs, 2);
                if (read_iovec_count == 0) {
                    return false;
                }

                size_t total_consumed = 0;
                bool need_more = false;

                for (size_t i = 0; i < read_iovec_count && values.size() < expected_replies; ++i) {
                    const char* chunk_data = static_cast<const char*>(read_iovecs[i].iov_base);
                    const size_t chunk_len = read_iovecs[i].iov_len;
                    if (chunk_data == nullptr || chunk_len == 0) {
                        continue;
                    }

                    size_t offset = 0;
                    while (values.size() < expected_replies && offset < chunk_len) {
                        protocol::RedisReply reply;
                        bool got_complete_reply = false;
                        if (!parser.has_pending_state()) {
                            const auto fast_result = parser.parse_fast(
                                chunk_data + offset,
                                chunk_len - offset,
                                &reply);
                            if (fast_result.has_value()) {
                                offset += fast_result.value();
                                got_complete_reply = true;
                            } else if (fast_result.error() != protocol::ParseError::kIncomplete) {
                                parser.reset();
                                total_consumed += offset;
                                if (total_consumed > 0) {
                                    ring_buffer.consume(total_consumed);
                                }
                                parse_error = true;
                                return true;
                            }
                        }

                        if (!got_complete_reply) {
                            const auto parse_result = parser.parse_incremental(
                                chunk_data + offset,
                                chunk_len - offset,
                                &reply);
                            if (parse_result.state == protocol::IncrementalParseState::kComplete) {
                                offset += parse_result.consumed;
                                got_complete_reply = true;
                            } else if (parse_result.state == protocol::IncrementalParseState::kIncomplete) {
                                offset = chunk_len;
                                need_more = true;
                                break;
                            } else {
                                total_consumed += offset;
                                if (total_consumed > 0) {
                                    ring_buffer.consume(total_consumed);
                                }
                                parse_error = true;
                                return true;
                            }
                        }

                        if (reply.is_attribute()) {
                            continue;
                        }
                        if (state_tracker != nullptr) {
                            update_subscription_tracker(*state_tracker, reply);
                        }
                        if (!allow_push && reply.is_push()) {
                            if (expect_pubsub_reply && is_pubsub_control_reply(reply)) {
                                values.emplace_back(std::move(reply));
                                continue;
                            }
                            if (on_push != nullptr && *on_push) {
                                (*on_push)(RedisValue(std::move(reply)));
                            }
                            continue;
                        }
                        values.emplace_back(std::move(reply));
                    }
                    total_consumed += offset;
                }

                if (total_consumed > 0) {
                    ring_buffer.consume(total_consumed);
                }
                if (values.size() >= expected_replies) {
                    return true;
                }
                if (need_more || total_consumed == 0) {
                    return false;
                }
            }
            return true;
        }

    } // namespace detail

    #include "../details/awaitable.inl"

    template<RingBufferBackendStrategy Strategy>
    RedisClient<Strategy>::RedisClient(IOScheduler* scheduler, AsyncRedisConfig config)
        : m_config(config)
        , m_ring_buffer(config.buffer_size)
        , m_scheduler(scheduler)
    {
    }

    template<RingBufferBackendStrategy Strategy>
    RedisClient<Strategy>::RedisClient(RedisClient&& other) noexcept
        : m_socket(std::move(other.m_socket))
        , m_config(other.m_config)
        , m_ring_buffer(std::move(other.m_ring_buffer))
        , m_parse_buffer(std::move(other.m_parse_buffer))
        , m_push_handler(std::move(other.m_push_handler))
        , m_state_tracker(std::move(other.m_state_tracker))
        , m_scheduler(other.m_scheduler)
        , m_socket_ip_type(other.m_socket_ip_type)
        , m_socket_used(other.m_socket_used)
        , m_state(other.m_state.exchange(ConnectionState::kClosed, std::memory_order_relaxed))
        , m_parser(std::move(other.m_parser))
    {
        other.m_socket_used = true;
    }

    template<RingBufferBackendStrategy Strategy>
    RedisClient<Strategy>& RedisClient<Strategy>::operator=(RedisClient&& other) noexcept
    {
        if (this != &other) {
            m_socket_ip_type = other.m_socket_ip_type;
            m_socket_used = other.m_socket_used;
            m_state.store(other.m_state.exchange(ConnectionState::kClosed, std::memory_order_relaxed),
                          std::memory_order_relaxed);
            m_socket = std::move(other.m_socket);
            m_scheduler = other.m_scheduler;
            m_parser = std::move(other.m_parser);
            m_config = other.m_config;
            m_ring_buffer = std::move(other.m_ring_buffer);
            m_parse_buffer = std::move(other.m_parse_buffer);
            m_push_handler = std::move(other.m_push_handler);
            m_state_tracker = std::move(other.m_state_tracker);
            other.m_socket_used = true;
        }
        return *this;
    }

    template<RingBufferBackendStrategy Strategy>
    RedisExchangeOperationFor<Strategy> RedisClient<Strategy>::command(RedisEncodedCommand command_packet)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<Strategy, detail::RedisExchangeResult>(
                          detail::RedisExchangeSharedState<Strategy, detail::RedisExchangeResult>(
                              *this,
                              std::move(command_packet.encoded),
                              command_packet.expected_replies,
                              false,
                              nullptr,
                              command_packet.state_flags)))
                      .build();
        return RedisExchangeOperationFor<Strategy>(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    template<RingBufferBackendStrategy Strategy>
    RedisBufferExchangeOperationFor<Strategy> RedisClient<Strategy>::command(
        RedisEncodedCommand command_packet,
        std::vector<RedisValue>& out)
    {
        out.clear();
        if (!is_connected()) {
            return make_error_buffer_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisBufferExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<Strategy, detail::RedisBufferExchangeResult>(
                          detail::RedisExchangeSharedState<Strategy, detail::RedisBufferExchangeResult>(
                              *this,
                              std::move(command_packet.encoded),
                              command_packet.expected_replies,
                              false,
                              &out,
                              command_packet.state_flags)))
                      .build();
        return RedisBufferExchangeOperationFor<Strategy>(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    template<RingBufferBackendStrategy Strategy>
    RedisExchangeOperationFor<Strategy> RedisClient<Strategy>::command(const RedisBorrowedCommand& packet)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<Strategy, detail::RedisExchangeResult>(
                          detail::RedisExchangeSharedState<Strategy, detail::RedisExchangeResult>(
                              *this,
                              packet.encoded(),
                              packet.expected_replies(),
                              false,
                              nullptr,
                              packet.state_flags())))
                      .build();
        return RedisExchangeOperationFor<Strategy>(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    template<RingBufferBackendStrategy Strategy>
    RedisBufferExchangeOperationFor<Strategy> RedisClient<Strategy>::command(
        const RedisBorrowedCommand& packet,
        std::vector<RedisValue>& out)
    {
        out.clear();
        if (!is_connected()) {
            return make_error_buffer_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisBufferExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<Strategy, detail::RedisBufferExchangeResult>(
                          detail::RedisExchangeSharedState<Strategy, detail::RedisBufferExchangeResult>(
                              *this,
                              packet.encoded(),
                              packet.expected_replies(),
                              false,
                              &out,
                              packet.state_flags())))
                      .build();
        return RedisBufferExchangeOperationFor<Strategy>(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    template<RingBufferBackendStrategy Strategy>
    RedisExchangeOperationFor<Strategy> RedisClient<Strategy>::receive(size_t expected_replies)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<Strategy, detail::RedisExchangeResult>(
                          detail::RedisExchangeSharedState<Strategy, detail::RedisExchangeResult>(
                              *this, std::string(), expected_replies, true)))
                      .build();
        return RedisExchangeOperationFor<Strategy>(
            std::move(sm), std::chrono::milliseconds(-1), m_config.recv_timeout);
    }

    template<RingBufferBackendStrategy Strategy>
    RedisBufferExchangeOperationFor<Strategy> RedisClient<Strategy>::receive(
        size_t expected_replies,
        std::vector<RedisValue>& out)
    {
        out.clear();
        if (!is_connected()) {
            return make_error_buffer_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisBufferExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<Strategy, detail::RedisBufferExchangeResult>(
                          detail::RedisExchangeSharedState<Strategy, detail::RedisBufferExchangeResult>(
                              *this, std::string(), expected_replies, true, &out)))
                      .build();
        return RedisBufferExchangeOperationFor<Strategy>(
            std::move(sm), std::chrono::milliseconds(-1), m_config.recv_timeout);
    }

    template<RingBufferBackendStrategy Strategy>
    RedisExchangeOperationFor<Strategy> RedisClient<Strategy>::batch(std::span<const RedisCommandView> commands)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<Strategy, detail::RedisExchangeResult>(
                          detail::RedisExchangeSharedState<Strategy, detail::RedisExchangeResult>(*this, commands)))
                      .build();
        return RedisExchangeOperationFor<Strategy>(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    template<RingBufferBackendStrategy Strategy>
    RedisBufferExchangeOperationFor<Strategy> RedisClient<Strategy>::batch(
        std::span<const RedisCommandView> commands,
        std::vector<RedisValue>& out)
    {
        out.clear();
        if (!is_connected()) {
            return make_error_buffer_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisBufferExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<Strategy, detail::RedisBufferExchangeResult>(
                          detail::RedisExchangeSharedState<Strategy, detail::RedisBufferExchangeResult>(
                              *this, commands, &out)))
                      .build();
        return RedisBufferExchangeOperationFor<Strategy>(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    template<RingBufferBackendStrategy Strategy>
    RedisExchangeOperationFor<Strategy> RedisClient<Strategy>::batch(const std::string& encoded,
                                                                     size_t expected_replies)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<Strategy, detail::RedisExchangeResult>(
                          detail::RedisExchangeSharedState<Strategy, detail::RedisExchangeResult>(
                              *this, std::string_view(encoded), expected_replies, false)))
                      .build();
        return RedisExchangeOperationFor<Strategy>(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    template<RingBufferBackendStrategy Strategy>
    RedisBufferExchangeOperationFor<Strategy> RedisClient<Strategy>::batch(
        const std::string& encoded,
        size_t expected_replies,
        std::vector<RedisValue>& out)
    {
        out.clear();
        if (!is_connected()) {
            return make_error_buffer_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisBufferExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<Strategy, detail::RedisBufferExchangeResult>(
                          detail::RedisExchangeSharedState<Strategy, detail::RedisBufferExchangeResult>(
                              *this, std::string_view(encoded), expected_replies, false, &out)))
                      .build();
        return RedisBufferExchangeOperationFor<Strategy>(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    template<RingBufferBackendStrategy Strategy>
    RedisExchangeOperationFor<Strategy> RedisClient<Strategy>::make_error_exchange(RedisError error)
    {
        detail::RedisExchangeSharedState<Strategy, detail::RedisExchangeResult> state(
            *this, std::string(), 0, false);
        state.result = std::unexpected(std::move(error));
        state.phase = detail::RedisExchangeSharedState<Strategy, detail::RedisExchangeResult>::Phase::Done;
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<Strategy, detail::RedisExchangeResult>(std::move(state)))
                      .build();
        return RedisExchangeOperationFor<Strategy>(std::move(sm));
    }

    template<RingBufferBackendStrategy Strategy>
    RedisBufferExchangeOperationFor<Strategy> RedisClient<Strategy>::make_error_buffer_exchange(RedisError error)
    {
        detail::RedisExchangeSharedState<Strategy, detail::RedisBufferExchangeResult> state(
            *this, std::string(), 0, false);
        state.result = std::unexpected(std::move(error));
        state.phase = detail::RedisExchangeSharedState<Strategy, detail::RedisBufferExchangeResult>::Phase::Done;
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisBufferExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<Strategy, detail::RedisBufferExchangeResult>(std::move(state)))
                      .build();
        return RedisBufferExchangeOperationFor<Strategy>(std::move(sm));
    }

    template<RingBufferBackendStrategy Strategy>
    typename detail::RedisConnectOperation<Strategy>::StateMachineOp
    RedisClient<Strategy>::build_resolved_connect_sm(const Host& resolved_host,
                                                     std::string ip_or_host,
                                                     int32_t port,
                                                     RedisConnectOptions options)
    {
        const IPType ip_type = resolved_host.is_ipv6() ? IPType::IPV6 : IPType::IPV4;
        const bool need_recreate = m_state.load(std::memory_order_relaxed) != ConnectionState::kIdle || m_socket_used ||
                                   m_socket.handle().fd < 0 || m_socket_ip_type != ip_type;
        set_connected(false);
        if (need_recreate) {
            if (const int old_fd = m_socket.handle().fd; old_fd >= 0) {
                if (::shutdown(old_fd, SHUT_RDWR) != 0 && errno != ENOTCONN && errno != EBADF) {
                    REDIS_LOG_DEBUG("[client]", "Shutdown previous TCP socket failed: {}", errno);
                }
            }
            m_socket = AsyncTcpSocket(ip_type);
            m_socket_ip_type = ip_type;
        }
        m_socket_used = true;
        m_parser.reset();
        m_ring_buffer.clear();
        m_parse_buffer.clear();
        m_state_tracker.reset();

        detail::RedisConnectSharedState<Strategy> state(
            *this,
            resolved_host,
            std::move(ip_or_host),
            port,
            std::move(options.username),
            std::move(options.password),
            options.db_index,
            options.version);
        if (m_socket.handle().fd < 0) {
            set_closed(true);
            state.result = std::unexpected(
                RedisError(RedisErrorType::kConnection, "Failed to create TCP socket"));
            state.phase = detail::RedisConnectSharedState<Strategy>::Phase::Invalid;
        } else if (auto opts = detail::configure_client_socket_options(m_socket, m_config.tcp_no_delay); !opts) {
            set_closed(true);
            state.result = std::unexpected(std::move(opts.error()));
            state.phase = detail::RedisConnectSharedState<Strategy>::Phase::Invalid;
        }
        return galay::kernel::AwaitableBuilder<RedisVoidResult>::from_state_machine(
                   m_socket.controller(),
                   detail::RedisConnectMachine<Strategy>(std::move(state)))
            .build();
    }

    template<RingBufferBackendStrategy Strategy>
    RedisConnectOperationFor<Strategy> RedisClient<Strategy>::connect(const std::string& url)
    {
        auto parsed = detail::parse_redis_url(url, "redis", 6379);
        if (!parsed.has_value()) {
            set_closed(true);
            return RedisConnectOperationFor<Strategy>(std::unexpected(parsed.error()));
        }

        RedisConnectOptions options;
        options.username = std::move(parsed->username);
        options.password = std::move(parsed->password);
        options.db_index = parsed->db_index;
        options.version = parsed->version;
        return connect(parsed->host, parsed->port, std::move(options));
    }

    template<RingBufferBackendStrategy Strategy>
    RedisConnectOperationFor<Strategy> RedisClient<Strategy>::connect(const std::string& ip,
                                                                      int32_t port,
                                                                      RedisConnectOptions options)
    {
        if (ip.empty()) {
            set_closed(true);
            return RedisConnectOperationFor<Strategy>(
                std::unexpected(RedisError(RedisErrorType::kHostInvalid, "Redis host cannot be empty")));
        }
        if (port <= 0 || port > 65535) {
            set_closed(true);
            return RedisConnectOperationFor<Strategy>(
                std::unexpected(RedisError(RedisErrorType::kPortInvalid, "Redis port out of range")));
        }
        if (options.db_index < 0) {
            set_closed(true);
            return RedisConnectOperationFor<Strategy>(
                std::unexpected(RedisError(RedisErrorType::kDbIndexInvalid, "Redis db_index cannot be negative")));
        }
        if (options.version != 2 && options.version != 3) {
            set_closed(true);
            return RedisConnectOperationFor<Strategy>(
                std::unexpected(RedisError(RedisErrorType::kVersionInvalid, "Unsupported RESP protocol version")));
        }

        std::expected<Host, IOError> fast_host{
            std::unexpected(IOError(galay::kernel::kNotReady, 0))};
        if (galay::kernel::detail::try_resolve_host_fast(
                ip, static_cast<uint16_t>(port), IPType::AUTO, fast_host)) {
            if (!fast_host || !fast_host->valid()) {
                set_closed(true);
                return RedisConnectOperationFor<Strategy>(
                    std::unexpected(RedisError(RedisErrorType::kHostInvalid,
                                               "Failed to resolve redis host: " + ip)));
            }
            return RedisConnectOperationFor<Strategy>(
                build_resolved_connect_sm(*fast_host, ip, port, std::move(options)));
        }

        // Cold DNS miss: reset client protocol state and resolve asynchronously on BlockingExecutor.
        if (is_connected() || m_socket_used) {
            if (const int old_fd = m_socket.handle().fd; old_fd >= 0) {
                (void)::shutdown(old_fd, SHUT_RDWR); // Best-effort shutdown before reconnect.
            }
        }
        set_connected(false);
        m_parser.reset();
        m_ring_buffer.clear();
        m_parse_buffer.clear();
        m_state_tracker.reset();

        auto cold_params = std::make_unique<typename detail::RedisConnectOperation<Strategy>::ColdDnsParams>();
        cold_params->client = this;
        cold_params->host = ip;
        cold_params->port = port;
        cold_params->options = std::move(options);
        return RedisConnectOperationFor<Strategy>(std::move(cold_params));
    }

    template struct detail::RedisExchangeSharedState<RingBufferBackendStrategy::Mmap, detail::RedisExchangeResult>;
    template struct detail::RedisExchangeMachine<RingBufferBackendStrategy::Mmap, detail::RedisExchangeResult>;
    template class detail::RedisExchangeOperation<RingBufferBackendStrategy::Mmap, detail::RedisExchangeResult>;
    template struct detail::RedisExchangeSharedState<RingBufferBackendStrategy::Mmap, detail::RedisBufferExchangeResult>;
    template struct detail::RedisExchangeMachine<RingBufferBackendStrategy::Mmap, detail::RedisBufferExchangeResult>;
    template class detail::RedisExchangeOperation<RingBufferBackendStrategy::Mmap, detail::RedisBufferExchangeResult>;
    template struct detail::RedisConnectSharedState<RingBufferBackendStrategy::Mmap>;
    template struct detail::RedisConnectMachine<RingBufferBackendStrategy::Mmap>;
    template class detail::RedisConnectOperation<RingBufferBackendStrategy::Mmap>;
    template class RedisClient<RingBufferBackendStrategy::Mmap>;

    template struct detail::RedisExchangeSharedState<RingBufferBackendStrategy::Vector, detail::RedisExchangeResult>;
    template struct detail::RedisExchangeMachine<RingBufferBackendStrategy::Vector, detail::RedisExchangeResult>;
    template class detail::RedisExchangeOperation<RingBufferBackendStrategy::Vector, detail::RedisExchangeResult>;
    template struct detail::RedisExchangeSharedState<RingBufferBackendStrategy::Vector, detail::RedisBufferExchangeResult>;
    template struct detail::RedisExchangeMachine<RingBufferBackendStrategy::Vector, detail::RedisBufferExchangeResult>;
    template class detail::RedisExchangeOperation<RingBufferBackendStrategy::Vector, detail::RedisBufferExchangeResult>;
    template struct detail::RedisConnectSharedState<RingBufferBackendStrategy::Vector>;
    template struct detail::RedisConnectMachine<RingBufferBackendStrategy::Vector>;
    template class detail::RedisConnectOperation<RingBufferBackendStrategy::Vector>;
    template class RedisClient<RingBufferBackendStrategy::Vector>;

    template struct detail::RedisExchangeSharedState<RingBufferBackendStrategy::Auto, detail::RedisExchangeResult>;
    template struct detail::RedisExchangeMachine<RingBufferBackendStrategy::Auto, detail::RedisExchangeResult>;
    template class detail::RedisExchangeOperation<RingBufferBackendStrategy::Auto, detail::RedisExchangeResult>;
    template struct detail::RedisExchangeSharedState<RingBufferBackendStrategy::Auto, detail::RedisBufferExchangeResult>;
    template struct detail::RedisExchangeMachine<RingBufferBackendStrategy::Auto, detail::RedisBufferExchangeResult>;
    template class detail::RedisExchangeOperation<RingBufferBackendStrategy::Auto, detail::RedisBufferExchangeResult>;
    template struct detail::RedisConnectSharedState<RingBufferBackendStrategy::Auto>;
    template struct detail::RedisConnectMachine<RingBufferBackendStrategy::Auto>;
    template class detail::RedisConnectOperation<RingBufferBackendStrategy::Auto>;
    template class RedisClient<RingBufferBackendStrategy::Auto>;

#ifdef GALAY_SSL_FEATURE_ENABLED
    namespace detail
    {
        std::pair<std::string, uint8_t> encode_pipeline_buffer(std::span<const RedisCommandView> commands)
        {
            static thread_local protocol::RespEncoder encoder;
            std::string encoded;
            size_t encoded_bytes = 0;
            for (const auto& cmd_view : commands) {
                encoded_bytes += !cmd_view.encoded.empty()
                                     ? cmd_view.encoded.size()
                                     : estimate_resp_command_bytes(cmd_view.command, cmd_view.args);
            }
            uint8_t batch_flags = kRedisCmdFlagKnown;
            bool all_commands_named = !commands.empty();
            encoded.reserve(encoded_bytes);
            for (const auto& cmd_view : commands) {
                if (!cmd_view.command.empty()) {
                    batch_flags = advance_redis_command_state_flags(batch_flags, cmd_view.command);
                } else {
                    all_commands_named = false;
                }
                if (!cmd_view.encoded.empty()) {
                    encoded.append(cmd_view.encoded.data(), cmd_view.encoded.size());
                } else {
                    encoder.append_command_fast(encoded, cmd_view.command, cmd_view.args);
                }
            }
            return {std::move(encoded), all_commands_named ? batch_flags : uint8_t{0}};
        }

        bool prepare_read_window(galay::utils::RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent>& ring_buffer,
                                 std::array<struct iovec, 2>& read_iovecs,
                                 size_t& read_iov_count,
                                 char*& read_buffer,
                                 size_t& read_length)
        {
            read_iov_count = ring_buffer.get_write_iovecs(read_iovecs.data(), read_iovecs.size());
            for (size_t i = 0; i < read_iov_count; ++i) {
                if (read_iovecs[i].iov_base != nullptr && read_iovecs[i].iov_len > 0) {
                    read_buffer = static_cast<char*>(read_iovecs[i].iov_base);
                    read_length = read_iovecs[i].iov_len;
                    return true;
                }
            }
            return false;
        }

        struct RedissClientImpl
        {
            RedissClientImpl(IOScheduler* scheduler_in,
                             AsyncRedisConfig config_in,
                             RedissClientConfig tls_config_in)
                : scheduler(scheduler_in)
                , config(std::move(config_in))
                , tls_config(std::move(tls_config_in))
                , ring_buffer(config.buffer_size)
                , ready_socket(GHandle::invalid())
                , ssl_context(galay::ssl::SslMethod::TLS_Client)
            {
                if (!ssl_context.is_valid()) {
                    boot_error = RedisError(RedisErrorType::kConnection, ssl_context.error().message());
                    return;
                }
                if (!tls_config.ca_path.empty()) {
                    if (const auto load_ca = ssl_context.load_ca_certificate(tls_config.ca_path); !load_ca) {
                        boot_error = RedisError(load_ca.error());
                        return;
                    }
                } else if (tls_config.verify_peer) {
                    if (const auto load_default_ca = ssl_context.use_default_ca(); !load_default_ca) {
                        boot_error = RedisError(load_default_ca.error());
                        return;
                    }
                }
                if (tls_config.verify_peer) {
                    ssl_context.set_verify_mode(galay::ssl::SslVerifyMode::Peer);
                    ssl_context.set_verify_depth(tls_config.verify_depth);
                } else {
                    ssl_context.set_verify_mode(galay::ssl::SslVerifyMode::None);
                }
            }

            void reset_protocol_state()
            {
                parser.reset();
                ring_buffer.clear();
                parse_buffer.clear();
                state_tracker.reset();
            }

            std::expected<void, RedisError> reset_socket(IPType ip_type, std::string_view server_name)
            {
                if (socket.has_value()) {
                    if (const int old_fd = socket->handle().fd; old_fd >= 0) {
                        if (::shutdown(old_fd, SHUT_RDWR) != 0 && errno != ENOTCONN && errno != EBADF) {
                            REDIS_LOG_DEBUG("[client]", "Shutdown previous TLS socket failed: {}", errno);
                        }
                    }
                }
                socket.reset();
                socket.emplace(&ssl_context, ip_type);
                if (socket->handle().fd < 0) {
                    socket.reset();
                    return std::unexpected(RedisError(RedisErrorType::kConnection, "Failed to create TLS socket"));
                }
                if (auto opts = configure_client_socket_options(*socket, config.tcp_no_delay); !opts) {
                    return opts;
                }
                if (!server_name.empty()) {
                    if (const auto sni_result = socket->set_hostname(std::string(server_name)); !sni_result) {
                        if (tls_config.verify_peer) {
                            socket.reset();
                            return std::unexpected(RedisError(sni_result.error()));
                        }
                        REDIS_LOG_WARN("[client]", "Failed to set TLS SNI to {}: {}",
                                       server_name, sni_result.error().message());
                    }
                }
                reset_protocol_state();
                is_closed = true;
                return {};
            }

            galay::ssl::SslSocket& socket_ref() { return *socket; }

            galay::kernel::IOController* ready_controller()
            {
                return socket.has_value() ? socket_ref().controller() : ready_socket.controller();
            }

            IOScheduler* scheduler = nullptr;
            AsyncRedisConfig config;
            RedissClientConfig tls_config;
            galay::utils::RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> ring_buffer;
            std::string parse_buffer;
            AsyncTcpSocket ready_socket;
            std::optional<RedisError> boot_error;
            galay::ssl::SslContext ssl_context;
            std::optional<galay::ssl::SslSocket> socket;
            std::function<void(RedisValue)> push_handler;
            RedisConnectionStateTracker state_tracker;
            ExchangePhaseTimerHook active_phase_timer_hook{};
            protocol::RespParser parser;
            bool active_exchange_in_send = false;
            std::atomic<bool> is_closed{true};
        };

        template<typename ResultT>
        RedissExchangeSharedStateT<ResultT>::RedissExchangeSharedStateT(
            RedissClientImpl* impl_in,
            std::string encoded_command_in,
            size_t expected_replies_in,
            bool recv_only_in,
            std::vector<RedisValue>* external_values_in,
            uint8_t state_flags_in)
            : encoded_cmd(std::move(encoded_command_in))
            , external_values(external_values_in)
            , impl(impl_in)
            , expected_replies(expected_replies_in)
            , recv_only(recv_only_in)
        {
            if (recv_only) {
                encoded_cmd.clear();
            } else if (impl != nullptr && !encoded_cmd.empty() && expected_replies > 0) {
                if ((state_flags_in & kRedisCmdFlagKnown) != 0 &&
                    (state_flags_in & kRedisCmdFlagHasPubSub) == 0) {
                    sets_transaction = (state_flags_in & kRedisCmdFlagSetsTx) != 0;
                    clears_transaction = (state_flags_in & kRedisCmdFlagClearsTx) != 0;
                    sets_watch = (state_flags_in & kRedisCmdFlagSetsWatch) != 0;
                    clears_watch = (state_flags_in & kRedisCmdFlagClearsWatch) != 0;
                } else {
                    const auto info = inspect_encoded_commands(
                        encoded_cmd, expected_replies, impl->state_tracker);
                    expected_replies = info.expected_replies;
                    expect_pubsub_reply = info.has_pubsub_command;
                    sets_transaction = info.sets_transaction;
                    clears_transaction = info.clears_transaction;
                    sets_watch = info.sets_watch;
                    clears_watch = info.clears_watch;
                }
            }
            if (external_values != nullptr) {
                external_values->clear();
                if (external_values->capacity() < expected_replies) {
                    external_values->reserve(expected_replies);
                }
            } else {
                values.reserve(std::min<size_t>(expected_replies, 256));
            }
            if (impl == nullptr) {
                result = std::unexpected(RedisError(RedisErrorType::kInternal, "Rediss client impl is null"));
                phase = Phase::Invalid;
                return;
            }
            if (expected_replies == 0 && (recv_only || encoded_cmd.empty())) {
                if constexpr (std::is_same_v<ResultT, RedisBufferExchangeResult>) {
                    result = size_t{0};
                } else {
                    result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
                }
                phase = Phase::Done;
            }
        }

        template<typename ResultT>
        RedissExchangeSharedStateT<ResultT>::RedissExchangeSharedStateT(
            RedissClientImpl* impl_in,
            std::string_view encoded_command_in,
            size_t expected_replies_in,
            bool recv_only_in,
            std::vector<RedisValue>* external_values_in,
            uint8_t state_flags_in)
            : encoded_view(recv_only_in ? std::string_view{} : encoded_command_in)
            , external_values(external_values_in)
            , impl(impl_in)
            , expected_replies(expected_replies_in)
            , recv_only(recv_only_in)
        {
            if (!recv_only && impl != nullptr && !encoded_view.empty() && expected_replies > 0) {
                if ((state_flags_in & kRedisCmdFlagKnown) != 0 &&
                    (state_flags_in & kRedisCmdFlagHasPubSub) == 0) {
                    sets_transaction = (state_flags_in & kRedisCmdFlagSetsTx) != 0;
                    clears_transaction = (state_flags_in & kRedisCmdFlagClearsTx) != 0;
                    sets_watch = (state_flags_in & kRedisCmdFlagSetsWatch) != 0;
                    clears_watch = (state_flags_in & kRedisCmdFlagClearsWatch) != 0;
                } else {
                    const auto info = inspect_encoded_commands(
                        encoded_view, expected_replies, impl->state_tracker);
                    expected_replies = info.expected_replies;
                    expect_pubsub_reply = info.has_pubsub_command;
                    sets_transaction = info.sets_transaction;
                    clears_transaction = info.clears_transaction;
                    sets_watch = info.sets_watch;
                    clears_watch = info.clears_watch;
                }
            }
            if (external_values != nullptr) {
                external_values->clear();
                if (external_values->capacity() < expected_replies) {
                    external_values->reserve(expected_replies);
                }
            } else {
                values.reserve(std::min<size_t>(expected_replies, 256));
            }
            if (impl == nullptr) {
                result = std::unexpected(RedisError(RedisErrorType::kInternal, "Rediss client impl is null"));
                phase = Phase::Invalid;
                return;
            }
            if (expected_replies == 0 && (recv_only || encoded_view.empty())) {
                if constexpr (std::is_same_v<ResultT, RedisBufferExchangeResult>) {
                    result = size_t{0};
                } else {
                    result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
                }
                phase = Phase::Done;
            }
        }

        template<typename ResultT>
        RedissExchangeMachineT<ResultT>::RedissExchangeMachineT(RedissExchangeSharedStateT<ResultT> state)
            : m_state(std::move(state))
        {
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::apply_command_state_on_send() noexcept
        {
            if (m_state.impl == nullptr) {
                return;
            }
            if (m_state.sets_transaction) {
                m_state.impl->state_tracker.in_transaction = true;
            }
            if (m_state.sets_watch) {
                m_state.impl->state_tracker.watched = true;
            }
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::apply_command_state_on_complete() noexcept
        {
            if (m_state.impl == nullptr) {
                return;
            }
            if (m_state.clears_transaction) {
                m_state.impl->state_tracker.in_transaction = false;
                m_state.impl->state_tracker.watched = false;
            } else if (m_state.clears_watch) {
                m_state.impl->state_tracker.watched = false;
            }
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::complete_empty() noexcept
        {
            if constexpr (std::is_same_v<ResultT, RedisBufferExchangeResult>) {
                m_state.result = size_t{0};
            } else {
                m_state.result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
            }
            m_state.phase = RedissExchangeSharedStateT<ResultT>::Phase::Done;
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::complete_values() noexcept
        {
            if constexpr (std::is_same_v<ResultT, RedisBufferExchangeResult>) {
                m_state.result = m_state.target_values().size();
            } else {
                m_state.result = std::optional<std::vector<RedisValue>>(std::move(m_state.values));
            }
            m_state.phase = RedissExchangeSharedStateT<ResultT>::Phase::Done;
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::set_error(RedisError error) noexcept
        {
            if (m_state.impl != nullptr && invalidates_redis_connection(error)) {
                m_state.impl->is_closed = true;
                m_state.impl->reset_protocol_state();
            }
            m_state.result = std::unexpected(std::move(error));
            m_state.phase = RedissExchangeSharedStateT<ResultT>::Phase::Invalid;
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::set_send_error(const galay::ssl::SslError& ssl_error) noexcept
        {
            if (m_state.impl != nullptr) {
                m_state.impl->is_closed = true;
                m_state.impl->reset_protocol_state();
            }
            set_error(RedisError(ssl_error));
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::set_recv_error(const galay::ssl::SslError& ssl_error) noexcept
        {
            if (m_state.impl != nullptr) {
                m_state.impl->is_closed = true;
                m_state.impl->reset_protocol_state();
            }
            set_error(RedisError(ssl_error));
        }

        template<typename ResultT>
        bool RedissExchangeMachineT<ResultT>::prepare_read_window()
        {
            if (!::galay::redis::detail::prepare_read_window(
                    m_state.impl->ring_buffer, m_state.read_iovecs,
                    m_state.read_iov_count, m_state.read_buffer, m_state.read_length)) {
                set_error(RedisError(
                    RedisErrorType::kBufferOverflow,
                    "Ring buffer exhausted before parsing complete response"));
                return false;
            }
            return true;
        }

        template<typename ResultT>
        std::expected<bool, RedisError> RedissExchangeMachineT<ResultT>::try_parse_replies()
        {
            bool parse_error = false;
            const bool done = parse_replies_from_ring_buffer(
                m_state.impl->ring_buffer,
                m_state.impl->parser,
                m_state.expected_replies,
                m_state.target_values(),
                parse_error,
                m_state.recv_only,
                m_state.expect_pubsub_reply,
                &m_state.impl->state_tracker,
                &m_state.impl->push_handler);
            if (parse_error) {
                return std::unexpected(RedisError(RedisErrorType::kParse, "Parse error"));
            }
            return done;
        }

        template<typename ResultT>
        galay::ssl::SslMachineAction<typename RedissExchangeMachineT<ResultT>::result_type>
        RedissExchangeMachineT<ResultT>::advance()
        {
            using Action = galay::ssl::SslMachineAction<result_type>;
            if (m_state.result.has_value()) {
                return Action::complete(std::move(*m_state.result));
            }

            const std::string_view encoded_view = m_state.active_encoded_view();
            switch (m_state.phase) {
            case RedissExchangeSharedStateT<ResultT>::Phase::Invalid:
                set_error(RedisError(RedisErrorType::kInternal, "Rediss exchange machine in invalid state"));
                return Action::complete(std::move(*m_state.result));
            case RedissExchangeSharedStateT<ResultT>::Phase::Start:
                if (m_state.impl == nullptr || m_state.impl->is_closed) {
                    set_error(RedisError(RedisErrorType::kConnectionClosed,
                                         "Rediss client is not connected"));
                    return Action::complete(std::move(*m_state.result));
                }
                if (m_state.expected_replies == 0 && (m_state.recv_only || encoded_view.empty())) {
                    complete_empty();
                    return Action::continue_();
                }
                if (!m_state.recv_only && !encoded_view.empty()) {
                    apply_command_state_on_send();
                    m_state.phase = RedissExchangeSharedStateT<ResultT>::Phase::Send;
                    if (m_state.impl != nullptr) {
                        m_state.impl->active_exchange_in_send = true;
                    }
                } else {
                    m_state.phase = RedissExchangeSharedStateT<ResultT>::Phase::Parse;
                    if (m_state.impl != nullptr) {
                        m_state.impl->active_exchange_in_send = false;
                    }
                }
                return Action::continue_();
            case RedissExchangeSharedStateT<ResultT>::Phase::Send:
                if (m_state.sent >= encoded_view.size()) {
                    if (m_state.impl != nullptr) {
                        m_state.impl->active_exchange_in_send = false;
                    }
                    if (m_state.expected_replies == 0) {
                        apply_command_state_on_complete();
                        complete_empty();
                        return Action::continue_();
                    }
                    m_state.phase = RedissExchangeSharedStateT<ResultT>::Phase::Parse;
                    return Action::continue_();
                }
                if (m_state.impl != nullptr) {
                    m_state.impl->active_exchange_in_send = true;
                }
                return Action::send(encoded_view.data() + m_state.sent,
                                    encoded_view.size() - m_state.sent);
            case RedissExchangeSharedStateT<ResultT>::Phase::Parse: {
                if (m_state.impl != nullptr) {
                    m_state.impl->active_exchange_in_send = false;
                }
                auto parsed = try_parse_replies();
                if (!parsed.has_value()) {
                    set_error(std::move(parsed.error()));
                    return Action::complete(std::move(*m_state.result));
                }
                if (parsed.value()) {
                    apply_command_state_on_complete();
                    complete_values();
                    return Action::continue_();
                }
                if (!prepare_read_window()) {
                    return Action::complete(std::move(*m_state.result));
                }
                return Action::recv(m_state.read_buffer, m_state.read_length);
            }
            case RedissExchangeSharedStateT<ResultT>::Phase::Done:
                return Action::complete(std::move(*m_state.result));
            }

            set_error(RedisError(RedisErrorType::kInternal, "Unknown rediss exchange state"));
            return Action::complete(std::move(*m_state.result));
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::on_handshake(std::expected<void, galay::ssl::SslError>) {}

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::on_recv(std::expected<size_t, galay::ssl::SslError> result)
        {
            if (m_state.result.has_value()) {
                return;
            }
            if (!result) {
                set_recv_error(result.error());
                return;
            }
            if (result.value() == 0) {
                set_error(RedisError(RedisErrorType::kConnectionClosed, "TLS redis connection closed"));
                return;
            }
            m_state.impl->ring_buffer.produce(result.value());
            m_state.phase = RedissExchangeSharedStateT<ResultT>::Phase::Parse;
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::on_send(std::expected<size_t, galay::ssl::SslError> result)
        {
            if (m_state.result.has_value()) {
                return;
            }
            if (!result) {
                set_send_error(result.error());
                return;
            }
            if (result.value() == 0) {
                set_error(RedisError(RedisErrorType::kSend, "Send returned 0"));
                return;
            }
            m_state.sent += result.value();
            if (m_state.sent >= m_state.active_encoded_view().size()) {
                if (m_state.impl != nullptr) {
                    m_state.impl->active_exchange_in_send = false;
                }
                if (m_state.expected_replies == 0) {
                    apply_command_state_on_complete();
                    complete_empty();
                } else {
                    m_state.phase = RedissExchangeSharedStateT<ResultT>::Phase::Parse;
                    if (m_state.impl != nullptr) {
                        m_state.impl->active_phase_timer_hook.notify_enter_recv();
                    }
                }
            }
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::on_shutdown(std::expected<void, galay::ssl::SslError>) {}

        RedissConnectSharedState::RedissConnectSharedState(RedissClientImpl* impl_in,
                                                           galay::kernel::Host resolved_host,
                                                           std::string ip_in,
                                                           int32_t port_in,
                                                           RedisConnectOptions options_in)
            : host(resolved_host)
            , options(std::move(options_in))
            , ip(std::move(ip_in))
            , impl(impl_in)
            , port(port_in)
        {
            values.reserve(1);
            if (impl == nullptr) {
                result = std::unexpected(RedisError(RedisErrorType::kInternal, "Rediss client impl is null"));
                phase = Phase::Invalid;
                return;
            }
            impl->reset_protocol_state();
            impl->is_closed = true;
        }

        RedissConnectMachine::RedissConnectMachine(RedissConnectSharedState state)
            : m_state(std::move(state))
            , m_driver((m_state.impl && m_state.impl->socket.has_value())
                           ? &m_state.impl->socket_ref()
                           : nullptr)
        {
        }

        void RedissConnectMachine::set_error(RedisError error) noexcept
        {
            if (m_state.impl != nullptr) {
                if (m_state.impl->socket.has_value()) {
                    const int fd = m_state.impl->socket->handle().fd;
                    if (fd >= 0) {
                        (void)::shutdown(fd, SHUT_RDWR); // Best-effort teardown on handshake/auth/select failure.
                    }
                }
                m_state.impl->is_closed = true;
                m_state.impl->reset_protocol_state();
            }
            m_state.result = std::unexpected(std::move(error));
            m_state.phase = RedissConnectSharedState::Phase::Invalid;
            m_ssl_active = false;
        }

        void RedissConnectMachine::set_connect_error(const IOError& io_error) noexcept
        {
            set_error(map_io_error_to_redis_error(io_error, RedisErrorType::kConnection));
        }

        void RedissConnectMachine::set_send_error(const galay::ssl::SslError& ssl_error) noexcept
        {
            set_error(RedisError(ssl_error));
        }

        void RedissConnectMachine::set_recv_error(const galay::ssl::SslError& ssl_error) noexcept
        {
            set_error(RedisError(ssl_error));
        }

        bool RedissConnectMachine::prepare_read_window()
        {
            if (!::galay::redis::detail::prepare_read_window(
                    m_state.impl->ring_buffer, m_state.read_iovecs,
                    m_state.read_iov_count, m_state.read_buffer, m_state.read_length)) {
                set_error(RedisError(
                    RedisErrorType::kBufferOverflow, "No writable TLS read window for response"));
                return false;
            }
            return true;
        }

        bool RedissConnectMachine::prepare_next_command()
        {
            RedisCommandBuilder builder;
            if (!m_state.hello_sent && m_state.options.version == 3) {
                m_state.pending_command = RedissConnectSharedState::PendingCommand::Hello;
                m_state.hello_sent = true;
                if (!m_state.options.username.empty() || !m_state.options.password.empty()) {
                    m_state.auth_sent = true;
                    const std::string_view user = m_state.options.username.empty()
                        ? std::string_view("default")
                        : std::string_view(m_state.options.username);
                    const std::array<std::string_view, 4> args{"3", "AUTH", user, m_state.options.password};
                    m_state.encoded_cmd = builder.command("HELLO", args).encoded;
                } else {
                    const std::array<std::string_view, 1> args{"3"};
                    m_state.encoded_cmd = builder.command("HELLO", args).encoded;
                }
                m_state.sent = 0;
                return true;
            }

            if (!m_state.auth_sent &&
                (!m_state.options.username.empty() || !m_state.options.password.empty())) {
                m_state.pending_command = RedissConnectSharedState::PendingCommand::Auth;
                m_state.auth_sent = true;
                m_state.encoded_cmd = m_state.options.username.empty()
                    ? builder.auth(m_state.options.password).encoded
                    : builder.auth(m_state.options.username, m_state.options.password).encoded;
                m_state.sent = 0;
                return true;
            }

            if (!m_state.select_sent && m_state.options.db_index != 0) {
                m_state.pending_command = RedissConnectSharedState::PendingCommand::Select;
                m_state.select_sent = true;
                m_state.encoded_cmd = builder.select(m_state.options.db_index).encoded;
                m_state.sent = 0;
                return true;
            }

            m_state.pending_command = RedissConnectSharedState::PendingCommand::None;
            m_state.encoded_cmd.clear();
            return false;
        }

        std::expected<bool, RedisError> RedissConnectMachine::try_parse_reply()
        {
            bool parse_error = false;
            const bool done = parse_replies_from_ring_buffer(
                m_state.impl->ring_buffer,
                m_state.impl->parser,
                1,
                m_state.values,
                parse_error,
                false,
                false,
                &m_state.impl->state_tracker,
                &m_state.impl->push_handler);

            if (parse_error) {
                return std::unexpected(RedisError(RedisErrorType::kParse, "Parse response error"));
            }
            if (!done) {
                return false;
            }
            if (m_state.values.empty()) {
                return std::unexpected(RedisError(RedisErrorType::kParse, "Empty response"));
            }

            RedisValue reply = std::move(m_state.values.front());
            m_state.values.clear();
            if (reply.is_error()) {
                const bool is_auth_error =
                    m_state.pending_command == RedissConnectSharedState::PendingCommand::Auth ||
                    (m_state.pending_command == RedissConnectSharedState::PendingCommand::Hello &&
                     (!m_state.options.username.empty() || !m_state.options.password.empty()));
                return std::unexpected(RedisError(
                    is_auth_error ? RedisErrorType::kAuth : RedisErrorType::kInvalid,
                    reply.to_error()));
            }

            if (prepare_next_command()) {
                m_state.phase = RedissConnectSharedState::Phase::Send;
            } else {
                m_state.phase = RedissConnectSharedState::Phase::Done;
                m_state.impl->is_closed = false;
                m_state.result = RedisVoidResult{};
            }
            return true;
        }

        galay::kernel::MachineAction<RedissConnectMachine::result_type>
        RedissConnectMachine::advance_ssl()
        {
            using Action = galay::kernel::MachineAction<result_type>;
            auto wait = m_driver.poll();
            if (m_driver.completed()) {
                if (m_state.phase == RedissConnectSharedState::Phase::Handshake) {
                    handle_handshake_result(m_driver.take_handshake_result());
                } else if (m_state.phase == RedissConnectSharedState::Phase::Send) {
                    handle_send_result(m_driver.take_send_result());
                } else if (m_state.phase == RedissConnectSharedState::Phase::Parse) {
                    handle_recv_result(m_driver.take_recv_result());
                } else {
                    set_error(RedisError(RedisErrorType::kInternal, "Unexpected TLS connect driver phase"));
                }
                return advance();
            }

            if (wait.kind == galay::ssl::SslOperationDriver::WaitKind::kRead) {
                return Action::wait_read(m_driver.recv_context().m_buffer, m_driver.recv_context().m_length);
            }
            if (wait.kind == galay::ssl::SslOperationDriver::WaitKind::kWrite) {
                return Action::wait_write(m_driver.send_context().m_buffer, m_driver.send_context().m_length);
            }

            set_error(RedisError(RedisErrorType::kInternal, "TLS connect driver returned no wait action"));
            return Action::complete(std::move(*m_state.result));
        }

        void RedissConnectMachine::handle_handshake_result(std::expected<void, galay::ssl::SslError> result)
        {
            m_ssl_active = false;
            if (!result) {
                set_error(RedisError(result.error()));
                return;
            }
            if (prepare_next_command()) {
                m_state.phase = RedissConnectSharedState::Phase::Send;
            } else {
                m_state.phase = RedissConnectSharedState::Phase::Done;
                m_state.impl->is_closed = false;
                m_state.result = RedisVoidResult{};
            }
        }

        void RedissConnectMachine::handle_send_result(std::expected<size_t, galay::ssl::SslError> result)
        {
            m_ssl_active = false;
            if (!result) {
                set_send_error(result.error());
                return;
            }
            if (result.value() == 0) {
                set_error(RedisError(RedisErrorType::kSend, "Send returned 0"));
                return;
            }
            m_state.sent += result.value();
            if (m_state.sent >= m_state.encoded_cmd.size()) {
                m_state.phase = RedissConnectSharedState::Phase::Parse;
            }
        }

        void RedissConnectMachine::handle_recv_result(std::expected<size_t, galay::ssl::SslError> result)
        {
            m_ssl_active = false;
            if (!result) {
                set_recv_error(result.error());
                return;
            }
            if (result.value() == 0) {
                set_error(RedisError(RedisErrorType::kConnectionClosed, "TLS redis connection closed"));
                return;
            }
            m_state.impl->ring_buffer.produce(result.value());
            m_state.phase = RedissConnectSharedState::Phase::Parse;
        }

        galay::kernel::MachineAction<RedissConnectMachine::result_type>
        RedissConnectMachine::advance()
        {
            using Action = galay::kernel::MachineAction<result_type>;
            if (m_state.result.has_value()) {
                return Action::complete(std::move(*m_state.result));
            }

            switch (m_state.phase) {
            case RedissConnectSharedState::Phase::Invalid:
                set_error(RedisError(RedisErrorType::kInternal, "Rediss connect machine in invalid state"));
                return Action::complete(std::move(*m_state.result));
            case RedissConnectSharedState::Phase::Connect:
                return Action::wait_connect(m_state.host);
            case RedissConnectSharedState::Phase::Handshake:
                if (!m_ssl_active) {
                    m_driver.start_handshake();
                    m_ssl_active = true;
                }
                return advance_ssl();
            case RedissConnectSharedState::Phase::Send:
                if (m_state.sent >= m_state.encoded_cmd.size()) {
                    m_state.phase = RedissConnectSharedState::Phase::Parse;
                    m_ssl_active = false;
                    return Action::continue_();
                }
                if (!m_ssl_active) {
                    m_driver.start_send(m_state.encoded_cmd.data() + m_state.sent,
                                        m_state.encoded_cmd.size() - m_state.sent);
                    m_ssl_active = true;
                }
                return advance_ssl();
            case RedissConnectSharedState::Phase::Parse: {
                auto parsed = try_parse_reply();
                if (!parsed.has_value()) {
                    set_error(std::move(parsed.error()));
                    return Action::complete(std::move(*m_state.result));
                }
                if (parsed.value()) {
                    return Action::continue_();
                }
                if (!prepare_read_window()) {
                    return Action::complete(std::move(*m_state.result));
                }
                if (!m_ssl_active) {
                    m_driver.start_recv(m_state.read_buffer, m_state.read_length);
                    m_ssl_active = true;
                }
                return advance_ssl();
            }
            case RedissConnectSharedState::Phase::Done:
                if (!m_state.result.has_value()) {
                    m_state.result = RedisVoidResult{};
                }
                return Action::complete(std::move(*m_state.result));
            }

            set_error(RedisError(RedisErrorType::kInternal, "Unknown rediss connect state"));
            return Action::complete(std::move(*m_state.result));
        }

        void RedissConnectMachine::on_connect(std::expected<void, IOError> result)
        {
            if (m_state.result.has_value()) {
                return;
            }
            if (!result.has_value()) {
                set_connect_error(result.error());
                return;
            }
            m_state.phase = RedissConnectSharedState::Phase::Handshake;
        }

        void RedissConnectMachine::on_read(std::expected<size_t, IOError> result)
        {
            if (!m_state.result.has_value()) {
                m_driver.on_read(std::move(result));
            }
        }

        void RedissConnectMachine::on_write(std::expected<size_t, IOError> result)
        {
            if (!m_state.result.has_value()) {
                m_driver.on_write(std::move(result));
            }
        }

        // ==================== RedissExchangeOperationT ====================

        template<typename ResultT>
        RedissExchangeOperationT<ResultT>::RedissExchangeOperationT(
            StateMachineOp op,
            RedissClientImpl* impl,
            std::chrono::milliseconds send_timeout,
            std::chrono::milliseconds recv_timeout,
            bool has_send_payload) noexcept
            : m_op(std::move(op))
            , m_impl(impl)
            , m_send_timeout(send_timeout)
            , m_recv_timeout(recv_timeout)
            , m_has_send_payload(has_send_payload)
            , m_use_config_timeout(send_timeout >= std::chrono::milliseconds(0) ||
                                   recv_timeout >= std::chrono::milliseconds(0))
        {
        }

        template<typename ResultT>
        RedissExchangeOperationT<ResultT>::RedissExchangeOperationT(
            RedissExchangeOperationT&& other) noexcept
            : m_op([&other]() noexcept -> StateMachineOp&& {
                  if (other.m_using_config_inline_timer) {
                      other.m_op.cancel_bound_timeout_timer();
                      other.m_config_inline_timer.cancel_on_owner();
                      other.m_using_config_inline_timer = false;
                  }
                  return std::move(other.m_op);
              }())
            , m_impl(std::exchange(other.m_impl, nullptr))
            , m_config_fallback_timer(std::move(other.m_config_fallback_timer))
            , m_config_scheduler(std::exchange(other.m_config_scheduler, nullptr))
            , m_config_waiter_state(std::exchange(other.m_config_waiter_state, nullptr))
            , m_send_timeout(other.m_send_timeout)
            , m_recv_timeout(other.m_recv_timeout)
            , m_has_send_payload(other.m_has_send_payload)
            , m_use_config_timeout(std::exchange(other.m_use_config_timeout, false))
            , m_using_config_inline_timer(false)
        {
            if (m_impl != nullptr && m_impl->active_phase_timer_hook.ctx == &other) {
                m_impl->active_phase_timer_hook.ctx = this;
            }
            if (m_config_fallback_timer != nullptr) {
                m_op.bind_timeout_timer(m_config_fallback_timer.get());
            }
        }

        template<typename ResultT>
        RedissExchangeOperationT<ResultT>& RedissExchangeOperationT<ResultT>::operator=(
            RedissExchangeOperationT&& other) noexcept
        {
            if (this != &other) {
                cancel_config_timer();
                m_op.cancel_bound_timeout_timer();
                if (other.m_using_config_inline_timer) {
                    other.m_op.cancel_bound_timeout_timer();
                    other.m_config_inline_timer.cancel_on_owner();
                    other.m_using_config_inline_timer = false;
                }
                m_op = std::move(other.m_op);
                m_impl = std::exchange(other.m_impl, nullptr);
                m_config_fallback_timer = std::move(other.m_config_fallback_timer);
                m_config_scheduler = std::exchange(other.m_config_scheduler, nullptr);
                m_config_waiter_state = std::exchange(other.m_config_waiter_state, nullptr);
                m_send_timeout = other.m_send_timeout;
                m_recv_timeout = other.m_recv_timeout;
                m_has_send_payload = other.m_has_send_payload;
                m_use_config_timeout = std::exchange(other.m_use_config_timeout, false);
                m_using_config_inline_timer = false;
                if (m_impl != nullptr && m_impl->active_phase_timer_hook.ctx == &other) {
                    m_impl->active_phase_timer_hook.ctx = this;
                }
                if (m_config_fallback_timer != nullptr) {
                    m_op.bind_timeout_timer(m_config_fallback_timer.get());
                }
            }
            return *this;
        }

        template<typename ResultT>
        RedissExchangeOperationT<ResultT>::~RedissExchangeOperationT() noexcept
        {
            cancel_config_timer();
            m_op.cancel_bound_timeout_timer();
        }

        template<typename ResultT>
        void RedissExchangeOperationT<ResultT>::cancel_config_timer() noexcept
        {
            detach_impl_hook();
            if (m_using_config_inline_timer) {
                m_using_config_inline_timer = false;
                m_config_inline_timer.cancel_on_owner();
            }
            if (m_config_fallback_timer != nullptr) {
                m_config_fallback_timer->clear_waker();
                m_config_fallback_timer->cancel();
                m_config_fallback_timer.reset();
            }
        }

        template<typename ResultT>
        void RedissExchangeOperationT<ResultT>::detach_impl_hook() noexcept
        {
            if (m_impl != nullptr && m_impl->active_phase_timer_hook.ctx == this) {
                m_impl->active_phase_timer_hook = {};
            }
        }

        template<typename ResultT>
        void RedissExchangeOperationT<ResultT>::on_enter_recv_trampoline(void* ctx) noexcept
        {
            if (ctx != nullptr) {
                static_cast<RedissExchangeOperationT<ResultT>*>(ctx)->on_enter_recv_phase();
            }
        }

        template<typename ResultT>
        bool RedissExchangeOperationT<ResultT>::arm_phase_timeout_on_owner(std::chrono::milliseconds duration)
        {
            const auto effective = duration > std::chrono::milliseconds(0)
                ? duration
                : std::chrono::milliseconds(1);
            m_config_inline_timer.arm_on_owner(effective, m_config_waiter_state);
            m_op.bind_inline_timeout_timer(&m_config_inline_timer);
            const bool added = m_config_scheduler->add_raw_timer(&m_config_inline_timer);
            m_config_inline_timer.finish_arming();
            if (!added || m_config_inline_timer.timed_out()) {
                m_op.cancel_bound_timeout_timer();
                m_config_inline_timer.cancel_on_owner();
                m_using_config_inline_timer = false;
                return false;
            }
            m_using_config_inline_timer = true;
            return true;
        }

        template<typename ResultT>
        void RedissExchangeOperationT<ResultT>::on_enter_recv_phase() noexcept
        {
            if (!m_use_config_timeout ||
                m_config_scheduler == nullptr ||
                m_config_scheduler->type() != galay::kernel::kIOScheduler ||
                galay::kernel::detail::current_scheduler() != m_config_scheduler) {
                return;
            }

            if (m_using_config_inline_timer) {
                m_op.cancel_bound_timeout_timer();
                m_config_inline_timer.cancel_on_owner();
                m_using_config_inline_timer = false;
            }

            if (m_recv_timeout >= std::chrono::milliseconds(0)) {
                const auto effective = m_recv_timeout > std::chrono::milliseconds(0)
                    ? m_recv_timeout
                    : std::chrono::milliseconds(1);
                m_config_inline_timer.arm_on_owner(effective, m_config_waiter_state);
                m_op.bind_inline_timeout_timer(&m_config_inline_timer);
                const bool added = m_config_scheduler->add_raw_timer(&m_config_inline_timer);
                m_config_inline_timer.finish_arming();
                if (added) {
                    m_using_config_inline_timer = true;
                } else {
                    m_op.cancel_bound_timeout_timer();
                    m_config_inline_timer.cancel_on_owner();
                }
            }
        }

        template<typename ResultT>
        bool RedissExchangeOperationT<ResultT>::arm_initial_config_timeout(
            galay::kernel::Scheduler* scheduler,
            galay::kernel::TaskState* waiter_state,
            galay::kernel::Waker fallback_waker)
        {
            if (scheduler == nullptr) {
                if (owns_io_registration()) {
                    m_op.mark_timeout();
                }
                return false;
            }

            m_config_scheduler = scheduler;
            m_config_waiter_state = waiter_state;
            const bool in_send =
                m_has_send_payload && (m_impl == nullptr || m_impl->active_exchange_in_send);
            const std::chrono::milliseconds initial_duration =
                in_send ? m_send_timeout : m_recv_timeout;

            if (scheduler->type() == galay::kernel::kIOScheduler &&
                galay::kernel::detail::current_scheduler() == scheduler) {
                if (in_send && m_impl != nullptr) {
                    m_impl->active_phase_timer_hook =
                        ExchangePhaseTimerHook{&on_enter_recv_trampoline, this};
                }
                if (initial_duration < std::chrono::milliseconds(0)) {
                    return true;
                }
                if (initial_duration == std::chrono::milliseconds(0) ||
                    !arm_phase_timeout_on_owner(initial_duration)) {
                    detach_impl_hook();
                    if (owns_io_registration()) {
                        if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                            const uint8_t mask = owned_io_slot_mask();
                            if (mask != 0) {
                                (void)galay::kernel::detail::remove_timed_out_io_registration(
                                    scheduler, ctrl, mask);
                            }
                        }
                        m_op.mark_timeout();
                    }
                    return false;
                }
                return true;
            }

            const std::chrono::milliseconds fallback_duration =
                initial_duration >= std::chrono::milliseconds(0) ? initial_duration : m_recv_timeout;
            if (fallback_duration < std::chrono::milliseconds(0)) {
                return true;
            }
            m_config_fallback_timer = galay::kernel::TimeoutTimer::create(fallback_duration);
            m_config_fallback_timer->set_waker(std::move(fallback_waker));
            m_op.bind_timeout_timer(m_config_fallback_timer.get());
            if (!scheduler->add_timer(m_config_fallback_timer)) {
                m_config_fallback_timer->timeout_now();
            }
            return m_config_fallback_timer->arm_waker();
        }

        template<typename ResultT>
        typename RedissExchangeOperationT<ResultT>::result_type
        RedissExchangeOperationT<ResultT>::await_resume()
        {
            detach_impl_hook();
            if (m_using_config_inline_timer) {
                m_using_config_inline_timer = false;
                const bool timed_out = m_config_inline_timer.timed_out();
                m_config_inline_timer.cancel_on_owner();
                if (timed_out && owns_io_registration()) {
                    if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                        const uint8_t mask = owned_io_slot_mask();
                        if (mask != 0) {
                            (void)galay::kernel::detail::remove_timed_out_io_registration(
                                m_config_scheduler, ctrl, mask);
                        }
                    }
                    m_op.mark_timeout();
                }
                return m_op.await_resume();
            }

            if (auto timer = std::move(m_config_fallback_timer)) {
                const bool timed_out = timer->timeouted();
                timer->clear_waker();
                if (timed_out && owns_io_registration()) {
                    if (auto* ctrl = io_registration_controller(); ctrl != nullptr) {
                        const uint8_t mask = owned_io_slot_mask();
                        if (mask != 0) {
                            (void)galay::kernel::detail::remove_timed_out_io_registration(
                                m_config_scheduler, ctrl, mask);
                        }
                    }
                    m_op.mark_timeout();
                }
                timer->cancel();
            }

            return m_op.await_resume();
        }

        // ==================== RedissConnectOperation ====================

        RedissConnectOperation::StateMachineOp build_resolved_rediss_connect_sm(
            RedissClientImpl* impl,
            const galay::kernel::Host& resolved_host,
            std::string host_label,
            int32_t port,
            RedisConnectOptions options,
            std::string_view server_name)
        {
            const IPType ip_type = resolved_host.is_ipv6() ? IPType::IPV6 : IPType::IPV4;
            if (const auto reset = impl->reset_socket(ip_type, server_name); !reset) {
                RedissConnectSharedState err_state(nullptr, Host{}, std::string(), 0, RedisConnectOptions{});
                err_state.result = std::unexpected(reset.error());
                err_state.phase = RedissConnectSharedState::Phase::Done;
                return galay::kernel::AwaitableBuilder<RedisVoidResult>::from_state_machine(
                           impl->ready_controller(),
                           RedissConnectMachine(std::move(err_state)))
                    .build();
            }
            return galay::kernel::AwaitableBuilder<RedisVoidResult>::from_state_machine(
                       impl->socket_ref().controller(),
                       RedissConnectMachine(
                           RedissConnectSharedState(
                               impl, resolved_host, std::move(host_label), port, std::move(options))))
                .build();
        }

        RedissConnectOperation::RedissConnectOperation(StateMachineOp op) noexcept
            : m_op(std::move(op))
        {
        }

        RedissConnectOperation::RedissConnectOperation(RedisVoidResult ready_result) noexcept
            : m_ready_result(std::move(ready_result))
        {
        }

        RedissConnectOperation::RedissConnectOperation(
            std::unique_ptr<ColdDnsParams> cold_params) noexcept
            : m_cold_params(std::move(cold_params))
        {
        }

        RedissConnectOperation::RedissConnectOperation(RedissConnectOperation&& other) noexcept
            : galay::kernel::TimeoutTimerBinding(std::move(other))
            , m_op(std::move(other.m_op))
            , m_ready_result(std::move(other.m_ready_result))
            , m_cold_params(std::move(other.m_cold_params))
            , m_cold_live_token(std::move(other.m_cold_live_token))
            , m_cold_waker(std::move(other.m_cold_waker))
            , m_caller_handle_addr(std::exchange(other.m_caller_handle_addr, nullptr))
            , m_suspend_op_fn(std::exchange(other.m_suspend_op_fn, nullptr))
            , m_observed_inline_timer(std::exchange(other.m_observed_inline_timer, nullptr))
            , m_observed_raw_timer(std::exchange(other.m_observed_raw_timer, nullptr))
        {
        }

        RedissConnectOperation&
        RedissConnectOperation::operator=(RedissConnectOperation&& other) noexcept
        {
            if (this != &other) {
                cancel_cold_dns_token();
                galay::kernel::TimeoutTimerBinding::operator=(std::move(other));
                m_op = std::move(other.m_op);
                m_ready_result = std::move(other.m_ready_result);
                m_cold_params = std::move(other.m_cold_params);
                m_cold_live_token = std::move(other.m_cold_live_token);
                m_cold_waker = std::move(other.m_cold_waker);
                m_caller_handle_addr = std::exchange(other.m_caller_handle_addr, nullptr);
                m_suspend_op_fn = std::exchange(other.m_suspend_op_fn, nullptr);
                m_observed_inline_timer = std::exchange(other.m_observed_inline_timer, nullptr);
                m_observed_raw_timer = std::exchange(other.m_observed_raw_timer, nullptr);
            }
            return *this;
        }

        RedissConnectOperation::~RedissConnectOperation()
        {
            cancel_cold_dns_token();
        }

        void RedissConnectOperation::cancel_cold_dns_token() noexcept
        {
            if (m_cold_live_token) {
                m_cold_live_token->store(false, std::memory_order_release);
                m_cold_live_token.reset();
            }
        }

        bool RedissConnectOperation::await_ready()
        {
            if (m_op.has_value()) {
                return m_op->await_ready();
            }
            if (m_ready_result.has_value()) {
                return true;
            }
            if (m_cold_params != nullptr && m_cold_params->impl != nullptr) {
                std::expected<galay::kernel::Host, IOError> fast_host{
                    std::unexpected(IOError(galay::kernel::kNotReady, 0))};
                if (galay::kernel::detail::try_resolve_host_fast(
                        m_cold_params->host,
                        static_cast<uint16_t>(m_cold_params->port),
                        IPType::AUTO,
                        fast_host)) {
                    auto params = std::move(m_cold_params);
                    if (!fast_host || !fast_host->valid()) {
                        params->impl->is_closed = true;
                        params->impl->reset_protocol_state();
                        m_ready_result = std::unexpected(
                            RedisError(RedisErrorType::kHostInvalid,
                                       "Failed to resolve redis host: " + params->host));
                        return true;
                    }
                    auto& built = m_op.emplace(build_resolved_rediss_connect_sm(
                        params->impl,
                        *fast_host,
                        std::move(params->host),
                        params->port,
                        std::move(params->options),
                        params->server_name));
                    return built.await_ready();
                }
            }
            return false;
        }

        bool RedissConnectOperation::start_cold_dns(galay::kernel::Waker waker,
                                                    void* handle_addr,
                                                    SuspendOpFn suspend_fn)
        {
            if (!m_cold_params || !m_cold_params->impl) {
                m_ready_result = std::unexpected(
                    RedisError(RedisErrorType::kInternal, "Invalid cold DNS TLS connect state"));
                return false;
            }

            auto* scheduler = waker.get_scheduler();
            if (scheduler == nullptr || scheduler->type() != galay::kernel::kIOScheduler) {
                m_cold_params->impl->is_closed = true;
                m_ready_result = std::unexpected(
                    RedisError(RedisErrorType::kInternal, "Rediss connect requires an IOScheduler"));
                return false;
            }

            auto live_token = std::shared_ptr<std::atomic<bool>>(
                new (std::nothrow) std::atomic<bool>(true));
            if (!live_token) {
                m_cold_params->impl->is_closed = true;
                m_ready_result = std::unexpected(
                    RedisError(RedisErrorType::kInternal, "Out of memory starting async DNS"));
                return false;
            }

            m_cold_live_token = live_token;
            m_cold_waker = std::move(waker);
            m_caller_handle_addr = handle_addr;
            m_suspend_op_fn = suspend_fn;

            auto* io_scheduler = static_cast<IOScheduler*>(scheduler);
            const std::string host_copy = m_cold_params->host;
            const uint16_t port_copy = static_cast<uint16_t>(m_cold_params->port);

            if (!schedule_cold_dns_lookup(io_scheduler, host_copy, port_copy, live_token, this)) {
                cancel_cold_dns_token();
                m_cold_params->impl->is_closed = true;
                m_ready_result = std::unexpected(
                    RedisError(RedisErrorType::kConnection, "Failed to schedule async DNS resolution"));
                return false;
            }
            return true;
        }

        void RedissConnectOperation::on_cold_dns_resolved(
            std::expected<galay::kernel::Host, IOError> resolved) noexcept
        {
            cancel_cold_dns_token();
            auto params = std::move(m_cold_params);
            if (!params || !params->impl) {
                return;
            }

            if ((m_observed_inline_timer != nullptr && m_observed_inline_timer->timed_out()) ||
                (m_observed_raw_timer != nullptr && m_observed_raw_timer->timeouted())) {
                params->impl->is_closed = true;
                params->impl->reset_protocol_state();
                m_ready_result = std::unexpected(
                    RedisError(RedisErrorType::kTimeout, "Rediss connect timed out"));
                return;
            }

            if (!resolved || !resolved->valid()) {
                params->impl->is_closed = true;
                params->impl->reset_protocol_state();
                m_ready_result = std::unexpected(
                    RedisError(RedisErrorType::kHostInvalid,
                               "Failed to resolve redis host: " + params->host));
                cancel_bound_timeout_timer();
                m_cold_waker.wake_up();
                return;
            }

            auto& built = m_op.emplace(build_resolved_rediss_connect_sm(
                params->impl,
                *resolved,
                std::move(params->host),
                params->port,
                std::move(params->options),
                params->server_name));
            this->forward_bound_timeout_timer(built);
            m_observed_inline_timer = nullptr;
            m_observed_raw_timer = nullptr;

            const bool suspended = m_suspend_op_fn != nullptr &&
                                   m_suspend_op_fn(built, m_caller_handle_addr);
            if (!suspended) {
                built.cancel_bound_timeout_timer();
                m_cold_waker.wake_up();
            }
        }

        RedissConnectOperation::result_type RedissConnectOperation::await_resume()
        {
            cancel_cold_dns_token();
            cancel_bound_timeout_timer();
            if (m_op.has_value()) {
                return m_op->await_resume();
            }
            if (m_ready_result.has_value()) {
                return std::move(*m_ready_result);
            }
            return std::unexpected(
                RedisError(RedisErrorType::kInternal, "Rediss connect completed without result"));
        }

        void RedissConnectOperation::mark_timeout()
        {
            cancel_cold_dns_token();
            if (m_op.has_value()) {
                m_op->mark_timeout();
                return;
            }
            if (m_cold_params && m_cold_params->impl) {
                m_cold_params->impl->is_closed = true;
                m_cold_params->impl->reset_protocol_state();
                m_cold_params.reset();
            }
            m_ready_result = std::unexpected(
                RedisError(RedisErrorType::kTimeout, "Rediss connect timed out"));
        }

        bool RedissConnectOperation::owns_io_registration() noexcept
        {
            if (m_op.has_value()) {
                return galay::kernel::detail::awaitable_still_owns_io_registration(*m_op);
            }
            return !m_ready_result.has_value();
        }

        galay::kernel::IOController* RedissConnectOperation::io_registration_controller() noexcept
        {
            return m_op.has_value() ? m_op->io_registration_controller() : nullptr;
        }

        uint8_t RedissConnectOperation::owned_io_slot_mask() noexcept
        {
            return m_op.has_value() ? m_op->owned_io_slot_mask() : uint8_t{0};
        }

        void RedissConnectOperation::bind_timeout_timer(galay::kernel::TimeoutTimer* timer) noexcept
        {
            if (m_op.has_value()) {
                m_op->bind_timeout_timer(timer);
                return;
            }
            m_observed_raw_timer = timer;
            m_observed_inline_timer = nullptr;
            galay::kernel::TimeoutTimerBinding::bind_timeout_timer(timer);
        }

        void RedissConnectOperation::bind_inline_timeout_timer(
            galay::kernel::InlineIoTimeoutTimer* timer) noexcept
        {
            if (m_op.has_value()) {
                m_op->bind_inline_timeout_timer(timer);
                return;
            }
            m_observed_inline_timer = timer;
            m_observed_raw_timer = nullptr;
            galay::kernel::TimeoutTimerBinding::bind_inline_timeout_timer(timer);
        }

        void RedissConnectOperation::cancel_bound_timeout_timer() noexcept
        {
            m_observed_inline_timer = nullptr;
            m_observed_raw_timer = nullptr;
            if (m_op.has_value()) {
                m_op->cancel_bound_timeout_timer();
            }
            galay::kernel::TimeoutTimerBinding::cancel_bound_timeout_timer();
        }

        template<typename ResultT>
        RedissExchangeOperationT<ResultT> make_ready_exchange_operation(
            galay::kernel::IOController* controller,
            galay::ssl::SslSocket* socket,
            ResultT result)
        {
            RedissExchangeSharedStateT<ResultT> state(nullptr, std::string(), 0, false);
            state.result = std::move(result);
            state.phase = RedissExchangeSharedStateT<ResultT>::Phase::Done;
            auto sm = galay::ssl::SslAwaitableBuilder<ResultT>::from_state_machine(
                          controller, socket, RedissExchangeMachineT<ResultT>(std::move(state)))
                          .build();
            return RedissExchangeOperationT<ResultT>(std::move(sm));
        }

        template<typename ResultT = RedissCommandResult, typename MakeStateFn>
        RedissExchangeOperationT<ResultT> build_rediss_exchange_from_state(
            RedissClientImpl* impl,
            MakeStateFn&& make_state,
            bool recv_only)
        {
            if (!impl) {
                return make_ready_exchange_operation<ResultT>(
                    nullptr, nullptr,
                    std::unexpected(RedisError(RedisErrorType::kInternal, "Rediss client impl is null")));
            }
            auto* sock = impl->socket.has_value() ? &impl->socket_ref() : nullptr;
            if (impl->boot_error.has_value()) {
                return make_ready_exchange_operation<ResultT>(
                    impl->ready_controller(), sock, std::unexpected(*impl->boot_error));
            }
            if (impl->is_closed) {
                return make_ready_exchange_operation<ResultT>(
                    impl->ready_controller(), sock,
                    std::unexpected(RedisError(RedisErrorType::kConnectionClosed,
                                               "Rediss client is not connected")));
            }
            RedissExchangeSharedStateT<ResultT> state = make_state();
            const bool has_send_payload = !recv_only && !state.active_encoded_view().empty();
            auto sm = galay::ssl::SslAwaitableBuilder<ResultT>::from_state_machine(
                          impl->socket_ref().controller(),
                          &impl->socket_ref(),
                          RedissExchangeMachineT<ResultT>(std::move(state)))
                          .build();
            return RedissExchangeOperationT<ResultT>(
                std::move(sm),
                impl,
                recv_only ? std::chrono::milliseconds(-1) : impl->config.send_timeout,
                impl->config.recv_timeout,
                has_send_payload);
        }

        RedissConnectOperation build_rediss_connect(RedissClientImpl* impl,
                                                    std::string host,
                                                    int32_t port,
                                                    RedisConnectOptions options,
                                                    std::string server_name)
        {
            if (!impl) {
                return RedissConnectOperation(
                    std::unexpected(RedisError(RedisErrorType::kInternal, "Rediss client impl is null")));
            }
            if (impl->boot_error.has_value()) {
                return RedissConnectOperation(std::unexpected(*impl->boot_error));
            }
            if (host.empty()) {
                impl->is_closed = true;
                return RedissConnectOperation(
                    std::unexpected(RedisError(RedisErrorType::kHostInvalid, "Empty redis host")));
            }
            if (port <= 0 || port > 65535) {
                impl->is_closed = true;
                return RedissConnectOperation(
                    std::unexpected(RedisError(RedisErrorType::kPortInvalid, "Redis port out of range")));
            }
            if (options.db_index < 0) {
                impl->is_closed = true;
                return RedissConnectOperation(
                    std::unexpected(RedisError(RedisErrorType::kDbIndexInvalid, "Redis db_index cannot be negative")));
            }
            if (options.version != 2 && options.version != 3) {
                impl->is_closed = true;
                return RedissConnectOperation(
                    std::unexpected(RedisError(RedisErrorType::kVersionInvalid, "Unsupported RESP protocol version")));
            }

            std::expected<Host, IOError> fast_host{
                std::unexpected(IOError(galay::kernel::kNotReady, 0))};
            if (galay::kernel::detail::try_resolve_host_fast(
                    host, static_cast<uint16_t>(port), IPType::AUTO, fast_host)) {
                if (!fast_host || !fast_host->valid()) {
                    impl->is_closed = true;
                    impl->reset_protocol_state();
                    return RedissConnectOperation(
                        std::unexpected(RedisError(RedisErrorType::kHostInvalid,
                                                   "Failed to resolve redis host: " + host)));
                }
                return RedissConnectOperation(build_resolved_rediss_connect_sm(
                    impl, *fast_host, std::move(host), port, std::move(options), server_name));
            }

            if (impl->socket.has_value()) {
                if (const int old_fd = impl->socket->handle().fd; old_fd >= 0) {
                    (void)::shutdown(old_fd, SHUT_RDWR); // Best-effort shutdown before reconnect.
                }
            }
            impl->is_closed = true;
            impl->reset_protocol_state();

            auto cold_params = std::make_unique<RedissConnectOperation::ColdDnsParams>();
            cold_params->impl = impl;
            cold_params->host = std::move(host);
            cold_params->server_name = std::move(server_name);
            cold_params->port = port;
            cold_params->options = std::move(options);
            return RedissConnectOperation(std::move(cold_params));
        }
    } // namespace detail

    RedissClient::RedissClient(IOScheduler* scheduler,
                               AsyncRedisConfig config,
                               RedissClientConfig tls_config)
        : m_impl(std::make_unique<detail::RedissClientImpl>(
              scheduler, std::move(config), std::move(tls_config)))
    {
    }

    RedissClient::RedissClient(RedissClient&& other) noexcept = default;
    RedissClient& RedissClient::operator=(RedissClient&& other) noexcept = default;
    RedissClient::~RedissClient() = default;

    detail::RedissConnectOperation RedissClient::connect(const std::string& url)
    {
        if (!m_impl) {
            return detail::RedissConnectOperation(
                std::unexpected(RedisError(RedisErrorType::kInternal, "Rediss client impl is null")));
        }
        if (m_impl->boot_error.has_value()) {
            return detail::RedissConnectOperation(std::unexpected(*m_impl->boot_error));
        }
        auto parsed = detail::parse_redis_url(url, "rediss", 6380);
        if (!parsed.has_value()) {
            m_impl->is_closed = true;
            return detail::RedissConnectOperation(std::unexpected(parsed.error()));
        }

        RedisConnectOptions options;
        options.username = std::move(parsed->username);
        options.password = std::move(parsed->password);
        options.db_index = parsed->db_index;
        options.version = parsed->version;

        std::string sni_name = !m_impl->tls_config.server_name.empty()
            ? m_impl->tls_config.server_name
            : parsed->host;
        return detail::build_rediss_connect(
            m_impl.get(), std::move(parsed->host), parsed->port,
            std::move(options), std::move(sni_name));
    }

    detail::RedissConnectOperation RedissClient::connect(const std::string& ip,
                                                         int32_t port,
                                                         RedisConnectOptions options)
    {
        if (!m_impl) {
            return detail::RedissConnectOperation(
                std::unexpected(RedisError(RedisErrorType::kInternal, "Rediss client impl is null")));
        }
        if (m_impl->boot_error.has_value()) {
            return detail::RedissConnectOperation(std::unexpected(*m_impl->boot_error));
        }

        std::string_view clean_host = ip;
        if (clean_host.size() >= 2 && clean_host.front() == '[' && clean_host.back() == ']') {
            clean_host.remove_prefix(1);
            clean_host.remove_suffix(1);
        }
        std::string sni_name = !m_impl->tls_config.server_name.empty()
            ? m_impl->tls_config.server_name
            : std::string(clean_host);
        return detail::build_rediss_connect(
            m_impl.get(), ip, port, std::move(options), std::move(sni_name));
    }

    detail::RedissExchangeOperation RedissClient::command(RedisEncodedCommand command_packet)
    {
        return detail::build_rediss_exchange_from_state<detail::RedissCommandResult>(
            m_impl.get(),
            [impl = m_impl.get(),
             pkt = std::move(command_packet.encoded),
             replies = command_packet.expected_replies,
             flags = command_packet.state_flags]() mutable {
                return detail::RedissExchangeSharedState(impl, std::move(pkt), replies, false, nullptr, flags);
            },
            false);
    }

    detail::RedissBufferExchangeOperation RedissClient::command(
        RedisEncodedCommand command_packet,
        std::vector<RedisValue>& out)
    {
        out.clear();
        return detail::build_rediss_exchange_from_state<detail::RedisBufferExchangeResult>(
            m_impl.get(),
            [impl = m_impl.get(),
             pkt = std::move(command_packet.encoded),
             replies = command_packet.expected_replies,
             flags = command_packet.state_flags,
             out_ptr = &out]() mutable {
                return detail::RedissBufferExchangeSharedState(impl, std::move(pkt), replies, false, out_ptr, flags);
            },
            false);
    }

    detail::RedissExchangeOperation RedissClient::command(const RedisBorrowedCommand& packet)
    {
        return detail::build_rediss_exchange_from_state<detail::RedissCommandResult>(
            m_impl.get(),
            [impl = m_impl.get(),
             encoded = packet.encoded(),
             replies = packet.expected_replies(),
             flags = packet.state_flags()]() {
                return detail::RedissExchangeSharedState(impl, encoded, replies, false, nullptr, flags);
            },
            false);
    }

    detail::RedissBufferExchangeOperation RedissClient::command(
        const RedisBorrowedCommand& packet,
        std::vector<RedisValue>& out)
    {
        out.clear();
        return detail::build_rediss_exchange_from_state<detail::RedisBufferExchangeResult>(
            m_impl.get(),
            [impl = m_impl.get(),
             encoded = packet.encoded(),
             replies = packet.expected_replies(),
             flags = packet.state_flags(),
             out_ptr = &out]() {
                return detail::RedissBufferExchangeSharedState(impl, encoded, replies, false, out_ptr, flags);
            },
            false);
    }

    detail::RedissExchangeOperation RedissClient::receive(size_t expected_replies)
    {
        return detail::build_rediss_exchange_from_state<detail::RedissCommandResult>(
            m_impl.get(),
            [impl = m_impl.get(), expected_replies]() {
                return detail::RedissExchangeSharedState(impl, std::string(), expected_replies, true);
            },
            true);
    }

    detail::RedissBufferExchangeOperation RedissClient::receive(
        size_t expected_replies,
        std::vector<RedisValue>& out)
    {
        out.clear();
        return detail::build_rediss_exchange_from_state<detail::RedisBufferExchangeResult>(
            m_impl.get(),
            [impl = m_impl.get(), expected_replies, out_ptr = &out]() {
                return detail::RedissBufferExchangeSharedState(
                    impl, std::string(), expected_replies, true, out_ptr);
            },
            true);
    }

    detail::RedissExchangeOperation RedissClient::batch(std::span<const RedisCommandView> commands)
    {
        return detail::build_rediss_exchange_from_state<detail::RedissCommandResult>(
            m_impl.get(),
            [impl = m_impl.get(), commands]() {
                auto [encoded, flags] = detail::encode_pipeline_buffer(commands);
                return detail::RedissExchangeSharedState(
                    impl, std::move(encoded), commands.size(), false, nullptr, flags);
            },
            false);
    }

    detail::RedissBufferExchangeOperation RedissClient::batch(
        std::span<const RedisCommandView> commands,
        std::vector<RedisValue>& out)
    {
        out.clear();
        return detail::build_rediss_exchange_from_state<detail::RedisBufferExchangeResult>(
            m_impl.get(),
            [impl = m_impl.get(), commands, out_ptr = &out]() {
                auto [encoded, flags] = detail::encode_pipeline_buffer(commands);
                return detail::RedissBufferExchangeSharedState(
                    impl, std::move(encoded), commands.size(), false, out_ptr, flags);
            },
            false);
    }

    detail::RedissExchangeOperation RedissClient::batch(const std::string& encoded,
                                                        size_t expected_replies)
    {
        return detail::build_rediss_exchange_from_state<detail::RedissCommandResult>(
            m_impl.get(),
            [impl = m_impl.get(), view = std::string_view(encoded), expected_replies]() {
                return detail::RedissExchangeSharedState(impl, view, expected_replies, false);
            },
            false);
    }

    detail::RedissBufferExchangeOperation RedissClient::batch(
        const std::string& encoded,
        size_t expected_replies,
        std::vector<RedisValue>& out)
    {
        out.clear();
        return detail::build_rediss_exchange_from_state<detail::RedisBufferExchangeResult>(
            m_impl.get(),
            [impl = m_impl.get(), view = std::string_view(encoded), expected_replies, out_ptr = &out]() {
                return detail::RedissBufferExchangeSharedState(impl, view, expected_replies, false, out_ptr);
            },
            false);
    }

    detail::RedissExchangeOperation RedissClient::make_error_exchange(RedisError error)
    {
        return detail::make_ready_exchange_operation<detail::RedissCommandResult>(
            m_impl ? m_impl->ready_controller() : nullptr,
            (m_impl && m_impl->socket.has_value()) ? &m_impl->socket_ref() : nullptr,
            std::unexpected(std::move(error)));
    }

    detail::RedissBufferExchangeOperation RedissClient::make_error_buffer_exchange(RedisError error)
    {
        return detail::make_ready_exchange_operation<detail::RedisBufferExchangeResult>(
            m_impl ? m_impl->ready_controller() : nullptr,
            (m_impl && m_impl->socket.has_value()) ? &m_impl->socket_ref() : nullptr,
            std::unexpected(std::move(error)));
    }

    template struct detail::RedissExchangeSharedStateT<detail::RedissCommandResult>;
    template struct detail::RedissExchangeMachineT<detail::RedissCommandResult>;
    template class detail::RedissExchangeOperationT<detail::RedissCommandResult>;
    template struct detail::RedissExchangeSharedStateT<detail::RedisBufferExchangeResult>;
    template struct detail::RedissExchangeMachineT<detail::RedisBufferExchangeResult>;
    template class detail::RedissExchangeOperationT<detail::RedisBufferExchangeResult>;

    void RedissClient::set_push_handler(std::function<void(RedisValue)> handler)
    {
        if (m_impl) {
            m_impl->push_handler = std::move(handler);
        }
    }

    bool RedissClient::is_connected() const { return !is_closed(); }

    size_t RedissClient::subscribed_channel_count() const noexcept
    {
        return m_impl ? m_impl->state_tracker.subscribed_channels.size() : 0;
    }

    size_t RedissClient::subscribed_pattern_count() const noexcept
    {
        return m_impl ? m_impl->state_tracker.subscribed_patterns.size() : 0;
    }

    size_t RedissClient::subscription_count() const noexcept
    {
        return m_impl ? m_impl->state_tracker.subscription_count() : 0;
    }

    bool RedissClient::is_subscribed() const noexcept
    {
        return m_impl && m_impl->state_tracker.is_subscribed();
    }

    bool RedissClient::is_in_transaction() const noexcept
    {
        return m_impl && m_impl->state_tracker.in_transaction;
    }

    bool RedissClient::is_dirty() const noexcept
    {
        if (!m_impl) {
            return false;
        }
        return m_impl->state_tracker.is_dirty() ||
               m_impl->ring_buffer.readable() > 0 ||
               m_impl->parser.has_pending_state();
    }

    const AsyncRedisConfig& RedissClient::async_config() const { return m_impl->config; }
    const RedissClientConfig& RedissClient::tls_config() const { return m_impl->tls_config; }
    bool RedissClient::is_closed() const { return !m_impl || m_impl->is_closed; }

    bool RedissClient::has_active_socket() const noexcept
    {
        return m_impl != nullptr &&
               m_impl->socket.has_value() &&
               m_impl->socket->handle().fd >= 0;
    }

    void RedissClient::set_closed(bool closed)
    {
        if (m_impl) {
            m_impl->is_closed = closed;
            if (closed) {
                m_impl->reset_protocol_state();
            }
        }
    }

    galay::kernel::CloseAwaitable RedissClient::close()
    {
        if (!m_impl) {
            return galay::kernel::CloseAwaitable(std::shared_ptr<galay::kernel::IOController>{});
        }
        m_impl->is_closed = true;
        m_impl->reset_protocol_state();
        if (!m_impl->socket.has_value()) {
            return galay::kernel::CloseAwaitable(std::shared_ptr<galay::kernel::IOController>{});
        }
        return m_impl->socket_ref().close();
    }
#endif // GALAY_SSL_FEATURE_ENABLED
} // namespace galay::redis
