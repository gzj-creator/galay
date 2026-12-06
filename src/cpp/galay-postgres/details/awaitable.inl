#ifndef GALAY_POSTGRES_DETAILS_AWAITABLE_INL
#define GALAY_POSTGRES_DETAILS_AWAITABLE_INL

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

#if defined(GALAY_SSL_FEATURE_ENABLED)
#include "../../galay-ssl/ssl/ssl_bio_codec.h"
#endif

namespace galay::postgres
{

template<RingBufferBackendStrategy Strategy>
struct AsyncPostgresClient<Strategy>::TlsState
#if defined(GALAY_SSL_FEATURE_ENABLED)
    : galay::ssl::SslMemoryBioSession
{
    std::string rx_triggered_tx;
    size_t rx_triggered_tx_sent = 0;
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
    return PostgresError(PostgresErrorType::kProtocol, std::string(message));
}

inline PostgresError server_error(protocol::ErrorFields fields,
                                  PostgresErrorType type = PostgresErrorType::kServer)
{
    std::string message = std::move(fields.message);
    if (!fields.detail.empty()) {
        message += "; detail: " + fields.detail;
    }
    if (!fields.hint.empty()) {
        message += "; hint: " + fields.hint;
    }
    return PostgresError(type,
                         std::move(fields.sql_state),
                         std::move(fields.severity),
                         std::move(message));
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

#if defined(GALAY_SSL_FEATURE_ENABLED)
template<RingBufferBackendStrategy Strategy>
std::expected<void, PostgresError>
decrypt_tls_into(galay::ssl::SslMemoryBioSession& tls,
                 RingBuffer<Strategy, std::dynamic_extent>& ring_buffer)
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

template<RingBufferBackendStrategy Strategy>
bool prepare_read_window(AsyncPostgresClient<Strategy>& client,
                         std::array<struct iovec, 2>& iovecs,
                         size_t& count,
                         PostgresError& error)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state(); tls != nullptr) {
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

template<RingBufferBackendStrategy Strategy, typename ParseFn>
std::expected<bool, PostgresError>
parse_and_drain_tls([[maybe_unused]] AsyncPostgresClient<Strategy>& client, ParseFn&& parse_fn)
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

template<RingBufferBackendStrategy Strategy>
std::expected<void, PostgresError>
consume_read_bytes(AsyncPostgresClient<Strategy>& client, size_t n)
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

template<RingBufferBackendStrategy Strategy>
std::expected<void, PostgresError>
encrypt_outbound([[maybe_unused]] AsyncPostgresClient<Strategy>& client,
                 [[maybe_unused]] std::string& payload)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state(); tls != nullptr && tls->active) {
        std::string prefix;
        if (tls->rx_triggered_tx_sent < tls->rx_triggered_tx.size()) {
            prefix.assign(tls->rx_triggered_tx.data() + tls->rx_triggered_tx_sent,
                          tls->rx_triggered_tx.size() - tls->rx_triggered_tx_sent);
            tls->rx_triggered_tx.clear();
            tls->rx_triggered_tx_sent = 0;
        }
        if (auto enc = tls->encrypt_in_place(payload); !enc) {
            client.set_closed(true);
            return std::unexpected(PostgresError(
                PostgresErrorType::kSend,
                "PostgreSQL TLS write failed: " + enc.error().message()));
        }
        if (!prefix.empty()) {
            prefix.append(payload);
            payload = std::move(prefix);
        }
    }
#endif
    return {};
}

template<RingBufferBackendStrategy Strategy, typename SetIoErrFn, typename SetErrFn>
bool try_handle_tls_rx_write(
    [[maybe_unused]] AsyncPostgresClient<Strategy>& client,
    [[maybe_unused]] const std::expected<size_t, galay::kernel::IOError>& result,
    [[maybe_unused]] const char* zero_msg,
    [[maybe_unused]] SetIoErrFn&& set_io_err_fn,
    [[maybe_unused]] SetErrFn&& set_err_fn)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state();
        tls != nullptr && tls->active &&
        tls->rx_triggered_tx_sent < tls->rx_triggered_tx.size()) {
        if (!result) {
            set_io_err_fn(result.error(), PostgresErrorType::kSend);
            return true;
        }
        if (*result == 0) {
            set_err_fn(PostgresError(PostgresErrorType::kSend, zero_msg));
            return true;
        }
        tls->rx_triggered_tx_sent += *result;
        if (tls->rx_triggered_tx_sent >= tls->rx_triggered_tx.size()) {
            tls->rx_triggered_tx.clear();
            tls->rx_triggered_tx_sent = 0;
        }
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

template<RingBufferBackendStrategy Strategy>
std::expected<std::optional<protocol::MessageView>, PostgresError>
peek_message(AsyncPostgresClient<Strategy>& client, std::string& scratch)
{
    std::array<struct iovec, 2> iovecs{};
    const size_t count = client.ring_buffer().get_read_iovecs(iovecs);
    if (count == 0) {
        return std::optional<protocol::MessageView>{};
    }

    const size_t first_len = iovecs[0].iov_len;
    const size_t second_len = count > 1 ? iovecs[1].iov_len : 0;
    const size_t total_readable = first_len + second_len;
    if (total_readable < protocol::kMessageHeaderSize) {
        return std::optional<protocol::MessageView>{};
    }

    const char* first_ptr = static_cast<const char*>(iovecs[0].iov_base);
    std::expected<protocol::MessageHeader, protocol::ParseError> header =
        std::unexpected(protocol::ParseError::kIncomplete);
    if (first_len >= protocol::kMessageHeaderSize) {
        header = client.parser().parse_header(first_ptr, first_len);
    } else {
        char hdr_buf[protocol::kMessageHeaderSize];
        std::memcpy(hdr_buf, first_ptr, first_len);
        std::memcpy(hdr_buf + first_len,
                    iovecs[1].iov_base,
                    protocol::kMessageHeaderSize - first_len);
        header = client.parser().parse_header(hdr_buf, sizeof(hdr_buf));
    }
    if (!header) {
        return std::unexpected(protocol_error("Malformed PostgreSQL message frame"));
    }

    const size_t total_length = 1 + static_cast<size_t>(header->length);
    if (total_readable < total_length) {
        return std::optional<protocol::MessageView>{};
    }

    const uint32_t payload_len =
        header->length - static_cast<uint32_t>(protocol::kLengthFieldSize);
    if (first_len >= total_length) {
        return std::optional<protocol::MessageView>(protocol::MessageView{
            .payload = first_ptr + protocol::kMessageHeaderSize,
            .consumed = total_length,
            .payload_len = payload_len,
            .type = header->type,
        });
    }
    if (first_len < protocol::kMessageHeaderSize) {
        const size_t second_offset = protocol::kMessageHeaderSize - first_len;
        return std::optional<protocol::MessageView>(protocol::MessageView{
            .payload = static_cast<const char*>(iovecs[1].iov_base) + second_offset,
            .consumed = total_length,
            .payload_len = payload_len,
            .type = header->type,
        });
    }

    const size_t first_payload_bytes = first_len - protocol::kMessageHeaderSize;
    scratch.clear();
    scratch.reserve(payload_len);
    if (first_payload_bytes > 0) {
        scratch.append(first_ptr + protocol::kMessageHeaderSize, first_payload_bytes);
    }
    scratch.append(static_cast<const char*>(iovecs[1].iov_base),
                   static_cast<size_t>(payload_len) - first_payload_bytes);
    return std::optional<protocol::MessageView>(protocol::MessageView{
        .payload = scratch.data(),
        .consumed = total_length,
        .payload_len = payload_len,
        .type = header->type,
    });
}

template<RingBufferBackendStrategy Strategy>
std::expected<void, PostgresError>
consume_common_message(AsyncPostgresClient<Strategy>& client,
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
    return std::unexpected(protocol_error("Unexpected PostgreSQL asynchronous message"));
}

template<RingBufferBackendStrategy Strategy>
std::expected<void, PostgresError>
apply_data_row(AsyncPostgresClient<Strategy>& client,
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
        (*row_view_callback)(std::span<const std::optional<std::string_view>>(row_view));
        return {};
    }
    auto row = client.parser().parse_data_row(message.payload, message.payload_len);
    if (!row || (result_set.field_count() != 0 && row->size() != result_set.field_count())) {
        return std::unexpected(protocol_error("Malformed DataRow"));
    }
    result_set.add_row(std::move(*row));
    return {};
}

template<RingBufferBackendStrategy Strategy>
std::expected<void, PostgresError>
apply_command_complete(AsyncPostgresClient<Strategy>& client,
                       const protocol::MessageView& message,
                       PostgresResultSet& result_set)
{
    auto complete = client.parser().parse_command_complete(message.payload, message.payload_len);
    if (!complete) {
        return std::unexpected(protocol_error("Malformed CommandComplete"));
    }
    result_set.set_command_tag(std::move(complete->tag));
    result_set.set_affected_rows(complete->affected_rows);
    return {};
}

template<RingBufferBackendStrategy Strategy>
std::expected<void, PostgresError>
capture_error_response(AsyncPostgresClient<Strategy>& client,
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

template<RingBufferBackendStrategy Strategy>
std::expected<void, PostgresError>
consume_ready_for_query(AsyncPostgresClient<Strategy>& client,
                        const protocol::MessageView& message)
{
    auto ready = client.parser().parse_ready_for_query(message.payload, message.payload_len);
    if (!ready) {
        return std::unexpected(protocol_error("Malformed ReadyForQuery"));
    }
    client.ring_buffer().consume(message.consumed);
    client.set_transaction_status(ready->transaction_status);
    return {};
}

template<RingBufferBackendStrategy Strategy, typename ResultOptT, typename MarkDoneFn>
std::expected<bool, PostgresError>
parse_single_result_stream(AsyncPostgresClient<Strategy>& client,
                           PostgresResultSet& result_set,
                           const PostgresRowViewCallback& row_view_callback,
                           std::optional<PostgresError>& pending_error,
                           ResultOptT& result_out,
                           bool is_extended,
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
            auto fields = client.parser().parse_row_description(message.payload, message.payload_len);
            if (!fields) {
                return std::unexpected(protocol_error("Malformed RowDescription"));
            }
            append_fields(result_set, std::move(*fields));
            break;
        }
        case protocol::kMsgDataRow:
            if (auto r = apply_data_row(client, message, result_set, &row_view_callback); !r) {
                return std::unexpected(std::move(r.error()));
            }
            break;
        case protocol::kMsgCommandComplete:
            if (auto r = apply_command_complete(client, message, result_set); !r) {
                return std::unexpected(std::move(r.error()));
            }
            break;
        case protocol::kMsgEmptyQueryResponse:
            if (is_extended) {
                return std::unexpected(protocol_error(
                    "Unexpected PostgreSQL execute response message"));
            }
            break;
        case protocol::kMsgNoData:
        case protocol::kMsgPortalSuspended:
            if (!is_extended) {
                return std::unexpected(protocol_error(
                    "Unexpected PostgreSQL simple-query response message"));
            }
            break;
        case protocol::kMsgNoticeResponse:
            break;
        case protocol::kMsgParameterStatus:
            if (auto common = consume_common_message(client, message); !common) {
                return std::unexpected(common.error());
            }
            break;
        case protocol::kMsgErrorResponse:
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
            mark_done();
            if (pending_error.has_value()) {
                result_out = std::unexpected(std::move(*pending_error));
            } else {
                result_out = std::optional<PostgresResultSet>(std::move(result_set));
            }
            return true;
        default:
            return std::unexpected(protocol_error(
                is_extended ? "Unexpected PostgreSQL execute response message"
                            : "Unexpected PostgreSQL simple-query response message"));
        }
        client.ring_buffer().consume(message.consumed);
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
        tls != nullptr && tls->active &&
        tls->rx_triggered_tx_sent < tls->rx_triggered_tx.size()) {
        return Action::wait_write(tls->rx_triggered_tx.data() + tls->rx_triggered_tx_sent,
                                  tls->rx_triggered_tx.size() - tls->rx_triggered_tx_sent);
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
        if (tls->has_pending_encrypted_output()) {
            if (auto drained = tls->drain_wbio(tls->rx_triggered_tx); !drained) {
                state.client->set_closed(true);
                set_err_fn(PostgresError(
                    PostgresErrorType::kSend,
                    "PostgreSQL TLS write failed: " + drained.error().message()));
                return Action::complete(std::move(*state.result));
            }
        }
        if (tls->rx_triggered_tx_sent < tls->rx_triggered_tx.size()) {
            return Action::wait_write(tls->rx_triggered_tx.data() + tls->rx_triggered_tx_sent,
                                      tls->rx_triggered_tx.size() - tls->rx_triggered_tx_sent);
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
            if (state.client->is_closed()) {
                set_err_fn(PostgresError(PostgresErrorType::kConnectionClosed,
                                         "PostgreSQL connection is closed"));
                return Action::complete(std::move(*state.result));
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
    set_err_fn(map_io_error(error, fallback));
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

// ======================== PostgresConnectAwaitable<Strategy> ========================

template<RingBufferBackendStrategy Strategy>
PostgresConnectAwaitable<Strategy>::PostgresConnectAwaitable(
    AsyncPostgresClient<Strategy>& client,
    PostgresConfig config)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, std::move(config))))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool PostgresConnectAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
PostgresConnectAwaitable<Strategy>::SharedState::SharedState(
    AsyncPostgresClient<Strategy>& client_in,
    PostgresConfig config_in)
    : client(&client_in)
    , config(std::move(config_in))
    , host(galay::kernel::IPType::IPV4, config.host, config.port)
{
    if (config.host.empty() || config.username.empty() || config.port == 0 || !host.valid()) {
        result = std::unexpected(PostgresError(
            PostgresErrorType::kInvalidParam,
            "PostgreSQL async connect requires an IPv4 address, username, and port"));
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
    }
}

template<RingBufferBackendStrategy Strategy>
PostgresConnectAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void PostgresConnectAwaitable<Strategy>::Machine::set_error(PostgresError error) noexcept
{
    m_state.client->set_closed(true);
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void PostgresConnectAwaitable<Strategy>::Machine::set_io_error(
    const galay::kernel::IOError& error,
    PostgresErrorType fallback) noexcept
{
    PostgresError mapped = detail::map_io_error(error, fallback);
    if (detail::invalidates_connection(error)) {
        set_error(std::move(mapped));
        return;
    }
    m_state.result = std::unexpected(std::move(mapped));
    m_state.phase = Phase::Invalid;
}

template<RingBufferBackendStrategy Strategy>
void PostgresConnectAwaitable<Strategy>::Machine::complete_success() noexcept
{
    m_state.client->set_closed(false);
    m_state.phase = Phase::Done;
    m_state.result = std::optional<bool>(true);
}

template<RingBufferBackendStrategy Strategy>
bool PostgresConnectAwaitable<Strategy>::Machine::prepare_read_window()
{
    PostgresError error(PostgresErrorType::kInternal);
    if (!detail::prepare_read_window(
            *m_state.client, m_state.read_iovecs, m_state.read_iov_count, error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, PostgresError>
PostgresConnectAwaitable<Strategy>::Machine::parse_from_ring_buffer()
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
            m_state.client->ring_buffer().consume(message.consumed);

            switch (authentication->kind) {
            case protocol::AuthRequestKind::Ok:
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
                m_state.auth_stage = AuthStage::AwaitAuthRequest;
                continue;
            }
            case protocol::AuthRequestKind::Md5Password: {
                if (authentication->data.size() != 4) {
                    return std::unexpected(detail::protocol_error(
                        "Malformed PostgreSQL MD5 authentication salt"));
                }
                std::array<uint8_t, 4> salt{};
                std::memcpy(salt.data(), authentication->data.data(), salt.size());
                return send_auth_packet(
                    m_state.client->encoder().encode_password_message(
                        protocol::md5_password(m_state.config.username, m_state.config.password, salt)),
                    AuthStage::AwaitAuthRequest,
                    nullptr);
            }
            case protocol::AuthRequestKind::CleartextPassword:
                return send_auth_packet(
                    m_state.client->encoder().encode_password_message(m_state.config.password),
                    AuthStage::AwaitAuthRequest,
                    nullptr);
            default:
                return std::unexpected(PostgresError(
                    PostgresErrorType::kAuth,
                    "Unsupported PostgreSQL authentication method"));
            }
        }

        if (message.type == protocol::kMsgParameterStatus ||
            message.type == protocol::kMsgBackendKeyData) {
            if (auto common = detail::consume_common_message(*m_state.client, message); !common) {
                return std::unexpected(common.error());
            }
            m_state.client->ring_buffer().consume(message.consumed);
            continue;
        }
        if (message.type == protocol::kMsgNoticeResponse) {
            m_state.client->ring_buffer().consume(message.consumed);
            continue;
        }
        if (message.type == protocol::kMsgErrorResponse) {
            auto fields = m_state.client->parser().parse_error_response(
                message.payload, message.payload_len);
            m_state.client->ring_buffer().consume(message.consumed);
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
            m_state.phase = Phase::StartupComplete;
            return true;
        }
        return std::unexpected(detail::protocol_error("Unexpected PostgreSQL message during startup"));
    }
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename PostgresConnectAwaitable<Strategy>::Result>
PostgresConnectAwaitable<Strategy>::Machine::advance()
{
    using Action = galay::kernel::MachineAction<result_type>;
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
        m_state.client->clear_tls();
        m_state.client->ring_buffer().clear();
        m_state.client->m_server_parameters.clear();
        m_state.client->m_backend_key_data.reset();
        m_state.client->set_transaction_status('I');
        m_state.client->set_closed(true);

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
}

template<RingBufferBackendStrategy Strategy>
void PostgresConnectAwaitable<Strategy>::Machine::on_connect(
    std::expected<void, galay::kernel::IOError> result)
{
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
}

template<RingBufferBackendStrategy Strategy>
void PostgresConnectAwaitable<Strategy>::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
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
        m_state.tls_handshake_want_read = false;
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
}

template<RingBufferBackendStrategy Strategy>
void PostgresConnectAwaitable<Strategy>::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    detail::handle_command_write(
        std::move(result), m_state, "PostgreSQL startup send returned zero bytes",
        [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
        [this](PostgresError err) { set_error(std::move(err)); });
}

// ======================== PostgresQueryAwaitable<Strategy> ========================

template<RingBufferBackendStrategy Strategy>
PostgresQueryAwaitable<Strategy>::PostgresQueryAwaitable(
    AsyncPostgresClient<Strategy>& client,
    std::string_view sql,
    PostgresRowViewCallback row_view_callback)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, sql, std::move(row_view_callback))))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool PostgresQueryAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
PostgresQueryAwaitable<Strategy>::SharedState::SharedState(
    AsyncPostgresClient<Strategy>& client_in,
    std::string_view sql,
    PostgresRowViewCallback row_view_callback_in)
    : client(&client_in)
    , encoded_cmd(client_in.encoder().encode_query(sql))
    , row_view_callback(std::move(row_view_callback_in))
{
    if (client_in.is_closed()) {
        result = std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                               "PostgreSQL connection is closed"));
        phase = Phase::Invalid;
    } else if (encoded_cmd.empty()) {
        result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                               "Invalid PostgreSQL query"));
        phase = Phase::Invalid;
    } else if (!row_view_callback && client_in.async_config().result_row_reserve_hint != 0) {
        result_set.reserve_rows(client_in.async_config().result_row_reserve_hint);
    }
}

template<RingBufferBackendStrategy Strategy>
PostgresQueryAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void PostgresQueryAwaitable<Strategy>::Machine::set_error(PostgresError error) noexcept
{
    detail::set_machine_error(m_state, std::move(error), Phase::Invalid);
}

template<RingBufferBackendStrategy Strategy>
void PostgresQueryAwaitable<Strategy>::Machine::set_io_error(
    const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept
{
    detail::set_machine_io_error(m_state, error, fallback, [this](PostgresError err) { set_error(std::move(err)); });
}

template<RingBufferBackendStrategy Strategy>
bool PostgresQueryAwaitable<Strategy>::Machine::prepare_read_window()
{
    return detail::prepare_machine_read_window(m_state, [this](PostgresError err) { set_error(std::move(err)); });
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, PostgresError>
PostgresQueryAwaitable<Strategy>::Machine::parse_from_ring_buffer()
{
    return detail::parse_single_result_stream(
        *m_state.client, m_state.result_set, m_state.row_view_callback,
        m_state.pending_error, m_state.result, false,
        [this] { m_state.phase = Phase::Done; });
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename PostgresQueryAwaitable<Strategy>::Result>
PostgresQueryAwaitable<Strategy>::Machine::advance()
{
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
}

template<RingBufferBackendStrategy Strategy>
void PostgresQueryAwaitable<Strategy>::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    detail::handle_command_read(
        std::move(result), m_state, "Connection closed during PostgreSQL query",
        [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
        [this](PostgresError err) { set_error(std::move(err)); });
}

template<RingBufferBackendStrategy Strategy>
void PostgresQueryAwaitable<Strategy>::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    detail::handle_command_write(
        std::move(result), m_state, "PostgreSQL query send returned zero bytes",
        [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
        [this](PostgresError err) { set_error(std::move(err)); });
}

// ======================== PostgresPrepareAwaitable<Strategy> ========================

template<RingBufferBackendStrategy Strategy>
typename PostgresPrepareAwaitable<Strategy>::PrepareResult
PostgresPrepareAwaitable<Strategy>::PrepareResult::clone() const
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

template<RingBufferBackendStrategy Strategy>
PostgresPrepareAwaitable<Strategy>::PostgresPrepareAwaitable(
    AsyncPostgresClient<Strategy>& client,
    std::string_view name,
    std::string_view sql,
    std::span<const uint32_t> parameter_types)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, name, sql, parameter_types)))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool PostgresPrepareAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
PostgresPrepareAwaitable<Strategy>::SharedState::SharedState(
    AsyncPostgresClient<Strategy>& client_in,
    std::string_view name,
    std::string_view sql,
    std::span<const uint32_t> parameter_types)
    : client(&client_in)
{
    prepare_result.statement_name.assign(name);
    if (client->is_closed()) {
        result = std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                               "PostgreSQL connection is closed"));
        phase = Phase::Invalid;
        return;
    }

    std::string parse = client->encoder().encode_parse(name, sql, parameter_types);
    std::string describe = client->encoder().encode_describe_statement(name);
    std::string sync = client->encoder().encode_sync();
    if (parse.empty() || describe.empty() || sync.empty()) {
        result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                               "Invalid PostgreSQL prepared statement"));
        phase = Phase::Invalid;
        return;
    }
    parse += describe;
    parse += sync;
    encoded_cmd = std::move(parse);
}

template<RingBufferBackendStrategy Strategy>
PostgresPrepareAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void PostgresPrepareAwaitable<Strategy>::Machine::set_error(PostgresError error) noexcept
{
    m_state.client->erase_prepared_fields(m_state.prepare_result.statement_name);
    detail::set_machine_error(m_state, std::move(error), Phase::Invalid);
}

template<RingBufferBackendStrategy Strategy>
void PostgresPrepareAwaitable<Strategy>::Machine::set_io_error(
    const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept
{
    detail::set_machine_io_error(m_state, error, fallback, [this](PostgresError err) { set_error(std::move(err)); });
}

template<RingBufferBackendStrategy Strategy>
bool PostgresPrepareAwaitable<Strategy>::Machine::prepare_read_window()
{
    return detail::prepare_machine_read_window(m_state, [this](PostgresError err) { set_error(std::move(err)); });
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, PostgresError>
PostgresPrepareAwaitable<Strategy>::Machine::parse_from_ring_buffer()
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
        case protocol::kMsgNoticeResponse:
            break;
        case protocol::kMsgParameterStatus:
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
        m_state.client->ring_buffer().consume(message.consumed);
    }
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename PostgresPrepareAwaitable<Strategy>::Result>
PostgresPrepareAwaitable<Strategy>::Machine::advance()
{
    return detail::advance_command_machine<result_type>(
        m_state, m_state.encoded_cmd, m_has_io_scheduler,
        Phase::Invalid, Phase::SendCommand, Phase::Receiving, Phase::Done,
        "PostgreSQL prepare machine entered invalid state",
        "Unknown PostgreSQL prepare machine state",
        [this] { return parse_from_ring_buffer(); },
        [this] { return prepare_read_window(); },
        [this](PostgresError err) { set_error(std::move(err)); },
        [] {});
}

template<RingBufferBackendStrategy Strategy>
void PostgresPrepareAwaitable<Strategy>::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    detail::handle_command_read(
        std::move(result), m_state, "Connection closed during PostgreSQL prepare",
        [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
        [this](PostgresError err) { set_error(std::move(err)); });
}

template<RingBufferBackendStrategy Strategy>
void PostgresPrepareAwaitable<Strategy>::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    detail::handle_command_write(
        std::move(result), m_state, "PostgreSQL prepare send returned zero bytes",
        [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
        [this](PostgresError err) { set_error(std::move(err)); });
}

// ======================== PostgresExecuteAwaitable<Strategy> ========================

template<RingBufferBackendStrategy Strategy>
PostgresExecuteAwaitable<Strategy>::PostgresExecuteAwaitable(
    AsyncPostgresClient<Strategy>& client,
    std::string_view name,
    std::span<const std::optional<std::string_view>> params,
    PostgresRowViewCallback row_view_callback)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, name, params, std::move(row_view_callback))))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool PostgresExecuteAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
PostgresExecuteAwaitable<Strategy>::SharedState::SharedState(
    AsyncPostgresClient<Strategy>& client_in,
    std::string_view name,
    std::span<const std::optional<std::string_view>> params,
    PostgresRowViewCallback row_view_callback_in)
    : client(&client_in)
    , row_view_callback(std::move(row_view_callback_in))
{
    if (client->is_closed()) {
        result = std::unexpected(PostgresError(PostgresErrorType::kConnectionClosed,
                                               "PostgreSQL connection is closed"));
        phase = Phase::Invalid;
        return;
    }

    if (const auto* cached_fields = client->find_prepared_fields(name); cached_fields != nullptr) {
        encoded_cmd = client->encoder().encode_bind_execute_sync(name, params);
        for (const auto& field : *cached_fields) {
            result_set.add_field(field.clone());
        }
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
}

template<RingBufferBackendStrategy Strategy>
PostgresExecuteAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void PostgresExecuteAwaitable<Strategy>::Machine::set_error(PostgresError error) noexcept
{
    detail::set_machine_error(m_state, std::move(error), Phase::Invalid);
}

template<RingBufferBackendStrategy Strategy>
void PostgresExecuteAwaitable<Strategy>::Machine::set_io_error(
    const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept
{
    detail::set_machine_io_error(m_state, error, fallback, [this](PostgresError err) { set_error(std::move(err)); });
}

template<RingBufferBackendStrategy Strategy>
bool PostgresExecuteAwaitable<Strategy>::Machine::prepare_read_window()
{
    return detail::prepare_machine_read_window(m_state, [this](PostgresError err) { set_error(std::move(err)); });
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, PostgresError>
PostgresExecuteAwaitable<Strategy>::Machine::parse_from_ring_buffer()
{
    return detail::parse_single_result_stream(
        *m_state.client, m_state.result_set, m_state.row_view_callback,
        m_state.pending_error, m_state.result, true,
        [this] { m_state.phase = Phase::Done; });
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename PostgresExecuteAwaitable<Strategy>::Result>
PostgresExecuteAwaitable<Strategy>::Machine::advance()
{
    return detail::advance_command_machine<result_type>(
        m_state, m_state.encoded_cmd, m_has_io_scheduler,
        Phase::Invalid, Phase::SendCommand, Phase::Receiving, Phase::Done,
        "PostgreSQL execute machine entered invalid state",
        "Unknown PostgreSQL execute machine state",
        [this] { return parse_from_ring_buffer(); },
        [this] { return prepare_read_window(); },
        [this](PostgresError err) { set_error(std::move(err)); },
        [] {});
}

template<RingBufferBackendStrategy Strategy>
void PostgresExecuteAwaitable<Strategy>::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    detail::handle_command_read(
        std::move(result), m_state, "Connection closed during PostgreSQL execute",
        [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
        [this](PostgresError err) { set_error(std::move(err)); });
}

template<RingBufferBackendStrategy Strategy>
void PostgresExecuteAwaitable<Strategy>::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    detail::handle_command_write(
        std::move(result), m_state, "PostgreSQL execute send returned zero bytes",
        [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
        [this](PostgresError err) { set_error(std::move(err)); });
}

// ======================== PostgresPipelineAwaitable<Strategy> ========================

template<RingBufferBackendStrategy Strategy>
PostgresPipelineAwaitable<Strategy>::PostgresPipelineAwaitable(
    AsyncPostgresClient<Strategy>& client,
    std::span<const protocol::PostgresCommandView> commands)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  client.socket().controller(),
                  Machine(SharedState(client, commands)))
                  .build())
{
}

template<RingBufferBackendStrategy Strategy>
bool PostgresPipelineAwaitable<Strategy>::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

template<RingBufferBackendStrategy Strategy>
PostgresPipelineAwaitable<Strategy>::SharedState::SharedState(
    AsyncPostgresClient<Strategy>& client_in,
    std::span<const protocol::PostgresCommandView> commands)
    : client(&client_in)
{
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
    size_t bytes = 0;
    for (const auto& command : commands) {
        if (command.encoded.empty()) {
            phase = Phase::Invalid;
            result = std::unexpected(PostgresError(PostgresErrorType::kInvalidParam,
                                                   "Pipeline contains an empty command"));
            return;
        }
        bytes += command.encoded.size();
        if (command.kind == protocol::PostgresCommandKind::Query ||
            command.kind == protocol::PostgresCommandKind::Sync) {
            ++expected_ready;
        }
    }
    if (expected_ready == 0) {
        phase = Phase::Invalid;
        result = std::unexpected(PostgresError(
            PostgresErrorType::kInvalidParam,
            "PostgreSQL pipeline must contain Query or Sync boundaries"));
        return;
    }
    encoded_commands.reserve(bytes);
    for (const auto& command : commands) {
        encoded_commands.append(command.encoded);
    }
    results.reserve(expected_ready);
    if (client->async_config().result_row_reserve_hint != 0) {
        current_result.reserve_rows(client->async_config().result_row_reserve_hint);
    }
}

template<RingBufferBackendStrategy Strategy>
PostgresPipelineAwaitable<Strategy>::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

template<RingBufferBackendStrategy Strategy>
void PostgresPipelineAwaitable<Strategy>::Machine::set_error(PostgresError error) noexcept
{
    detail::set_machine_error(m_state, std::move(error), Phase::Invalid);
}

template<RingBufferBackendStrategy Strategy>
void PostgresPipelineAwaitable<Strategy>::Machine::set_io_error(
    const galay::kernel::IOError& error, PostgresErrorType fallback) noexcept
{
    detail::set_machine_io_error(m_state, error, fallback, [this](PostgresError err) { set_error(std::move(err)); });
}

template<RingBufferBackendStrategy Strategy>
bool PostgresPipelineAwaitable<Strategy>::Machine::prepare_read_window()
{
    return detail::prepare_machine_read_window(m_state, [this](PostgresError err) { set_error(std::move(err)); });
}

template<RingBufferBackendStrategy Strategy>
std::expected<bool, PostgresError>
PostgresPipelineAwaitable<Strategy>::Machine::parse_from_ring_buffer()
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
            auto fields = m_state.client->parser().parse_row_description(
                message.payload, message.payload_len);
            if (!fields) {
                return std::unexpected(detail::protocol_error("Malformed RowDescription"));
            }
            detail::append_fields(m_state.current_result, std::move(*fields));
            break;
        }
        case protocol::kMsgDataRow:
            if (auto r = detail::apply_data_row(
                    *m_state.client, message, m_state.current_result, nullptr);
                !r) {
                return std::unexpected(std::move(r.error()));
            }
            break;
        case protocol::kMsgCommandComplete:
            if (auto r = detail::apply_command_complete(
                    *m_state.client, message, m_state.current_result);
                !r) {
                return std::unexpected(std::move(r.error()));
            }
            break;
        case protocol::kMsgParseComplete:
        case protocol::kMsgBindComplete:
        case protocol::kMsgNoData:
        case protocol::kMsgPortalSuspended:
        case protocol::kMsgCloseComplete:
        case protocol::kMsgEmptyQueryResponse:
        case protocol::kMsgNoticeResponse:
            break;
        case protocol::kMsgParameterStatus:
            if (auto common = detail::consume_common_message(*m_state.client, message); !common) {
                return std::unexpected(common.error());
            }
            break;
        case protocol::kMsgErrorResponse:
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
            m_state.results.push_back(std::move(m_state.current_result));
            if (++m_state.completed_ready >= m_state.expected_ready) {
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
        m_state.client->ring_buffer().consume(message.consumed);
    }
    return true;
}

template<RingBufferBackendStrategy Strategy>
galay::kernel::MachineAction<typename PostgresPipelineAwaitable<Strategy>::Result>
PostgresPipelineAwaitable<Strategy>::Machine::advance()
{
    return detail::advance_command_machine<result_type>(
        m_state, m_state.encoded_commands, m_has_io_scheduler,
        Phase::Invalid, Phase::SendCommands, Phase::Receiving, Phase::Done,
        "PostgreSQL pipeline machine entered invalid state",
        "Unknown PostgreSQL pipeline machine state",
        [this] { return parse_from_ring_buffer(); },
        [this] { return prepare_read_window(); },
        [this](PostgresError err) { set_error(std::move(err)); },
        [] {});
}

template<RingBufferBackendStrategy Strategy>
void PostgresPipelineAwaitable<Strategy>::Machine::on_read(
    std::expected<size_t, galay::kernel::IOError> result)
{
    detail::handle_command_read(
        std::move(result), m_state, "Connection closed during PostgreSQL pipeline",
        [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
        [this](PostgresError err) { set_error(std::move(err)); });
}

template<RingBufferBackendStrategy Strategy>
void PostgresPipelineAwaitable<Strategy>::Machine::on_write(
    std::expected<size_t, galay::kernel::IOError> result)
{
    detail::handle_command_write(
        std::move(result), m_state, "PostgreSQL pipeline send returned zero bytes",
        [this](const galay::kernel::IOError& err, PostgresErrorType fb) { set_io_error(err, fb); },
        [this](PostgresError err) { set_error(std::move(err)); });
}

} // namespace galay::postgres::details

#endif // GALAY_POSTGRES_DETAILS_AWAITABLE_INL
