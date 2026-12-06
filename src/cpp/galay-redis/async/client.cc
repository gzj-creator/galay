#include "client.h"

#include "../base/redis_error.h"
#include "../base/redis_log.h"

#include "../../galay-utils/system/system.hpp"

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
#include <regex>
#include <string_view>
#include <sys/uio.h>
#include <utility>
#include <vector>

namespace galay::redis
{
    using galay::utils::RingBufferBackendStrategy;

    namespace detail
    {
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

        enum class ParseChunkState : uint8_t
        {
            Done,
            NeedMore,
            ParseError
        };

        struct ParseChunkResult
        {
            size_t consumed = 0;
            ParseChunkState state = ParseChunkState::NeedMore;
        };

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

        ParseChunkResult parse_replies_from_chunk(
            protocol::RespParser& parser,
            const char* data,
            size_t len,
            size_t expected_replies,
            std::vector<RedisValue>& values,
            bool allow_push = false,
            const std::function<void(RedisValue)>* on_push = nullptr)
        {
            ParseChunkResult result;
            while (values.size() < expected_replies && result.consumed < len) {
                protocol::RedisReply reply;
                auto parse_result =
                    parser.parse_fast(data + result.consumed, len - result.consumed, &reply);
                if (parse_result) {
                    result.consumed += parse_result.value();
                    if (reply.is_attribute()) {
                        continue;
                    }
                    if (!allow_push && reply.is_push()) {
                        if (on_push != nullptr && *on_push) {
                            (*on_push)(RedisValue(std::move(reply)));
                        }
                        continue;
                    }
                    values.emplace_back(std::move(reply));
                    continue;
                }

                result.state = (parse_result.error() == protocol::ParseError::kIncomplete)
                                   ? ParseChunkState::NeedMore
                                   : ParseChunkState::ParseError;
                return result;
            }

            result.state = values.size() >= expected_replies
                               ? ParseChunkState::Done
                               : ParseChunkState::NeedMore;
            return result;
        }

        template<RingBufferBackendStrategy Strategy>
        bool parse_replies_from_ring_buffer(
            galay::utils::RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
            protocol::RespParser& parser,
            std::string& parse_buffer,
            size_t expected_replies,
            std::vector<RedisValue>& values,
            bool& parse_error,
            bool allow_push = false,
            const std::function<void(RedisValue)>* on_push = nullptr)
        {
            struct iovec read_iovecs[2];
            while (values.size() < expected_replies) {
                const size_t read_iovec_count = ring_buffer.get_read_iovecs(read_iovecs, 2);
                if (read_iovec_count == 0) {
                    return false;
                }

                const char* first_data = static_cast<const char*>(read_iovecs[0].iov_base);
                const size_t first_len = read_iovecs[0].iov_len;
                if (first_data == nullptr || first_len == 0) {
                    return false;
                }

                const auto first_chunk = parse_replies_from_chunk(
                    parser, first_data, first_len, expected_replies, values, allow_push, on_push);
                if (first_chunk.consumed > 0) {
                    ring_buffer.consume(first_chunk.consumed);
                }
                if (first_chunk.state == ParseChunkState::ParseError) {
                    parse_error = true;
                    return true;
                }
                if (values.size() >= expected_replies) {
                    return true;
                }
                if (first_chunk.consumed == first_len) {
                    if (first_chunk.consumed == 0) {
                        return false;
                    }
                    continue;
                }
                if (read_iovec_count < 2) {
                    return false;
                }

                const char* second_data = static_cast<const char*>(read_iovecs[1].iov_base);
                const size_t second_len = read_iovecs[1].iov_len;
                if (second_data == nullptr || second_len == 0) {
                    return false;
                }

                const size_t first_tail_len = first_len - first_chunk.consumed;
                parse_buffer.clear();
                parse_buffer.reserve(first_tail_len + second_len);
                parse_buffer.append(first_data + first_chunk.consumed, first_tail_len);
                parse_buffer.append(second_data, second_len);

                const auto stitched_chunk = parse_replies_from_chunk(
                    parser, parse_buffer.data(), parse_buffer.size(),
                    expected_replies, values, allow_push, on_push);
                if (stitched_chunk.consumed > 0) {
                    ring_buffer.consume(stitched_chunk.consumed);
                }
                if (stitched_chunk.state == ParseChunkState::ParseError) {
                    parse_error = true;
                    return true;
                }
                if (values.size() >= expected_replies) {
                    return true;
                }
                if (stitched_chunk.consumed == 0) {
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
        , m_scheduler(other.m_scheduler)
        , m_socket_ip_type(other.m_socket_ip_type)
        , m_socket_used(other.m_socket_used)
        , m_is_connected(other.m_is_connected)
        , m_is_closed(other.m_is_closed)
        , m_parser(std::move(other.m_parser))
    {
        other.m_socket_used = true;
        other.m_is_connected = false;
        other.m_is_closed = true;
    }

    template<RingBufferBackendStrategy Strategy>
    RedisClient<Strategy>& RedisClient<Strategy>::operator=(RedisClient&& other) noexcept
    {
        if (this != &other) {
            m_socket_ip_type = other.m_socket_ip_type;
            m_socket_used = other.m_socket_used;
            m_is_connected = other.m_is_connected;
            m_is_closed = other.m_is_closed;
            m_socket = std::move(other.m_socket);
            m_scheduler = other.m_scheduler;
            m_parser = std::move(other.m_parser);
            m_config = other.m_config;
            m_ring_buffer = std::move(other.m_ring_buffer);
            m_parse_buffer = std::move(other.m_parse_buffer);
            m_push_handler = std::move(other.m_push_handler);
            other.m_socket_used = true;
            other.m_is_connected = false;
            other.m_is_closed = true;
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
        return galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                   m_socket.controller(),
                   detail::RedisExchangeMachine<Strategy>(
                       detail::RedisExchangeSharedState<Strategy>(
                           *this, std::move(command_packet.encoded), command_packet.expected_replies, false)))
            .build();
    }

    template<RingBufferBackendStrategy Strategy>
    RedisExchangeOperationFor<Strategy> RedisClient<Strategy>::command_borrowed(const RedisBorrowedCommand& packet)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        return galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                   m_socket.controller(),
                   detail::RedisExchangeMachine<Strategy>(
                       detail::RedisExchangeSharedState<Strategy>(
                           *this, packet.encoded(), packet.expected_replies(), false)))
            .build();
    }

    template<RingBufferBackendStrategy Strategy>
    RedisExchangeOperationFor<Strategy> RedisClient<Strategy>::receive(size_t expected_replies)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        return galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                   m_socket.controller(),
                   detail::RedisExchangeMachine<Strategy>(
                       detail::RedisExchangeSharedState<Strategy>(
                           *this, std::string(), expected_replies, true)))
            .build();
    }

    template<RingBufferBackendStrategy Strategy>
    RedisExchangeOperationFor<Strategy> RedisClient<Strategy>::batch(std::span<const RedisCommandView> commands)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        return galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                   m_socket.controller(),
                   detail::RedisExchangeMachine<Strategy>(
                       detail::RedisExchangeSharedState<Strategy>(*this, commands)))
            .build();
    }

    template<RingBufferBackendStrategy Strategy>
    RedisExchangeOperationFor<Strategy> RedisClient<Strategy>::batch_borrowed(const std::string& encoded,
                                                                              size_t expected_replies)
    {
        if (!is_connected()) {
            return make_error_exchange(
                RedisError(RedisErrorType::kConnectionClosed, "Redis client is not connected"));
        }
        return galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                   m_socket.controller(),
                   detail::RedisExchangeMachine<Strategy>(
                       detail::RedisExchangeSharedState<Strategy>(
                           *this, std::string_view(encoded), expected_replies, false)))
            .build();
    }

    template<RingBufferBackendStrategy Strategy>
    RedisExchangeOperationFor<Strategy> RedisClient<Strategy>::make_error_exchange(RedisError error)
    {
        detail::RedisExchangeSharedState<Strategy> state(*this, std::string(), 0, false);
        state.result = std::unexpected(std::move(error));
        state.phase = detail::RedisExchangeSharedState<Strategy>::Phase::Done;
        return galay::kernel::AwaitableBuilder<detail::RedisExchangeResult>::from_state_machine(
                   m_socket.controller(),
                   detail::RedisExchangeMachine<Strategy>(std::move(state)))
            .build();
    }

    template<RingBufferBackendStrategy Strategy>
    RedisConnectOperationFor<Strategy> RedisClient<Strategy>::connect(const std::string& url)
    {
        static const std::regex kPattern(
            R"(^redis://(?:([^:@]*)(?::([^@]*))?@)?([a-zA-Z0-9\-\.]+)(?::(\d+))?(?:/(\d+))?$)");
        std::smatch matches;
        std::string username;
        std::string password;
        std::string host;
        int32_t port = 6379;
        int32_t db_index = 0;

        if (std::regex_match(url, matches, kPattern)) {
            if (matches.size() > 1 && !matches[1].str().empty()) {
                username = matches[1];
            }
            if (matches.size() > 2 && !matches[2].str().empty()) {
                password = matches[2];
            }
            if (matches.size() > 3 && !matches[3].str().empty()) {
                host = matches[3];
            }
            if (matches.size() > 4 && !matches[4].str().empty()) {
                const std::string port_str = matches[4].str();
                int32_t parsed_port = 6379;
                const auto [ptr, ec] = std::from_chars(port_str.data(), port_str.data() + port_str.size(), parsed_port);
                if (ec == std::errc{} && ptr == port_str.data() + port_str.size()) {
                    port = parsed_port;
                } else {
                    REDIS_LOG_WARN("[client]", "Failed to parse port from URL, using default 6379");
                }
            }
            if (matches.size() > 5 && !matches[5].str().empty()) {
                const std::string db_str = matches[5].str();
                int32_t parsed_db = 0;
                const auto [ptr, ec] = std::from_chars(db_str.data(), db_str.data() + db_str.size(), parsed_db);
                if (ec == std::errc{} && ptr == db_str.data() + db_str.size()) {
                    db_index = parsed_db;
                } else {
                    REDIS_LOG_WARN("[client]", "Failed to parse db_index from URL, using default 0");
                }
            }
        }

        using namespace galay::utils;
        std::string ip;
        int version = 2;
        switch (System::check_address_type(host)) {
        case System::AddressType::IPv4:
            ip = host;
            break;
        case System::AddressType::IPv6:
            ip = host;
            version = 6;
            break;
        case System::AddressType::Domain:
        case System::AddressType::Invalid:
            ip = System::resolve_host_ipv4(host);
            if (ip.empty()) {
                ip = System::resolve_host_ipv6(host);
                version = ip.empty() ? 2 : 6;
            }
            break;
        default:
            ip = host;
            break;
        }

        RedisConnectOptions options;
        options.username = std::move(username);
        options.password = std::move(password);
        options.db_index = db_index;
        options.version = version;
        return connect(ip, port, std::move(options));
    }

    template<RingBufferBackendStrategy Strategy>
    RedisConnectOperationFor<Strategy> RedisClient<Strategy>::connect(const std::string& ip,
                                                                      int32_t port,
                                                                      RedisConnectOptions options)
    {
        const bool want_ipv6 = (options.version == 6) || (ip.find(':') != std::string::npos);
        const auto ip_type = want_ipv6 ? IPType::IPV6 : IPType::IPV4;
        const bool need_recreate = m_is_closed || m_is_connected || m_socket_used ||
                                   m_socket.handle().fd < 0 || m_socket_ip_type != ip_type;
        m_is_connected = false;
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
        m_is_closed = false;
        m_parser = protocol::RespParser();
        m_ring_buffer.clear();
        m_parse_buffer.clear();
        detail::RedisConnectSharedState<Strategy> state(
            *this, ip, port, std::move(options.username), std::move(options.password),
            options.db_index, options.version);
        if (m_socket.handle().fd < 0) {
            m_is_closed = true;
            state.result = std::unexpected(RedisError(RedisErrorType::kConnection, "Failed to create TCP socket"));
            state.phase = detail::RedisConnectSharedState<Strategy>::Phase::Invalid;
        } else if (auto opts = detail::configure_client_socket_options(m_socket, m_config.tcp_no_delay); !opts) {
            m_is_closed = true;
            state.result = std::unexpected(std::move(opts.error()));
            state.phase = detail::RedisConnectSharedState<Strategy>::Phase::Invalid;
        }
        return galay::kernel::AwaitableBuilder<RedisVoidResult>::from_state_machine(
                   m_socket.controller(),
                   detail::RedisConnectMachine<Strategy>(std::move(state)))
            .build();
    }

    template struct detail::RedisExchangeSharedState<RingBufferBackendStrategy::Mmap>;
    template struct detail::RedisExchangeMachine<RingBufferBackendStrategy::Mmap>;
    template struct detail::RedisConnectSharedState<RingBufferBackendStrategy::Mmap>;
    template struct detail::RedisConnectMachine<RingBufferBackendStrategy::Mmap>;
    template class RedisClient<RingBufferBackendStrategy::Mmap>;

    template struct detail::RedisExchangeSharedState<RingBufferBackendStrategy::Vector>;
    template struct detail::RedisExchangeMachine<RingBufferBackendStrategy::Vector>;
    template struct detail::RedisConnectSharedState<RingBufferBackendStrategy::Vector>;
    template struct detail::RedisConnectMachine<RingBufferBackendStrategy::Vector>;
    template class RedisClient<RingBufferBackendStrategy::Vector>;

    template struct detail::RedisExchangeSharedState<RingBufferBackendStrategy::Auto>;
    template struct detail::RedisExchangeMachine<RingBufferBackendStrategy::Auto>;
    template struct detail::RedisConnectSharedState<RingBufferBackendStrategy::Auto>;
    template struct detail::RedisConnectMachine<RingBufferBackendStrategy::Auto>;
    template class RedisClient<RingBufferBackendStrategy::Auto>;

#ifdef GALAY_SSL_FEATURE_ENABLED
    namespace detail
    {
        std::string encode_pipeline_buffer(std::span<const RedisCommandView> commands)
        {
            protocol::RespEncoder encoder;
            std::string encoded;
            size_t encoded_bytes = 0;
            for (const auto& cmd_view : commands) {
                encoded_bytes += !cmd_view.encoded.empty()
                                     ? cmd_view.encoded.size()
                                     : estimate_resp_command_bytes(cmd_view.command, cmd_view.args);
            }
            encoded.reserve(encoded_bytes);
            for (const auto& cmd_view : commands) {
                if (!cmd_view.encoded.empty()) {
                    encoded.append(cmd_view.encoded.data(), cmd_view.encoded.size());
                } else {
                    encoder.append_command_fast(encoded, cmd_view.command, cmd_view.args);
                }
            }
            return encoded;
        }

        struct ParsedRedisEndpoint
        {
            std::string original_host;
            std::string resolved_host;
            int32_t port = 0;
            int version = 2;
            RedisConnectOptions options;
        };

        bool resolve_redis_host(std::string_view host, std::string* resolved_host, int* version)
        {
            if (!resolved_host || !version || host.empty()) {
                return false;
            }
            using galay::utils::System;
            *resolved_host = System::resolve_host_ipv4(std::string(host));
            *version = 2;
            if (!resolved_host->empty()) {
                return true;
            }
            *resolved_host = System::resolve_host_ipv6(std::string(host));
            *version = resolved_host->empty() ? 2 : 6;
            return !resolved_host->empty();
        }

        std::expected<ParsedRedisEndpoint, RedisError> parse_redis_url(const std::string& url,
                                                                       std::string_view expected_scheme,
                                                                       int32_t default_port)
        {
            static const std::regex kUrlPattern(
                R"(^(redis|rediss)://(?:([^:@/]*)(?::([^@/]*))?@)?(\[[^\]]+\]|[^:/?#]+)(?::(\d+))?(?:/(\d+))?$)",
                std::regex::icase);

            std::smatch matches;
            if (!std::regex_match(url, matches, kUrlPattern)) {
                return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Invalid redis url"));
            }

            std::string scheme = matches[1].str();
            std::transform(scheme.begin(), scheme.end(), scheme.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            if (scheme != expected_scheme) {
                return std::unexpected(RedisError(RedisErrorType::kUrlInvalid, "Unexpected redis url scheme"));
            }

            ParsedRedisEndpoint parsed;
            if (matches[2].matched) {
                parsed.options.username = matches[2].str();
            }
            if (matches[3].matched) {
                parsed.options.password = matches[3].str();
            }

            parsed.original_host = matches[4].str();
            if (parsed.original_host.size() >= 2 &&
                parsed.original_host.front() == '[' &&
                parsed.original_host.back() == ']') {
                parsed.original_host = parsed.original_host.substr(1, parsed.original_host.size() - 2);
            }

            parsed.port = default_port;
            if (matches[5].matched) {
                const std::string port_str = matches[5].str();
                int32_t parsed_port = 0;
                const auto [ptr, ec] = std::from_chars(port_str.data(), port_str.data() + port_str.size(), parsed_port);
                if (ec != std::errc{} || ptr != port_str.data() + port_str.size()) {
                    return std::unexpected(RedisError(RedisErrorType::kPortInvalid, "Invalid redis port"));
                }
                parsed.port = parsed_port;
            }

            if (matches[6].matched) {
                const std::string db_str = matches[6].str();
                int32_t parsed_db = 0;
                const auto [ptr, ec] = std::from_chars(db_str.data(), db_str.data() + db_str.size(), parsed_db);
                if (ec != std::errc{} || ptr != db_str.data() + db_str.size()) {
                    return std::unexpected(RedisError(RedisErrorType::kDbIndexInvalid, "Invalid redis db index"));
                }
                parsed.options.db_index = parsed_db;
            }

            using galay::utils::System;
            switch (System::check_address_type(parsed.original_host)) {
            case System::AddressType::IPv4:
                parsed.resolved_host = parsed.original_host;
                parsed.version = 2;
                break;
            case System::AddressType::IPv6:
                parsed.resolved_host = parsed.original_host;
                parsed.version = 6;
                break;
            case System::AddressType::Domain:
            case System::AddressType::Invalid:
                if (!resolve_redis_host(parsed.original_host, &parsed.resolved_host, &parsed.version)) {
                    return std::unexpected(RedisError(RedisErrorType::kHostInvalid, "Failed to resolve redis host"));
                }
                break;
            }

            parsed.options.version = parsed.version;
            return parsed;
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
                , ready_socket(IPType::IPV4)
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
                parser = protocol::RespParser();
                ring_buffer.clear();
            }

            std::expected<void, RedisError> reset_socket(std::string_view ip,
                                                         int version,
                                                         std::string_view server_name)
            {
                const bool want_ipv6 = (version == 6) || (ip.find(':') != std::string_view::npos);
                const auto ip_type = want_ipv6 ? IPType::IPV6 : IPType::IPV4;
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
            protocol::RespParser parser;
            bool is_closed = true;
        };

        RedissExchangeSharedState::RedissExchangeSharedState(RedissClientImpl* impl_in,
                                                             std::string encoded_command_in,
                                                             size_t expected_replies_in,
                                                             bool recv_only_in)
            : encoded_cmd(std::move(encoded_command_in))
            , impl(impl_in)
            , expected_replies(expected_replies_in)
            , recv_only(recv_only_in)
        {
            if (recv_only) {
                encoded_cmd.clear();
            }
            values.reserve(expected_replies);
            if (impl == nullptr) {
                result = std::unexpected(RedisError(RedisErrorType::kInternal, "Rediss client impl is null"));
                phase = Phase::Invalid;
                return;
            }
            if (expected_replies == 0) {
                result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
                phase = Phase::Done;
            }
        }

        RedissExchangeMachine::RedissExchangeMachine(RedissExchangeSharedState state)
            : m_state(std::move(state))
        {
        }

        void RedissExchangeMachine::set_error(RedisError error) noexcept
        {
            if (m_state.impl != nullptr && invalidates_redis_connection(error)) {
                m_state.impl->is_closed = true;
            }
            m_state.result = std::unexpected(std::move(error));
            m_state.phase = RedissExchangeSharedState::Phase::Invalid;
        }

        void RedissExchangeMachine::set_send_error(const galay::ssl::SslError& ssl_error) noexcept
        {
            if (m_state.impl != nullptr) {
                m_state.impl->is_closed = true;
            }
            set_error(RedisError(ssl_error));
        }

        void RedissExchangeMachine::set_recv_error(const galay::ssl::SslError& ssl_error) noexcept
        {
            if (m_state.impl != nullptr) {
                m_state.impl->is_closed = true;
            }
            set_error(RedisError(ssl_error));
        }

        bool RedissExchangeMachine::prepare_read_window()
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

        std::expected<bool, RedisError> RedissExchangeMachine::try_parse_replies()
        {
            bool parse_error = false;
            const bool done = parse_replies_from_ring_buffer(
                m_state.impl->ring_buffer,
                m_state.impl->parser,
                m_state.impl->parse_buffer,
                m_state.expected_replies,
                m_state.values,
                parse_error,
                m_state.recv_only,
                &m_state.impl->push_handler);
            if (parse_error) {
                return std::unexpected(RedisError(RedisErrorType::kParse, "Parse error"));
            }
            return done;
        }

        galay::ssl::SslMachineAction<RedissExchangeMachine::result_type>
        RedissExchangeMachine::advance()
        {
            using Action = galay::ssl::SslMachineAction<result_type>;
            if (m_state.result.has_value()) {
                return Action::complete(std::move(*m_state.result));
            }

            switch (m_state.phase) {
            case RedissExchangeSharedState::Phase::Invalid:
                set_error(RedisError(RedisErrorType::kInternal, "Rediss exchange machine in invalid state"));
                return Action::complete(std::move(*m_state.result));
            case RedissExchangeSharedState::Phase::Start:
                if (m_state.impl == nullptr || m_state.impl->is_closed) {
                    set_error(RedisError(RedisErrorType::kConnectionClosed,
                                         "Rediss client is not connected"));
                    return Action::complete(std::move(*m_state.result));
                }
                if (m_state.expected_replies == 0) {
                    m_state.result = std::optional<std::vector<RedisValue>>(std::vector<RedisValue>{});
                    m_state.phase = RedissExchangeSharedState::Phase::Done;
                    return Action::continue_();
                }
                m_state.phase = (m_state.recv_only || m_state.encoded_cmd.empty())
                    ? RedissExchangeSharedState::Phase::Parse
                    : RedissExchangeSharedState::Phase::Send;
                return Action::continue_();
            case RedissExchangeSharedState::Phase::Send:
                if (m_state.sent >= m_state.encoded_cmd.size()) {
                    m_state.phase = RedissExchangeSharedState::Phase::Parse;
                    return Action::continue_();
                }
                return Action::send(m_state.encoded_cmd.data() + m_state.sent,
                                    m_state.encoded_cmd.size() - m_state.sent);
            case RedissExchangeSharedState::Phase::Parse: {
                auto parsed = try_parse_replies();
                if (!parsed.has_value()) {
                    set_error(std::move(parsed.error()));
                    return Action::complete(std::move(*m_state.result));
                }
                if (parsed.value()) {
                    m_state.result = std::optional<std::vector<RedisValue>>(std::move(m_state.values));
                    m_state.phase = RedissExchangeSharedState::Phase::Done;
                    return Action::continue_();
                }
                if (!prepare_read_window()) {
                    return Action::complete(std::move(*m_state.result));
                }
                return Action::recv(m_state.read_buffer, m_state.read_length);
            }
            case RedissExchangeSharedState::Phase::Done:
                return Action::complete(std::move(*m_state.result));
            }

            set_error(RedisError(RedisErrorType::kInternal, "Unknown rediss exchange state"));
            return Action::complete(std::move(*m_state.result));
        }

        void RedissExchangeMachine::on_handshake(std::expected<void, galay::ssl::SslError>) {}

        void RedissExchangeMachine::on_recv(std::expected<size_t, galay::ssl::SslError> result)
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
            m_state.phase = RedissExchangeSharedState::Phase::Parse;
        }

        void RedissExchangeMachine::on_send(std::expected<size_t, galay::ssl::SslError> result)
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
            if (m_state.sent >= m_state.encoded_cmd.size()) {
                m_state.phase = RedissExchangeSharedState::Phase::Parse;
            }
        }

        void RedissExchangeMachine::on_shutdown(std::expected<void, galay::ssl::SslError>) {}

        RedissConnectSharedState::RedissConnectSharedState(RedissClientImpl* impl_in,
                                                           std::string ip_in,
                                                           int32_t port_in,
                                                           RedisConnectOptions options_in)
            : host((options_in.version == 6 || ip_in.find(':') != std::string::npos) ? IPType::IPV6 : IPType::IPV4, ip_in, port_in)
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
                m_state.impl->is_closed = true;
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
                m_state.impl->parse_buffer,
                1,
                m_state.values,
                parse_error,
                false,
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

        RedissExchangeOperation make_ready_exchange_operation(galay::kernel::IOController* controller,
                                                              galay::ssl::SslSocket* socket,
                                                              RedissCommandResult result)
        {
            RedissExchangeSharedState state(nullptr, std::string(), 0, false);
            state.result = std::move(result);
            state.phase = RedissExchangeSharedState::Phase::Done;
            return galay::ssl::SslAwaitableBuilder<RedissCommandResult>::from_state_machine(
                       controller, socket, RedissExchangeMachine(std::move(state)))
                .build();
        }

        RedissConnectOperation make_ready_connect_operation(galay::kernel::IOController* controller,
                                                            RedisVoidResult result)
        {
            RedissConnectSharedState state(nullptr, std::string(), 0, RedisConnectOptions{});
            state.result = std::move(result);
            state.phase = RedissConnectSharedState::Phase::Done;
            return galay::kernel::AwaitableBuilder<RedisVoidResult>::from_state_machine(
                       controller, RedissConnectMachine(std::move(state)))
                .build();
        }

        template<typename MakeEncodedFn>
        RedissExchangeOperation build_rediss_exchange(RedissClientImpl* impl,
                                                      MakeEncodedFn&& make_encoded,
                                                      size_t expected_replies,
                                                      bool recv_only)
        {
            if (!impl) {
                return make_ready_exchange_operation(
                    nullptr, nullptr,
                    std::unexpected(RedisError(RedisErrorType::kInternal, "Rediss client impl is null")));
            }
            auto* sock = impl->socket.has_value() ? &impl->socket_ref() : nullptr;
            if (impl->boot_error.has_value()) {
                return make_ready_exchange_operation(
                    impl->ready_controller(), sock, std::unexpected(*impl->boot_error));
            }
            if (impl->is_closed) {
                return make_ready_exchange_operation(
                    impl->ready_controller(), sock,
                    std::unexpected(RedisError(RedisErrorType::kConnectionClosed,
                                               "Rediss client is not connected")));
            }
            return galay::ssl::SslAwaitableBuilder<RedissCommandResult>::from_state_machine(
                       impl->socket_ref().controller(),
                       &impl->socket_ref(),
                       RedissExchangeMachine(
                           RedissExchangeSharedState(impl, make_encoded(), expected_replies, recv_only)))
                .build();
        }

        RedissConnectOperation build_rediss_connect(RedissClientImpl* impl,
                                                    std::string ip,
                                                    int32_t port,
                                                    RedisConnectOptions options,
                                                    std::string_view server_name)
        {
            if (!impl) {
                return make_ready_connect_operation(
                    nullptr,
                    std::unexpected(RedisError(RedisErrorType::kInternal, "Rediss client impl is null")));
            }
            if (impl->boot_error.has_value()) {
                return make_ready_connect_operation(
                    impl->ready_controller(), std::unexpected(*impl->boot_error));
            }
            if (const auto reset = impl->reset_socket(ip, options.version, server_name); !reset) {
                return make_ready_connect_operation(
                    impl->ready_controller(), std::unexpected(reset.error()));
            }
            return galay::kernel::AwaitableBuilder<RedisVoidResult>::from_state_machine(
                       impl->socket_ref().controller(),
                       RedissConnectMachine(
                           RedissConnectSharedState(impl, std::move(ip), port, std::move(options))))
                .build();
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
            return detail::make_ready_connect_operation(
                nullptr,
                std::unexpected(RedisError(RedisErrorType::kInternal, "Rediss client impl is null")));
        }
        if (m_impl->boot_error.has_value()) {
            return detail::make_ready_connect_operation(
                m_impl->ready_controller(), std::unexpected(*m_impl->boot_error));
        }
        auto parsed = detail::parse_redis_url(url, "rediss", 6380);
        if (!parsed.has_value()) {
            return detail::make_ready_connect_operation(
                m_impl->ready_controller(), std::unexpected(parsed.error()));
        }
        const std::string_view server_name = !m_impl->tls_config.server_name.empty()
            ? std::string_view(m_impl->tls_config.server_name)
            : std::string_view(parsed->original_host);
        return detail::build_rediss_connect(
            m_impl.get(), std::move(parsed->resolved_host), parsed->port,
            std::move(parsed->options), server_name);
    }

    detail::RedissConnectOperation RedissClient::connect(const std::string& ip,
                                                         int32_t port,
                                                         RedisConnectOptions options)
    {
        if (!m_impl) {
            return detail::make_ready_connect_operation(
                nullptr,
                std::unexpected(RedisError(RedisErrorType::kInternal, "Rediss client impl is null")));
        }
        if (m_impl->boot_error.has_value()) {
            return detail::make_ready_connect_operation(
                m_impl->ready_controller(), std::unexpected(*m_impl->boot_error));
        }

        std::string original_host = ip;
        if (original_host.size() >= 2 &&
            original_host.front() == '[' &&
            original_host.back() == ']') {
            original_host = original_host.substr(1, original_host.size() - 2);
        }
        if (original_host.empty()) {
            return detail::make_ready_connect_operation(
                m_impl->ready_controller(),
                std::unexpected(RedisError(RedisErrorType::kHostInvalid, "Empty redis host")));
        }

        std::string resolved_host;
        int resolved_family = 2;
        using galay::utils::System;
        switch (System::check_address_type(original_host)) {
        case System::AddressType::IPv4:
        case System::AddressType::IPv6:
            resolved_host = original_host;
            break;
        case System::AddressType::Domain:
        case System::AddressType::Invalid:
            if (!detail::resolve_redis_host(original_host, &resolved_host, &resolved_family)) {
                return detail::make_ready_connect_operation(
                    m_impl->ready_controller(),
                    std::unexpected(RedisError(RedisErrorType::kHostInvalid, "Failed to resolve redis host")));
            }
            break;
        }

        const std::string_view server_name = !m_impl->tls_config.server_name.empty()
            ? std::string_view(m_impl->tls_config.server_name)
            : std::string_view(original_host);
        return detail::build_rediss_connect(
            m_impl.get(), std::move(resolved_host), port, std::move(options), server_name);
    }

    detail::RedissExchangeOperation RedissClient::command(RedisEncodedCommand command_packet)
    {
        return detail::build_rediss_exchange(
            m_impl.get(),
            [pkt = std::move(command_packet.encoded)]() mutable { return std::move(pkt); },
            command_packet.expected_replies,
            false);
    }

    detail::RedissExchangeOperation RedissClient::receive(size_t expected_replies)
    {
        return detail::build_rediss_exchange(
            m_impl.get(), [] { return std::string(); }, expected_replies, true);
    }

    detail::RedissExchangeOperation RedissClient::batch(std::span<const RedisCommandView> commands)
    {
        return detail::build_rediss_exchange(
            m_impl.get(),
            [commands] { return detail::encode_pipeline_buffer(commands); },
            commands.size(),
            false);
    }

    detail::RedissExchangeOperation RedissClient::make_error_exchange(RedisError error)
    {
        return detail::make_ready_exchange_operation(
            m_impl ? m_impl->ready_controller() : nullptr,
            (m_impl && m_impl->socket.has_value()) ? &m_impl->socket_ref() : nullptr,
            std::unexpected(std::move(error)));
    }

    void RedissClient::set_push_handler(std::function<void(RedisValue)> handler)
    {
        if (m_impl) {
            m_impl->push_handler = std::move(handler);
        }
    }

    bool RedissClient::is_connected() const { return !is_closed(); }
    const AsyncRedisConfig& RedissClient::async_config() const { return m_impl->config; }
    const RedissClientConfig& RedissClient::tls_config() const { return m_impl->tls_config; }
    bool RedissClient::is_closed() const { return !m_impl || m_impl->is_closed; }

    void RedissClient::set_closed(bool closed)
    {
        if (m_impl) {
            m_impl->is_closed = closed;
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
            if (const auto reset = m_impl->reset_socket(std::string_view{}, 2, std::string_view{}); !reset) {
                REDIS_LOG_DEBUG("[client]", "Fallback TLS socket init on close failed: {}",
                                reset.error().message());
                return m_impl->ready_socket.close();
            }
        }
        return m_impl->socket_ref().close();
    }
#endif // GALAY_SSL_FEATURE_ENABLED
} // namespace galay::redis
