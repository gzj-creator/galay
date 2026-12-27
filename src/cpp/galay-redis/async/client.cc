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

        bool parse_replies_from_ring_buffer(
            RedisRingBuffer& ring_buffer,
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

    RedisClient::RedisClient(IOScheduler* scheduler, AsyncRedisConfig config)
        : m_config(config)
        , m_ring_buffer(config.buffer_size)
        , m_scheduler(scheduler)
    {
        if (auto* ctrl = m_socket.controller(); ctrl != nullptr) {
            ctrl->m_track_owner_scheduler = true;
        }
    }

    void RedisClient::shutdown_socket() noexcept
    {
        m_state.store(ConnectionState::kClosed, std::memory_order_release);
        if (m_socket_used) {
            const int fd = m_socket.handle().fd;
            if (fd >= 0) {
                if (::shutdown(fd, SHUT_RDWR) != 0 && errno != ENOTCONN && errno != EBADF) {
                    REDIS_LOG_DEBUG("[client]", "Shutdown TCP socket failed: {}", errno);
                }
            }
        }
    }

    IOScheduler* RedisClient::resolve_owner_scheduler() noexcept
    {
        if (auto* ctrl = m_socket.controller(); ctrl != nullptr) {
            if (auto* tracked = ctrl->m_owner_scheduler.load(std::memory_order_acquire);
                tracked != nullptr && tracked->type() == galay::kernel::kIOScheduler) {
                return static_cast<IOScheduler*>(tracked);
            }
        }
        return m_scheduler;
    }

    RedisClient::DetachedClosePayload RedisClient::detach_close_payload() noexcept
    {
        const bool prev_used = m_socket_used;
        const auto prev_state = m_state.load(std::memory_order_acquire);
        DetachedClosePayload payload{std::move(m_socket), prev_used, prev_state};
        m_socket_used = false;
        set_closed(true);
        return payload;
    }

    void RedisClient::restore_close_payload(DetachedClosePayload&& payload) noexcept
    {
        m_socket = std::move(payload.socket);
        m_socket_used = payload.socket_used;
        m_state.store(payload.prev_state, std::memory_order_release);
    }

    std::expected<void, IOError>
    RedisClient::close_detached_on_owner(DetachedClosePayload& payload,
                                         IOScheduler* owner) noexcept
    {
        auto* ctrl = payload.socket.controller();
        if (ctrl == nullptr || ctrl->m_handle == GHandle::invalid()) {
            AsyncTcpSocket released(std::move(payload.socket));
            return std::unexpected(IOError(galay::kernel::kClosed, 0));
        }
        std::expected<void, IOError> result{};
        if (owner != nullptr && payload.socket.get_shared_count() <= 1) {
            const int rc = galay::kernel::detail::register_io_scheduler_close(owner, ctrl);
            if (rc != 0) {
                result = std::unexpected(IOError(
                    galay::kernel::kDisconnectError,
                    galay::kernel::detail::normalize_awaitable_errno(rc)));
            }
        }
        AsyncTcpSocket released(std::move(payload.socket));
        return result;
    }

    std::expected<void, IOError>
    RedisClient::close_on_owner(IOScheduler* owner) noexcept
    {
        auto payload = detach_close_payload();
        return close_detached_on_owner(payload, owner);
    }

    RedisClient::RedisClient(RedisClient&& other) noexcept
        : m_socket(std::move(other.m_socket))
        , m_config(other.m_config)
        , m_ring_buffer(std::move(other.m_ring_buffer))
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

    RedisClient& RedisClient::operator=(RedisClient&& other) noexcept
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
            m_push_handler = std::move(other.m_push_handler);
            m_state_tracker = std::move(other.m_state_tracker);
            other.m_socket_used = true;
        }
        return *this;
    }

    RedisExchangeOperation RedisClient::command(RedisEncodedCommand command_packet)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<detail::RedisExchangeResult>(
                          detail::RedisExchangeSharedState<detail::RedisExchangeResult>(
                              *this,
                              std::move(command_packet.encoded),
                              command_packet.expected_replies,
                              false,
                              nullptr,
                              command_packet.state_flags)))
                      .build();
        return RedisExchangeOperation(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    RedisBufferExchangeOperation RedisClient::command(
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
                      detail::RedisExchangeMachine<detail::RedisBufferExchangeResult>(
                          detail::RedisExchangeSharedState<detail::RedisBufferExchangeResult>(
                              *this,
                              std::move(command_packet.encoded),
                              command_packet.expected_replies,
                              false,
                              &out,
                              command_packet.state_flags)))
                      .build();
        return RedisBufferExchangeOperation(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    RedisExchangeOperation RedisClient::command(const RedisBorrowedCommand& packet)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<detail::RedisExchangeResult>(
                          detail::RedisExchangeSharedState<detail::RedisExchangeResult>(
                              *this,
                              packet.encoded(),
                              packet.expected_replies(),
                              false,
                              nullptr,
                              packet.state_flags())))
                      .build();
        return RedisExchangeOperation(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    RedisBufferExchangeOperation RedisClient::command(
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
                      detail::RedisExchangeMachine<detail::RedisBufferExchangeResult>(
                          detail::RedisExchangeSharedState<detail::RedisBufferExchangeResult>(
                              *this,
                              packet.encoded(),
                              packet.expected_replies(),
                              false,
                              &out,
                              packet.state_flags())))
                      .build();
        return RedisBufferExchangeOperation(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    RedisExchangeOperation RedisClient::receive(size_t expected_replies)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<detail::RedisExchangeResult>(
                          detail::RedisExchangeSharedState<detail::RedisExchangeResult>(
                              *this, std::string(), expected_replies, true)))
                      .build();
        return RedisExchangeOperation(
            std::move(sm), std::chrono::milliseconds(-1), m_config.recv_timeout);
    }

    RedisBufferExchangeOperation RedisClient::receive(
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
                      detail::RedisExchangeMachine<detail::RedisBufferExchangeResult>(
                          detail::RedisExchangeSharedState<detail::RedisBufferExchangeResult>(
                              *this, std::string(), expected_replies, true, &out)))
                      .build();
        return RedisBufferExchangeOperation(
            std::move(sm), std::chrono::milliseconds(-1), m_config.recv_timeout);
    }

    RedisExchangeOperation RedisClient::batch(std::span<const RedisCommandView> commands)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<detail::RedisExchangeResult>(
                          detail::RedisExchangeSharedState<detail::RedisExchangeResult>(*this, commands)))
                      .build();
        return RedisExchangeOperation(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    RedisBufferExchangeOperation RedisClient::batch(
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
                      detail::RedisExchangeMachine<detail::RedisBufferExchangeResult>(
                          detail::RedisExchangeSharedState<detail::RedisBufferExchangeResult>(
                              *this, commands, &out)))
                      .build();
        return RedisBufferExchangeOperation(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    RedisExchangeOperation RedisClient::batch(const std::string& encoded,
                                              size_t expected_replies)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<detail::RedisExchangeResult>(
                          detail::RedisExchangeSharedState<detail::RedisExchangeResult>(
                              *this, std::string_view(encoded), expected_replies, false)))
                      .build();
        return RedisExchangeOperation(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    RedisBufferExchangeOperation RedisClient::batch(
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
                      detail::RedisExchangeMachine<detail::RedisBufferExchangeResult>(
                          detail::RedisExchangeSharedState<detail::RedisBufferExchangeResult>(
                              *this, std::string_view(encoded), expected_replies, false, &out)))
                      .build();
        return RedisBufferExchangeOperation(
            std::move(sm), m_config.send_timeout, m_config.recv_timeout);
    }

    RedisExchangeOperation RedisClient::make_error_exchange(RedisError error)
    {
        detail::RedisExchangeSharedState<detail::RedisExchangeResult> state(
            *this, std::string(), 0, false);
        state.core.result = std::unexpected(std::move(error));
        state.core.phase = detail::RedisExchangePhase::Done;
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<detail::RedisExchangeResult>(std::move(state)))
                      .build();
        return RedisExchangeOperation(std::move(sm));
    }

    RedisBufferExchangeOperation RedisClient::make_error_buffer_exchange(RedisError error)
    {
        detail::RedisExchangeSharedState<detail::RedisBufferExchangeResult> state(
            *this, std::string(), 0, false);
        state.core.result = std::unexpected(std::move(error));
        state.core.phase = detail::RedisExchangePhase::Done;
        auto sm = galay::kernel::AwaitableBuilder<detail::RedisBufferExchangeResult>::from_state_machine(
                      m_socket.controller(),
                      detail::RedisExchangeMachine<detail::RedisBufferExchangeResult>(std::move(state)))
                      .build();
        return RedisBufferExchangeOperation(std::move(sm));
    }

    detail::RedisConnectOperation::StateMachineOp
    RedisClient::build_resolved_connect_sm(const Host& resolved_host,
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
            if (auto* ctrl = m_socket.controller(); ctrl != nullptr) {
                ctrl->m_track_owner_scheduler = true;
            }
            m_socket_ip_type = ip_type;
        }
        m_socket_used = true;
        m_parser.reset();
        m_ring_buffer.clear();
        m_state_tracker.reset();

        detail::RedisConnectSharedState state(
            *this,
            resolved_host,
            std::move(ip_or_host),
            port,
            std::move(options));
        if (m_socket.handle().fd < 0) {
            set_closed(true);
            state.result = std::unexpected(
                RedisError(RedisErrorType::kConnection, "Failed to create TCP socket"));
            state.phase = detail::RedisConnectSharedState::Phase::Invalid;
        } else if (auto opts = detail::configure_client_socket_options(m_socket, m_config.tcp_no_delay); !opts) {
            set_closed(true);
            state.result = std::unexpected(std::move(opts.error()));
            state.phase = detail::RedisConnectSharedState::Phase::Invalid;
        }
        return galay::kernel::AwaitableBuilder<RedisVoidResult>::from_state_machine(
                   m_socket.controller(),
                   detail::RedisConnectMachine(std::move(state)))
            .build();
    }

    RedisConnectOperation RedisClient::connect(const std::string& url)
    {
        auto parsed = detail::parse_redis_url(url, "redis", 6379);
        if (!parsed.has_value()) {
            set_closed(true);
            return RedisConnectOperation(std::unexpected(parsed.error()));
        }

        RedisConnectOptions options;
        options.username = std::move(parsed->username);
        options.password = std::move(parsed->password);
        options.client_name = std::move(parsed->client_name);
        options.db_index = parsed->db_index;
        options.version = parsed->version;
        return connect(parsed->host, parsed->port, std::move(options));
    }

    RedisConnectOperation RedisClient::connect(const std::string& ip,
                                               int32_t port,
                                               RedisConnectOptions options)
    {
        if (ip.empty()) {
            set_closed(true);
            return RedisConnectOperation(
                std::unexpected(RedisError(RedisErrorType::kHostInvalid, "Redis host cannot be empty")));
        }
        if (port <= 0 || port > 65535) {
            set_closed(true);
            return RedisConnectOperation(
                std::unexpected(RedisError(RedisErrorType::kPortInvalid, "Redis port out of range")));
        }
        if (options.db_index < 0) {
            set_closed(true);
            return RedisConnectOperation(
                std::unexpected(RedisError(RedisErrorType::kDbIndexInvalid, "Redis db_index cannot be negative")));
        }
        if (options.version != 2 && options.version != 3) {
            set_closed(true);
            return RedisConnectOperation(
                std::unexpected(RedisError(RedisErrorType::kVersionInvalid, "Unsupported RESP protocol version")));
        }
        if (!detail::is_valid_redis_client_name(options.client_name)) {
            set_closed(true);
            return RedisConnectOperation(
                std::unexpected(RedisError(RedisErrorType::kInvalid,
                                           "Redis client_name must not contain whitespace or control characters")));
        }

        std::expected<Host, IOError> fast_host{
            std::unexpected(IOError(galay::kernel::kNotReady, 0))};
        if (galay::kernel::detail::try_resolve_host_fast(
                ip, static_cast<uint16_t>(port), IPType::AUTO, fast_host)) {
            if (!fast_host || !fast_host->valid()) {
                set_closed(true);
                return RedisConnectOperation(
                    std::unexpected(RedisError(RedisErrorType::kHostInvalid,
                                               "Failed to resolve redis host: " + ip)));
            }
            return RedisConnectOperation(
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
        m_state_tracker.reset();

        auto cold_params = std::make_unique<detail::RedisConnectOperation::ColdDnsParams>();
        cold_params->client = this;
        cold_params->host = ip;
        cold_params->port = port;
        cold_params->options = std::move(options);
        return RedisConnectOperation(std::move(cold_params));
    }

    template struct detail::RedisExchangeProtocolCore<detail::RedisExchangeResult>;
    template struct detail::RedisExchangeProtocolCore<detail::RedisBufferExchangeResult>;
    template struct detail::RedisExchangeSharedState<detail::RedisExchangeResult>;
    template struct detail::RedisExchangeMachine<detail::RedisExchangeResult>;
    template class detail::BasicRedisExchangeOperation<detail::RedisExchangeTraits<detail::RedisExchangeResult>>;
    template struct detail::RedisExchangeSharedState<detail::RedisBufferExchangeResult>;
    template struct detail::RedisExchangeMachine<detail::RedisBufferExchangeResult>;
    template class detail::BasicRedisExchangeOperation<detail::RedisExchangeTraits<detail::RedisBufferExchangeResult>>;
    template class detail::BasicRedisConnectOperation<detail::RedisConnectTraits>;

#ifdef GALAY_SSL_FEATURE_ENABLED
    namespace detail
    {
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
            : core(impl_in != nullptr ? &impl_in->state_tracker : nullptr,
                   std::move(encoded_command_in),
                   expected_replies_in,
                   recv_only_in,
                   external_values_in,
                   state_flags_in)
            , impl(impl_in)
        {
            if (impl == nullptr) {
                core.fail(RedisError(RedisErrorType::kInternal, "Rediss client impl is null"));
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
            : core(impl_in != nullptr ? &impl_in->state_tracker : nullptr,
                   encoded_command_in,
                   expected_replies_in,
                   recv_only_in,
                   external_values_in,
                   state_flags_in)
            , impl(impl_in)
        {
            if (impl == nullptr) {
                core.fail(RedisError(RedisErrorType::kInternal, "Rediss client impl is null"));
            }
        }

        template<typename ResultT>
        RedissExchangeSharedStateT<ResultT>::RedissExchangeSharedStateT(
            RedissClientImpl* impl_in,
            std::span<const RedisCommandView> commands,
            std::vector<RedisValue>* external_values_in)
            : core(impl_in != nullptr ? &impl_in->state_tracker : nullptr,
                   commands,
                   external_values_in)
            , impl(impl_in)
        {
            if (impl == nullptr) {
                core.fail(RedisError(RedisErrorType::kInternal, "Rediss client impl is null"));
            }
        }

        template<typename ResultT>
        RedissExchangeMachineT<ResultT>::RedissExchangeMachineT(RedissExchangeSharedStateT<ResultT> state)
            : m_state(std::move(state))
        {
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::set_error(RedisError error) noexcept
        {
            if (m_state.impl != nullptr && invalidates_redis_connection(error)) {
                m_state.impl->is_closed = true;
                m_state.impl->reset_protocol_state();
            }
            m_state.core.fail(std::move(error));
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
        galay::ssl::SslMachineAction<typename RedissExchangeMachineT<ResultT>::result_type>
        RedissExchangeMachineT<ResultT>::advance()
        {
            using Action = galay::ssl::SslMachineAction<result_type>;
            if (m_state.core.result.has_value()) {
                return Action::complete(std::move(*m_state.core.result));
            }

            const std::string_view encoded_view = m_state.active_encoded_view();
            switch (m_state.core.phase) {
            case RedisExchangePhase::Invalid:
                set_error(RedisError(RedisErrorType::kInternal, "Rediss exchange machine in invalid state"));
                return Action::complete(std::move(*m_state.core.result));
            case RedisExchangePhase::Start:
                if (m_state.impl == nullptr || m_state.impl->is_closed) {
                    set_error(RedisError(RedisErrorType::kConnectionClosed,
                                         "Rediss client is not connected"));
                    return Action::complete(std::move(*m_state.core.result));
                }
                m_state.core.enter_initial_phase(m_state.impl->state_tracker);
                m_state.impl->active_exchange_in_send =
                    (m_state.core.phase == RedisExchangePhase::Send);
                return Action::continue_();
            case RedisExchangePhase::Send:
                if (m_state.core.sent >= encoded_view.size()) {
                    m_state.impl->active_exchange_in_send = false;
                    (void)m_state.core.advance_after_send(0, m_state.impl->state_tracker);
                    return Action::continue_();
                }
                m_state.impl->active_exchange_in_send = true;
                return Action::send(encoded_view.data() + m_state.core.sent,
                                    encoded_view.size() - m_state.core.sent);
            case RedisExchangePhase::Parse: {
                m_state.impl->active_exchange_in_send = false;
                auto parsed = m_state.core.try_parse_replies(
                    m_state.impl->ring_buffer,
                    m_state.impl->parser,
                    m_state.impl->state_tracker,
                    m_state.impl->push_handler);
                if (!parsed.has_value()) {
                    set_error(std::move(parsed.error()));
                    return Action::complete(std::move(*m_state.core.result));
                }
                if (parsed.value()) {
                    m_state.core.apply_command_state_on_complete(m_state.impl->state_tracker);
                    m_state.core.complete_values();
                    return Action::continue_();
                }
                if (!prepare_read_window()) {
                    return Action::complete(std::move(*m_state.core.result));
                }
                return Action::recv(m_state.read_buffer, m_state.read_length);
            }
            case RedisExchangePhase::Done:
                return Action::complete(std::move(*m_state.core.result));
            }

            set_error(RedisError(RedisErrorType::kInternal, "Unknown rediss exchange state"));
            return Action::complete(std::move(*m_state.core.result));
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::on_handshake(std::expected<void, galay::ssl::SslError>) {}

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::on_recv(std::expected<size_t, galay::ssl::SslError> result)
        {
            if (m_state.core.result.has_value()) {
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
            m_state.core.phase = RedisExchangePhase::Parse;
        }

        template<typename ResultT>
        void RedissExchangeMachineT<ResultT>::on_send(std::expected<size_t, galay::ssl::SslError> result)
        {
            if (m_state.core.result.has_value()) {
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
            if (m_state.core.advance_after_send(result.value(), m_state.impl->state_tracker)) {
                m_state.impl->active_exchange_in_send = false;
                m_state.impl->active_phase_timer_hook.notify_enter_recv();
            } else if (m_state.core.phase == RedisExchangePhase::Done) {
                m_state.impl->active_exchange_in_send = false;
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
            , ip(std::move(ip_in))
            , handshake(std::move(options_in))
            , impl(impl_in)
            , port(port_in)
        {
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

        std::expected<bool, RedisError> RedissConnectMachine::try_parse_reply()
        {
            bool handshake_complete = false;
            auto parsed = m_state.handshake.try_parse_reply(
                m_state.impl->ring_buffer,
                m_state.impl->parser,
                m_state.impl->state_tracker,
                m_state.impl->push_handler,
                handshake_complete);
            if (!parsed || !*parsed) {
                return parsed;
            }
            if (!handshake_complete) {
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
            if (m_state.handshake.prepare_next_command()) {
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
            m_state.handshake.sent += result.value();
            if (m_state.handshake.sent >= m_state.handshake.encoded_cmd.size()) {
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
                if (m_state.handshake.sent >= m_state.handshake.encoded_cmd.size()) {
                    m_state.phase = RedissConnectSharedState::Phase::Parse;
                    m_ssl_active = false;
                    return Action::continue_();
                }
                if (!m_ssl_active) {
                    m_driver.start_send(m_state.handshake.encoded_cmd.data() + m_state.handshake.sent,
                                        m_state.handshake.encoded_cmd.size() - m_state.handshake.sent);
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

        // ==================== RedissExchangeTraitsBase ====================

        bool RedissExchangeTraitsBase::is_send_phase_impl(const HookState& state) noexcept
        {
            return state.has_send_payload &&
                   (state.impl == nullptr || state.impl->active_exchange_in_send);
        }

        void RedissExchangeTraitsBase::set_phase_hook_impl(
            HookState& state,
            ExchangePhaseTimerHook hook) noexcept
        {
            if (state.impl != nullptr) {
                state.impl->active_phase_timer_hook = hook;
            }
        }

        void RedissExchangeTraitsBase::rebind_phase_hook_impl(
            HookState& state,
            const void* old_ctx,
            void* new_ctx) noexcept
        {
            if (state.impl != nullptr && state.impl->active_phase_timer_hook.ctx == old_ctx) {
                state.impl->active_phase_timer_hook.ctx = new_ctx;
            }
        }

        void RedissExchangeTraitsBase::detach_phase_hook_impl(
            HookState& state,
            const void* self) noexcept
        {
            if (state.impl != nullptr && state.impl->active_phase_timer_hook.ctx == self) {
                state.impl->active_phase_timer_hook = {};
            }
        }

        // ==================== RedissConnectTraits ====================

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

        void RedissConnectTraits::on_cold_dns_error(ColdDnsParams& params) noexcept
        {
            if (params.impl != nullptr) {
                params.impl->is_closed = true;
                params.impl->reset_protocol_state();
            }
        }

        RedissConnectTraits::StateMachineOp RedissConnectTraits::build_resolved_sm(
            ColdDnsParams& params,
            const galay::kernel::Host& resolved_host)
        {
            return build_resolved_rediss_connect_sm(
                params.impl,
                resolved_host,
                std::move(params.host),
                params.port,
                std::move(params.options),
                params.server_name);
        }

        template<typename ResultT>
        RedissExchangeOperationT<ResultT> make_ready_exchange_operation(
            galay::kernel::IOController* controller,
            galay::ssl::SslSocket* socket,
            ResultT result)
        {
            RedissExchangeSharedStateT<ResultT> state(nullptr, std::string(), 0, false);
            state.core.result = std::move(result);
            state.core.phase = RedisExchangePhase::Done;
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
                recv_only ? std::chrono::milliseconds(-1) : impl->config.send_timeout,
                impl->config.recv_timeout,
                RedissExchangeHookState{impl, has_send_payload});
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
            if (!is_valid_redis_client_name(options.client_name)) {
                impl->is_closed = true;
                return RedissConnectOperation(
                    std::unexpected(RedisError(RedisErrorType::kInvalid,
                                               "Redis client_name must not contain whitespace or control characters")));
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
        options.client_name = std::move(parsed->client_name);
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
                return detail::RedissExchangeSharedState(impl, commands);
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
                return detail::RedissBufferExchangeSharedState(impl, commands, out_ptr);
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
    template class detail::BasicRedisExchangeOperation<detail::RedissExchangeTraits<detail::RedissCommandResult>>;
    template struct detail::RedissExchangeSharedStateT<detail::RedisBufferExchangeResult>;
    template struct detail::RedissExchangeMachineT<detail::RedisBufferExchangeResult>;
    template class detail::BasicRedisExchangeOperation<detail::RedissExchangeTraits<detail::RedisBufferExchangeResult>>;
    template class detail::BasicRedisConnectOperation<detail::RedissConnectTraits>;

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

    void RedissClient::shutdown_socket() noexcept
    {
        if (!m_impl) {
            return;
        }
        m_impl->is_closed.store(true, std::memory_order_release);
        if (m_impl->socket.has_value()) {
            const int fd = m_impl->socket->handle().fd;
            if (fd >= 0) {
                if (::shutdown(fd, SHUT_RDWR) != 0 && errno != ENOTCONN && errno != EBADF) {
                    REDIS_LOG_DEBUG("[client]", "Shutdown TLS socket failed: {}", errno);
                }
            }
        }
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

    RedissClient::CloseAwaitable RedissClient::close() noexcept
    {
        return CloseAwaitable(this);
    }

    IOScheduler* RedissClient::resolve_owner_scheduler() noexcept
    {
        if (!m_impl) {
            return nullptr;
        }
        if (m_impl->socket.has_value()) {
            if (auto* ctrl = m_impl->socket->controller(); ctrl != nullptr) {
                if (auto* tracked = ctrl->m_owner_scheduler.load(std::memory_order_acquire);
                    tracked != nullptr && tracked->type() == galay::kernel::kIOScheduler) {
                    return static_cast<IOScheduler*>(tracked);
                }
            }
        }
        return m_impl->scheduler;
    }

    RedissClient::DetachedClosePayload RedissClient::detach_close_payload() noexcept
    {
        DetachedClosePayload payload{};
        if (!m_impl) {
            return payload;
        }
        payload.was_closed = m_impl->is_closed.load(std::memory_order_acquire);
        payload.socket = std::move(m_impl->socket);
        m_impl->socket.reset();
        m_impl->is_closed.store(true, std::memory_order_release);
        m_impl->reset_protocol_state();
        return payload;
    }

    void RedissClient::restore_close_payload(DetachedClosePayload&& payload) noexcept
    {
        if (!m_impl) {
            return;
        }
        m_impl->socket = std::move(payload.socket);
        m_impl->is_closed.store(payload.was_closed, std::memory_order_release);
    }

    std::expected<void, IOError>
    RedissClient::close_detached_on_owner(DetachedClosePayload& payload,
                                          IOScheduler* owner) noexcept
    {
        if (!payload.socket.has_value()) {
            return std::unexpected(IOError(galay::kernel::kClosed, 0));
        }
        auto* ctrl = payload.socket->controller();
        if (ctrl == nullptr || ctrl->m_handle == GHandle::invalid()) {
            payload.socket.reset();
            return std::unexpected(IOError(galay::kernel::kClosed, 0));
        }
        std::expected<void, IOError> result{};
        if (owner != nullptr) {
            const int rc = galay::kernel::detail::register_io_scheduler_close(owner, ctrl);
            if (rc != 0) {
                result = std::unexpected(IOError(
                    galay::kernel::kDisconnectError,
                    galay::kernel::detail::normalize_awaitable_errno(rc)));
            }
        }
        payload.socket.reset();
        return result;
    }

    std::expected<void, IOError>
    RedissClient::close_on_owner(IOScheduler* owner) noexcept
    {
        if (!m_impl) {
            return std::unexpected(IOError(galay::kernel::kClosed, 0));
        }
        auto payload = detach_close_payload();
        return close_detached_on_owner(payload, owner);
    }
#endif // GALAY_SSL_FEATURE_ENABLED
} // namespace galay::redis
