#ifndef GALAY_POSTGRES_DETAILS_AWAITABLE_INL
#define GALAY_POSTGRES_DETAILS_AWAITABLE_INL

#include "wire_frame_utils.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cctype>
#include <cstring>
#include <limits>
#include <utility>

#if defined(GALAY_SSL_FEATURE_ENABLED)
#include "../../galay-ssl/ssl/ssl_bio_codec.h"
#endif

namespace galay::postgres
{

struct AsyncPostgresClient::TlsState
#if defined(GALAY_SSL_FEATURE_ENABLED)
    : galay::ssl::SslMemoryBioSession
{
};
#else
{
    bool active = false;
    bool peer_closed = false;
    bool has_pending_plaintext = false;
};
#endif

} // namespace galay::postgres

namespace galay::postgres::details
{

namespace detail
{

inline PostgresError protocol_error(std::string_view message)
{
    return wire::make_protocol_error(message);
}

inline PostgresError server_error(protocol::ErrorFields fields,
                                  PostgresErrorType type = PostgresErrorType::kServer)
{
    return wire::make_server_error(std::move(fields), type);
}

inline PostgresError map_io_error(const galay::kernel::IOError& error,
                                  PostgresErrorType fallback)
{
    if (galay::kernel::IOError::contains(error.code(), galay::kernel::kTimeout)) {
        return PostgresError(PostgresErrorType::kTimeout, error.message());
    }
    if (galay::kernel::IOError::contains(error.code(), galay::kernel::kDisconnectError) ||
        galay::kernel::IOError::contains(error.code(), galay::kernel::kClosed)) {
        return PostgresError(PostgresErrorType::kConnectionClosed, error.message());
    }
    if (galay::kernel::IOError::contains(error.code(), galay::kernel::kNotReady) ||
        galay::kernel::IOError::contains(error.code(),
                                         galay::kernel::kNotRunningOnIOScheduler)) {
        return PostgresError(PostgresErrorType::kInternal, error.message());
    }
    return PostgresError(fallback, error.message());
}

inline bool invalidates_connection(const galay::kernel::IOError& error)
{
    return !galay::kernel::IOError::contains(error.code(), galay::kernel::kNotReady) &&
           !galay::kernel::IOError::contains(error.code(),
                                             galay::kernel::kNotRunningOnIOScheduler);
}

inline bool invalidates_connection(const PostgresError& error) noexcept
{
    switch (error.type()) {
    case PostgresErrorType::kConnection:
    case PostgresErrorType::kProtocol:
    case PostgresErrorType::kTimeout:
    case PostgresErrorType::kSend:
    case PostgresErrorType::kRecv:
    case PostgresErrorType::kConnectionClosed:
    case PostgresErrorType::kBufferOverflow:
        return true;
    default:
        return false;
    }
}

inline bool is_syntactically_valid_host(std::string_view host) noexcept
{
    if (host.empty() || host.size() > galay::kernel::DnsResolveAwaitable::kMaxHostBytes) {
        return false;
    }
    if (host.front() == '[') {
        if (host.size() < 3 || host.back() != ']') {
            return false;
        }
        char buf[galay::kernel::DnsResolveAwaitable::kMaxHostBytes + 1]{};
        const std::string_view inner = host.substr(1, host.size() - 2);
        std::memcpy(buf, inner.data(), inner.size());
        in6_addr addr6{};
        return ::inet_pton(AF_INET6, buf, &addr6) == 1;
    }
    if (host.find(':') != std::string_view::npos) {
        char buf[galay::kernel::DnsResolveAwaitable::kMaxHostBytes + 1]{};
        std::memcpy(buf, host.data(), host.size());
        in6_addr addr6{};
        return ::inet_pton(AF_INET6, buf, &addr6) == 1;
    }

    const bool has_trailing_dot = (host.back() == '.');
    const std::string_view effective =
        has_trailing_dot ? host.substr(0, host.size() - 1) : host;
    if (effective.empty()) {
        return false;
    }

    bool all_digits_or_dots = true;
    size_t label_len = 0;
    for (size_t i = 0; i < effective.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(effective[i]);
        if (c == '.') {
            if (label_len == 0 || effective[i - 1] == '-') {
                return false;
            }
            label_len = 0;
            continue;
        }
        const bool is_digit = (c >= '0' && c <= '9');
        const bool is_alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        const bool is_hyphen = (c == '-');
        const bool is_underscore = (c == '_');
        if (!is_digit && !is_alpha && !is_hyphen && !is_underscore) {
            return false;
        }
        if (is_hyphen && label_len == 0) {
            return false;
        }
        if (!is_digit) {
            all_digits_or_dots = false;
        }
        ++label_len;
        if (label_len > 63) {
            return false;
        }
    }
    if (label_len == 0 || effective.back() == '-') {
        return false;
    }
    if (all_digits_or_dots) {
        if (has_trailing_dot) {
            return false;
        }
        char buf[galay::kernel::DnsResolveAwaitable::kMaxHostBytes + 1]{};
        std::memcpy(buf, effective.data(), effective.size());
        in_addr addr4{};
        return ::inet_pton(AF_INET, buf, &addr4) == 1;
    }
    return true;
}

inline bool tag_invalidates_prepared_cache(std::string_view tag) noexcept
{
    auto starts_ci = [](std::string_view text, std::string_view prefix) noexcept {
        if (text.size() < prefix.size()) {
            return false;
        }
        for (size_t i = 0; i < prefix.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(text[i])) !=
                std::tolower(static_cast<unsigned char>(prefix[i]))) {
                return false;
            }
        }
        return text.size() == prefix.size() || text[prefix.size()] == ' ';
    };
    return starts_ci(tag, "DEALLOCATE") || starts_ci(tag, "DISCARD") || starts_ci(tag, "PREPARE");
}

#if defined(GALAY_SSL_FEATURE_ENABLED)
std::expected<void, PostgresError>
decrypt_tls_into(galay::ssl::SslMemoryBioSession& tls,
                 PostgresRingBuffer& ring_buffer)
{
    auto dec = tls.decrypt_into(ring_buffer);
    if (!dec) {
        return std::unexpected(PostgresError(
            PostgresErrorType::kRecv, "PostgreSQL TLS read failed: " + dec.error().message()));
    }
    if (!*dec) {
        return std::unexpected(PostgresError(
            PostgresErrorType::kConnectionClosed, "PostgreSQL TLS peer closed connection"));
    }
    return {};
}

inline std::expected<void, PostgresError>
feed_tls_ciphertext(galay::ssl::SslMemoryBioSession& tls, size_t n)
{
    if (auto fed = tls.feed_ciphertext(n); !fed) {
        return std::unexpected(PostgresError(
            PostgresErrorType::kRecv, "PostgreSQL TLS feed failed: " + fed.error().message()));
    }
    return {};
}
#endif

bool prepare_read_window(AsyncPostgresClient& client,
                         std::array<struct iovec, 2>& iovecs,
                         size_t& count,
                         PostgresError& error)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state(); tls != nullptr && (tls->active || !tls->peer_closed)) {
        if (tls->active) {
            if (tls->peer_closed) {
                error = PostgresError(PostgresErrorType::kConnectionClosed,
                                      "PostgreSQL TLS peer closed connection");
                return false;
            }
            if (client.ring_buffer().writable() == 0) {
                error = PostgresError(PostgresErrorType::kBufferOverflow,
                                      "PostgreSQL TLS response exceeds receive buffer capacity");
                return false;
            }
        }
        iovecs[0].iov_base = tls->rx_cipher.data();
        iovecs[0].iov_len = tls->rx_cipher.size();
        count = 1;
        return true;
    }
#endif
    count = client.ring_buffer().get_write_iovecs(iovecs);
    if (count != 0) {
        return true;
    }
    error = PostgresError(PostgresErrorType::kBufferOverflow,
                          "PostgreSQL response exceeds receive buffer capacity");
    return false;
}

template<typename ParseFn>
std::expected<bool, PostgresError>
parse_and_drain_tls([[maybe_unused]] AsyncPostgresClient& client, ParseFn&& parse_fn)
{
    while (true) {
        auto parsed = parse_fn();
        if (!parsed || *parsed) {
            return parsed;
        }
#if defined(GALAY_SSL_FEATURE_ENABLED)
        if (auto* tls = client.tls_state();
            tls != nullptr && tls->active && tls->has_pending_plaintext &&
            client.ring_buffer().writable() > 0) {
            const size_t before = client.ring_buffer().readable();
            if (auto dec = decrypt_tls_into(*tls, client.ring_buffer()); !dec) {
                return std::unexpected(std::move(dec.error()));
            }
            if (client.ring_buffer().readable() > before) {
                continue;
            }
        }
#endif
        return false;
    }
}

std::expected<void, PostgresError>
consume_read_bytes(AsyncPostgresClient& client, size_t n)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state(); tls != nullptr && tls->active) {
        if (auto fed = feed_tls_ciphertext(*tls, n); !fed) {
            return fed;
        }
        return decrypt_tls_into(*tls, client.ring_buffer());
    }
#endif
    client.ring_buffer().produce(n);
    return {};
}

std::expected<void, PostgresError>
encrypt_outbound([[maybe_unused]] AsyncPostgresClient& client,
                 [[maybe_unused]] std::string& payload)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state(); tls != nullptr && tls->active) {
        if (auto enc = tls->encrypt_with_scratch(payload); !enc) {
            client.set_closed(true);
            return std::unexpected(PostgresError(
                PostgresErrorType::kSend,
                "PostgreSQL TLS write failed: " + enc.error().message()));
        }
    }
#endif
    return {};
}

template<typename SetIoErrFn, typename SetErrFn>
bool try_handle_tls_rx_write(
    [[maybe_unused]] AsyncPostgresClient& client,
    [[maybe_unused]] const std::expected<size_t, galay::kernel::IOError>& result,
    [[maybe_unused]] const char* zero_msg,
    [[maybe_unused]] SetIoErrFn&& set_io_err_fn,
    [[maybe_unused]] SetErrFn&& set_err_fn)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state();
        tls != nullptr && tls->active && tls->has_pending_rx_triggered_tx()) {
        if (!result) {
            set_io_err_fn(result.error(), PostgresErrorType::kSend);
            return true;
        }
        if (*result == 0) {
            set_err_fn(PostgresError(PostgresErrorType::kSend, zero_msg));
            return true;
        }
        tls->advance_rx_triggered_tx(*result);
        return true;
    }
#endif
    return false;
}

inline void append_fields(PostgresResultSet& result,
                          std::vector<protocol::RowDescriptionField> fields)
{
    result.reserve_fields(fields.size());
    for (auto& field : fields) {
        result.add_field(PostgresField(std::move(field.name),
                                       field.table_oid,
                                       field.column_index,
                                       field.type_oid,
                                       field.type_size,
                                       field.type_modifier,
                                       field.format));
    }
}

inline void append_fields(std::vector<PostgresField>& output,
                          std::vector<protocol::RowDescriptionField> fields)
{
    output.reserve(fields.size());
    for (auto& field : fields) {
        output.emplace_back(std::move(field.name),
                            field.table_oid,
                            field.column_index,
                            field.type_oid,
                            field.type_size,
                            field.type_modifier,
                            field.format);
    }
}

void consume_message(AsyncPostgresClient& client,
                     const protocol::MessageView& message) noexcept
{
    wire::consume_wire_message(client.ring_buffer(),
                               client.parse_scratch(),
                               client.m_large_frame_buf,
                               client.m_large_frame_expected,
                               message);
}

std::expected<std::optional<protocol::MessageView>, PostgresError>
peek_message(AsyncPostgresClient& client, std::string& scratch)
{
    return wire::peek_wire_message(client.ring_buffer(),
                                   client.parser(),
                                   client.effective_max_packet_size(),
                                   scratch,
                                   client.m_large_frame_buf,
                                   client.m_large_frame_expected);
}

std::expected<void, PostgresError>
consume_common_message(AsyncPostgresClient& client,
                       const protocol::MessageView& message)
{
    if (message.type == protocol::kMsgParameterStatus) {
        auto status = client.parser().parse_parameter_status(message.payload, message.payload_len);
        if (!status) {
            return std::unexpected(protocol_error("Malformed ParameterStatus"));
        }
        client.set_server_parameter(std::move(status->name), std::move(status->value));
        return {};
    }
    if (message.type == protocol::kMsgBackendKeyData) {
        auto key = client.parser().parse_backend_key_data(message.payload, message.payload_len);
        if (!key) {
            return std::unexpected(protocol_error("Malformed BackendKeyData"));
        }
        client.set_backend_key_data(*key);
        return {};
    }
    if (message.type == protocol::kMsgNotificationResponse) {
        auto notification =
            client.parser().parse_notification_response(message.payload, message.payload_len);
        if (!notification) {
            return std::unexpected(protocol_error("Malformed NotificationResponse"));
        }
        return {};
    }
    return std::unexpected(protocol_error("Unexpected PostgreSQL asynchronous message"));
}

std::expected<void, PostgresError>
drain_buffered_async_messages(AsyncPostgresClient& client)
{
    while (client.ring_buffer().readable() != 0 || client.has_pending_large_frame()) {
        auto message_result = peek_message(client, client.parse_scratch());
        if (!message_result) {
            return std::unexpected(std::move(message_result.error()));
        }
        if (!message_result->has_value()) {
            return {};
        }
        const protocol::MessageView message = **message_result;
        switch (message.type) {
        case protocol::kMsgParameterStatus:
        case protocol::kMsgBackendKeyData:
        case protocol::kMsgNotificationResponse:
            if (auto common = consume_common_message(client, message); !common) {
                return std::unexpected(std::move(common.error()));
            }
            break;
        case protocol::kMsgNoticeResponse:
            if (!client.parser().parse_error_response(message.payload, message.payload_len)) {
                return std::unexpected(protocol_error("Malformed NoticeResponse"));
            }
            break;
        default:
            return std::unexpected(protocol_error(
                "Unexpected unread PostgreSQL message after ReadyForQuery"));
        }
        consume_message(client, message);
    }
    return {};
}

std::expected<void, PostgresError>
apply_data_row(AsyncPostgresClient& client,
               const protocol::MessageView& message,
               PostgresResultSet& result_set,
               const PostgresRowViewCallback* row_view_callback)
{
    if (row_view_callback != nullptr && *row_view_callback) {
        auto& row_view = client.row_view_scratch();
        auto parsed = client.parser().parse_data_row_view_into(
            message.payload, message.payload_len, row_view);
        if (!parsed || (result_set.field_count() != 0 &&
                        row_view.size() != result_set.field_count())) {
            return std::unexpected(protocol_error("Malformed DataRow"));
        }
        try {
            (*row_view_callback)(std::span<const std::optional<std::string_view>>(row_view));
        } catch (...) {
            client.set_closed(true);
            try {
                return std::unexpected(PostgresError(
                    PostgresErrorType::kInternal,
                    "PostgreSQL row view callback threw an exception"));
            } catch (...) {
                return std::unexpected(PostgresError(PostgresErrorType::kInternal));
            }
        }
        return {};
    }
    auto parsed = client.parser().parse_data_row_into_result(
        message.payload, message.payload_len, result_set);
    if (!parsed) {
        return std::unexpected(protocol_error("Malformed DataRow"));
    }
    return {};
}

std::expected<void, PostgresError>
apply_command_complete(AsyncPostgresClient& client,
                       const protocol::MessageView& message,
                       PostgresResultSet& result_set)
{
    auto complete = client.parser().parse_command_complete(message.payload, message.payload_len);
    if (!complete) {
        return std::unexpected(protocol_error("Malformed CommandComplete"));
    }
    if (tag_invalidates_prepared_cache(complete->tag)) {
        client.clear_prepared_fields();
    }
    result_set.set_command_tag(std::move(complete->tag));
    result_set.set_affected_rows(complete->affected_rows);
    return {};
}

std::expected<void, PostgresError>
capture_error_response(AsyncPostgresClient& client,
                       const protocol::MessageView& message,
                       std::optional<PostgresError>& error_slot,
                       PostgresErrorType error_type)
{
    auto fields = client.parser().parse_error_response(message.payload, message.payload_len);
    if (!fields) {
        return std::unexpected(protocol_error("Malformed ErrorResponse"));
    }
    if (!error_slot.has_value()) {
        error_slot = server_error(std::move(*fields), error_type);
    }
    return {};
}

std::expected<void, PostgresError>
consume_ready_for_query(AsyncPostgresClient& client,
                        const protocol::MessageView& message)
{
    auto ready = client.parser().parse_ready_for_query(message.payload, message.payload_len);
    if (!ready) {
        return std::unexpected(protocol_error("Malformed ReadyForQuery"));
    }
    consume_message(client, message);
    client.set_transaction_status(ready->transaction_status);
    return {};
}

template<typename ResultOptT, typename MarkDoneFn>
std::expected<bool, PostgresError>
parse_single_result_stream(AsyncPostgresClient& client,
                           PostgresResultSet& result_set,
                           const PostgresRowViewCallback& row_view_callback,
                           std::optional<PostgresError>& pending_error,
                           ResultOptT& result_out,
                           bool is_extended,
                           bool& command_completed,
                           bool is_commit,
                           bool was_failed_tx,
                           std::string_view prepared_stmt_name,
                           MarkDoneFn&& mark_done)
{
    while (true) {
        auto message_result = peek_message(client, client.parse_scratch());
        if (!message_result) {
            return std::unexpected(message_result.error());
        }
        if (!message_result->has_value()) {
            return false;
        }
        const protocol::MessageView message = **message_result;

        switch (message.type) {
        case protocol::kMsgBindComplete:
            if (!is_extended) {
                return std::unexpected(protocol_error(
                    "Unexpected PostgreSQL simple-query response message"));
            }
            if (!client.parser().parse_bind_complete(message.payload, message.payload_len)) {
                return std::unexpected(protocol_error("Malformed BindComplete"));
            }
            break;
        case protocol::kMsgRowDescription: {
            if (command_completed) {
                result_set.clear_for_next_result();
                command_completed = false;
            }
            auto fields = client.parser().parse_row_description(message.payload, message.payload_len);
            if (!fields) {
                return std::unexpected(protocol_error("Malformed RowDescription"));
            }
            if (result_set.field_count() != 0) {
                result_set.clear_for_next_result();
            }
            append_fields(result_set, std::move(*fields));
            break;
        }
        case protocol::kMsgDataRow:
            if (command_completed) {
                result_set.clear_for_next_result();
                command_completed = false;
            }
            if (auto r = apply_data_row(client, message, result_set, &row_view_callback); !r) {
                return std::unexpected(std::move(r.error()));
            }
            break;
        case protocol::kMsgCommandComplete:
            if (command_completed) {
                result_set.clear_for_next_result();
            }
            if (auto r = apply_command_complete(client, message, result_set); !r) {
                return std::unexpected(std::move(r.error()));
            }
            command_completed = true;
            break;
        case protocol::kMsgEmptyQueryResponse:
            if (is_extended) {
                return std::unexpected(protocol_error(
                    "Unexpected PostgreSQL execute response message"));
            }
            if (message.payload_len != 0) {
                return std::unexpected(protocol_error("Malformed EmptyQueryResponse"));
            }
            if (command_completed) {
                result_set.clear_for_next_result();
            }
            command_completed = true;
            break;
        case protocol::kMsgNoData:
            if (!is_extended) {
                return std::unexpected(protocol_error(
                    "Unexpected PostgreSQL simple-query response message"));
            }
            if (!client.parser().parse_no_data(message.payload, message.payload_len)) {
                return std::unexpected(protocol_error("Malformed NoData"));
            }
            break;
        case protocol::kMsgPortalSuspended:
            if (!is_extended) {
                return std::unexpected(protocol_error(
                    "Unexpected PostgreSQL simple-query response message"));
            }
            if (!client.parser().parse_portal_suspended(message.payload, message.payload_len)) {
                return std::unexpected(protocol_error("Malformed PortalSuspended"));
            }
            break;
        case protocol::kMsgNoticeResponse:
            break;
        case protocol::kMsgParameterStatus:
        case protocol::kMsgBackendKeyData:
        case protocol::kMsgNotificationResponse:
            if (auto common = consume_common_message(client, message); !common) {
                return std::unexpected(common.error());
            }
            break;
        case protocol::kMsgErrorResponse:
            if (!prepared_stmt_name.empty()) {
                client.erase_prepared_fields(prepared_stmt_name);
            }
            if (auto r = capture_error_response(
                    client, message, pending_error,
                    is_extended ? PostgresErrorType::kPreparedStmt : PostgresErrorType::kServer);
                !r) {
                return std::unexpected(std::move(r.error()));
            }
            break;
        case protocol::kMsgReadyForQuery:
            if (auto r = consume_ready_for_query(client, message); !r) {
                return std::unexpected(std::move(r.error()));
            }
            if (auto drained = drain_buffered_async_messages(client); !drained) {
                return std::unexpected(std::move(drained.error()));
            }
            mark_done();
            if (pending_error.has_value()) {
                result_out = std::unexpected(std::move(*pending_error));
            } else if (is_commit &&
                       (was_failed_tx || result_set.command_tag() == "ROLLBACK")) {
                result_out = std::unexpected(PostgresError(
                    PostgresErrorType::kTransaction,
                    "25P02",
                    "ERROR",
                    "Transaction was implicitly rolled back on COMMIT"));
            } else {
                result_out = std::optional<PostgresResultSet>(std::move(result_set));
            }
            return true;
        default:
            return std::unexpected(protocol_error(
                is_extended ? "Unexpected PostgreSQL execute response message"
                            : "Unexpected PostgreSQL simple-query response message"));
        }
        consume_message(client, message);
    }
}

template<typename ResultT, typename StateT, typename ParseFn, typename PrepFn, typename SetErrFn>
galay::kernel::MachineAction<ResultT>
advance_tls_receive_phase(StateT& state,
                          ParseFn&& parse_fn,
                          PrepFn&& prep_fn,
                          SetErrFn&& set_err_fn)
{
    using Action = galay::kernel::MachineAction<ResultT>;
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = state.client->tls_state();
        tls != nullptr && tls->active && tls->has_pending_rx_triggered_tx()) {
        const auto pending = tls->pending_rx_triggered_tx();
        return Action::wait_write(pending.data(), pending.size());
    }
#endif
    auto parsed = parse_and_drain_tls(*state.client, std::forward<ParseFn>(parse_fn));
    if (!parsed) {
        set_err_fn(std::move(parsed.error()));
        return Action::complete(std::move(*state.result));
    }
    if (*parsed) {
        return Action::continue_();
    }
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = state.client->tls_state(); tls != nullptr && tls->active) {
        auto pending = tls->drain_rx_triggered_tx();
        if (!pending) {
            state.client->set_closed(true);
            set_err_fn(PostgresError(
                PostgresErrorType::kSend,
                "PostgreSQL TLS write failed: " + pending.error().message()));
            return Action::complete(std::move(*state.result));
        }
        if (!pending->empty()) {
            return Action::wait_write(pending->data(), pending->size());
        }
    }
#endif
    if (!prep_fn()) {
        return Action::complete(std::move(*state.result));
    }
    return Action::wait_readv(state.read_iovecs.data(), state.read_iov_count);
}

template<typename ResultT, typename StateT, typename PhaseT, typename ParseFn, typename PrepFn, typename SetErrFn, typename DoneFn>
galay::kernel::MachineAction<ResultT>
advance_command_machine(StateT& state,
                        std::string& outbound,
                        bool has_io_scheduler,
                        PhaseT invalid_phase,
                        PhaseT send_phase,
                        PhaseT recv_phase,
                        PhaseT done_phase,
                        const char* invalid_msg,
                        const char* unknown_msg,
                        ParseFn&& parse_fn,
                        PrepFn&& prep_fn,
                        SetErrFn&& set_err_fn,
                        DoneFn&& done_fn)
{
    using Action = galay::kernel::MachineAction<ResultT>;
    if (state.result.has_value()) {
        return Action::complete(std::move(*state.result));
    }
    if (!has_io_scheduler) {
        return Action::fail(galay::kernel::IOError(galay::kernel::kNotRunningOnIOScheduler, 0));
    }
    if (state.phase == invalid_phase) {
        set_err_fn(PostgresError(PostgresErrorType::kInternal, invalid_msg));
        return Action::complete(std::move(*state.result));
    }
    if (state.phase == send_phase) {
        if (!state.outbound_ready) {
            if (state.client->is_slow_connect_in_flight()) {
                set_err_fn(PostgresError(
                    PostgresErrorType::kInternal,
                    galay::kernel::IOError(galay::kernel::kNotReady, 0).message()));
                return Action::complete(std::move(*state.result));
            }
            if (state.client->is_closed()) {
                set_err_fn(PostgresError(PostgresErrorType::kConnectionClosed,
                                         "PostgreSQL connection is closed"));
                return Action::complete(std::move(*state.result));
            }
            if (state.client->ring_buffer().readable() != 0 ||
                state.client->has_pending_large_frame()) {
                if (auto drained = drain_buffered_async_messages(*state.client); !drained) {
                    state.client->set_closed(true);
                    set_err_fn(std::move(drained.error()));
                    return Action::complete(std::move(*state.result));
                }
                if (state.client->ring_buffer().readable() != 0 ||
                    state.client->has_pending_large_frame()) {
                    state.client->set_closed(true);
                    set_err_fn(PostgresError(PostgresErrorType::kProtocol,
                                             "Unread PostgreSQL bytes remain on connection before command"));
                    return Action::complete(std::move(*state.result));
                }
            }
            if constexpr (requires { state.is_commit; state.was_failed_tx; }) {
                if (state.is_commit) {
                    state.was_failed_tx = (state.client->transaction_status() == 'E');
                }
            }
            if (auto enc = encrypt_outbound(*state.client, outbound); !enc) {
                state.client->set_closed(true);
                set_err_fn(std::move(enc.error()));
                return Action::complete(std::move(*state.result));
            }
            state.outbound_ready = true;
        }
        if (state.sent >= outbound.size()) {
            state.phase = recv_phase;
            return Action::continue_();
        }
        return Action::wait_write(outbound.data() + state.sent, outbound.size() - state.sent);
    }
    if (state.phase == recv_phase) {
        return advance_tls_receive_phase<ResultT>(
            state,
            std::forward<ParseFn>(parse_fn),
            std::forward<PrepFn>(prep_fn),
            std::forward<SetErrFn>(set_err_fn));
    }
    if (state.phase == done_phase) {
        done_fn();
        return Action::complete(std::move(*state.result));
    }
    set_err_fn(PostgresError(PostgresErrorType::kInternal, unknown_msg));
    return Action::complete(std::move(*state.result));
}

template<typename StateT, typename SetIoErrFn, typename SetErrFn>
void handle_command_read(std::expected<size_t, galay::kernel::IOError> result,
                         StateT& state,
                         const char* closed_msg,
                         SetIoErrFn&& set_io_err_fn,
                         SetErrFn&& set_err_fn)
{
    if (state.result.has_value()) {
        return;
    }
    if (!result) {
        set_io_err_fn(result.error(), PostgresErrorType::kRecv);
        return;
    }
    if (*result == 0) {
        state.client->set_closed(true);
        set_err_fn(PostgresError(PostgresErrorType::kConnectionClosed, closed_msg));
        return;
    }
    if (auto consumed = consume_read_bytes(*state.client, *result); !consumed) {
        set_err_fn(std::move(consumed.error()));
    }
}

template<typename StateT, typename SetIoErrFn, typename SetErrFn>
void handle_command_write(std::expected<size_t, galay::kernel::IOError> result,
                          StateT& state,
                          const char* zero_msg,
                          SetIoErrFn&& set_io_err_fn,
                          SetErrFn&& set_err_fn)
{
    if (state.result.has_value()) {
        return;
    }
    if (try_handle_tls_rx_write(*state.client, result, zero_msg, set_io_err_fn, set_err_fn)) {
        return;
    }
    if (!result) {
        set_io_err_fn(result.error(), PostgresErrorType::kSend);
        return;
    }
    if (*result == 0) {
        set_err_fn(PostgresError(PostgresErrorType::kSend, zero_msg));
        return;
    }
    state.sent += *result;
}

template<typename StateT, typename PhaseT>
void set_machine_error(StateT& state, PostgresError error, PhaseT invalid_phase) noexcept
{
    if (invalidates_connection(error)) {
        state.client->set_closed(true);
    }
    state.result = std::unexpected(std::move(error));
    state.phase = invalid_phase;
}

template<typename StateT, typename SetErrFn>
void set_machine_io_error(StateT& state,
                          const galay::kernel::IOError& error,
                          PostgresErrorType fallback,
                          SetErrFn&& set_err_fn) noexcept
{
    if (invalidates_connection(error)) {
        state.client->set_closed(true);
    }
    try {
        set_err_fn(map_io_error(error, fallback));
    } catch (...) {
        set_err_fn(PostgresError(PostgresErrorType::kInternal));
    }
}

template<typename StateT, typename SetErrFn>
bool prepare_machine_read_window(StateT& state, SetErrFn&& set_err_fn)
{
    PostgresError error(PostgresErrorType::kInternal);
    if (!prepare_read_window(*state.client, state.read_iovecs, state.read_iov_count, error)) {
        set_err_fn(std::move(error));
        return false;
    }
    return true;
}

} // namespace detail

// ======================== PostgresConnectAwaitable ========================

PostgresConnectAwaitable::PostgresConnectAwaitable(
    AsyncPostgresClient& client,
    PostgresConfig config)
    : m_cfg_timeout(config.connect_timeout_ms > 0
                        ? std::chrono::milliseconds(config.connect_timeout_ms)
                        : std::chrono::milliseconds(-1))
{
    SharedState init_state(client, std::move(config));
    if (init_state.phase != Phase::Invalid && !client.has_in_flight_io()) {
        try {
            client.clear_tls();
            client.set_closed(true);
            if (client.m_ring_buffer.capacity() < protocol::kMessageHeaderSize) {
                const size_t target_size = client.m_config.buffer_size == 0
                    ? size_t{16384}
                    : std::max(client.m_config.buffer_size, protocol::kMessageHeaderSize);
                client.m_ring_buffer = PostgresRingBuffer(target_size);
            }
            client.ensure_socket_for_ip_type(
                init_state.host_resolved
                    ? (init_state.host.is_ipv6()
                           ? galay::kernel::IPType::IPV6
                           : galay::kernel::IPType::IPV4)
                    : client.m_socket_ip_type,
                false);
        } catch (...) {
            init_state.outgoing.clear();
            init_state.result = std::unexpected(PostgresError(PostgresErrorType::kInternal));
            init_state.phase = Phase::Invalid;
        }
    }
    if (init_state.host_resolved || init_state.phase == Phase::Invalid ||
        client.has_in_flight_io()) {
        m_inner.emplace(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                            client.socket().controller(),
                            Machine(std::move(init_state)))
                            .build());
    } else {
        m_pending_state.emplace(std::move(init_state));
    }
}

PostgresConnectAwaitable::PostgresConnectAwaitable(
    AsyncPostgresClient& client,
    PostgresErrorType error_type,
    ErrorTag)
    : m_cfg_timeout(std::chrono::milliseconds(-1))
{
    m_inner.emplace(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                        client.socket().controller(),
                        Machine(SharedState(client, error_type, ErrorTag{})))
                        .build());
}

PostgresConnectAwaitable::PostgresConnectAwaitable(
    AsyncPostgresClient& client,
    PostgresConfig config,
    const galay::kernel::Host& pre_resolved,
    PreResolvedTag)
    : m_cfg_timeout(std::chrono::milliseconds(-1))
{
    SharedState init_state(client, std::move(config));
    if (init_state.phase != Phase::Invalid) {
        init_state.host = pre_resolved;
        init_state.host_resolved = true;
        init_state.result.reset();
        init_state.phase = Phase::Connect;
        if (!client.has_in_flight_io()) {
            client.ensure_socket_for_ip_type(
                pre_resolved.is_ipv6()
                    ? galay::kernel::IPType::IPV6
                    : galay::kernel::IPType::IPV4,
                false);
        }
    }
    m_inner.emplace(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                        client.socket().controller(),
                        Machine(std::move(init_state)))
                        .build());
}

PostgresConnectAwaitable::PostgresConnectAwaitable(
    PostgresConnectAwaitable&& other) noexcept
    : m_inner(std::move(other.m_inner))
    , m_pending_state(std::move(other.m_pending_state))
    , m_slow_bridge(std::move(other.m_slow_bridge))
    , m_slow_target_client(std::exchange(other.m_slow_target_client, nullptr))
    , m_bound_timeout_timer(std::move(other.m_bound_timeout_timer))
    , m_explicit_timeout(std::exchange(other.m_explicit_timeout, std::nullopt))
    , m_cfg_timeout(std::move(other.m_cfg_timeout))
    , m_timed_out(std::exchange(other.m_timed_out, false))
{
}

PostgresConnectAwaitable&
PostgresConnectAwaitable::operator=(PostgresConnectAwaitable&& other) noexcept
{
    if (this != &other) {
        cancel_slow_bridge();
        m_inner = std::move(other.m_inner);
        m_pending_state = std::move(other.m_pending_state);
        m_slow_bridge = std::move(other.m_slow_bridge);
        m_slow_target_client = std::exchange(other.m_slow_target_client, nullptr);
        m_bound_timeout_timer = std::move(other.m_bound_timeout_timer);
        m_explicit_timeout = std::exchange(other.m_explicit_timeout, std::nullopt);
        m_cfg_timeout = std::move(other.m_cfg_timeout);
        m_timed_out = std::exchange(other.m_timed_out, false);
    }
    return *this;
}

PostgresConnectAwaitable::~PostgresConnectAwaitable() noexcept
{
    m_bound_timeout_timer.reset();
    cancel_slow_bridge();
}

void PostgresConnectAwaitable::release_slow_target_client() noexcept
{
    if (auto* target = std::exchange(m_slow_target_client, nullptr); target != nullptr) {
        target->m_slow_connect_in_flight.store(false, std::memory_order_release);
    }
}

void PostgresConnectAwaitable::cancel_slow_bridge() noexcept
{
    release_slow_target_client();
    SlowDnsBridge::cancel(m_slow_bridge);
}

bool PostgresConnectAwaitable::is_invalid() const
{
    if (m_inner.has_value()) {
        return m_inner->machine().is_invalid();
    }
    if (m_pending_state.has_value()) {
        return m_pending_state->phase == Phase::Invalid;
    }
    return true;
}

bool PostgresConnectAwaitable::await_ready()
{
    if (m_timed_out) {
        return true;
    }
    if (m_inner.has_value()) {
        return m_inner->await_ready();
    }
    if (m_pending_state.has_value()) {
        return m_pending_state->result.has_value();
    }
    return true;
}

PostgresConnectAwaitable::Result
PostgresConnectAwaitable::await_resume()
{
    m_bound_timeout_timer.reset();
    if (m_timed_out) {
        cancel_slow_bridge();
        if (m_inner.has_value()) {
            m_cfg_timeout.finish_before_resume(*m_inner);
        }
        return std::unexpected(
            PostgresError(PostgresErrorType::kTimeout, "PostgreSQL connect timed out"));
    }
    if (m_inner.has_value()) {
        m_cfg_timeout.finish_before_resume(*m_inner);
        return m_inner->await_resume();
    }
    if (m_slow_bridge != nullptr) {
        AsyncPostgresClient* target = std::exchange(m_slow_target_client, nullptr);
        if (target != nullptr) {
            target->m_slow_connect_in_flight.store(false, std::memory_order_release);
        }
        return SlowDnsBridge::consume_on_resume(
            m_slow_bridge,
            target,
            Result(std::unexpected(
                PostgresError(PostgresErrorType::kConnection, "Async DNS connect incomplete"))));
    }
    if (m_pending_state.has_value() && m_pending_state->result.has_value()) {
        return std::move(*m_pending_state->result);
    }
    return std::unexpected(
        PostgresError(PostgresErrorType::kInternal, "Connect awaitable in invalid state"));
}

void PostgresConnectAwaitable::mark_timeout()
{
    m_timed_out = true;
    m_bound_timeout_timer.reset();
    cancel_slow_bridge();
    if (m_inner.has_value()) {
        m_inner->mark_timeout();
    }
}

bool PostgresConnectAwaitable::owns_io_registration() noexcept
{
    if (m_inner.has_value()) {
        return galay::kernel::detail::awaitable_still_owns_io_registration(*m_inner);
    }
    if (m_slow_bridge != nullptr) {
        return m_slow_bridge->is_pending();
    }
    return false;
}

galay::kernel::IOController*
PostgresConnectAwaitable::io_registration_controller() noexcept
{
    if (m_inner.has_value()) {
        return galay::kernel::detail::io_registration_controller(*m_inner);
    }
    return nullptr;
}

uint8_t PostgresConnectAwaitable::owned_io_slot_mask() noexcept
{
    if (m_inner.has_value()) {
        return galay::kernel::detail::owned_io_slot_mask(*m_inner);
    }
    return 0;
}

void PostgresConnectAwaitable::bind_timeout_timer(
    const galay::kernel::TimeoutTimer::ptr& timer) noexcept
{
    m_cfg_timeout.disable();
    m_bound_timeout_timer = timer;
    if (m_inner.has_value()) {
        m_inner->bind_timeout_timer(timer.get());
    }
}

void PostgresConnectAwaitable::cancel_bound_timeout_timer() noexcept
{
    m_bound_timeout_timer.reset();
    if (m_inner.has_value()) {
        m_inner->cancel_bound_timeout_timer();
    }
}

PostgresConnectAwaitable::SharedState::SharedState(
    AsyncPostgresClient& client_in,
    PostgresConfig config_in)
    : client(&client_in)
    , config(std::move(config_in))
{
    try {
        if (!detail::is_syntactically_valid_host(config.host) ||
            config.username.empty() ||
            config.port == 0) {
            result = std::unexpected(PostgresError(
                PostgresErrorType::kInvalidParam,
                "PostgreSQL async connect requires a valid host, username, and port"));
            phase = Phase::Invalid;
            return;
        }
        outgoing = client->encoder().encode_startup_message(config);
        if (outgoing.empty()) {
            result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                                   "Invalid PostgreSQL startup parameters"));
            phase = Phase::Invalid;
            return;
        }
        if (config.ssl_mode != PostgresSslMode::kDisable) {
            outgoing = client->encoder().encode_ssl_request();
            if (outgoing.empty()) {
                result = std::unexpected(PostgresError(
                    PostgresErrorType::kInternal,
                    "Failed to encode PostgreSQL SSLRequest"));
                phase = Phase::Invalid;
                return;
            }
        }

        std::expected<galay::kernel::Host, galay::kernel::IOError> fast_host{
            std::unexpected(galay::kernel::IOError(galay::kernel::kNotReady, 0))};
        if (galay::kernel::detail::try_resolve_host_fast(
                config.host, config.port, galay::kernel::IPType::AUTO, fast_host)) {
            if (!fast_host || !fast_host->valid()) {
                result = std::unexpected(PostgresError(
                    PostgresErrorType::kInvalidParam,
                    "Invalid PostgreSQL host address: " + config.host));
                phase = Phase::Invalid;
                return;
            }
            host = *fast_host;
            host_resolved = true;
        }
    } catch (...) {
        outgoing.clear();
        result = std::unexpected(PostgresError(PostgresErrorType::kInternal));
        phase = Phase::Invalid;
    }
}

PostgresConnectAwaitable::SharedState::SharedState(
    AsyncPostgresClient& client_in,
    PostgresErrorType error_type,
    ErrorTag) noexcept
    : client(&client_in)
    , result(std::unexpected(PostgresError(error_type)))
    , phase(Phase::Invalid)
{
}

PostgresConnectAwaitable::SharedState::SharedState(SharedState&& other) noexcept
    : client(std::exchange(other.client, nullptr))
    , config(std::move(other.config))
    , host(std::move(other.host))
    , scram(std::move(other.scram))
    , outgoing(std::move(other.outgoing))
    , client_nonce(std::move(other.client_nonce))
    , read_iovecs(other.read_iovecs)
    , result(std::move(other.result))
    , sent(other.sent)
    , read_iov_count(other.read_iov_count)
    , phase(other.phase)
    , auth_stage(other.auth_stage)
    , ssl_reply_byte(other.ssl_reply_byte)
    , host_resolved(other.host_resolved)
    , started(std::exchange(other.started, false))
    , authentication_ok(other.authentication_ok)
    , server_signature_verified(other.server_signature_verified)
{
}

PostgresConnectAwaitable::SharedState&
PostgresConnectAwaitable::SharedState::operator=(SharedState&& other) noexcept
{
    if (this != &other) {
        if (client != nullptr && started && phase != Phase::Done) {
            client->set_closed(true);
        }
        client = std::exchange(other.client, nullptr);
        config = std::move(other.config);
        host = std::move(other.host);
        scram = std::move(other.scram);
        outgoing = std::move(other.outgoing);
        client_nonce = std::move(other.client_nonce);
        read_iovecs = other.read_iovecs;
        result = std::move(other.result);
        sent = other.sent;
        read_iov_count = other.read_iov_count;
        phase = other.phase;
        auth_stage = other.auth_stage;
        ssl_reply_byte = other.ssl_reply_byte;
        host_resolved = other.host_resolved;
        started = std::exchange(other.started, false);
        authentication_ok = other.authentication_ok;
        server_signature_verified = other.server_signature_verified;
    }
    return *this;
}

PostgresConnectAwaitable::SharedState::~SharedState() noexcept
{
    if (client != nullptr && started && phase != Phase::Done) {
        client->set_closed(true);
    }
}

PostgresConnectAwaitable::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

void PostgresConnectAwaitable::Machine::set_error(PostgresError error) noexcept
{
    m_state.client->set_closed(true);
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

void PostgresConnectAwaitable::Machine::set_io_error(
    const galay::kernel::IOError& error,
    PostgresErrorType fallback) noexcept
{
    try {
        PostgresError mapped = detail::map_io_error(error, fallback);
        if (detail::invalidates_connection(error)) {
            set_error(std::move(mapped));
            return;
        }
        m_state.result = std::unexpected(std::move(mapped));
        m_state.phase = Phase::Invalid;
    } catch (...) {
        if (detail::invalidates_connection(error)) {
            set_error(PostgresError(PostgresErrorType::kInternal));
            return;
        }
        m_state.result = std::unexpected(PostgresError(PostgresErrorType::kInternal));
        m_state.phase = Phase::Invalid;
    }
}

void PostgresConnectAwaitable::Machine::complete_success() noexcept
{
    m_state.client->set_closed(false);
    m_state.phase = Phase::Done;
    m_state.result = std::optional<bool>(true);
}

bool PostgresConnectAwaitable::Machine::prepare_read_window()
{
    PostgresError error(PostgresErrorType::kInternal);
    if (!detail::prepare_read_window(
            *m_state.client, m_state.read_iovecs, m_state.read_iov_count, error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

std::expected<bool, PostgresError>
PostgresConnectAwaitable::Machine::parse_from_ring_buffer()
{
    auto send_auth_packet = [this](std::string packet,
                                   AuthStage next_stage,
                                   const char* empty_err) -> std::expected<bool, PostgresError> {
        if (empty_err != nullptr && packet.empty()) {
            return std::unexpected(PostgresError(PostgresErrorType::kAuth, empty_err));
        }
        if (auto enc = detail::encrypt_outbound(*m_state.client, packet); !enc) {
            return std::unexpected(std::move(enc.error()));
        }
        m_state.outgoing = std::move(packet);
        m_state.sent = 0;
        m_state.auth_stage = next_stage;
        m_state.phase = Phase::AuthWrite;
        return true;
    };

    while (true) {
        auto message_result = detail::peek_message(*m_state.client, m_state.client->parse_scratch());
        if (!message_result) {
            return std::unexpected(message_result.error());
        }
        if (!message_result->has_value()) {
            return false;
        }

        const protocol::MessageView message = **message_result;
        if (message.type == protocol::kMsgAuthentication) {
            auto authentication = m_state.client->parser().parse_authentication_request(
                message.payload, message.payload_len);
            if (!authentication) {
                return std::unexpected(detail::protocol_error(
                    "Malformed PostgreSQL AuthenticationRequest"));
            }
            detail::consume_message(*m_state.client, message);

            switch (authentication->kind) {
            case protocol::AuthRequestKind::Ok:
                if (m_state.auth_stage != AuthStage::AwaitAuthRequest &&
                    m_state.auth_stage != AuthStage::AwaitAuthOk) {
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Unexpected PostgreSQL AuthenticationOk stage"));
                }
                m_state.authentication_ok = true;
                m_state.auth_stage = AuthStage::AwaitReadyForQuery;
                continue;
            case protocol::AuthRequestKind::Sasl: {
                if (m_state.auth_stage != AuthStage::AwaitAuthRequest ||
                    std::find(authentication->mechanisms.begin(),
                              authentication->mechanisms.end(),
                              "SCRAM-SHA-256") == authentication->mechanisms.end()) {
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Server did not offer SCRAM-SHA-256 at the expected stage"));
                }
                auto nonce = protocol::ScramSha256::generate_nonce();
                if (!nonce) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth, nonce.error()));
                }
                m_state.client_nonce = std::move(*nonce);
                auto first = m_state.scram.client_first_message({}, m_state.client_nonce);
                if (!first) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth, first.error()));
                }
                return send_auth_packet(
                    m_state.client->encoder().encode_sasl_initial_response("SCRAM-SHA-256", *first),
                    AuthStage::SendSASLInitial,
                    "Failed to encode PostgreSQL SCRAM initial response");
            }
            case protocol::AuthRequestKind::SaslContinue: {
                if (m_state.auth_stage != AuthStage::AwaitSASLContinue) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth,
                                                         "Unexpected SCRAM continuation"));
                }
                if (auto parsed = m_state.scram.parse_server_first(authentication->data); !parsed) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth, parsed.error()));
                }
                auto final_message = m_state.scram.client_final_message(m_state.config.password);
                if (!final_message) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth, final_message.error()));
                }
                return send_auth_packet(
                    m_state.client->encoder().encode_sasl_response(*final_message),
                    AuthStage::SendSASLFinal,
                    "Failed to encode PostgreSQL SCRAM final response");
            }
            case protocol::AuthRequestKind::SaslFinal: {
                if (m_state.auth_stage != AuthStage::AwaitSASLFinal) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth,
                                                         "Unexpected SCRAM final response"));
                }
                if (auto verified = m_state.scram.verify_server_final(authentication->data); !verified) {
                    return std::unexpected(PostgresError(PostgresErrorType::kAuth, verified.error()));
                }
                m_state.server_signature_verified = true;
                m_state.auth_stage = AuthStage::AwaitAuthOk;
                continue;
            }
            case protocol::AuthRequestKind::Md5Password: {
                if (m_state.auth_stage != AuthStage::AwaitAuthRequest) {
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Unexpected MD5 authentication request stage"));
                }
                if (authentication->data.size() != 4) {
                    return std::unexpected(detail::protocol_error(
                        "Malformed PostgreSQL MD5 authentication salt"));
                }
                std::array<uint8_t, 4> salt{};
                std::memcpy(salt.data(), authentication->data.data(), salt.size());
                return send_auth_packet(
                    m_state.client->encoder().encode_password_message(
                        protocol::md5_password(m_state.config.username, m_state.config.password, salt)),
                    AuthStage::AwaitAuthOk,
                    "Failed to encode PostgreSQL MD5 password message");
            }
            case protocol::AuthRequestKind::CleartextPassword:
                if (m_state.auth_stage != AuthStage::AwaitAuthRequest) {
                    return std::unexpected(PostgresError(
                        PostgresErrorType::kAuth,
                        "Unexpected cleartext password authentication stage"));
                }
                return send_auth_packet(
                    m_state.client->encoder().encode_password_message(m_state.config.password),
                    AuthStage::AwaitAuthOk,
                    "Failed to encode PostgreSQL password message");
            default:
                return std::unexpected(PostgresError(
                    PostgresErrorType::kAuth,
                    "Unsupported PostgreSQL authentication method"));
            }
        }

        if (message.type == protocol::kMsgParameterStatus ||
            message.type == protocol::kMsgBackendKeyData ||
            message.type == protocol::kMsgNotificationResponse) {
            if (auto common = detail::consume_common_message(*m_state.client, message); !common) {
                return std::unexpected(common.error());
            }
            detail::consume_message(*m_state.client, message);
            continue;
        }
        if (message.type == protocol::kMsgNoticeResponse) {
            detail::consume_message(*m_state.client, message);
            continue;
        }
        if (message.type == protocol::kMsgErrorResponse) {
            auto fields = m_state.client->parser().parse_error_response(
                message.payload, message.payload_len);
            detail::consume_message(*m_state.client, message);
            if (!fields) {
                return std::unexpected(detail::protocol_error("Malformed ErrorResponse"));
            }
            return std::unexpected(detail::server_error(std::move(*fields), PostgresErrorType::kAuth));
        }
        if (message.type == protocol::kMsgReadyForQuery) {
            if (auto r = detail::consume_ready_for_query(*m_state.client, message); !r) {
                return std::unexpected(std::move(r.error()));
            }
            if (!m_state.authentication_ok ||
                (!m_state.client_nonce.empty() && !m_state.server_signature_verified)) {
                return std::unexpected(PostgresError(
                    PostgresErrorType::kAuth,
                    "Authentication did not complete before ReadyForQuery"));
            }
            if (auto drained = detail::drain_buffered_async_messages(*m_state.client); !drained) {
                return std::unexpected(std::move(drained.error()));
            }
            m_state.phase = Phase::StartupComplete;
            return true;
        }
        return std::unexpected(detail::protocol_error("Unexpected PostgreSQL message during startup"));
    }
}

galay::kernel::MachineAction<PostgresConnectAwaitable::Result>
PostgresConnectAwaitable::Machine::advance()
{
    using Action = galay::kernel::MachineAction<result_type>;
    try {
    if (m_state.result.has_value()) {
        return Action::complete(std::move(*m_state.result));
    }
    if (!m_has_io_scheduler) {
        return Action::fail(galay::kernel::IOError(galay::kernel::kNotRunningOnIOScheduler, 0));
    }

    switch (m_state.phase) {
    case Phase::Invalid:
        set_error(PostgresError(PostgresErrorType::kInternal,
                                "PostgreSQL connect machine entered invalid state"));
        return Action::complete(std::move(*m_state.result));
    case Phase::Connect: {
        if (m_state.client->m_slow_connect_in_flight.load(std::memory_order_acquire)) {
            m_state.result = std::unexpected(PostgresError(
                PostgresErrorType::kInternal,
                galay::kernel::IOError(galay::kernel::kNotReady, 0).message()));
            m_state.phase = Phase::Invalid;
            return Action::complete(std::move(*m_state.result));
        }
        m_state.started = true;
        m_state.client->clear_tls();
        if (m_state.client->ring_buffer().capacity() < protocol::kMessageHeaderSize) {
            const size_t cap = m_state.client->m_config.buffer_size == 0
                ? size_t{16384}
                : std::max(m_state.client->m_config.buffer_size, protocol::kMessageHeaderSize);
            m_state.client->ring_buffer() = PostgresRingBuffer(cap);
        }
        m_state.client->ring_buffer().clear();
        m_state.client->m_large_frame_buf.clear();
        m_state.client->m_large_frame_expected = 0;
        m_state.client->m_server_parameters.clear();
        m_state.client->m_backend_key_data.reset();
        m_state.client->set_transaction_status('I');
        m_state.client->set_closed(true);
        m_state.client->m_active_max_packet_size =
            m_state.config.max_packet_size > 0
                ? m_state.config.max_packet_size
                : (m_state.client->m_config.max_packet_size > 0
                       ? m_state.client->m_config.max_packet_size
                       : protocol::kDefaultMaxPacketSize);

        if (auto nonblocking = m_state.client->socket().option().handle_non_block(); !nonblocking) {
            set_error(PostgresError(PostgresErrorType::kConnection, nonblocking.error().message()));
            return Action::complete(std::move(*m_state.result));
        }
        if (m_state.config.tcp_no_delay) {
            if (auto no_delay = m_state.client->socket().option().handle_tcp_no_delay(); !no_delay) {
                set_error(PostgresError(PostgresErrorType::kConnection, no_delay.error().message()));
                return Action::complete(std::move(*m_state.result));
            }
        }
        m_state.client->m_socket_used = true;
        return Action::wait_connect(m_state.host);
    }
    case Phase::SslRequestWrite:
        if (m_state.sent >= m_state.outgoing.size()) {
            m_state.sent = 0;
            m_state.phase = Phase::SslResponseRead;
            return Action::continue_();
        }
        return Action::wait_write(m_state.outgoing.data() + m_state.sent,
                                  m_state.outgoing.size() - m_state.sent);
    case Phase::SslResponseRead:
        m_state.read_iovecs[0].iov_base = &m_state.ssl_reply_byte;
        m_state.read_iovecs[0].iov_len = 1;
        m_state.read_iov_count = 1;
        return Action::wait_readv(m_state.read_iovecs.data(), 1);
    case Phase::TlsHandshake: {
        if (m_state.sent < m_state.outgoing.size()) {
            return Action::wait_write(m_state.outgoing.data() + m_state.sent,
                                      m_state.outgoing.size() - m_state.sent);
        }
        m_state.outgoing.clear();
        m_state.sent = 0;
#if defined(GALAY_SSL_FEATURE_ENABLED)
        auto* tls = m_state.client->tls_state();
        if (tls == nullptr) {
            set_error(PostgresError(PostgresErrorType::kConnection, "PostgreSQL TLS state missing"));
            return Action::complete(std::move(*m_state.result));
        }
        auto step = tls->advance_handshake(m_state.outgoing);
        if (!step) {
            set_error(PostgresError(PostgresErrorType::kConnection,
                                    "PostgreSQL TLS handshake failed: " + step.error().message()));
            return Action::complete(std::move(*m_state.result));
        }
        if (*step == galay::ssl::SslHandshakeStep::kNeedFlushOrRead) {
            if (!m_state.outgoing.empty()) {
                return Action::wait_write(m_state.outgoing.data(), m_state.outgoing.size());
            }
            if (!prepare_read_window()) {
                return Action::complete(std::move(*m_state.result));
            }
            return Action::wait_readv(m_state.read_iovecs.data(), m_state.read_iov_count);
        }
        if (auto dec = detail::decrypt_tls_into(*tls, m_state.client->ring_buffer()); !dec) {
            set_error(std::move(dec.error()));
            return Action::complete(std::move(*m_state.result));
        }
        std::string startup = m_state.client->encoder().encode_startup_message(m_state.config);
        if (startup.empty()) {
            set_error(PostgresError(PostgresErrorType::kInternal,
                                    "Failed to encode PostgreSQL startup message"));
            return Action::complete(std::move(*m_state.result));
        }
        if (auto enc = detail::encrypt_outbound(*m_state.client, startup); !enc) {
            set_error(std::move(enc.error()));
            return Action::complete(std::move(*m_state.result));
        }
        m_state.outgoing.append(startup);
        m_state.sent = 0;
        m_state.phase = Phase::StartupWrite;
        return Action::continue_();
#else
        set_error(PostgresError(PostgresErrorType::kConnection,
                                "PostgreSQL TLS requested but galay-ssl is not compiled"));
        return Action::complete(std::move(*m_state.result));
#endif
    }
    case Phase::StartupWrite:
    case Phase::AuthWrite:
        if (m_state.sent >= m_state.outgoing.size()) {
            m_state.sent = 0;
            if (m_state.phase == Phase::StartupWrite) {
                m_state.auth_stage = AuthStage::AwaitAuthRequest;
            } else if (m_state.auth_stage == AuthStage::SendSASLInitial) {
                m_state.auth_stage = AuthStage::AwaitSASLContinue;
            } else if (m_state.auth_stage == AuthStage::SendSASLFinal) {
                m_state.auth_stage = AuthStage::AwaitSASLFinal;
            }
            m_state.phase = Phase::AuthRead;
            return Action::continue_();
        }
        return Action::wait_write(m_state.outgoing.data() + m_state.sent,
                                  m_state.outgoing.size() - m_state.sent);
    case Phase::AuthRead:
        return detail::advance_tls_receive_phase<result_type>(
            m_state,
            [this] { return parse_from_ring_buffer(); },
            [this] { return prepare_read_window(); },
            [this](PostgresError err) { set_error(std::move(err)); });
    case Phase::StartupComplete:
        complete_success();
        return Action::continue_();
    case Phase::Done:
        if (!m_state.result.has_value()) {
            complete_success();
        }
        return Action::complete(std::move(*m_state.result));
    }

    set_error(PostgresError(PostgresErrorType::kInternal,
                            "Unknown PostgreSQL connect machine state"));
    return Action::complete(std::move(*m_state.result));
    } catch (...) {
        set_error(PostgresError(PostgresErrorType::kInternal));
        return Action::complete(std::move(*m_state.result));
    }
}

void PostgresConnectAwaitable::Machine::on_connect(
    std::expected<void, galay::kernel::IOError> result)
{
    try {
        if (m_state.result.has_value()) {
            return;
        }
        if (!result) {
            set_io_error(result.error(), PostgresErrorType::kConnection);
            return;
        }
        m_state.phase = (m_state.config.ssl_mode != PostgresSslMode::kDisable)
            ? Phase::SslRequestWrite
            : Phase::StartupWrite;
    } catch (...) {
        set_error(PostgresError(PostgresErrorType::kInternal));
    }
}

void PostgresConnectAwaitable::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    try {
    if (m_state.result.has_value()) {
        return;
    }
    if (!result) {
        set_io_error(result.error(), PostgresErrorType::kRecv);
        return;
    }
    if (*result == 0) {
        set_error(PostgresError(PostgresErrorType::kConnectionClosed,
                                "Connection closed during PostgreSQL startup"));
        return;
    }
    if (m_state.phase == Phase::SslResponseRead) {
        auto ssl_reply = m_state.client->parser().parse_ssl_response(m_state.ssl_reply_byte);
        if (!ssl_reply) {
            set_error(detail::protocol_error("Invalid PostgreSQL SSLRequest response byte"));
            return;
        }
        if (!*ssl_reply) {
            if (m_state.config.ssl_mode == PostgresSslMode::kPrefer) {
                m_state.outgoing = m_state.client->encoder().encode_startup_message(m_state.config);
                if (m_state.outgoing.empty()) {
                    set_error(PostgresError(PostgresErrorType::kInternal,
                                            "Failed to encode PostgreSQL startup message"));
                    return;
                }
                m_state.sent = 0;
                m_state.phase = Phase::StartupWrite;
                return;
            }
            set_error(PostgresError(PostgresErrorType::kConnection,
                                    "PostgreSQL server rejected SSL upgrade"));
            return;
        }
        if (auto tls_init = m_state.client->init_tls(m_state.config); !tls_init) {
            set_error(std::move(tls_init.error()));
            return;
        }
        m_state.outgoing.clear();
        m_state.sent = 0;
        m_state.phase = Phase::TlsHandshake;
        return;
    }
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (m_state.phase == Phase::TlsHandshake) {
        auto* tls = m_state.client->tls_state();
        if (tls == nullptr) {
            set_error(PostgresError(PostgresErrorType::kConnection, "PostgreSQL TLS state missing"));
            return;
        }
        if (auto fed = detail::feed_tls_ciphertext(*tls, *result); !fed) {
            set_error(std::move(fed.error()));
        }
        return;
    }
#endif
    if (auto consumed = detail::consume_read_bytes(*m_state.client, *result); !consumed) {
        set_error(std::move(consumed.error()));
    }
    } catch (...) {
        set_error(PostgresError(PostgresErrorType::kInternal));
    }
}

void PostgresConnectAwaitable::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    try {
        detail::handle_command_write(
            std::move(result), m_state, "PostgreSQL startup send returned zero bytes",
            [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
            [this](PostgresError err) { set_error(std::move(err)); });
    } catch (...) {
        set_error(PostgresError(PostgresErrorType::kInternal));
    }
}

// ======================== PostgresQueryAwaitable ========================

PostgresQueryAwaitable::PostgresQueryAwaitable(
    AsyncPostgresClient& client,
    std::string_view sql,
    PostgresRowViewCallback row_view_callback,
    bool is_commit)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, sql, std::move(row_view_callback), is_commit)))
                  .build())
    , m_cfg_timeout(compute_configured_op_timeout(client.async_config(), true))
{
}

PostgresQueryAwaitable::PostgresQueryAwaitable(
    AsyncPostgresClient& client,
    PostgresErrorType error_type,
    ErrorTag)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, error_type, ErrorTag{})))
                  .build())
    , m_cfg_timeout(std::chrono::milliseconds(-1))
{
}

bool PostgresQueryAwaitable::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

PostgresQueryAwaitable::SharedState::SharedState(
    AsyncPostgresClient& client_in,
    std::string_view sql,
    PostgresRowViewCallback row_view_callback_in,
    bool is_commit_cmd)
    : client(&client_in)
    , row_view_callback(std::move(row_view_callback_in))
    , is_commit(is_commit_cmd)
{
    try {
        if (client_in.is_closed()) {
            result = std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                                   "PostgreSQL connection is closed"));
            phase = Phase::Invalid;
            return;
        }
        if (!client_in.encoder().encode_query_into(encoded_cmd, sql) ||
            encoded_cmd.size() - protocol::kMessageHeaderSize > client_in.effective_max_packet_size()) {
            encoded_cmd.clear();
            result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                                   "Invalid PostgreSQL query"));
            phase = Phase::Invalid;
            return;
        }
        if (!row_view_callback && client_in.async_config().result_row_reserve_hint != 0) {
            result_set.reserve_rows(client_in.async_config().result_row_reserve_hint);
        }
    } catch (...) {
        encoded_cmd.clear();
        result = std::unexpected(PostgresError(PostgresErrorType::kInternal));
        phase = Phase::Invalid;
    }
}

PostgresQueryAwaitable::SharedState::SharedState(
    AsyncPostgresClient& client_in,
    PostgresErrorType error_type,
    ErrorTag) noexcept
    : client(&client_in)
    , result(std::unexpected(PostgresError(error_type)))
    , phase(Phase::Invalid)
{
}

PostgresQueryAwaitable::SharedState::SharedState(SharedState&& other) noexcept
    : client(std::exchange(other.client, nullptr))
    , encoded_cmd(std::move(other.encoded_cmd))
    , result_set(std::move(other.result_set))
    , row_view_callback(std::move(other.row_view_callback))
    , pending_error(std::move(other.pending_error))
    , read_iovecs(other.read_iovecs)
    , result(std::move(other.result))
    , sent(other.sent)
    , read_iov_count(other.read_iov_count)
    , phase(other.phase)
    , outbound_ready(std::exchange(other.outbound_ready, false))
    , command_completed(other.command_completed)
    , is_commit(other.is_commit)
    , was_failed_tx(other.was_failed_tx)
{
}

PostgresQueryAwaitable::SharedState&
PostgresQueryAwaitable::SharedState::operator=(SharedState&& other) noexcept
{
    if (this != &other) {
        if (client != nullptr && outbound_ready && phase != Phase::Done) {
            client->set_closed(true);
        }
        client = std::exchange(other.client, nullptr);
        encoded_cmd = std::move(other.encoded_cmd);
        result_set = std::move(other.result_set);
        row_view_callback = std::move(other.row_view_callback);
        pending_error = std::move(other.pending_error);
        read_iovecs = other.read_iovecs;
        result = std::move(other.result);
        sent = other.sent;
        read_iov_count = other.read_iov_count;
        phase = other.phase;
        outbound_ready = std::exchange(other.outbound_ready, false);
        command_completed = other.command_completed;
        is_commit = other.is_commit;
        was_failed_tx = other.was_failed_tx;
    }
    return *this;
}

PostgresQueryAwaitable::SharedState::~SharedState() noexcept
{
    if (client != nullptr && outbound_ready && phase != Phase::Done) {
        client->set_closed(true);
    }
}

PostgresQueryAwaitable::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

void PostgresQueryAwaitable::Machine::set_error(PostgresError error) noexcept
{
    detail::set_machine_error(m_state, std::move(error), Phase::Invalid);
}

void PostgresQueryAwaitable::Machine::set_io_error(
    const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept
{
    detail::set_machine_io_error(m_state, error, fallback, [this](PostgresError err) { set_error(std::move(err)); });
}

bool PostgresQueryAwaitable::Machine::prepare_read_window()
{
    return detail::prepare_machine_read_window(m_state, [this](PostgresError err) { set_error(std::move(err)); });
}

std::expected<bool, PostgresError>
PostgresQueryAwaitable::Machine::parse_from_ring_buffer()
{
    return detail::parse_single_result_stream(
        *m_state.client, m_state.result_set, m_state.row_view_callback,
        m_state.pending_error, m_state.result, false,
        m_state.command_completed, m_state.is_commit, m_state.was_failed_tx, {},
        [this] { m_state.phase = Phase::Done; });
}

galay::kernel::MachineAction<PostgresQueryAwaitable::Result>
PostgresQueryAwaitable::Machine::advance()
{
    try {
        return detail::advance_command_machine<result_type>(
            m_state, m_state.encoded_cmd, m_has_io_scheduler,
            Phase::Invalid, Phase::SendCommand, Phase::Receiving, Phase::Done,
            "PostgreSQL query machine entered invalid state",
            "Unknown PostgreSQL query machine state",
            [this] { return parse_from_ring_buffer(); },
            [this] { return prepare_read_window(); },
            [this](PostgresError err) { set_error(std::move(err)); },
            [this] {
                if (!m_state.result.has_value()) {
                    m_state.result = std::optional<PostgresResultSet>(std::move(m_state.result_set));
                }
            });
    } catch (...) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kInternal));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }
}

void PostgresQueryAwaitable::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    try {
        detail::handle_command_read(
            std::move(result), m_state, "Connection closed during PostgreSQL query",
            [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
            [this](PostgresError err) { set_error(std::move(err)); });
    } catch (...) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kInternal));
    }
}

void PostgresQueryAwaitable::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    try {
        detail::handle_command_write(
            std::move(result), m_state, "PostgreSQL query send returned zero bytes",
            [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
            [this](PostgresError err) { set_error(std::move(err)); });
    } catch (...) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kInternal));
    }
}

// ======================== PostgresPrepareAwaitable ========================

PostgresPrepareAwaitable::PrepareResult
PostgresPrepareAwaitable::PrepareResult::clone() const
{
    PrepareResult copy;
    copy.statement_name = statement_name;
    copy.parameter_types = parameter_types;
    copy.fields.reserve(fields.size());
    for (const auto& field : fields) {
        copy.fields.push_back(field.clone());
    }
    return copy;
}

PostgresPrepareAwaitable::PostgresPrepareAwaitable(
    AsyncPostgresClient& client,
    std::string_view name,
    std::string_view sql,
    std::span<const uint32_t> parameter_types)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, name, sql, parameter_types)))
                  .build())
    , m_cfg_timeout(compute_configured_op_timeout(client.async_config(), true))
{
}

PostgresPrepareAwaitable::PostgresPrepareAwaitable(
    AsyncPostgresClient& client,
    PostgresErrorType error_type,
    ErrorTag)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, error_type, ErrorTag{})))
                  .build())
    , m_cfg_timeout(std::chrono::milliseconds(-1))
{
}

bool PostgresPrepareAwaitable::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

PostgresPrepareAwaitable::SharedState::SharedState(
    AsyncPostgresClient& client_in,
    std::string_view name,
    std::string_view sql,
    std::span<const uint32_t> parameter_types)
    : client(&client_in)
{
    try {
        prepare_result.statement_name.assign(name);
        if (client->is_closed()) {
            result = std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                                   "PostgreSQL connection is closed"));
            phase = Phase::Invalid;
            return;
        }

        encoded_cmd.reserve(protocol::kMessageHeaderSize * 3 + name.size() * 2 + sql.size() +
                            parameter_types.size() * 4 + 8);
        if (!client->encoder().encode_parse_into(encoded_cmd, name, sql, parameter_types) ||
            !client->encoder().encode_describe_statement_into(encoded_cmd, name) ||
            !client->encoder().encode_sync_into(encoded_cmd)) {
            encoded_cmd.clear();
            result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                                   "Invalid PostgreSQL prepared statement"));
            phase = Phase::Invalid;
            return;
        }
    } catch (...) {
        encoded_cmd.clear();
        result = std::unexpected(PostgresError(PostgresErrorType::kInternal));
        phase = Phase::Invalid;
    }
}

PostgresPrepareAwaitable::SharedState::SharedState(
    AsyncPostgresClient& client_in,
    PostgresErrorType error_type,
    ErrorTag) noexcept
    : client(&client_in)
    , result(std::unexpected(PostgresError(error_type)))
    , phase(Phase::Invalid)
{
}

PostgresPrepareAwaitable::SharedState::SharedState(SharedState&& other) noexcept
    : client(std::exchange(other.client, nullptr))
    , encoded_cmd(std::move(other.encoded_cmd))
    , prepare_result(std::move(other.prepare_result))
    , pending_error(std::move(other.pending_error))
    , read_iovecs(other.read_iovecs)
    , result(std::move(other.result))
    , sent(other.sent)
    , read_iov_count(other.read_iov_count)
    , phase(other.phase)
    , outbound_ready(std::exchange(other.outbound_ready, false))
{
}

PostgresPrepareAwaitable::SharedState&
PostgresPrepareAwaitable::SharedState::operator=(SharedState&& other) noexcept
{
    if (this != &other) {
        if (client != nullptr && outbound_ready && phase != Phase::Done) {
            client->set_closed(true);
        }
        client = std::exchange(other.client, nullptr);
        encoded_cmd = std::move(other.encoded_cmd);
        prepare_result = std::move(other.prepare_result);
        pending_error = std::move(other.pending_error);
        read_iovecs = other.read_iovecs;
        result = std::move(other.result);
        sent = other.sent;
        read_iov_count = other.read_iov_count;
        phase = other.phase;
        outbound_ready = std::exchange(other.outbound_ready, false);
    }
    return *this;
}

PostgresPrepareAwaitable::SharedState::~SharedState() noexcept
{
    if (client != nullptr && outbound_ready && phase != Phase::Done) {
        client->set_closed(true);
    }
}

PostgresPrepareAwaitable::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

void PostgresPrepareAwaitable::Machine::set_error(PostgresError error) noexcept
{
    m_state.client->erase_prepared_fields(m_state.prepare_result.statement_name);
    detail::set_machine_error(m_state, std::move(error), Phase::Invalid);
}

void PostgresPrepareAwaitable::Machine::set_io_error(
    const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept
{
    detail::set_machine_io_error(m_state, error, fallback, [this](PostgresError err) { set_error(std::move(err)); });
}

bool PostgresPrepareAwaitable::Machine::prepare_read_window()
{
    return detail::prepare_machine_read_window(m_state, [this](PostgresError err) { set_error(std::move(err)); });
}

std::expected<bool, PostgresError>
PostgresPrepareAwaitable::Machine::parse_from_ring_buffer()
{
    while (true) {
        auto message_result = detail::peek_message(*m_state.client, m_state.client->parse_scratch());
        if (!message_result) {
            return std::unexpected(message_result.error());
        }
        if (!message_result->has_value()) {
            return false;
        }
        const protocol::MessageView message = **message_result;
        switch (message.type) {
        case protocol::kMsgParseComplete:
            if (!m_state.client->parser().parse_parse_complete(message.payload, message.payload_len)) {
                return std::unexpected(detail::protocol_error("Malformed ParseComplete"));
            }
            break;
        case protocol::kMsgParameterDescription: {
            auto parameters = m_state.client->parser().parse_parameter_description(
                message.payload, message.payload_len);
            if (!parameters) {
                return std::unexpected(detail::protocol_error("Malformed ParameterDescription"));
            }
            m_state.prepare_result.parameter_types = std::move(*parameters);
            break;
        }
        case protocol::kMsgRowDescription: {
            auto fields = m_state.client->parser().parse_row_description(
                message.payload, message.payload_len);
            if (!fields) {
                return std::unexpected(detail::protocol_error("Malformed prepared RowDescription"));
            }
            detail::append_fields(m_state.prepare_result.fields, std::move(*fields));
            break;
        }
        case protocol::kMsgNoData:
            if (!m_state.client->parser().parse_no_data(message.payload, message.payload_len)) {
                return std::unexpected(detail::protocol_error("Malformed NoData"));
            }
            break;
        case protocol::kMsgNoticeResponse:
            break;
        case protocol::kMsgParameterStatus:
        case protocol::kMsgBackendKeyData:
        case protocol::kMsgNotificationResponse:
            if (auto common = detail::consume_common_message(*m_state.client, message); !common) {
                return std::unexpected(common.error());
            }
            break;
        case protocol::kMsgErrorResponse:
            if (auto r = detail::capture_error_response(
                    *m_state.client, message, m_state.pending_error, PostgresErrorType::kPreparedStmt);
                !r) {
                return std::unexpected(std::move(r.error()));
            }
            break;
        case protocol::kMsgReadyForQuery:
            if (auto r = detail::consume_ready_for_query(*m_state.client, message); !r) {
                return std::unexpected(std::move(r.error()));
            }
            if (auto drained = detail::drain_buffered_async_messages(*m_state.client); !drained) {
                return std::unexpected(std::move(drained.error()));
            }
            m_state.phase = Phase::Done;
            if (m_state.pending_error.has_value()) {
                m_state.client->erase_prepared_fields(m_state.prepare_result.statement_name);
                m_state.result = std::unexpected(std::move(*m_state.pending_error));
            } else {
                m_state.client->cache_prepared_fields(
                    m_state.prepare_result.statement_name, m_state.prepare_result.fields);
                m_state.result = std::optional<PrepareResult>(std::move(m_state.prepare_result));
            }
            return true;
        default:
            return std::unexpected(detail::protocol_error(
                "Unexpected PostgreSQL prepare response message"));
        }
        detail::consume_message(*m_state.client, message);
    }
}

galay::kernel::MachineAction<PostgresPrepareAwaitable::Result>
PostgresPrepareAwaitable::Machine::advance()
{
    try {
        return detail::advance_command_machine<result_type>(
            m_state, m_state.encoded_cmd, m_has_io_scheduler,
            Phase::Invalid, Phase::SendCommand, Phase::Receiving, Phase::Done,
            "PostgreSQL prepare machine entered invalid state",
            "Unknown PostgreSQL prepare machine state",
            [this] { return parse_from_ring_buffer(); },
            [this] { return prepare_read_window(); },
            [this](PostgresError err) { set_error(std::move(err)); },
            [] {});
    } catch (...) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kInternal));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }
}

void PostgresPrepareAwaitable::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    try {
        detail::handle_command_read(
            std::move(result), m_state, "Connection closed during PostgreSQL prepare",
            [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
            [this](PostgresError err) { set_error(std::move(err)); });
    } catch (...) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kInternal));
    }
}

void PostgresPrepareAwaitable::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    try {
        detail::handle_command_write(
            std::move(result), m_state, "PostgreSQL prepare send returned zero bytes",
            [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
            [this](PostgresError err) { set_error(std::move(err)); });
    } catch (...) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kInternal));
    }
}

// ======================== PostgresExecuteAwaitable ========================

PostgresExecuteAwaitable::PostgresExecuteAwaitable(
    AsyncPostgresClient& client,
    std::string_view name,
    std::span<const std::optional<std::string_view>> params,
    PostgresRowViewCallback row_view_callback)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, name, params, std::move(row_view_callback))))
                  .build())
    , m_cfg_timeout(compute_configured_op_timeout(client.async_config(), true))
{
}

PostgresExecuteAwaitable::PostgresExecuteAwaitable(
    AsyncPostgresClient& client,
    PostgresErrorType error_type,
    ErrorTag)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, error_type, ErrorTag{})))
                  .build())
    , m_cfg_timeout(std::chrono::milliseconds(-1))
{
}

bool PostgresExecuteAwaitable::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

PostgresExecuteAwaitable::SharedState::SharedState(
    AsyncPostgresClient& client_in,
    std::string_view name,
    std::span<const std::optional<std::string_view>> params,
    PostgresRowViewCallback row_view_callback_in)
    : client(&client_in)
    , row_view_callback(std::move(row_view_callback_in))
{
    try {
        statement_name.assign(name);
        if (client->is_closed()) {
            result = std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                                   "PostgreSQL connection is closed"));
            phase = Phase::Invalid;
            return;
        }

        if (auto cached_fields = client->find_prepared_fields_shared(name); cached_fields != nullptr) {
            encoded_cmd = client->encoder().encode_bind_execute_sync(name, params);
            result_set.set_shared_fields(std::move(cached_fields));
        } else {
            encoded_cmd = client->encoder().encode_bind_describe_execute_sync(name, params);
        }
        if (encoded_cmd.empty()) {
            result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                                   "Invalid PostgreSQL prepared execution"));
            phase = Phase::Invalid;
            return;
        }
        if (!row_view_callback && client->async_config().result_row_reserve_hint != 0) {
            result_set.reserve_rows(client->async_config().result_row_reserve_hint);
        }
    } catch (...) {
        encoded_cmd.clear();
        result = std::unexpected(PostgresError(PostgresErrorType::kInternal));
        phase = Phase::Invalid;
    }
}

PostgresExecuteAwaitable::SharedState::SharedState(
    AsyncPostgresClient& client_in,
    PostgresErrorType error_type,
    ErrorTag) noexcept
    : client(&client_in)
    , result(std::unexpected(PostgresError(error_type)))
    , phase(Phase::Invalid)
{
}

PostgresExecuteAwaitable::SharedState::SharedState(SharedState&& other) noexcept
    : client(std::exchange(other.client, nullptr))
    , statement_name(std::move(other.statement_name))
    , encoded_cmd(std::move(other.encoded_cmd))
    , result_set(std::move(other.result_set))
    , row_view_callback(std::move(other.row_view_callback))
    , pending_error(std::move(other.pending_error))
    , read_iovecs(other.read_iovecs)
    , result(std::move(other.result))
    , sent(other.sent)
    , read_iov_count(other.read_iov_count)
    , phase(other.phase)
    , outbound_ready(std::exchange(other.outbound_ready, false))
    , command_completed(other.command_completed)
{
}

PostgresExecuteAwaitable::SharedState&
PostgresExecuteAwaitable::SharedState::operator=(SharedState&& other) noexcept
{
    if (this != &other) {
        if (client != nullptr && outbound_ready && phase != Phase::Done) {
            client->set_closed(true);
        }
        client = std::exchange(other.client, nullptr);
        statement_name = std::move(other.statement_name);
        encoded_cmd = std::move(other.encoded_cmd);
        result_set = std::move(other.result_set);
        row_view_callback = std::move(other.row_view_callback);
        pending_error = std::move(other.pending_error);
        read_iovecs = other.read_iovecs;
        result = std::move(other.result);
        sent = other.sent;
        read_iov_count = other.read_iov_count;
        phase = other.phase;
        outbound_ready = std::exchange(other.outbound_ready, false);
        command_completed = other.command_completed;
    }
    return *this;
}

PostgresExecuteAwaitable::SharedState::~SharedState() noexcept
{
    if (client != nullptr && outbound_ready && phase != Phase::Done) {
        client->set_closed(true);
    }
}

PostgresExecuteAwaitable::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

void PostgresExecuteAwaitable::Machine::set_error(PostgresError error) noexcept
{
    detail::set_machine_error(m_state, std::move(error), Phase::Invalid);
}

void PostgresExecuteAwaitable::Machine::set_io_error(
    const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept
{
    detail::set_machine_io_error(m_state, error, fallback, [this](PostgresError err) { set_error(std::move(err)); });
}

bool PostgresExecuteAwaitable::Machine::prepare_read_window()
{
    return detail::prepare_machine_read_window(m_state, [this](PostgresError err) { set_error(std::move(err)); });
}

std::expected<bool, PostgresError>
PostgresExecuteAwaitable::Machine::parse_from_ring_buffer()
{
    return detail::parse_single_result_stream(
        *m_state.client, m_state.result_set, m_state.row_view_callback,
        m_state.pending_error, m_state.result, true,
        m_state.command_completed, false, false, m_state.statement_name,
        [this] { m_state.phase = Phase::Done; });
}

galay::kernel::MachineAction<PostgresExecuteAwaitable::Result>
PostgresExecuteAwaitable::Machine::advance()
{
    try {
        return detail::advance_command_machine<result_type>(
            m_state, m_state.encoded_cmd, m_has_io_scheduler,
            Phase::Invalid, Phase::SendCommand, Phase::Receiving, Phase::Done,
            "PostgreSQL execute machine entered invalid state",
            "Unknown PostgreSQL execute machine state",
            [this] { return parse_from_ring_buffer(); },
            [this] { return prepare_read_window(); },
            [this](PostgresError err) { set_error(std::move(err)); },
            [] {});
    } catch (...) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kInternal));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }
}

void PostgresExecuteAwaitable::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    try {
        detail::handle_command_read(
            std::move(result), m_state, "Connection closed during PostgreSQL execute",
            [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
            [this](PostgresError err) { set_error(std::move(err)); });
    } catch (...) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kInternal));
    }
}

void PostgresExecuteAwaitable::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    try {
        detail::handle_command_write(
            std::move(result), m_state, "PostgreSQL execute send returned zero bytes",
            [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
            [this](PostgresError err) { set_error(std::move(err)); });
    } catch (...) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kInternal));
    }
}

// ======================== PostgresPipelineAwaitable ========================

PostgresPipelineAwaitable::PostgresPipelineAwaitable(
    AsyncPostgresClient& client,
    std::span<const protocol::PostgresCommandView> commands)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, commands)))
                  .build())
    , m_cfg_timeout(compute_configured_op_timeout(client.async_config(), !commands.empty()))
{
}

PostgresPipelineAwaitable::PostgresPipelineAwaitable(
    AsyncPostgresClient& client,
    protocol::PostgresEncodedBatch batch,
    bool empty_batch_allowed)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, std::move(batch), empty_batch_allowed)))
                  .build())
    , m_cfg_timeout(compute_configured_op_timeout(client.async_config(), true))
{
}

PostgresPipelineAwaitable::PostgresPipelineAwaitable(
    AsyncPostgresClient& client,
    PostgresErrorType error_type,
    ErrorTag)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, error_type, ErrorTag{})))
                  .build())
    , m_cfg_timeout(std::chrono::milliseconds(-1))
{
}

bool PostgresPipelineAwaitable::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

PostgresPipelineAwaitable::SharedState::SharedState(
    AsyncPostgresClient& client_in,
    std::span<const protocol::PostgresCommandView> commands)
    : client(&client_in)
{
    try {
        if (commands.empty()) {
            phase = Phase::Done;
            result = std::optional<std::vector<PostgresResultSet>>(std::vector<PostgresResultSet>{});
            return;
        }
        if (client->is_closed()) {
            phase = Phase::Invalid;
            result = std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                                   "PostgreSQL connection is closed"));
            return;
        }
        const size_t max_packet = client->effective_max_packet_size();
        size_t bytes = 0;
        protocol::detail::BatchBoundary boundary;
        for (const auto& command : commands) {
            auto validated = wire::validate_batch_command_view(command, max_packet);
            if (!validated ||
                !boundary.accept(validated->effective_kind) ||
                command.encoded.size() > std::numeric_limits<size_t>::max() - bytes) {
                phase = Phase::Invalid;
                result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                                       "Pipeline contains an invalid command"));
                return;
            }
            bytes += command.encoded.size();
            if (!boundary.needs_sync) {
                ++expected_ready;
            }
            if (validated->invalidates_prepared_cache) {
                invalidates_prepared_cache = true;
            }
        }
        if (boundary.needs_sync) {
            phase = Phase::Invalid;
            result = std::unexpected(PostgresError(
                PostgresErrorType::kInvalidParam,
                "PostgreSQL pipeline must terminate with a Query or Sync boundary"));
            return;
        }
        if (invalidates_prepared_cache) {
            client->clear_prepared_fields();
        }
        encoded_commands.reserve(bytes);
        for (const auto& command : commands) {
            encoded_commands.append(command.encoded);
        }
        results.reserve(expected_ready);
        if (client->async_config().result_row_reserve_hint != 0) {
            current_result.reserve_rows(client->async_config().result_row_reserve_hint);
        }
    } catch (...) {
        encoded_commands.clear();
        result = std::unexpected(PostgresError(PostgresErrorType::kInternal));
        phase = Phase::Invalid;
    }
}

PostgresPipelineAwaitable::SharedState::SharedState(
    AsyncPostgresClient& client_in,
    protocol::PostgresEncodedBatch batch,
    bool empty_batch_allowed)
    : client(&client_in)
    , invalidates_prepared_cache(batch.invalidates_prepared_cache)
{
    try {
        if (empty_batch_allowed && batch.encoded.empty() && batch.expected_ready == 0) {
            phase = Phase::Done;
            result = std::optional<std::vector<PostgresResultSet>>(std::vector<PostgresResultSet>{});
            return;
        }
        if (client->is_closed()) {
            phase = Phase::Invalid;
            result = std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                                   "PostgreSQL connection is closed"));
            return;
        }
        if (batch.encoded.empty() || batch.expected_ready == 0) {
            phase = Phase::Invalid;
            result = std::unexpected(PostgresError(
                PostgresErrorType::kInvalidParam,
                "Invalid PostgreSQL pipeline batch"));
            return;
        }
        if (invalidates_prepared_cache) {
            client->clear_prepared_fields();
        }
        encoded_commands = std::move(batch.encoded);
        expected_ready = batch.expected_ready;
        results.reserve(expected_ready);
        if (client->async_config().result_row_reserve_hint != 0) {
            current_result.reserve_rows(client->async_config().result_row_reserve_hint);
        }
    } catch (...) {
        encoded_commands.clear();
        result = std::unexpected(PostgresError(PostgresErrorType::kInternal));
        phase = Phase::Invalid;
    }
}

PostgresPipelineAwaitable::SharedState::SharedState(
    AsyncPostgresClient& client_in,
    PostgresErrorType error_type,
    ErrorTag) noexcept
    : client(&client_in)
    , result(std::unexpected(PostgresError(error_type)))
    , phase(Phase::Invalid)
{
}

PostgresPipelineAwaitable::SharedState::SharedState(SharedState&& other) noexcept
    : client(std::exchange(other.client, nullptr))
    , encoded_commands(std::move(other.encoded_commands))
    , results(std::move(other.results))
    , current_result(std::move(other.current_result))
    , first_error(std::move(other.first_error))
    , read_iovecs(other.read_iovecs)
    , result(std::move(other.result))
    , expected_ready(other.expected_ready)
    , completed_ready(other.completed_ready)
    , sent(other.sent)
    , read_iov_count(other.read_iov_count)
    , phase(other.phase)
    , outbound_ready(std::exchange(other.outbound_ready, false))
    , command_completed(other.command_completed)
    , invalidates_prepared_cache(other.invalidates_prepared_cache)
{
}

PostgresPipelineAwaitable::SharedState&
PostgresPipelineAwaitable::SharedState::operator=(SharedState&& other) noexcept
{
    if (this != &other) {
        if (client != nullptr && outbound_ready && phase != Phase::Done) {
            client->set_closed(true);
        }
        client = std::exchange(other.client, nullptr);
        encoded_commands = std::move(other.encoded_commands);
        results = std::move(other.results);
        current_result = std::move(other.current_result);
        first_error = std::move(other.first_error);
        read_iovecs = other.read_iovecs;
        result = std::move(other.result);
        expected_ready = other.expected_ready;
        completed_ready = other.completed_ready;
        sent = other.sent;
        read_iov_count = other.read_iov_count;
        phase = other.phase;
        outbound_ready = std::exchange(other.outbound_ready, false);
        command_completed = other.command_completed;
        invalidates_prepared_cache = other.invalidates_prepared_cache;
    }
    return *this;
}

PostgresPipelineAwaitable::SharedState::~SharedState() noexcept
{
    if (client != nullptr && outbound_ready && phase != Phase::Done) {
        client->set_closed(true);
    }
}

PostgresPipelineAwaitable::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

void PostgresPipelineAwaitable::Machine::set_error(PostgresError error) noexcept
{
    detail::set_machine_error(m_state, std::move(error), Phase::Invalid);
}

void PostgresPipelineAwaitable::Machine::set_io_error(
    const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept
{
    detail::set_machine_io_error(m_state, error, fallback, [this](PostgresError err) { set_error(std::move(err)); });
}

bool PostgresPipelineAwaitable::Machine::prepare_read_window()
{
    return detail::prepare_machine_read_window(m_state, [this](PostgresError err) { set_error(std::move(err)); });
}

std::expected<bool, PostgresError>
PostgresPipelineAwaitable::Machine::parse_from_ring_buffer()
{
    while (m_state.completed_ready < m_state.expected_ready) {
        auto message_result = detail::peek_message(*m_state.client, m_state.client->parse_scratch());
        if (!message_result) {
            return std::unexpected(message_result.error());
        }
        if (!message_result->has_value()) {
            return false;
        }
        const protocol::MessageView message = **message_result;

        switch (message.type) {
        case protocol::kMsgRowDescription: {
            if (m_state.command_completed) {
                m_state.current_result.clear_for_next_result();
                m_state.command_completed = false;
            }
            auto fields = m_state.client->parser().parse_row_description(
                message.payload, message.payload_len);
            if (!fields) {
                return std::unexpected(detail::protocol_error("Malformed RowDescription"));
            }
            if (m_state.current_result.field_count() != 0) {
                m_state.current_result.clear_for_next_result();
            }
            detail::append_fields(m_state.current_result, std::move(*fields));
            break;
        }
        case protocol::kMsgDataRow:
            if (m_state.command_completed) {
                m_state.current_result.clear_for_next_result();
                m_state.command_completed = false;
            }
            if (auto r = detail::apply_data_row(
                    *m_state.client, message, m_state.current_result, nullptr);
                !r) {
                return std::unexpected(std::move(r.error()));
            }
            break;
        case protocol::kMsgCommandComplete:
            if (m_state.command_completed) {
                m_state.current_result.clear_for_next_result();
            }
            if (auto r = detail::apply_command_complete(
                    *m_state.client, message, m_state.current_result);
                !r) {
                return std::unexpected(std::move(r.error()));
            }
            m_state.command_completed = true;
            break;
        case protocol::kMsgParseComplete:
            if (!m_state.client->parser().parse_parse_complete(message.payload, message.payload_len)) {
                return std::unexpected(detail::protocol_error("Malformed ParseComplete"));
            }
            if (m_state.invalidates_prepared_cache) {
                m_state.client->clear_prepared_fields();
            }
            break;
        case protocol::kMsgCloseComplete:
            if (!m_state.client->parser().parse_close_complete(message.payload, message.payload_len)) {
                return std::unexpected(detail::protocol_error("Malformed CloseComplete"));
            }
            if (m_state.invalidates_prepared_cache) {
                m_state.client->clear_prepared_fields();
            }
            break;
        case protocol::kMsgParameterDescription: {
            if (!m_state.client->parser().parse_parameter_description(
                    message.payload, message.payload_len)) {
                return std::unexpected(detail::protocol_error("Malformed ParameterDescription"));
            }
            break;
        }
        case protocol::kMsgBindComplete:
            if (!m_state.client->parser().parse_bind_complete(message.payload, message.payload_len)) {
                return std::unexpected(detail::protocol_error("Malformed BindComplete"));
            }
            break;
        case protocol::kMsgNoData:
            if (!m_state.client->parser().parse_no_data(message.payload, message.payload_len)) {
                return std::unexpected(detail::protocol_error("Malformed NoData"));
            }
            break;
        case protocol::kMsgPortalSuspended:
            if (!m_state.client->parser().parse_portal_suspended(message.payload, message.payload_len)) {
                return std::unexpected(detail::protocol_error("Malformed PortalSuspended"));
            }
            break;
        case protocol::kMsgNoticeResponse:
            break;
        case protocol::kMsgEmptyQueryResponse:
            if (message.payload_len != 0) {
                return std::unexpected(detail::protocol_error("Malformed EmptyQueryResponse"));
            }
            if (m_state.command_completed) {
                m_state.current_result.clear_for_next_result();
            }
            m_state.command_completed = true;
            break;
        case protocol::kMsgParameterStatus:
        case protocol::kMsgBackendKeyData:
        case protocol::kMsgNotificationResponse:
            if (auto common = detail::consume_common_message(*m_state.client, message); !common) {
                return std::unexpected(common.error());
            }
            break;
        case protocol::kMsgErrorResponse:
            m_state.client->clear_prepared_fields();
            if (auto r = detail::capture_error_response(
                    *m_state.client, message, m_state.first_error, PostgresErrorType::kServer);
                !r) {
                return std::unexpected(std::move(r.error()));
            }
            break;
        case protocol::kMsgReadyForQuery:
            if (auto r = detail::consume_ready_for_query(*m_state.client, message); !r) {
                return std::unexpected(std::move(r.error()));
            }
            m_state.command_completed = false;
            m_state.results.push_back(std::move(m_state.current_result));
            if (++m_state.completed_ready >= m_state.expected_ready) {
                if (auto drained = detail::drain_buffered_async_messages(*m_state.client); !drained) {
                    return std::unexpected(std::move(drained.error()));
                }
                m_state.phase = Phase::Done;
                if (m_state.first_error.has_value()) {
                    m_state.result = std::unexpected(std::move(*m_state.first_error));
                } else {
                    m_state.result = std::optional<std::vector<PostgresResultSet>>(
                        std::move(m_state.results));
                }
                return true;
            }
            m_state.current_result = PostgresResultSet{};
            if (m_state.client->async_config().result_row_reserve_hint != 0) {
                m_state.current_result.reserve_rows(
                    m_state.client->async_config().result_row_reserve_hint);
            }
            continue;
        default:
            return std::unexpected(detail::protocol_error(
                "Unexpected PostgreSQL pipeline response message"));
        }
        detail::consume_message(*m_state.client, message);
    }
    return true;
}

galay::kernel::MachineAction<PostgresPipelineAwaitable::Result>
PostgresPipelineAwaitable::Machine::advance()
{
    try {
        return detail::advance_command_machine<result_type>(
            m_state, m_state.encoded_commands, m_has_io_scheduler,
            Phase::Invalid, Phase::SendCommands, Phase::Receiving, Phase::Done,
            "PostgreSQL pipeline machine entered invalid state",
            "Unknown PostgreSQL pipeline machine state",
            [this] { return parse_from_ring_buffer(); },
            [this] { return prepare_read_window(); },
            [this](PostgresError err) { set_error(std::move(err)); },
            [] {});
    } catch (...) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kInternal));
        return galay::kernel::MachineAction<result_type>::complete(std::move(*m_state.result));
    }
}

void PostgresPipelineAwaitable::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    try {
        detail::handle_command_read(
            std::move(result), m_state, "Connection closed during PostgreSQL pipeline",
            [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
            [this](PostgresError err) { set_error(std::move(err)); });
    } catch (...) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kInternal));
    }
}

void PostgresPipelineAwaitable::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    try {
        detail::handle_command_write(
            std::move(result), m_state, "PostgreSQL pipeline send returned zero bytes",
            [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
            [this](PostgresError err) { set_error(std::move(err)); });
    } catch (...) {
        m_state.client->set_closed(true);
        set_error(PostgresError(PostgresErrorType::kInternal));
    }
}

} // namespace galay::postgres::details

#endif // GALAY_POSTGRES_DETAILS_AWAITABLE_INL
