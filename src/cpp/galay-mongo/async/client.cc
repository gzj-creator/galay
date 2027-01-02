#include "client.h"

#include "../base/wire_codec.h"
#include "../protoc/builder.h"
#include "../protoc/scram_sha256.h"

#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/common/handle_option.h"
#include "../../galay-kernel/core/runtime.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace galay::mongo
{

namespace
{

MongoError map_io_error(const IOError& io_error, MongoErrorType fallback)
{
    if (IOError::contains(io_error.code(), galay::kernel::kTimeout)) {
        return MongoError(MongoErrorType::kTimeout, io_error.message());
    }
    if (IOError::contains(io_error.code(), galay::kernel::kDisconnectError)) {
        return MongoError(MongoErrorType::kConnectionClosed, io_error.message());
    }
    return MongoError(fallback, io_error.message());
}

MongoError map_task_result_error(const galay::kernel::detail::TaskResultError& task_error,
                              MongoErrorType fallback)
{
    return MongoError(fallback, std::string(task_error.message()));
}

template <typename T>
std::expected<T, MongoError>
flatten_mongo_task_result(std::expected<std::expected<T, MongoError>,
                                     galay::kernel::detail::TaskResultError>&& task_result,
                       MongoErrorType fallback)
{
    if (!task_result) {
        return std::unexpected(map_task_result_error(task_result.error(), fallback));
    }
    return std::move(task_result.value());
}

struct DecodeView
{
    const char* data = nullptr;
    int32_t msg_len = 0;
};

struct SendSegment
{
    const char* data = nullptr;
    size_t len = 0;
};

constexpr size_t kAsyncMaxMessageSize = 48 * 1024 * 1024;
constexpr size_t kLargeFrameInitialChunkBytes = 64 * 1024;

std::expected<std::optional<DecodeView>, MongoError>
prepare_decode_view(std::span<const struct iovec> read_iovecs, std::string& parse_buffer)
{
    if (read_iovecs.empty()) {
        return std::optional<DecodeView>{};
    }

    const auto& first = read_iovecs.front();
    size_t total_len = first.iov_len;
    for (size_t i = 1; i < read_iovecs.size(); ++i) {
        total_len += read_iovecs[i].iov_len;
    }
    if (total_len < 4) {
        return std::optional<DecodeView>{};
    }

    int32_t msg_len = 0;
    if (first.iov_len >= 4) {
        msg_len = detail::read_int32_le(static_cast<const char*>(first.iov_base));
    } else {
        char header_bytes[4];
        size_t copied = 0;
        for (const auto& iov : read_iovecs) {
            if (copied >= 4) {
                break;
            }
            const size_t chunk = std::min(iov.iov_len, static_cast<size_t>(4 - copied));
            std::memcpy(header_bytes + copied, iov.iov_base, chunk);
            copied += chunk;
        }
        msg_len = detail::read_int32_le(header_bytes);
    }

    if (msg_len < 16) {
        return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                          "Invalid Mongo message length in response"));
    }
    if (static_cast<size_t>(msg_len) > kAsyncMaxMessageSize) {
        return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                          "Mongo message exceeds max supported size"));
    }
    if (total_len < static_cast<size_t>(msg_len)) {
        return std::optional<DecodeView>{};
    }

    if (first.iov_len >= static_cast<size_t>(msg_len)) {
        return std::optional<DecodeView>(
            DecodeView{static_cast<const char*>(first.iov_base), msg_len});
    }

    const size_t msg_size = static_cast<size_t>(msg_len);
    if (parse_buffer.size() < msg_size) {
        parse_buffer.resize(msg_size);
    }

    size_t copied = std::min(first.iov_len, msg_size);
    if (copied > 0) {
        std::memcpy(parse_buffer.data(), first.iov_base, copied);
    }

    for (size_t i = 1; i < read_iovecs.size() && copied < msg_size; ++i) {
        const auto& iov = read_iovecs[i];
        const size_t chunk = std::min(iov.iov_len, msg_size - copied);
        std::memcpy(parse_buffer.data() + copied, iov.iov_base, chunk);
        copied += chunk;
    }

    return std::optional<DecodeView>(DecodeView{parse_buffer.data(), msg_len});
}

size_t fill_send_iovecs_from_segments(std::array<struct iovec, 3>& iovecs,
                                      std::span<const SendSegment> segments,
                                      size_t sent) noexcept
{
    size_t count = 0;
    size_t skip = sent;

    for (const auto& segment : segments) {
        if (segment.data == nullptr || segment.len == 0) {
            continue;
        }
        if (skip >= segment.len) {
            skip -= segment.len;
            continue;
        }

        iovecs[count++] = iovec{
            const_cast<char*>(segment.data + skip),
            segment.len - skip
        };
        skip = 0;
        if (count == iovecs.size()) {
            break;
        }
    }
    return count;
}

bool is_simple_ping_command(const MongoDocument& command, const std::string& database)
{
    const auto& fields = command.fields();
    if (fields.empty() || fields.size() > 2) {
        return false;
    }
    if (fields[0].first != "ping") {
        return false;
    }
    if (fields.size() == 2) {
        if (fields[1].first != "$db" ||
            !fields[1].second.is_string() ||
            fields[1].second.to_string() != database) {
            return false;
        }
    }

    const MongoValue& ping = fields[0].second;
    if (ping.is_int32()) {
        return ping.to_int32() == 1;
    }
    if (ping.is_int64()) {
        return ping.to_int64() == 1;
    }
    if (ping.is_double()) {
        const double d = ping.to_double();
        return std::isfinite(d) && std::abs(d - 1.0) < 1e-12;
    }
    return false;
}

MongoError make_server_error(MongoReply&& reply, std::string_view default_message)
{
    return MongoError(MongoErrorType::kServer,
                      reply.error_code(),
                      reply.error_message().empty()
                          ? std::string(default_message)
                          : reply.error_message());
}

} // namespace

namespace detail
{

int32_t reserve_session_request_id_block(MongoAsyncSession& session, size_t count) noexcept
{
    if (count == 0) {
        count = 1;
    }
    if (session.next_request_id <= 0) {
        session.next_request_id = 1;
    }

    const int64_t max_request_id = std::numeric_limits<int32_t>::max();
    if (static_cast<int64_t>(session.next_request_id) + static_cast<int64_t>(count) - 1 >
        max_request_id) {
        session.next_request_id = 1;
    }
    return detail::allocate_request_id_block(session.next_request_id, count);
}

} // namespace detail

struct AsyncMongoClientInternals
{
    enum class AuthPhase {
        HelloReply,
        SaslStartReply,
        SaslContinueReply,
        SaslFinalReply,
    };

    struct ConnectFlowState {
        detail::MongoAsyncSession& session;
        MongoConfig config;
        std::string auth_db;
        detail::MongoScramConversation scram;
        int32_t expected_request_id = 0;
        AuthPhase auth_phase = AuthPhase::HelloReply;
        bool auth_enabled = false;

        ConnectFlowState(detail::MongoAsyncSession& session_ref, MongoConfig cfg)
            : session(session_ref)
            , config(std::move(cfg))
        {
        }

        std::expected<void, MongoError> initialize()
        {
            auth_enabled = !config.username.empty() || !config.password.empty();
            auth_db = !config.auth_database.empty()
                ? config.auth_database
                : (!config.database.empty() ? config.database : "admin");

            if ((config.username.empty() && !config.password.empty()) ||
                (!config.username.empty() && config.password.empty())) {
                return std::unexpected(MongoError(
                    MongoErrorType::kInvalidParam,
                    "Both username and password are required for SCRAM authentication"));
            }

            MongoDocument hello;
            hello.append("hello", int32_t(1));
            hello.append("helloOk", true);
            hello.append("$db", config.hello_database.empty() ? std::string("admin")
                                                              : config.hello_database);
            hello.append("client", detail::build_mongo_client_metadata(config.app_name));

            session.encode_scratch.clear();
            expected_request_id = detail::reserve_session_request_id_block(session, 1);
            auto encoded = protocol::MongoProtocol::append_op_msg(
                session.encode_scratch,
                expected_request_id,
                hello);
            if (!encoded) {
                return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
            }
            return {};
        }

        Task<std::expected<bool, MongoError>> handle_reply(MongoReply&& reply)
        {
            switch (auth_phase) {
            case AuthPhase::HelloReply:
                co_return handle_hello_reply(std::move(reply));
            case AuthPhase::SaslStartReply:
                co_return flatten_mongo_task_result(
                    co_await handle_sasl_start_reply(std::move(reply)),
                    MongoErrorType::kAuth);
            case AuthPhase::SaslContinueReply:
                co_return handle_sasl_continue_reply(std::move(reply));
            case AuthPhase::SaslFinalReply:
                co_return handle_sasl_final_reply(std::move(reply));
            }

            co_return std::unexpected(MongoError(MongoErrorType::kInternal,
                                                 "Unknown auth phase in connect flow"));
        }

    private:
        std::expected<bool, MongoError> handle_hello_reply(MongoReply&&)
        {
            if (!auth_enabled) {
                return true;
            }

            auto sasl_start = scram.build_sasl_start(config.username, auth_db, true);
            if (!sasl_start) {
                return std::unexpected(sasl_start.error());
            }

            session.encode_scratch.clear();
            expected_request_id = detail::reserve_session_request_id_block(session, 1);
            auto encoded = protocol::MongoProtocol::append_op_msg(
                session.encode_scratch,
                expected_request_id,
                *sasl_start);
            if (!encoded) {
                return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
            }
            auth_phase = AuthPhase::SaslStartReply;
            return false;
        }

        Task<std::expected<bool, MongoError>> handle_sasl_start_reply(MongoReply&& reply)
        {
            auto parsed = scram.parse_server_first(reply.document());
            if (!parsed) {
                co_return std::unexpected(parsed.error());
            }

            const int32_t iterations = parsed->iterations;
            const auto cache_digest = detail::compute_scram_cache_digest(
                config.password, parsed->salt, iterations);
            std::optional<detail::MongoScramDerivedKeys> derived_keys =
                detail::thread_local_scram_key_cache().lookup(
                    cache_digest, static_cast<uint32_t>(iterations));
            if (!derived_keys.has_value()) {
                std::expected<detail::MongoScramDerivedKeys, MongoError> derived =
                    std::unexpected(MongoError(MongoErrorType::kAuth, "SCRAM key derivation not run"));
                if (auto rt_handle = galay::kernel::RuntimeHandle::try_current(); rt_handle.has_value()) {
                    const std::string pwd_copy = config.password;
                    const std::vector<uint8_t> salt_copy = parsed->salt;
                    auto blocking_handle = rt_handle->spawn_blocking(
                        [pwd_copy, salt_copy, iterations]() {
                            return detail::derive_mongo_scram_keys_uncached(
                                pwd_copy, salt_copy, iterations);
                        });
                    if (blocking_handle.has_value()) {
                        auto joined = co_await std::move(*blocking_handle);
                        if (!joined.has_value()) {
                            co_return std::unexpected(
                                map_task_result_error(joined.error(), MongoErrorType::kAuth));
                        }
                        derived = std::move(*joined);
                    } else {
                        derived = detail::derive_mongo_scram_keys_uncached(
                            config.password, parsed->salt, iterations);
                    }
                } else {
                    derived = detail::derive_mongo_scram_keys_uncached(
                        config.password, parsed->salt, iterations);
                }

                if (!derived.has_value()) {
                    co_return std::unexpected(derived.error());
                }
                detail::thread_local_scram_key_cache().insert(
                    cache_digest, static_cast<uint32_t>(iterations), *derived);
                derived_keys = std::move(*derived);
            }

            auto sasl_continue = scram.build_sasl_continue(
                *parsed, *derived_keys, auth_db, true);
            if (!sasl_continue) {
                co_return std::unexpected(sasl_continue.error());
            }

            session.encode_scratch.clear();
            expected_request_id = detail::reserve_session_request_id_block(session, 1);
            auto encoded = protocol::MongoProtocol::append_op_msg(
                session.encode_scratch,
                expected_request_id,
                *sasl_continue);
            if (!encoded) {
                co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
            }
            auth_phase = AuthPhase::SaslContinueReply;
            co_return false;
        }

        std::expected<bool, MongoError> handle_sasl_continue_reply(MongoReply&& reply)
        {
            auto next_doc = scram.verify_sasl_continue_reply(reply.document(), auth_db, true);
            if (!next_doc) {
                return std::unexpected(next_doc.error());
            }
            if (!next_doc->has_value()) {
                return true;
            }

            session.encode_scratch.clear();
            expected_request_id = detail::reserve_session_request_id_block(session, 1);
            auto encoded = protocol::MongoProtocol::append_op_msg(
                session.encode_scratch,
                expected_request_id,
                **next_doc);
            if (!encoded) {
                return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
            }
            auth_phase = AuthPhase::SaslFinalReply;
            return false;
        }

        std::expected<bool, MongoError> handle_sasl_final_reply(MongoReply&& reply)
        {
            if (auto verified = detail::MongoScramConversation::verify_sasl_final_reply(
                    reply.document());
                !verified) {
                return std::unexpected(verified.error());
            }
            return true;
        }
    };

    static bool is_session_owner(const detail::MongoAsyncSession& session) noexcept
    {
        auto* owner = session.scheduler.load(std::memory_order_acquire);
        return owner != nullptr && owner == galay::kernel::detail::current_scheduler();
    }

    template <typename Result>
    static Task<Result> bind_operation(
        const std::shared_ptr<detail::MongoAsyncSession>& session,
        Task<Result> task) noexcept
    {
        if (session && task.is_valid()) {
            auto* owner = session->scheduler.load(std::memory_order_acquire);
            // The new coroutine is still private to the caller. Task's awaiter
            // dispatches prebound children to their scheduler before running them.
            galay::kernel::detail::TaskAccess::task_ref(task).state()->m_scheduler = owner;
        }
        return task;
    }

    static constexpr size_t kMaxRetainedSessionScratchBytes = 1024 * 1024;

    static void mark_closed(detail::MongoAsyncSession& session) noexcept
    {
        session.is_closed.store(true, std::memory_order_release);
        session.protocol_dirty.store(false, std::memory_order_release);
        session.last_server_request_id = 0;
        session.ring_buffer.clear();
        session.decode_scratch.clear();
        if (session.decode_scratch.capacity() > kMaxRetainedSessionScratchBytes) {
            std::string().swap(session.decode_scratch);
        }
        session.encode_scratch.clear();
        if (session.encode_scratch.capacity() > kMaxRetainedSessionScratchBytes) {
            std::string().swap(session.encode_scratch);
        }
    }

    static std::expected<void, IOError> close_transport(
        detail::MongoAsyncSession& session) noexcept
    {
        if (session.m_socket.handle() == GHandle::invalid()) {
            return {};
        }
        auto* owner = session.scheduler.load(std::memory_order_acquire);
        if (owner == nullptr) {
            try {
                session.m_socket = AsyncTcpSocket{GHandle::invalid()};
            } catch (...) {
                AsyncTcpSocket dropped(std::move(session.m_socket));
            }
            return {};
        }
        const int result = galay::kernel::detail::register_io_scheduler_close(
            owner, session.m_socket.controller());
        if (result != 0) {
            return std::unexpected(IOError(galay::kernel::kDisconnectError,
                galay::kernel::detail::normalize_awaitable_errno(result)));
        }
        return {};
    }

    static std::expected<void, IOError> close_on_owner(
        detail::MongoAsyncSession& session) noexcept
    {
        session.close_requested = true;
        session.is_closed.store(true, std::memory_order_release);
        session.socket_used = true;
        if (!session.op_active) {
            mark_closed(session);
        }

        // Reactor close invalidates the descriptor and cancels parked reads and
        // writes. It runs on their owner and can proceed while op_mutex is held.
        return close_transport(session);
    }

    static Task<void> complete_close(
        std::shared_ptr<detail::MongoAsyncSession> session,
        std::shared_ptr<detail::MongoCloseWaiter> waiter)
    {
        auto closed = close_on_owner(*session);
        if (waiter) {
            // False means the caller no longer needs this notification.
            [[maybe_unused]] const bool notified = waiter->notify(std::move(closed));
        } else if (!closed) {
            MONGO_LOG_DEBUG("[client]", "detached Mongo close failed: {}", closed.error().message());
        }
        co_return;
    }

    static std::expected<void, IOError> submit_close(
        const std::shared_ptr<detail::MongoAsyncSession>& session,
        IOScheduler* owner,
        const std::shared_ptr<detail::MongoCloseWaiter>& waiter = {}) noexcept
    {
        auto task = complete_close(session, waiter);
        if (!task.is_valid()) {
            return std::unexpected(IOError(galay::kernel::kOutOfMemory, ENOMEM));
        }

        auto ref = galay::kernel::detail::TaskAccess::detach_task(std::move(task));
        ref.state()->m_scheduler = owner;
        // Resume admission rejects stopped schedulers and uses an intrusive
        // queue. A successful request will be drained even during owner shutdown.
        if (!owner->schedule_resume(std::move(ref))) {
            return std::unexpected(IOError(galay::kernel::kClosed, ESHUTDOWN));
        }
        return {};
    }

    struct OpSessionGuard
    {
        detail::MongoAsyncSession& session;
        bool active;

        OpSessionGuard(detail::MongoAsyncSession& s, bool is_connect_op) noexcept
            : session(s)
            , active(is_connect_op || (!session.close_requested &&
                                       !session.is_closed.load(std::memory_order_relaxed)))
        {
            if (is_connect_op) {
                session.close_requested = false;
            }
            session.op_active = active;
        }

        OpSessionGuard(const OpSessionGuard&) = delete;
        OpSessionGuard& operator=(const OpSessionGuard&) = delete;

        ~OpSessionGuard() noexcept
        {
            if (active) {
                session.op_active = false;
                if (session.close_requested) {
                    mark_closed(session);
                }
            }
            session.op_mutex.unlock();
        }
    };

    struct WireFlightGuard
    {
        detail::MongoAsyncSession& session;
        bool in_flight = true;

        explicit WireFlightGuard(detail::MongoAsyncSession& s) noexcept : session(s) {}

        WireFlightGuard(const WireFlightGuard&) = delete;
        WireFlightGuard& operator=(const WireFlightGuard&) = delete;

        void finish_cleanly() noexcept
        {
            in_flight = false;
        }

        ~WireFlightGuard() noexcept
        {
            if (in_flight) {
                if (auto closed = close_on_owner(session); !closed) {
                    MONGO_LOG_DEBUG("[client]", "failed to retire interrupted Mongo socket: {}",
                                    closed.error().message());
                }
            }
        }
    };

    static void copy_ring_prefix(
        const detail::MongoRingBuffer& ring,
        char* dst,
        size_t len) noexcept
    {
        struct iovec iovecs[2];
        const size_t count = ring.get_read_iovecs(iovecs, 2);
        size_t copied = 0;
        for (size_t i = 0; i < count && copied < len; ++i) {
            const size_t chunk = std::min(iovecs[i].iov_len, len - copied);
            std::memcpy(dst + copied, iovecs[i].iov_base, chunk);
            copied += chunk;
        }
    }

    static Task<std::expected<void, MongoError>> connect_socket(detail::MongoAsyncSession& client,
                                                                const MongoConfig& config)
    {
        if (config.host.empty() || config.port == 0) {
            co_return std::unexpected(MongoError(
                MongoErrorType::kInvalidParam,
                "Mongo host and port must be non-empty"));
        }

        auto resolved = (config.connect_timeout_ms > 0)
            ? co_await galay::kernel::async_resolve_host(
                  config.host, config.port, galay::kernel::IPType::AUTO)
                  .timeout(std::chrono::milliseconds(config.connect_timeout_ms))
            : co_await galay::kernel::async_resolve_host(
                  config.host, config.port, galay::kernel::IPType::AUTO);
        if (!resolved.has_value()) {
            co_return std::unexpected(map_io_error(resolved.error(), MongoErrorType::kConnection));
        }

        const galay::kernel::Host& host = *resolved;
        const auto ip_type = host.is_ipv6()
            ? galay::kernel::IPType::IPV6
            : galay::kernel::IPType::IPV4;
        if (client.close_requested) {
            co_return std::unexpected(MongoError(
                MongoErrorType::kConnectionClosed,
                "Mongo client closed during connect"));
        }
        if (client.socket_used ||
            client.m_socket.handle().fd < 0 ||
            client.socket_ip_type != ip_type) {
            if (auto closed = close_transport(client); !closed) {
                co_return std::unexpected(map_io_error(closed.error(), MongoErrorType::kConnection));
            }
            auto created = AsyncTcpSocket::create(ip_type);
            if (!created) {
                co_return std::unexpected(map_io_error(created.error(), MongoErrorType::kConnection));
            }
            client.m_socket = std::move(*created);
            client.socket_ip_type = ip_type;
        }
        client.socket_used = true;

        struct ConnectSocketCleanupGuard
        {
            detail::MongoAsyncSession& session;
            bool active = true;

            explicit ConnectSocketCleanupGuard(detail::MongoAsyncSession& s) noexcept : session(s) {}
            ConnectSocketCleanupGuard(const ConnectSocketCleanupGuard&) = delete;
            ConnectSocketCleanupGuard& operator=(const ConnectSocketCleanupGuard&) = delete;

            void release() noexcept
            {
                active = false;
            }

            ~ConnectSocketCleanupGuard() noexcept
            {
                if (active) {
                    if (auto closed = close_transport(session); !closed) {
                        MONGO_LOG_DEBUG("[client]", "failed to cleanup failed connect socket: {}",
                                        closed.error().message());
                    }
                    mark_closed(session);
                }
            }
        };
        ConnectSocketCleanupGuard cleanup_guard(client);

        auto non_block_result = client.m_socket.option().handle_non_block();
        if (!non_block_result.has_value()) {
            co_return std::unexpected(map_io_error(non_block_result.error(), MongoErrorType::kConnection));
        }

        auto connect_result = (config.connect_timeout_ms > 0)
            ? co_await client.m_socket.connect(host).timeout(
                  std::chrono::milliseconds(config.connect_timeout_ms))
            : co_await client.m_socket.connect(host);
        if (!connect_result.has_value()) {
            co_return std::unexpected(map_io_error(connect_result.error(), MongoErrorType::kConnection));
        }

        if (client.close_requested) {
            co_return std::unexpected(MongoError(
                MongoErrorType::kConnectionClosed,
                "Mongo client closed during connect"));
        }

        if (config.tcp_nodelay) {
            auto nodelay_result = client.m_socket.option().handle_tcp_no_delay();
            if (!nodelay_result.has_value()) {
                co_return std::unexpected(map_io_error(nodelay_result.error(), MongoErrorType::kConnection));
            }
        }
        cleanup_guard.release();
        co_return std::expected<void, MongoError>{};
    }

    static std::expected<std::optional<protocol::MongoMessage>, MongoError>
    try_parse_message(detail::MongoAsyncSession& session)
    {
        struct iovec read_iovecs[2];
        const size_t read_iovecs_count = session.ring_buffer.get_read_iovecs(read_iovecs, 2);
        if (read_iovecs_count == 0) {
            return std::optional<protocol::MongoMessage>{};
        }

        auto decode_view_or_err = prepare_decode_view(
            std::span<const struct iovec>(read_iovecs, read_iovecs_count),
            session.decode_scratch);
        if (!decode_view_or_err) {
            return std::unexpected(decode_view_or_err.error());
        }
        if (!decode_view_or_err->has_value()) {
            return std::optional<protocol::MongoMessage>{};
        }

        const DecodeView& view = decode_view_or_err->value();
        auto message =
            protocol::MongoProtocol::decode_message(view.data, static_cast<size_t>(view.msg_len));
        if (!message) {
            return std::unexpected(message.error());
        }

        session.ring_buffer.consume(static_cast<size_t>(view.msg_len));
        return std::optional<protocol::MongoMessage>(std::move(message.value()));
    }

    static Task<std::expected<protocol::MongoMessage, MongoError>>
    recv_message(detail::MongoAsyncSession& session,
                 MongoErrorType io_error_type,
                 std::string_view closed_message,
                 std::string_view no_space_message)
    {
        while (true) {
            if (session.ring_buffer.readable() >= 4) {
                char header_bytes[4]{};
                copy_ring_prefix(session.ring_buffer, header_bytes, sizeof(header_bytes));
                const int32_t frame_len = detail::read_int32_le(header_bytes);
                if (frame_len < 16) {
                    mark_closed(session);
                    co_return std::unexpected(MongoError(
                        MongoErrorType::kProtocol,
                        "Invalid Mongo message length in response"));
                }
                if (static_cast<size_t>(frame_len) > kAsyncMaxMessageSize) {
                    mark_closed(session);
                    co_return std::unexpected(MongoError(
                        MongoErrorType::kProtocol,
                        "Mongo message exceeds max supported size"));
                }

                const size_t frame_size = static_cast<size_t>(frame_len);
                if (frame_size > session.ring_buffer.capacity()) {
                    const size_t buffered = std::min(session.ring_buffer.readable(), frame_size);
                    std::vector<char> large_frame;
                    const size_t initial_alloc =
                        (frame_size - buffered >= kLargeFrameInitialChunkBytes)
                            ? buffered + kLargeFrameInitialChunkBytes
                            : frame_size;
                    large_frame.resize(initial_alloc);
                    if (buffered > 0) {
                        copy_ring_prefix(session.ring_buffer, large_frame.data(), buffered);
                        session.ring_buffer.consume(buffered);
                    }

                    size_t got = buffered;
                    while (got < frame_size) {
                        if (got == large_frame.size()) {
                            const size_t doubled = large_frame.size() <= (frame_size / 2)
                                ? large_frame.size() * 2
                                : frame_size;
                            const size_t min_step =
                                (frame_size - got >= kLargeFrameInitialChunkBytes)
                                    ? got + kLargeFrameInitialChunkBytes
                                    : frame_size;
                            large_frame.resize(std::min(frame_size, std::max(doubled, min_step)));
                        }
                        std::array<struct iovec, 2> direct_iovecs{};
                        direct_iovecs[0].iov_base = large_frame.data() + got;
                        direct_iovecs[0].iov_len = large_frame.size() - got;
                        auto io_result = session.config.is_recv_timeout_enabled()
                            ? co_await session.m_socket.readv(direct_iovecs, 1)
                                  .timeout(session.config.recv_timeout)
                            : co_await session.m_socket.readv(direct_iovecs, 1);
                        if (!io_result.has_value()) {
                            mark_closed(session);
                            co_return std::unexpected(map_io_error(io_result.error(), io_error_type));
                        }
                        if (io_result.value() == 0) {
                            mark_closed(session);
                            co_return std::unexpected(
                                MongoError(MongoErrorType::kConnectionClosed,
                                           std::string(closed_message)));
                        }
                        got += io_result.value();
                    }

                    auto decoded = protocol::MongoProtocol::decode_message(
                        large_frame.data(), frame_size);
                    if (!decoded) {
                        mark_closed(session);
                        co_return std::unexpected(std::move(decoded.error()));
                    }
                    co_return std::move(decoded.value());
                }
            }

            auto message_or_err = try_parse_message(session);
            if (!message_or_err) {
                mark_closed(session);
                co_return std::unexpected(std::move(message_or_err.error()));
            }
            if (message_or_err->has_value()) {
                co_return std::move(message_or_err->value());
            }

            std::array<struct iovec, 2> borrowed_iovecs{};
            const size_t count = session.ring_buffer.get_write_iovecs(
                borrowed_iovecs.data(), borrowed_iovecs.size());
            if (count == 0) {
                mark_closed(session);
                co_return std::unexpected(
                    MongoError(MongoErrorType::kRecv, std::string(no_space_message)));
            }

            auto io_result = session.config.is_recv_timeout_enabled()
                ? co_await session.m_socket.readv(borrowed_iovecs, count)
                      .timeout(session.config.recv_timeout)
                : co_await session.m_socket.readv(borrowed_iovecs, count);
            if (!io_result.has_value()) {
                mark_closed(session);
                co_return std::unexpected(map_io_error(io_result.error(), io_error_type));
            }
            if (io_result.value() == 0) {
                mark_closed(session);
                co_return std::unexpected(
                    MongoError(MongoErrorType::kConnectionClosed, std::string(closed_message)));
            }
            session.ring_buffer.produce(io_result.value());
        }
    }

    static Task<std::expected<bool, MongoError>> send_segments(
        detail::MongoAsyncSession& session,
        std::span<const SendSegment> segments,
        MongoErrorType io_error_type,
        std::string_view closed_message)
    {
        size_t total_len = 0;
        for (const auto& segment : segments) {
            total_len += segment.len;
        }

        size_t sent = 0;
        std::array<struct iovec, 3> borrowed_iovecs{};

        while (sent < total_len) {
            const size_t iov_count = fill_send_iovecs_from_segments(borrowed_iovecs, segments, sent);
            if (iov_count == 0) {
                mark_closed(session);
                co_return std::unexpected(MongoError(MongoErrorType::kInternal,
                                                     "sendSegments produced empty iovecs"));
            }

            auto io_result = session.config.is_send_timeout_enabled()
                ? co_await session.m_socket.writev(borrowed_iovecs, iov_count)
                      .timeout(session.config.send_timeout)
                : co_await session.m_socket.writev(borrowed_iovecs, iov_count);
            if (!io_result.has_value()) {
                mark_closed(session);
                co_return std::unexpected(map_io_error(io_result.error(), io_error_type));
            }
            if (io_result.value() == 0) {
                mark_closed(session);
                co_return std::unexpected(
                    MongoError(MongoErrorType::kConnectionClosed, std::string(closed_message)));
            }

            sent += io_result.value();
        }

        co_return true;
    }

    static MongoConnectAwaitable connect(std::shared_ptr<detail::MongoAsyncSession> session,
                                         MongoConfig config)
    {
        if (config.seeds.size() > 1 ||
            !config.topology.replica_set_name.empty() ||
            config.topology.read_preference != MongoReadPreference::kPrimary) {
            co_return std::unexpected(MongoError(
                MongoErrorType::kUnsupported,
                "Async MongoDB replica set server selection is not supported"));
        }
        if (!config.seeds.empty()) {
            config.host = config.seeds.front().host;
            config.port = config.seeds.front().port;
        }
        if (session == nullptr) {
            co_return std::unexpected(MongoError(MongoErrorType::kInternal,
                                                 "Mongo session is uninitialized"));
        }

        auto* current = galay::kernel::detail::current_scheduler();
        if (current == nullptr || current->type() != galay::kernel::kIOScheduler) {
            co_return std::unexpected(MongoError(
                MongoErrorType::kConnection, "Mongo connect requires an I/O scheduler"));
        }
        auto* unbound = static_cast<IOScheduler*>(nullptr);
        if (!session->scheduler.compare_exchange_strong(
                unbound, static_cast<IOScheduler*>(current), std::memory_order_acq_rel) &&
            unbound != current) {
            co_return std::unexpected(MongoError(
                MongoErrorType::kConnection, "Mongo session is bound to another I/O scheduler"));
        }
        if (auto locked = co_await session->op_mutex.lock(); !locked) {
            co_return std::unexpected(MongoError(
                MongoErrorType::kInternal, std::string(locked.error().message())));
        }
        OpSessionGuard session_guard(*session, true);

        if (auto closed = close_transport(*session); !closed) {
            mark_closed(*session);
            co_return std::unexpected(map_io_error(closed.error(), MongoErrorType::kConnection));
        }
        mark_closed(*session);

        ConnectFlowState state(*session, std::move(config));
        auto init_result = state.initialize();
        if (!init_result.has_value()) {
            co_return std::unexpected(std::move(init_result.error()));
        }

        auto connect_result = flatten_mongo_task_result(
            co_await connect_socket(*session, state.config),
            MongoErrorType::kConnection);
        if (!connect_result.has_value()) {
            mark_closed(*session);
            co_return std::unexpected(std::move(connect_result.error()));
        }

        WireFlightGuard flight_guard(*session);
        while (true) {
            const std::array<SendSegment, 1> segments{{
                SendSegment{session->encode_scratch.data(), session->encode_scratch.size()}
            }};
            auto send_result = flatten_mongo_task_result(
                co_await send_segments(
                    *session,
                    std::span<const SendSegment>(segments),
                    MongoErrorType::kSend,
                    "Connection closed during connect/auth request send"),
                MongoErrorType::kSend);
            if (!send_result.has_value()) {
                mark_closed(*session);
                co_return std::unexpected(std::move(send_result.error()));
            }

            auto message_result = flatten_mongo_task_result(
                co_await recv_message(
                    *session,
                    MongoErrorType::kRecv,
                    "Connection closed while receiving connect/auth reply",
                    "No writable ring buffer space while receiving connect/auth reply"),
                MongoErrorType::kRecv);
            if (!message_result.has_value()) {
                mark_closed(*session);
                co_return std::unexpected(std::move(message_result.error()));
            }
            if (message_result->header.response_to != state.expected_request_id) {
                mark_closed(*session);
                co_return std::unexpected(MongoError(
                    MongoErrorType::kProtocol, "Mongo handshake reply does not match the request ID"));
            }
            session->last_server_request_id = message_result->header.request_id;

            MongoReply reply(std::move(message_result->body), message_result->flags);
            if (!reply.ok()) {
                mark_closed(*session);
                co_return std::unexpected(make_server_error(
                    std::move(reply),
                    "Mongo connect/auth command failed"));
            }

            auto next_result = flatten_mongo_task_result(
                co_await state.handle_reply(std::move(reply)),
                MongoErrorType::kAuth);
            if (!next_result.has_value()) {
                mark_closed(*session);
                co_return std::unexpected(std::move(next_result.error()));
            }
            if (next_result.value()) {
                if (session->close_requested) {
                    co_return std::unexpected(MongoError(
                        MongoErrorType::kConnectionClosed,
                        "Mongo client closed during connect"));
                }
                flight_guard.finish_cleanly();
                session->protocol_dirty.store(
                    session->ring_buffer.readable() > 0, std::memory_order_release);
                session->is_closed.store(false, std::memory_order_release);
                if (state.auth_enabled) {
                    MONGO_LOG_INFO("[client]", "Mongo connected and authenticated successfully to {}:{}",
                                 state.config.host,
                                 state.config.port);
                } else {
                    MONGO_LOG_INFO("[client]", "Mongo connected successfully to {}:{}",
                                 state.config.host,
                                 state.config.port);
                }
                co_return true;
            }
        }
    }

    static MongoCommandAwaitable command(std::shared_ptr<detail::MongoAsyncSession> session,
                                         std::string database,
                                         MongoDocument command)
    {
        if (database.empty()) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                                 "database name must not be empty"));
        }
        if (session == nullptr || !is_session_owner(*session)) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnection,
                                                 "Mongo client is not connected"));
        }
        if (auto locked = co_await session->op_mutex.lock(); !locked) {
            co_return std::unexpected(MongoError(
                MongoErrorType::kInternal, std::string(locked.error().message())));
        }
        OpSessionGuard session_guard(*session, false);

        if (!session_guard.active) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnection,
                                                 "Mongo client is not connected"));
        }

        const int32_t request_id = detail::reserve_session_request_id_block(*session, 1);
        std::array<char, 4> request_id_le{};
        detail::write_int32_le(request_id_le.data(), request_id);

        std::array<SendSegment, 3> send_segments{};
        size_t send_segment_count = 0;

        if (is_simple_ping_command(command, database)) {
            if (session->ping_encoded_template.empty() || session->ping_template_db != database) {
                std::string next_template;
                MongoDocument canonical_ping;
                canonical_ping.append("ping", int32_t(1));
                auto encoded = protocol::MongoProtocol::append_op_msg_with_database(
                    next_template,
                    0,
                    canonical_ping,
                    database);
                if (!encoded) {
                    co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
                }
                session->ping_encoded_template = std::move(next_template);
                session->ping_template_db = database;
            }

            if (session->ping_encoded_template.size() < 8) {
                co_return std::unexpected(MongoError(MongoErrorType::kInternal,
                                                     "Invalid cached ping template"));
            }

            send_segments[0] = SendSegment{session->ping_encoded_template.data(), 4};
            send_segments[1] = SendSegment{request_id_le.data(), request_id_le.size()};
            send_segments[2] = SendSegment{
                session->ping_encoded_template.data() + 8,
                session->ping_encoded_template.size() - 8
            };
            send_segment_count = 3;
        } else {
            session->encode_scratch.clear();
            auto encoded = protocol::MongoProtocol::append_op_msg_with_database(
                session->encode_scratch,
                request_id,
                command,
                database);
            if (!encoded) {
                co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
            }
            send_segments[0] = SendSegment{
                session->encode_scratch.data(), session->encode_scratch.size()};
            send_segment_count = 1;
        }

        WireFlightGuard flight_guard(*session);
        auto send_result = flatten_mongo_task_result(
            co_await AsyncMongoClientInternals::send_segments(
                *session,
                std::span<const SendSegment>(send_segments.data(), send_segment_count),
                MongoErrorType::kSend,
                "Connection closed during command send"),
            MongoErrorType::kSend);
        if (!send_result.has_value()) {
            co_return std::unexpected(std::move(send_result.error()));
        }

        auto message_result = flatten_mongo_task_result(
            co_await recv_message(
                *session,
                MongoErrorType::kRecv,
                "Connection closed while receiving command reply",
                "No writable ring buffer space while receiving command reply"),
            MongoErrorType::kRecv);
        if (!message_result.has_value()) {
            mark_closed(*session);
            co_return std::unexpected(std::move(message_result.error()));
        }
        if (message_result->header.response_to != request_id) {
            mark_closed(*session);
            co_return std::unexpected(MongoError(
                MongoErrorType::kProtocol,
                "Response responseTo does not match sent requestId"));
        }
        session->last_server_request_id = message_result->header.request_id;
        session->protocol_dirty.store(
            message_result->more_to_come() || session->ring_buffer.readable() > 0,
            std::memory_order_release);
        flight_guard.finish_cleanly();

        MongoReply reply(std::move(message_result->body), message_result->flags);
        if (!reply.ok()) {
            co_return std::unexpected(make_server_error(std::move(reply), "Mongo command failed"));
        }

        co_return std::move(reply);
    }

    static MongoVoidCommandAwaitable send_more_to_come(
        std::shared_ptr<detail::MongoAsyncSession> session,
        std::string database,
        MongoDocument command)
    {
        if (database.empty() && !command.has("$db")) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                                 "database name must not be empty"));
        }
        if (session == nullptr || !is_session_owner(*session)) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnection,
                                                 "Mongo client is not connected"));
        }
        if (auto locked = co_await session->op_mutex.lock(); !locked) {
            co_return std::unexpected(MongoError(
                MongoErrorType::kInternal, std::string(locked.error().message())));
        }
        OpSessionGuard session_guard(*session, false);

        if (!session_guard.active) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnection,
                                                 "Mongo client is not connected"));
        }

        const int32_t request_id = detail::reserve_session_request_id_block(*session, 1);
        session->encode_scratch.clear();
        auto encoded = protocol::MongoProtocol::append_op_msg_with_database(
            session->encode_scratch,
            request_id,
            command,
            database,
            protocol::kOpMsgFlagMoreToCome);
        if (!encoded) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam, encoded.error()));
        }

        WireFlightGuard flight_guard(*session);
        const std::array<SendSegment, 1> segments{{
            SendSegment{session->encode_scratch.data(), session->encode_scratch.size()}
        }};
        auto send_result = flatten_mongo_task_result(
            co_await AsyncMongoClientInternals::send_segments(
                *session,
                std::span<const SendSegment>(segments),
                MongoErrorType::kSend,
                "Connection closed during moreToCome send"),
            MongoErrorType::kSend);
        if (!send_result.has_value()) {
            co_return std::unexpected(std::move(send_result.error()));
        }
        if (session->ring_buffer.readable() > 0) {
            session->protocol_dirty.store(true, std::memory_order_release);
        }
        flight_guard.finish_cleanly();
        co_return std::expected<void, MongoError>{};
    }

    static MongoCommandAwaitable recv_reply(
        std::shared_ptr<detail::MongoAsyncSession> session,
        bool check_ok)
    {
        if (session == nullptr || !is_session_owner(*session)) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnection,
                                                 "Mongo client is not connected"));
        }
        if (auto locked = co_await session->op_mutex.lock(); !locked) {
            co_return std::unexpected(MongoError(
                MongoErrorType::kInternal, std::string(locked.error().message())));
        }
        OpSessionGuard session_guard(*session, false);

        if (!session_guard.active) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnection,
                                                 "Mongo client is not connected"));
        }

        WireFlightGuard flight_guard(*session);
        auto message_result = flatten_mongo_task_result(
            co_await recv_message(
                *session,
                MongoErrorType::kRecv,
                "Connection closed while receiving continuation reply",
                "No writable ring buffer space while receiving continuation reply"),
            MongoErrorType::kRecv);
        if (!message_result.has_value()) {
            mark_closed(*session);
            co_return std::unexpected(std::move(message_result.error()));
        }
        if (session->last_server_request_id > 0 &&
            message_result->header.response_to != 0 &&
            message_result->header.response_to != session->last_server_request_id) {
            mark_closed(*session);
            co_return std::unexpected(MongoError(
                MongoErrorType::kProtocol,
                "Continuation responseTo does not match previous server requestId"));
        }
        session->last_server_request_id = message_result->header.request_id;
        session->protocol_dirty.store(
            message_result->more_to_come() || session->ring_buffer.readable() > 0,
            std::memory_order_release);
        flight_guard.finish_cleanly();

        MongoReply reply(std::move(message_result->body), message_result->flags);
        if (check_ok && !reply.ok()) {
            co_return std::unexpected(make_server_error(std::move(reply), "Mongo command failed"));
        }
        co_return std::move(reply);
    }

    static MongoPipelineAwaitable pipeline(std::shared_ptr<detail::MongoAsyncSession> session,
                                           std::string database,
                                           std::vector<MongoDocument> commands)
    {
        if (database.empty()) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                                 "database name must not be empty"));
        }
        if (commands.empty()) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                                 "Pipeline commands must not be empty"));
        }
        if (commands.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
            co_return std::unexpected(MongoError(MongoErrorType::kInvalidParam,
                                                 "Pipeline commands exceed supported size"));
        }
        if (session == nullptr || !is_session_owner(*session)) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnection,
                                                 "Mongo client is not connected"));
        }

        if (auto locked = co_await session->op_mutex.lock(); !locked) {
            co_return std::unexpected(MongoError(
                MongoErrorType::kInternal, std::string(locked.error().message())));
        }
        OpSessionGuard session_guard(*session, false);

        if (!session_guard.active) {
            co_return std::unexpected(MongoError(MongoErrorType::kConnection,
                                                 "Mongo client is not connected"));
        }

        std::vector<MongoPipelineResponse> responses(commands.size());
        const int32_t first_request_id =
            detail::reserve_session_request_id_block(*session, commands.size());
        for (size_t i = 0; i < commands.size(); ++i) {
            responses[i].request_id = static_cast<int32_t>(
                static_cast<int64_t>(first_request_id) + static_cast<int64_t>(i));
        }

        session->encode_scratch.clear();
        const size_t reserve_hint = detail::compute_pipeline_reserve_hint(
            commands.size(), session->pipeline_reserve_per_command);
        if (session->encode_scratch.capacity() < reserve_hint) {
            session->encode_scratch.reserve(reserve_hint);
        }
        for (size_t i = 0; i < commands.size(); ++i) {
            auto appended = protocol::MongoProtocol::append_op_msg_with_database(
                session->encode_scratch,
                responses[i].request_id,
                commands[i],
                database);
            if (!appended) {
                co_return std::unexpected(
                    MongoError(MongoErrorType::kInvalidParam, appended.error()));
            }
        }

        WireFlightGuard flight_guard(*session);
        const std::array<SendSegment, 1> send_segments{{
            SendSegment{session->encode_scratch.data(), session->encode_scratch.size()}
        }};
        auto send_result = flatten_mongo_task_result(
            co_await AsyncMongoClientInternals::send_segments(
                *session,
                std::span<const SendSegment>(send_segments),
                MongoErrorType::kSend,
                "Connection closed during pipeline send"),
            MongoErrorType::kSend);
        if (!send_result.has_value()) {
            co_return std::unexpected(std::move(send_result.error()));
        }

        size_t received = 0;
        bool any_more_to_come = false;
        while (received < responses.size()) {
            auto message_result = flatten_mongo_task_result(
                co_await recv_message(
                    *session,
                    MongoErrorType::kRecv,
                    "Connection closed while receiving pipeline replies",
                    "No writable ring buffer space while receiving pipeline replies"),
                MongoErrorType::kRecv);
            if (!message_result.has_value()) {
                mark_closed(*session);
                co_return std::unexpected(std::move(message_result.error()));
            }

            const int32_t response_to = message_result->header.response_to;
            if (response_to <= 0) {
                mark_closed(*session);
                co_return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                                     "Pipeline response has invalid responseTo"));
            }

            const int64_t index_i64 =
                static_cast<int64_t>(response_to) - static_cast<int64_t>(first_request_id);
            if (index_i64 < 0 || index_i64 >= static_cast<int64_t>(responses.size())) {
                mark_closed(*session);
                co_return std::unexpected(MongoError(
                    MongoErrorType::kProtocol,
                    "Pipeline responseTo does not match any in-flight requestId"));
            }

            auto& slot = responses[static_cast<size_t>(index_i64)];
            if (slot.request_id != response_to) {
                mark_closed(*session);
                co_return std::unexpected(MongoError(
                    MongoErrorType::kProtocol,
                    "Pipeline responseTo does not map to expected requestId"));
            }
            if (slot.reply.has_value() || slot.error.has_value()) {
                mark_closed(*session);
                co_return std::unexpected(MongoError(
                    MongoErrorType::kProtocol,
                    "Pipeline received duplicate response for the same requestId"));
            }
            session->last_server_request_id = message_result->header.request_id;
            any_more_to_come = any_more_to_come || message_result->more_to_come();

            MongoReply reply(std::move(message_result->body), message_result->flags);
            if (reply.ok()) {
                slot.reply = std::move(reply);
            } else {
                slot.error = make_server_error(std::move(reply), "Mongo pipeline command failed");
            }

            ++received;
        }

        session->protocol_dirty.store(
            any_more_to_come || session->ring_buffer.readable() > 0,
            std::memory_order_release);
        flight_guard.finish_cleanly();
        co_return std::move(responses);
    }
};

std::shared_ptr<detail::MongoAsyncSession>& AsyncMongoClient::ensure_session() const
{
    if (m_session == nullptr) {
        m_session = std::make_shared<detail::MongoAsyncSession>(m_scheduler, m_config);
    }
    return m_session;
}

AsyncTcpSocket& AsyncMongoClient::socket()
{
    return ensure_session()->m_socket;
}

detail::MongoRingBuffer& AsyncMongoClient::ring_buffer()
{
    return ensure_session()->ring_buffer;
}

const detail::MongoRingBuffer& AsyncMongoClient::ring_buffer() const
{
    return ensure_session()->ring_buffer;
}

AsyncMongoClient::AsyncMongoClient(IOScheduler* scheduler,
                                   AsyncMongoConfig config)
    : m_scheduler(scheduler)
    , m_config(std::move(config))
    , m_session(nullptr)
{
    try {
        m_session = std::make_shared<detail::MongoAsyncSession>(m_scheduler, m_config);
    } catch (...) {
        m_session.reset();
    }
}

AsyncMongoClient::~AsyncMongoClient() noexcept
{
    close_detached();
}

AsyncMongoClient::AsyncMongoClient(AsyncMongoClient&& other) noexcept
    : m_scheduler(std::exchange(other.m_scheduler, nullptr))
    , m_config(std::move(other.m_config))
    , m_session(std::move(other.m_session))
{
}

AsyncMongoClient& AsyncMongoClient::operator=(AsyncMongoClient&& other) noexcept
{
    if (this != &other) {
        close_detached();
        m_scheduler = std::exchange(other.m_scheduler, nullptr);
        m_config = std::move(other.m_config);
        m_session = std::move(other.m_session);
    }
    return *this;
}

MongoCloseAwaitable AsyncMongoClient::close() noexcept
{
    if (m_session == nullptr) {
        return MongoCloseAwaitable(std::expected<void, IOError>{});
    }
    auto* owner = m_session->scheduler.load(std::memory_order_acquire);
    if (owner == nullptr) {
        if (m_session->m_socket.handle() != GHandle::invalid()) {
            return MongoCloseAwaitable(AsyncMongoClientInternals::close_on_owner(*m_session));
        }
        return MongoCloseAwaitable(std::expected<void, IOError>{});
    }
    if (owner == galay::kernel::detail::current_scheduler()) {
        return MongoCloseAwaitable(AsyncMongoClientInternals::close_on_owner(*m_session));
    }

    std::shared_ptr<detail::MongoCloseWaiter> waiter;
    try {
        waiter = std::make_shared<detail::MongoCloseWaiter>();
    } catch (...) {
        return MongoCloseAwaitable(std::unexpected(IOError(galay::kernel::kOutOfMemory, ENOMEM)));
    }
    if (auto submitted = AsyncMongoClientInternals::submit_close(m_session, owner, waiter); !submitted) {
        return MongoCloseAwaitable(std::unexpected(submitted.error()));
    }
    return MongoCloseAwaitable(std::move(waiter));
}

void AsyncMongoClient::close_detached() noexcept
{
    if (m_session == nullptr) {
        return;
    }
    auto* owner = m_session->scheduler.load(std::memory_order_acquire);
    if (owner == nullptr) {
        if (m_session->m_socket.handle() != GHandle::invalid()) {
            if (auto closed = AsyncMongoClientInternals::close_on_owner(*m_session); !closed) {
                MONGO_LOG_DEBUG("[client]", "detached Mongo close failed: {}", closed.error().message());
            }
        }
        return;
    }
    if (owner == galay::kernel::detail::current_scheduler()) {
        if (auto closed = AsyncMongoClientInternals::close_on_owner(*m_session); !closed) {
            MONGO_LOG_DEBUG("[client]", "detached Mongo close failed: {}", closed.error().message());
        }
    } else if (auto submitted = AsyncMongoClientInternals::submit_close(m_session, owner); !submitted) {
        // Do not touch reactor-owned state when admission is closed. The
        // scheduler drains parked I/O and the session retains the socket.
        MONGO_LOG_DEBUG("[client]", "detached Mongo close submission failed: {}", submitted.error().message());
    }
}

namespace
{

MongoConnectAwaitable make_connect_error_task(MongoError error)
{
    co_return std::unexpected(std::move(error));
}

MongoCommandAwaitable immediate_command_error(MongoError error)
{
    co_return std::unexpected(std::move(error));
}

MongoVoidCommandAwaitable make_void_command_error_task(MongoError error)
{
    co_return std::unexpected(std::move(error));
}

MongoPipelineAwaitable make_pipeline_error_task(MongoError error)
{
    co_return std::unexpected(std::move(error));
}

MongoConnectAwaitable safe_connect_error_task(MongoError error) noexcept
{
    try {
        return make_connect_error_task(std::move(error));
    } catch (...) {
        return {};
    }
}

MongoCommandAwaitable safe_command_error_task(MongoError error) noexcept
{
    try {
        return immediate_command_error(std::move(error));
    } catch (...) {
        return {};
    }
}

MongoVoidCommandAwaitable safe_void_command_error_task(MongoError error) noexcept
{
    try {
        return make_void_command_error_task(std::move(error));
    } catch (...) {
        return {};
    }
}

MongoPipelineAwaitable safe_pipeline_error_task(MongoError error) noexcept
{
    try {
        return make_pipeline_error_task(std::move(error));
    } catch (...) {
        return {};
    }
}

MongoDocument build_update_command(std::string collection,
                                   MongoDocument filter,
                                   MongoDocument update,
                                   bool multi,
                                   bool upsert)
{
    MongoDocument update_item;
    update_item.append("q", std::move(filter));
    update_item.append("u", std::move(update));
    update_item.append("multi", multi);
    update_item.append("upsert", upsert);

    MongoArray updates;
    updates.append(std::move(update_item));

    MongoDocument cmd;
    cmd.append("update", std::move(collection));
    cmd.append("updates", std::move(updates));
    cmd.append("ordered", true);
    return cmd;
}

MongoDocument build_delete_command(std::string collection,
                                   MongoDocument filter,
                                   int32_t limit)
{
    MongoDocument delete_item;
    delete_item.append("q", std::move(filter));
    delete_item.append("limit", limit);

    MongoArray deletes;
    deletes.append(std::move(delete_item));

    MongoDocument cmd;
    cmd.append("delete", std::move(collection));
    cmd.append("deletes", std::move(deletes));
    cmd.append("ordered", true);
    return cmd;
}

} // namespace

MongoConnectAwaitable AsyncMongoClient::connect(MongoConfig config)
{
    try {
        const auto& session = ensure_session();
        return AsyncMongoClientInternals::bind_operation(
            session, AsyncMongoClientInternals::connect(session, std::move(config)));
    } catch (const std::bad_alloc&) {
        return safe_connect_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_connect_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_connect_error_task(detail::make_unknown_mongo_error());
    }
}

MongoConnectAwaitable AsyncMongoClient::connect(std::string_view host,
                                                uint16_t port,
                                                std::string_view database)
{
    try {
        MongoConfig config;
        config.host.assign(host.data(), host.size());
        config.port = port;
        config.database.assign(database.data(), database.size());
        return connect(std::move(config));
    } catch (const std::bad_alloc&) {
        return safe_connect_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_connect_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_connect_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::command(std::string database, MongoDocument command)
{
    try {
        return AsyncMongoClientInternals::bind_operation(m_session, AsyncMongoClientInternals::command(
            m_session, std::move(database), std::move(command)));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoVoidCommandAwaitable AsyncMongoClient::send_more_to_come(std::string database,
                                                              MongoDocument command)
{
    try {
        return AsyncMongoClientInternals::bind_operation(m_session, AsyncMongoClientInternals::send_more_to_come(
            m_session, std::move(database), std::move(command)));
    } catch (const std::bad_alloc&) {
        return safe_void_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_void_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_void_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::recv_reply(bool check_ok)
{
    try {
        return AsyncMongoClientInternals::bind_operation(
            m_session, AsyncMongoClientInternals::recv_reply(m_session, check_ok));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::ping(std::string database)
{
    try {
        MongoDocument ping_doc;
        ping_doc.append("ping", int32_t(1));
        return command(std::move(database), std::move(ping_doc));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::find_one(std::string database,
                                                 std::string collection,
                                                 MongoDocument filter,
                                                 MongoDocument projection)
{
    try {
        MongoFindOptions options;
        options.projection = std::move(projection);
        options.limit = int64_t(1);
        return find(std::move(database), std::move(collection), std::move(filter), std::move(options));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::find(std::string database,
                                             std::string collection,
                                             MongoDocument filter,
                                             MongoFindOptions options)
{
    try {
        if (collection.empty()) {
            return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                      "collection name must not be empty"));
        }
        MongoDocument cmd;
        cmd.append("find", std::move(collection));
        cmd.append("filter", std::move(filter));
        if (!options.projection.empty()) {
            cmd.append("projection", std::move(options.projection));
        }
        if (!options.sort.empty()) {
            cmd.append("sort", std::move(options.sort));
        }
        if (options.limit.has_value()) {
            cmd.append("limit", *options.limit);
        }
        if (options.skip.has_value()) {
            cmd.append("skip", *options.skip);
        }
        if (options.batch_size.has_value()) {
            cmd.append("batchSize", *options.batch_size);
        }
        return command(std::move(database), std::move(cmd));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::insert_one(std::string database,
                                                   std::string collection,
                                                   MongoDocument document)
{
    try {
        if (collection.empty()) {
            return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                      "collection name must not be empty"));
        }
        MongoArray documents;
        documents.append(std::move(document));

        MongoDocument cmd;
        cmd.append("insert", std::move(collection));
        cmd.append("documents", std::move(documents));
        cmd.append("ordered", true);
        return command(std::move(database), std::move(cmd));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::insert_many(std::string database,
                                                    std::string collection,
                                                    std::vector<MongoDocument> documents,
                                                    bool ordered)
{
    try {
        if (collection.empty()) {
            return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                      "collection name must not be empty"));
        }
        if (documents.empty()) {
            return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                      "insert_many requires at least one document"));
        }
        MongoArray array;
        for (auto& doc : documents) {
            array.append(std::move(doc));
        }

        MongoDocument cmd;
        cmd.append("insert", std::move(collection));
        cmd.append("documents", std::move(array));
        cmd.append("ordered", ordered);
        return command(std::move(database), std::move(cmd));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::update_one(std::string database,
                                                   std::string collection,
                                                   MongoDocument filter,
                                                   MongoDocument update,
                                                   bool upsert)
{
    try {
        if (collection.empty()) {
            return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                      "collection name must not be empty"));
        }
        return command(std::move(database),
                       build_update_command(std::move(collection),
                                            std::move(filter),
                                            std::move(update),
                                            false,
                                            upsert));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::update_many(std::string database,
                                                    std::string collection,
                                                    MongoDocument filter,
                                                    MongoDocument update,
                                                    bool upsert)
{
    try {
        if (collection.empty()) {
            return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                      "collection name must not be empty"));
        }
        return command(std::move(database),
                       build_update_command(std::move(collection),
                                            std::move(filter),
                                            std::move(update),
                                            true,
                                            upsert));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::delete_one(std::string database,
                                                   std::string collection,
                                                   MongoDocument filter)
{
    try {
        if (collection.empty()) {
            return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                      "collection name must not be empty"));
        }
        return command(std::move(database),
                       build_delete_command(std::move(collection), std::move(filter), int32_t(1)));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::delete_many(std::string database,
                                                    std::string collection,
                                                    MongoDocument filter)
{
    try {
        if (collection.empty()) {
            return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                      "collection name must not be empty"));
        }
        return command(std::move(database),
                       build_delete_command(std::move(collection), std::move(filter), int32_t(0)));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::get_more(std::string database,
                                                 std::string collection,
                                                 int64_t cursor_id,
                                                 std::optional<int32_t> batch_size)
{
    try {
        if (collection.empty()) {
            return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                      "collection name must not be empty"));
        }
        if (cursor_id <= 0) {
            return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                      "get_more requires a positive cursor id"));
        }
        MongoDocument cmd;
        cmd.append("getMore", cursor_id);
        cmd.append("collection", std::move(collection));
        if (batch_size.has_value()) {
            cmd.append("batchSize", *batch_size);
        }
        return command(std::move(database), std::move(cmd));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoCommandAwaitable AsyncMongoClient::kill_cursors(std::string database,
                                                     std::string collection,
                                                     std::vector<int64_t> cursor_ids)
{
    try {
        if (collection.empty()) {
            return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                      "collection name must not be empty"));
        }
        if (cursor_ids.empty()) {
            return immediate_command_error(MongoError(MongoErrorType::kInvalidParam,
                                                      "kill_cursors requires at least one cursor id"));
        }
        MongoArray cursors;
        for (int64_t id : cursor_ids) {
            cursors.append(id);
        }
        MongoDocument cmd;
        cmd.append("killCursors", std::move(collection));
        cmd.append("cursors", std::move(cursors));
        return command(std::move(database), std::move(cmd));
    } catch (const std::bad_alloc&) {
        return safe_command_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_command_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_command_error_task(detail::make_unknown_mongo_error());
    }
}

MongoPipelineAwaitable AsyncMongoClient::pipeline(std::string database,
                                                  std::span<const MongoDocument> commands)
{
    try {
        if (database.empty()) {
            return make_pipeline_error_task(MongoError(MongoErrorType::kInvalidParam,
                                                       "database name must not be empty"));
        }
        if (commands.empty()) {
            return make_pipeline_error_task(MongoError(MongoErrorType::kInvalidParam,
                                                       "Pipeline commands must not be empty"));
        }
        if (commands.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
            return make_pipeline_error_task(MongoError(MongoErrorType::kInvalidParam,
                                                       "Pipeline commands exceed supported size"));
        }

        std::vector<MongoDocument> owned_commands;
        owned_commands.reserve(commands.size());
        for (const auto& cmd : commands) {
            owned_commands.push_back(cmd.clone());
        }

        return AsyncMongoClientInternals::bind_operation(
            m_session,
            AsyncMongoClientInternals::pipeline(
                m_session, std::move(database), std::move(owned_commands)));
    } catch (const std::bad_alloc&) {
        return safe_pipeline_error_task(detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return safe_pipeline_error_task(detail::make_exception_mongo_error(e));
    } catch (...) {
        return safe_pipeline_error_task(detail::make_unknown_mongo_error());
    }
}

} // namespace galay::mongo
