#ifndef GALAY_MYSQL_DETAILS_AWAITABLE_INL
#define GALAY_MYSQL_DETAILS_AWAITABLE_INL

#include "../base/mysql_log.h"
#include "../protoc/builder.h"
#include "packet_codec_internal.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <sys/uio.h>
#include <utility>

#if defined(GALAY_SSL_FEATURE_ENABLED)
#include "../../galay-ssl/ssl/ssl_bio_codec.h"
#endif

namespace galay::mysql
{

struct AsyncMysqlClient::TlsState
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

namespace detail
{

constexpr const char* kAwaitableInternalErrorMsg = "internal error";

inline bool invalidates_mysql_connection(const IOError& error) noexcept
{
    return !IOError::contains(error.code(), galay::kernel::kNotReady) &&
           !IOError::contains(error.code(), galay::kernel::kNotRunningOnIOScheduler);
}

inline bool invalidates_mysql_connection(const MysqlError& error) noexcept
{
    switch (error.type()) {
    case MysqlErrorType::kConnection:
    case MysqlErrorType::kAuth:
    case MysqlErrorType::kProtocol:
    case MysqlErrorType::kTimeout:
    case MysqlErrorType::kSend:
    case MysqlErrorType::kRecv:
    case MysqlErrorType::kConnectionClosed:
    case MysqlErrorType::kBufferOverflow:
        return true;
    default:
        return false;
    }
}

#if defined(GALAY_SSL_FEATURE_ENABLED)
inline std::expected<void, MysqlError>
decrypt_tls_into(galay::ssl::SslMemoryBioSession& tls,
                 MysqlRingBuffer& ring_buffer)
{
    auto dec = tls.decrypt_into(ring_buffer);
    if (!dec) {
        return std::unexpected(MysqlError(
            MysqlErrorType::kRecv, "MySQL TLS read failed: " + dec.error().message()));
    }
    if (!*dec) {
        return std::unexpected(MysqlError(
            MysqlErrorType::kConnectionClosed, "MySQL TLS peer closed connection"));
    }
    return {};
}

inline std::expected<void, MysqlError>
feed_tls_ciphertext(galay::ssl::SslMemoryBioSession& tls, size_t n)
{
    if (auto fed = tls.feed_ciphertext(n); !fed) {
        return std::unexpected(MysqlError(
            MysqlErrorType::kRecv, "MySQL TLS feed failed: " + fed.error().message()));
    }
    return {};
}
#endif

inline bool prepare_client_read_window(AsyncMysqlClient& client,
                                       std::array<struct iovec, 2>& iovecs,
                                       size_t& count,
                                       MysqlError& error)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state(); tls != nullptr && (tls->active || !tls->peer_closed)) {
        if (tls->active) {
            if (tls->peer_closed) {
                error = MysqlError(MysqlErrorType::kConnectionClosed,
                                   "MySQL TLS peer closed connection");
                return false;
            }
            if (client.ring_buffer().writable() == 0) {
                error = MysqlError(MysqlErrorType::kBufferOverflow,
                                   "MySQL TLS response exceeds receive buffer capacity");
                return false;
            }
        }
        iovecs[0].iov_base = tls->rx_cipher.data();
        iovecs[0].iov_len = tls->rx_cipher.size();
        count = 1;
        return true;
    }
#endif
    count = client.ring_buffer().get_write_iovecs(iovecs.data(), iovecs.size());
    if (count != 0) {
        return true;
    }
    error = MysqlError(MysqlErrorType::kBufferOverflow,
                       "MySQL response exceeds receive buffer capacity");
    return false;
}

template<typename ParseFn>
inline std::expected<bool, MysqlError>
parse_and_drain_tls([[maybe_unused]] AsyncMysqlClient& client, ParseFn&& parse_fn)
{
    while (true) {
        auto parsed = parse_fn();
        if (!parsed.has_value() || parsed.value()) {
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

inline std::expected<void, MysqlError>
consume_client_read_bytes(AsyncMysqlClient& client, size_t n)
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

inline std::expected<void, MysqlError>
encrypt_client_outbound([[maybe_unused]] AsyncMysqlClient& client,
                        [[maybe_unused]] std::string& payload)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state(); tls != nullptr && tls->active) {
        if (auto enc = tls->encrypt_with_scratch(payload); !enc) {
            client.set_closed(true);
            return std::unexpected(MysqlError(
                MysqlErrorType::kSend, "MySQL TLS write failed: " + enc.error().message()));
        }
    }
#endif
    return {};
}

template<typename SetSendErrFn, typename SetErrFn>
inline bool try_handle_tls_rx_write(
    [[maybe_unused]] AsyncMysqlClient& client,
    [[maybe_unused]] const std::expected<size_t, IOError>& result,
    [[maybe_unused]] SetSendErrFn&& set_send_err,
    [[maybe_unused]] SetErrFn&& set_err)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = client.tls_state();
        tls != nullptr && tls->active && tls->has_pending_rx_triggered_tx()) {
        if (!result.has_value()) {
            set_send_err(result.error());
            return true;
        }
        if (result.value() == 0) {
            set_err(MysqlError(MysqlErrorType::kSend, "Send returned 0 bytes"));
            return true;
        }
        tls->advance_rx_triggered_tx(result.value());
        return true;
    }
#endif
    return false;
}

inline MysqlErrorType map_awaitable_io_error_type(const IOError& io_error,
                                                  MysqlErrorType fallback_type) noexcept
{
    if (IOError::contains(io_error.code(), galay::kernel::kTimeout)) {
        return MysqlErrorType::kTimeout;
    }
    if (IOError::contains(io_error.code(), galay::kernel::kDisconnectError) ||
        IOError::contains(io_error.code(), galay::kernel::kClosed)) {
        return MysqlErrorType::kConnectionClosed;
    }
    if (IOError::contains(io_error.code(), galay::kernel::kNotReady) ||
        IOError::contains(io_error.code(), galay::kernel::kNotRunningOnIOScheduler)) {
        return MysqlErrorType::kInternal;
    }
    return fallback_type;
}

inline MysqlError map_awaitable_io_error(const IOError& io_error,
                                         MysqlErrorType fallback_type) noexcept
{
    const MysqlErrorType type = map_awaitable_io_error_type(io_error, fallback_type);
    try {
        return MysqlError(type, io_error.message());
    } catch (...) {
        return MysqlError(type);
    }
}

inline MysqlError make_not_on_io_scheduler_error() noexcept
{
    try {
        return MysqlError(MysqlErrorType::kInternal,
                          IOError(galay::kernel::kNotRunningOnIOScheduler, 0).message());
    } catch (...) {
        return MysqlError(MysqlErrorType::kInternal, "not on IO");
    }
}

inline MysqlError make_in_flight_io_error() noexcept
{
    try {
        return MysqlError(MysqlErrorType::kInternal,
                          IOError(galay::kernel::kNotReady, 0).message());
    } catch (...) {
        return MysqlError(MysqlErrorType::kInternal, "IO in flight");
    }
}

template<typename StateT, typename PhaseT>
inline bool bind_command_controller_on_io_scheduler(
    StateT& state,
    PhaseT invalid_phase,
    galay::kernel::IOController*& controller_out) noexcept
{
    if (state.result.has_value()) {
        controller_out = nullptr;
        return false;
    }
    if (state.client == nullptr) {
        state.result = std::unexpected(
            MysqlError(MysqlErrorType::kConnectionClosed, "MySQL closed"));
        state.phase = invalid_phase;
        controller_out = nullptr;
        return false;
    }
    if (state.client->close_generation() != state.expected_generation ||
        state.client->is_closed()) {
        state.client = nullptr;
        state.result = std::unexpected(
            MysqlError(MysqlErrorType::kConnectionClosed, "MySQL closed"));
        state.phase = invalid_phase;
        controller_out = nullptr;
        return false;
    }
    if (state.client->has_in_flight_io() ||
        state.client->has_dns_in_flight()) {
        state.client = nullptr;
        state.result = std::unexpected(make_in_flight_io_error());
        state.phase = invalid_phase;
        controller_out = nullptr;
        return false;
    }
    auto* ctrl = state.client->socket().controller();
    if (ctrl == nullptr || ctrl->m_handle == GHandle::invalid()) {
        state.client = nullptr;
        state.result = std::unexpected(
            MysqlError(MysqlErrorType::kConnectionClosed, "MySQL closed"));
        state.phase = invalid_phase;
        controller_out = nullptr;
        return false;
    }
    controller_out = ctrl;
    return true;
}

template<typename StateT, typename PhaseT>
inline void fail_command_not_on_io_scheduler(StateT& state, PhaseT invalid_phase) noexcept
{
    state.client = nullptr;
    state.result = std::unexpected(make_not_on_io_scheduler_error());
    state.phase = invalid_phase;
}

template<typename StateT, typename PhaseT>
inline void fail_command_internal_error(StateT& state, PhaseT invalid_phase) noexcept
{
    if (state.client != nullptr &&
        (state.outbound_ready || state.client->has_pending_large_frame())) {
        state.client->set_closed(true);
    }
    state.client = nullptr;
    state.result = std::unexpected(MysqlError(MysqlErrorType::kInternal, kAwaitableInternalErrorMsg));
    state.phase = invalid_phase;
}

template<typename StateT, typename PhaseT>
inline void poison_command_state_if_unfinished(StateT& state, PhaseT done_phase) noexcept
{
    if (state.client != nullptr &&
        state.outbound_ready &&
        state.phase != done_phase &&
        !state.result.has_value() &&
        state.client->close_generation() == state.expected_generation) {
        state.client->set_closed(true);
    }
}

/**
 * @brief 提取下一个逻辑 MySQL 数据包（零拷贝快路径 + 大帧溢出缓冲 + 0xFFFFFF 多包重组）
 */
inline std::expected<std::optional<protocol::MysqlParser::PacketView>, MysqlError>
extract_next_packet(AsyncMysqlClient& client, size_t& consumed)
{
    using Access = typename AsyncMysqlClient::InboundLargeFrameAccess;
    return extract_next_packet_from_ring(
        client.ring_buffer(),
        client.parse_scratch(),
        Access::buf(client),
        Access::phys_remaining(client),
        Access::seq_id(client),
        Access::need_continuation(client),
        Access::in_large_frame(client),
        Access::ready(client),
        client.effective_max_packet_size(),
        consumed);
}

inline MysqlError parse_err_and_consume(AsyncMysqlClient& client,
                                        const protocol::MysqlParser::PacketView& pkt,
                                        uint32_t caps,
                                        size_t consumed,
                                        MysqlErrorType parsed_type,
                                        MysqlErrorType fallback_type,
                                        const char* fallback_msg)
{
    auto err = client.parser().parse_err(pkt.payload, pkt.payload_len, caps);
    client.consume_extracted_packet(consumed);
    if (err) {
        return MysqlError(parsed_type, err->error_code, err->error_message);
    }
    return MysqlError(fallback_type, fallback_msg);
}

inline MysqlField make_mysql_field(protocol::ColumnDefinitionPacket&& col,
                                   bool with_table_metadata)
{
    MysqlField field(std::move(col.name),
                     static_cast<MysqlFieldType>(col.column_type),
                     col.flags,
                     col.column_length,
                     col.decimals);
    if (with_table_metadata) {
        field.set_catalog(std::move(col.catalog));
        field.set_schema(std::move(col.schema));
        field.set_table(std::move(col.table));
        field.set_org_table(std::move(col.org_table));
        field.set_org_name(std::move(col.org_name));
        field.set_character_set(col.character_set);
    }
    return field;
}

inline std::expected<void, MysqlError>
parse_and_add_text_row(AsyncMysqlClient& client,
                       const protocol::MysqlParser::PacketView& pkt,
                       size_t consumed,
                       uint64_t column_count,
                       MysqlResultSet& result_set)
{
    const auto err = client.parser().parse_text_row_into_result(
        pkt.payload, pkt.payload_len, static_cast<size_t>(column_count), result_set);
    client.consume_extracted_packet(consumed);
    if (err != protocol::ParseError::kSuccess) {
        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse text row"));
    }
    return {};
}

enum class ResultSetPacketStep : uint8_t {
    kContinue,
    kComplete,
};

template<typename PhaseT, typename RowParseFn>
inline std::expected<ResultSetPacketStep, MysqlError>
step_result_set_packet(AsyncMysqlClient& client,
                       const protocol::MysqlParser::PacketView& pkt,
                       size_t consumed,
                       PhaseT& phase,
                       PhaseT receiving_header,
                       PhaseT receiving_columns,
                       PhaseT receiving_column_eof,
                       PhaseT receiving_rows,
                       MysqlResultSet& result_set,
                       uint64_t& column_count,
                       size_t& columns_received,
                       bool copy_ok_info,
                       const char* header_err_fallback,
                       const char* row_err_fallback,
                       RowParseFn&& parse_row)
{
    if (pkt.payload_len == 0) {
        client.consume_extracted_packet(consumed);
        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Unexpected empty MySQL packet"));
    }
    const uint8_t first_byte = static_cast<uint8_t>(pkt.payload[0]);
    const uint32_t caps = client.server_capabilities();

    if (phase == receiving_header) {
        if (first_byte == 0xFF) {
            return std::unexpected(parse_err_and_consume(
                client, pkt, caps, consumed,
                MysqlErrorType::kServer, MysqlErrorType::kProtocol, header_err_fallback));
        }
        if (first_byte == 0x00) {
            auto ok = client.parser().parse_ok(pkt.payload, pkt.payload_len, caps);
            client.consume_extracted_packet(consumed);
            if (!ok) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse OK packet"));
            }
            result_set.set_affected_rows(ok->affected_rows);
            result_set.set_last_insert_id(ok->last_insert_id);
            result_set.set_warnings(ok->warnings);
            result_set.set_status_flags(ok->status_flags);
            if (copy_ok_info) {
                result_set.set_info(std::move(ok->info));
            }
            client.update_status_flags(ok->status_flags);
            return ResultSetPacketStep::kComplete;
        }
        if (first_byte == 0xFB) {
            client.consume_extracted_packet(consumed);
            return std::unexpected(
                MysqlError(MysqlErrorType::kProtocol, "MySQL LOCAL INFILE request is not supported"));
        }

        size_t int_consumed = 0;
        auto col_count = protocol::read_len_enc_int(pkt.payload, pkt.payload_len, int_consumed);
        client.consume_extracted_packet(consumed);
        if (!col_count || col_count.value() == 0 || col_count.value() > 65535 ||
            int_consumed != pkt.payload_len) {
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Invalid result-set column count"));
        }
        column_count = col_count.value();
        columns_received = 0;
        result_set.reserve_fields(static_cast<size_t>(column_count));
        phase = receiving_columns;
        return ResultSetPacketStep::kContinue;
    }

    if (phase == receiving_columns) {
        auto col = client.parser().parse_column_definition(pkt.payload, pkt.payload_len);
        client.consume_extracted_packet(consumed);
        if (!col) {
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse column definition"));
        }
        result_set.add_field(make_mysql_field(std::move(*col), true));
        if (++columns_received >= column_count) {
            phase = (caps & protocol::CLIENT_DEPRECATE_EOF) ? receiving_rows : receiving_column_eof;
        }
        return ResultSetPacketStep::kContinue;
    }

    if (phase == receiving_column_eof) {
        if (first_byte == 0xFF) {
            return std::unexpected(parse_err_and_consume(
                client, pkt, caps, consumed,
                MysqlErrorType::kServer, MysqlErrorType::kProtocol, header_err_fallback));
        }
        auto eof = client.parser().parse_eof(pkt.payload, pkt.payload_len);
        client.consume_extracted_packet(consumed);
        if (!eof) {
            return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse column EOF packet"));
        }
        client.update_status_flags(eof->status_flags);
        phase = receiving_rows;
        return ResultSetPacketStep::kContinue;
    }

    if (phase == receiving_rows) {
        const bool deprecate_eof = (caps & protocol::CLIENT_DEPRECATE_EOF) != 0;
        const bool is_eof_or_ok = first_byte == 0xFE &&
            (deprecate_eof
                ? (pkt.payload_len < protocol::MYSQL_MAX_PACKET_SIZE)
                : (pkt.payload_len < 9U));
        if (is_eof_or_ok) {
            if (deprecate_eof) {
                auto ok = client.parser().parse_ok(pkt.payload, pkt.payload_len, caps);
                client.consume_extracted_packet(consumed);
                if (!ok) {
                    return std::unexpected(
                        MysqlError(MysqlErrorType::kProtocol, "Failed to parse result-set OK packet"));
                }
                result_set.set_warnings(ok->warnings);
                result_set.set_status_flags(ok->status_flags);
                client.update_status_flags(ok->status_flags);
            } else {
                auto eof = client.parser().parse_eof(pkt.payload, pkt.payload_len);
                client.consume_extracted_packet(consumed);
                if (!eof) {
                    return std::unexpected(
                        MysqlError(MysqlErrorType::kProtocol, "Failed to parse result-set EOF packet"));
                }
                result_set.set_warnings(eof->warnings);
                result_set.set_status_flags(eof->status_flags);
                client.update_status_flags(eof->status_flags);
            }
            return ResultSetPacketStep::kComplete;
        }
        if (first_byte == 0xFF) {
            return std::unexpected(parse_err_and_consume(
                client, pkt, caps, consumed,
                MysqlErrorType::kServer, MysqlErrorType::kProtocol, row_err_fallback));
        }
        if (auto row_res = parse_row(pkt, consumed); !row_res) {
            return std::unexpected(std::move(row_res.error()));
        }
        return ResultSetPacketStep::kContinue;
    }

    return std::unexpected(MysqlError(MysqlErrorType::kInternal, "Invalid result-set parser state"));
}

template<typename ResultOptT, typename PhaseT>
inline bool init_outbound_command_state(AsyncMysqlClient& client,
                                        std::string& encoded_cmd,
                                        const char* empty_err_msg,
                                        ResultOptT& result,
                                        PhaseT& phase,
                                        PhaseT invalid_phase)
{
    if (client.is_closed()) {
        result = std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                            "MySQL connection is closed"));
        phase = invalid_phase;
        return false;
    }
    if (encoded_cmd.empty()) {
        result = std::unexpected(MysqlError(MysqlErrorType::kInvalidParam, empty_err_msg));
        phase = invalid_phase;
        return false;
    }
    return true;
}

template<typename StateT, typename PhaseT>
inline void set_machine_error(StateT& state, MysqlError error, PhaseT invalid_phase) noexcept
{
    if (state.client != nullptr && invalidates_mysql_connection(error)) {
        state.client->set_closed(true);
    }
    state.result = std::unexpected(std::move(error));
    state.phase = invalid_phase;
}

template<typename StateT, typename PhaseT>
inline void set_machine_io_error(StateT& state,
                                 const IOError& io_error,
                                 MysqlErrorType fallback_type,
                                 PhaseT invalid_phase) noexcept
{
    if (state.client != nullptr && invalidates_mysql_connection(io_error)) {
        state.client->set_closed(true);
    }
    set_machine_error(state, map_awaitable_io_error(io_error, fallback_type), invalid_phase);
}

template<typename StateT, typename PhaseT>
inline bool prepare_machine_read_window(StateT& state, PhaseT invalid_phase)
{
    MysqlError error(MysqlErrorType::kInternal, "");
    if (!prepare_client_read_window(*state.client, state.read_iovecs, state.read_iov_count, error)) {
        set_machine_error(state, std::move(error), invalid_phase);
        return false;
    }
    return true;
}

template<typename ResultT, typename StateT, typename ParseFn, typename PrepFn, typename SetErrFn>
inline galay::kernel::MachineAction<ResultT>
advance_receive_phase(StateT& state,
                      ParseFn&& parse_fn,
                      PrepFn&& prepare_window,
                      SetErrFn&& set_err)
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
    if (!parsed.has_value()) {
        set_err(std::move(parsed.error()));
        return Action::complete(std::move(*state.result));
    }
    if (parsed.value()) {
        return Action::continue_();
    }
#if defined(GALAY_SSL_FEATURE_ENABLED)
    if (auto* tls = state.client->tls_state(); tls != nullptr && tls->active) {
        auto pending = tls->drain_rx_triggered_tx();
        if (!pending) {
            state.client->set_closed(true);
            set_err(MysqlError(MysqlErrorType::kSend,
                               "MySQL TLS write failed: " + pending.error().message()));
            return Action::complete(std::move(*state.result));
        }
        if (!pending->empty()) {
            return Action::wait_write(pending->data(), pending->size());
        }
    }
#endif
    if (!prepare_window()) {
        return Action::complete(std::move(*state.result));
    }
    return Action::wait_readv(state.read_iovecs.data(), state.read_iov_count);
}

template<typename ResultT,
         typename StateT,
         typename PhaseT,
         typename OnSentDoneFn,
         typename ParseFn,
         typename PrepFn,
         typename SetErrFn,
         typename OnDoneFn>
inline galay::kernel::MachineAction<ResultT>
advance_single_command_machine(StateT& state,
                               bool has_io_scheduler,
                               PhaseT invalid_phase,
                               PhaseT send_phase,
                               PhaseT done_phase,
                               const char* invalid_msg,
                               OnSentDoneFn&& on_sent_done,
                               ParseFn&& parse_fn,
                               PrepFn&& prep_fn,
                               SetErrFn&& set_err_fn,
                               OnDoneFn&& on_done_fn)
{
    using Action = galay::kernel::MachineAction<ResultT>;
    try {
        if (state.result.has_value()) {
            return Action::complete(std::move(*state.result));
        }
        if (!has_io_scheduler) {
            return Action::fail(IOError(galay::kernel::kNotRunningOnIOScheduler, 0));
        }
        if (state.phase == invalid_phase || state.client == nullptr) {
            set_err_fn(MysqlError(MysqlErrorType::kInternal, invalid_msg));
            return Action::complete(std::move(*state.result));
        }
        if (state.phase == send_phase) {
            if (!state.outbound_ready) {
                if (state.client->is_closed()) {
                    set_err_fn(MysqlError(MysqlErrorType::kConnectionClosed,
                                          "MySQL connection is closed"));
                    return Action::complete(std::move(*state.result));
                }
                if (state.client->ring_buffer().readable() != 0 ||
                    state.client->has_pending_large_frame()) {
                    state.client->set_closed(true);
                    set_err_fn(MysqlError(MysqlErrorType::kProtocol,
                                          "Unread MySQL bytes remain on connection before command"));
                    return Action::complete(std::move(*state.result));
                }
                if (auto enc = encrypt_client_outbound(*state.client, state.encoded_cmd); !enc) {
                    set_err_fn(std::move(enc.error()));
                    return Action::complete(std::move(*state.result));
                }
                state.outbound_ready = true;
            }
            if (state.sent >= state.encoded_cmd.size()) {
                on_sent_done();
                return Action::continue_();
            }
            return Action::wait_write(state.encoded_cmd.data() + state.sent,
                                      state.encoded_cmd.size() - state.sent);
        }
        if (state.phase == done_phase) {
            on_done_fn();
            return Action::complete(std::move(*state.result));
        }
        return advance_receive_phase<ResultT>(
            state, std::forward<ParseFn>(parse_fn),
            std::forward<PrepFn>(prep_fn), std::forward<SetErrFn>(set_err_fn));
    } catch (...) {
        fail_command_internal_error(state, invalid_phase);
        return Action::complete(std::move(*state.result));
    }
}

template<typename StateT, typename PhaseT, typename SetRecvErrFn, typename SetErrFn>
inline void handle_machine_read(std::expected<size_t, IOError> result,
                                StateT& state,
                                PhaseT invalid_phase,
                                SetRecvErrFn&& set_recv_err,
                                SetErrFn&& set_err)
{
    try {
        if (state.result.has_value()) {
            return;
        }
        if (state.client == nullptr) {
            fail_command_internal_error(state, invalid_phase);
            return;
        }
        if (!result.has_value()) {
            set_recv_err(result.error());
            return;
        }
        if (result.value() == 0) {
            set_err(MysqlError(MysqlErrorType::kConnectionClosed, "Connection closed"));
            return;
        }
        if (auto consumed = consume_client_read_bytes(*state.client, result.value()); !consumed) {
            set_err(std::move(consumed.error()));
        }
    } catch (...) {
        fail_command_internal_error(state, invalid_phase);
    }
}

template<typename StateT, typename PhaseT, typename OnSentDoneFn, typename SetSendErrFn, typename SetErrFn>
inline void handle_machine_write(std::expected<size_t, IOError> result,
                                 StateT& state,
                                 PhaseT invalid_phase,
                                 OnSentDoneFn&& on_sent_done,
                                 SetSendErrFn&& set_send_err,
                                 SetErrFn&& set_err)
{
    try {
        if (state.result.has_value()) {
            return;
        }
        if (state.client == nullptr) {
            fail_command_internal_error(state, invalid_phase);
            return;
        }
        if (try_handle_tls_rx_write(*state.client, result, set_send_err, set_err)) {
            return;
        }
        if (!result.has_value()) {
            set_send_err(result.error());
            return;
        }
        if (result.value() == 0) {
            set_err(MysqlError(MysqlErrorType::kSend, "Send returned 0 bytes"));
            return;
        }
        state.sent += result.value();
        if (state.sent >= state.encoded_cmd.size()) {
            on_sent_done();
        }
    } catch (...) {
        fail_command_internal_error(state, invalid_phase);
    }
}

inline std::string build_single_command_packet(AsyncMysqlClient& client,
                                               protocol::CommandType cmd,
                                               std::string_view payload)
{
    return client.encoder().encode_simple_command(cmd, payload, 0);
}

} // namespace detail

namespace details
{

namespace detail
{
using namespace ::galay::mysql::detail;
} // namespace detail

// ======================== MysqlConnectAwaitable ========================

MysqlConnectAwaitable MysqlConnectAwaitable::make_error(MysqlError error) noexcept
{
    return MysqlConnectAwaitable(PresetErrorTag{}, std::move(error));
}

MysqlConnectAwaitable::MysqlConnectAwaitable(PresetErrorTag tag, MysqlError error) noexcept
    : m_cfg_timeout(std::chrono::milliseconds(-1))
{
    m_inner.emplace(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                        nullptr,
                        Machine(SharedState(tag, std::move(error))))
                        .build());
}

MysqlConnectAwaitable::MysqlConnectAwaitable(AsyncMysqlClient& client, MysqlConfig config)
    : m_cfg_timeout(config.connect_timeout_ms > 0
                        ? std::chrono::milliseconds(config.connect_timeout_ms)
                        : std::chrono::milliseconds(-1))
{
    SharedState init_state(client, std::move(config));
    if (init_state.host_resolved || init_state.phase == Phase::Invalid) {
        m_inner.emplace(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                            nullptr,
                            Machine(std::move(init_state)))
                            .build());
    } else {
        m_slow_close_generation = init_state.expected_generation;
        m_pending_state.emplace(std::move(init_state));
    }
}

MysqlConnectAwaitable::MysqlConnectAwaitable(AsyncMysqlClient& client,
                                             MysqlConfig config,
                                             const galay::kernel::Host& pre_resolved,
                                             PreResolvedTag)
    : m_cfg_timeout(std::chrono::milliseconds(-1))
{
    SharedState init_state(client, std::move(config));
    init_state.client = &client;
    init_state.expected_generation = client.m_close_generation.load(std::memory_order_acquire);
    init_state.host = pre_resolved;
    init_state.host_resolved = true;
    init_state.result.reset();
    init_state.phase = Phase::Connect;
    m_inner.emplace(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                        nullptr,
                        Machine(std::move(init_state)))
                        .build());
}

MysqlConnectAwaitable::MysqlConnectAwaitable(MysqlConnectAwaitable&& other) noexcept
    : m_inner(std::move(other.m_inner))
    , m_pending_state(std::move(other.m_pending_state))
    , m_slow_bridge(std::move(other.m_slow_bridge))
    , m_slow_target_client(std::exchange(other.m_slow_target_client, nullptr))
    , m_slow_close_generation(other.m_slow_close_generation)
    , m_bound_timeout_timer(std::move(other.m_bound_timeout_timer))
    , m_explicit_timeout(std::exchange(other.m_explicit_timeout, std::nullopt))
    , m_cfg_timeout(std::move(other.m_cfg_timeout))
    , m_timed_out(std::exchange(other.m_timed_out, false))
{
}

MysqlConnectAwaitable&
MysqlConnectAwaitable::operator=(MysqlConnectAwaitable&& other) noexcept
{
    if (this != &other) {
        cancel_slow_bridge();
        m_inner = std::move(other.m_inner);
        m_pending_state = std::move(other.m_pending_state);
        m_slow_bridge = std::move(other.m_slow_bridge);
        m_slow_target_client = std::exchange(other.m_slow_target_client, nullptr);
        m_slow_close_generation = other.m_slow_close_generation;
        m_bound_timeout_timer = std::move(other.m_bound_timeout_timer);
        m_explicit_timeout = std::exchange(other.m_explicit_timeout, std::nullopt);
        m_cfg_timeout = std::move(other.m_cfg_timeout);
        m_timed_out = std::exchange(other.m_timed_out, false);
    }
    return *this;
}

MysqlConnectAwaitable::~MysqlConnectAwaitable() noexcept
{
    m_bound_timeout_timer.reset();
    cancel_slow_bridge();
}

void MysqlConnectAwaitable::cancel_slow_bridge() noexcept
{
    SlowDnsBridge::cancel(m_slow_bridge);
    // A retry can register a new bridge before the cancelled caller resumes.
    if (auto* target = std::exchange(m_slow_target_client, nullptr);
        target && target->m_close_generation.load(std::memory_order_acquire) == m_slow_close_generation) {
        target->m_dns_bridge.reset();
        target->m_dns_owner.store(nullptr, std::memory_order_release);
    }
}

bool MysqlConnectAwaitable::is_invalid() const
{
    if (m_inner.has_value()) {
        return m_inner->machine().is_invalid();
    }
    if (m_pending_state.has_value()) {
        return m_pending_state->phase == Phase::Invalid;
    }
    return true;
}

bool MysqlConnectAwaitable::await_ready()
{
    if (m_timed_out) {
        return true;
    }
    if (m_inner.has_value()) {
        return m_inner->machine().has_preset_result();
    }
    if (m_pending_state.has_value()) {
        return m_pending_state->result.has_value();
    }
    return true;
}

MysqlConnectAwaitable::Result
MysqlConnectAwaitable::await_resume()
{
    m_bound_timeout_timer.reset();
    if (m_timed_out) {
        cancel_slow_bridge();
        if (m_inner.has_value()) {
            m_cfg_timeout.finish_before_resume(*m_inner);
        }
        return std::unexpected(MysqlError(MysqlErrorType::kTimeout, "MySQL connect timed out"));
    }
    if (m_inner.has_value()) {
        m_cfg_timeout.finish_before_resume(*m_inner);
        return m_inner->await_resume();
    }
    if (m_slow_bridge != nullptr) {
        // The handshake used a temporary client. A close may have won before adoption.
        if (m_slow_target_client == nullptr ||
            m_slow_target_client->m_close_generation.load(std::memory_order_acquire) != m_slow_close_generation) {
            cancel_slow_bridge();
            return std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                              "MySQL connection closed during DNS connect"));
        }
        auto* target = m_slow_target_client;
        auto result = SlowDnsBridge::consume_on_resume(
            m_slow_bridge,
            m_slow_target_client,
            Result(std::unexpected(
                MysqlError(MysqlErrorType::kConnection, "Async DNS connect incomplete"))));
        target->m_dns_bridge.reset();
        target->m_dns_owner.store(nullptr, std::memory_order_release);
        return result;
    }
    if (m_pending_state.has_value() && m_pending_state->result.has_value()) {
        return std::move(*m_pending_state->result);
    }
    return std::unexpected(MysqlError(MysqlErrorType::kInternal, "Connect awaitable in invalid state"));
}

void MysqlConnectAwaitable::mark_timeout()
{
    m_timed_out = true;
    m_bound_timeout_timer.reset();
    cancel_slow_bridge();
    if (m_inner.has_value()) {
        m_inner->mark_timeout();
    }
}

bool MysqlConnectAwaitable::owns_io_registration() noexcept
{
    if (m_inner.has_value()) {
        return galay::kernel::detail::awaitable_still_owns_io_registration(*m_inner);
    }
    if (m_slow_bridge != nullptr) {
        return m_slow_bridge->is_pending();
    }
    return false;
}

galay::kernel::IOController* MysqlConnectAwaitable::io_registration_controller() noexcept
{
    if (m_inner.has_value()) {
        return galay::kernel::detail::io_registration_controller(*m_inner);
    }
    return nullptr;
}

uint8_t MysqlConnectAwaitable::owned_io_slot_mask() noexcept
{
    if (m_inner.has_value()) {
        return galay::kernel::detail::owned_io_slot_mask(*m_inner);
    }
    return 0;
}

void MysqlConnectAwaitable::bind_timeout_timer(
    const galay::kernel::TimeoutTimer::ptr& timer) noexcept
{
    m_cfg_timeout.disable();
    m_bound_timeout_timer = timer;
    if (m_inner.has_value()) {
        m_inner->bind_timeout_timer(timer.get());
    }
}

void MysqlConnectAwaitable::cancel_bound_timeout_timer() noexcept
{
    m_bound_timeout_timer.reset();
    if (m_inner.has_value()) {
        m_inner->cancel_bound_timeout_timer();
    }
}

MysqlConnectAwaitable::SharedState::SharedState(PresetErrorTag, MysqlError error) noexcept
    : client(nullptr)
    , result(std::unexpected(std::move(error)))
    , phase(Phase::Invalid)
{
}

MysqlConnectAwaitable::SharedState::SharedState(AsyncMysqlClient& client_in, MysqlConfig config_in)
    : client(&client_in)
    , expected_generation(client_in.m_close_generation.load(std::memory_order_acquire))
    , config(std::move(config_in))
{
    try {
        if (config.host.empty() ||
            config.host.size() > galay::kernel::DnsResolveAwaitable::kMaxHostBytes ||
            config.port == 0) {
            client = nullptr;
            result = std::unexpected(MysqlError(
                MysqlErrorType::kInvalidParam,
                "MySQL async connect requires a non-empty host and non-zero port"));
            phase = Phase::Invalid;
            return;
        }
        if (auto charset_id = protocol::resolve_charset_id(config.charset); !charset_id) {
            client = nullptr;
            result = std::unexpected(std::move(charset_id.error()));
            phase = Phase::Invalid;
            return;
        }

        std::expected<Host, IOError> fast_host{std::unexpected(IOError(galay::kernel::kNotReady, 0))};
        if (!galay::kernel::detail::try_resolve_host_fast(
                config.host, config.port, IPType::AUTO, fast_host)) {
            host_resolved = false;
            return;
        }
        if (!fast_host) {
            client = nullptr;
            result = std::unexpected(MysqlError(
                MysqlErrorType::kInvalidParam,
                "MySQL async connect failed to parse host: " + fast_host.error().message()));
            phase = Phase::Invalid;
            return;
        }
        host = *fast_host;
        host_resolved = true;
    } catch (...) {
        client = nullptr;
        result = std::unexpected(MysqlError(MysqlErrorType::kInternal, detail::kAwaitableInternalErrorMsg));
        phase = Phase::Invalid;
    }
}

bool MysqlConnectAwaitable::SharedState::prepare_for_connect_on_owner(
    galay::kernel::IOController*& controller_out) noexcept
{
    if (result.has_value()) {
        controller_out = nullptr;
        return false;
    }
    if (client == nullptr ||
        client->m_close_generation.load(std::memory_order_acquire) != expected_generation) {
        client = nullptr;
        result = std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed, "MySQL closed"));
        phase = Phase::Invalid;
        controller_out = nullptr;
        return false;
    }
    if (client->has_in_flight_io() ||
        client->m_dns_owner.load(std::memory_order_acquire) != nullptr) {
        client = nullptr;
        result = std::unexpected(detail::make_in_flight_io_error());
        phase = Phase::Invalid;
        controller_out = nullptr;
        return false;
    }

    try {
        expected_generation =
            client->m_close_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        socket_prepared = true;

        const size_t eff_max_pkt = config.max_packet_size > 0
            ? config.max_packet_size
            : (client->async_config().max_packet_size > 0
                   ? client->async_config().max_packet_size
                   : protocol::MYSQL_DEFAULT_MAX_PACKET_SIZE);
        client->set_effective_max_packet_size(eff_max_pkt);
        client->clear_tls();
        client->ring_buffer().clear();
        client->reset_inbound_frame_state();
        client->set_closed(true);
        client->ensure_socket_for_ip_type(host.is_ipv6() ? IPType::IPV6 : IPType::IPV4, false);

        if (auto nonblock_result = client->socket().option().handle_non_block(); !nonblock_result) {
            result = std::unexpected(MysqlError(
                MysqlErrorType::kConnection,
                "Failed to set non-blocking before connect: " + nonblock_result.error().message()));
            phase = Phase::Invalid;
            controller_out = nullptr;
            return false;
        }
        if (config.tcp_no_delay) {
            if (auto nodelay_result = client->socket().option().handle_tcp_no_delay(); !nodelay_result) {
                result = std::unexpected(MysqlError(
                    MysqlErrorType::kConnection,
                    "Failed to set TCP_NODELAY before connect: " + nodelay_result.error().message()));
                phase = Phase::Invalid;
                controller_out = nullptr;
                return false;
            }
        }

        auto* ctrl = client->socket().controller();
        if (ctrl == nullptr || ctrl->m_handle == GHandle::invalid()) {
            result = std::unexpected(MysqlError(MysqlErrorType::kConnection, "Invalid socket"));
            phase = Phase::Invalid;
            controller_out = nullptr;
            return false;
        }
        controller_out = ctrl;
        return true;
    } catch (...) {
        if (client != nullptr) {
            client->set_closed(true);
        }
        client = nullptr;
        result = std::unexpected(MysqlError(MysqlErrorType::kInternal, detail::kAwaitableInternalErrorMsg));
        phase = Phase::Invalid;
        controller_out = nullptr;
        return false;
    }
}

MysqlConnectAwaitable::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

void MysqlConnectAwaitable::Machine::fail_not_on_io_scheduler() noexcept
{
    m_state.client = nullptr;
    m_state.result = std::unexpected(detail::make_not_on_io_scheduler_error());
    m_state.phase = Phase::Invalid;
}

void MysqlConnectAwaitable::Machine::fail_internal_error() noexcept
{
    if (m_state.client != nullptr &&
        (m_state.socket_prepared || m_state.client->has_pending_large_frame())) {
        m_state.client->set_closed(true);
    }
    m_state.client = nullptr;
    m_state.result = std::unexpected(MysqlError(MysqlErrorType::kInternal, detail::kAwaitableInternalErrorMsg));
    m_state.phase = Phase::Invalid;
}

void MysqlConnectAwaitable::Machine::set_error(MysqlError error) noexcept
{
    if (m_state.client != nullptr) {
        m_state.client->set_closed(true);
    }
    m_state.result = std::unexpected(std::move(error));
    m_state.phase = Phase::Invalid;
}

void MysqlConnectAwaitable::Machine::set_connect_error(const IOError& io_error) noexcept
{
    MysqlError mapped = detail::map_awaitable_io_error(io_error, MysqlErrorType::kConnection);
    if (detail::invalidates_mysql_connection(io_error)) {
        set_error(std::move(mapped));
        return;
    }
    m_state.result = std::unexpected(std::move(mapped));
    m_state.phase = Phase::Invalid;
}

void MysqlConnectAwaitable::Machine::set_send_error(const IOError& io_error) noexcept
{
    MysqlError mapped = detail::map_awaitable_io_error(io_error, MysqlErrorType::kSend);
    if (detail::invalidates_mysql_connection(io_error)) {
        set_error(std::move(mapped));
        return;
    }
    m_state.result = std::unexpected(std::move(mapped));
    m_state.phase = Phase::Invalid;
}

void MysqlConnectAwaitable::Machine::set_recv_error(const std::string& phase, const IOError& io_error) noexcept
{
    MysqlError mapped = detail::map_awaitable_io_error(io_error, MysqlErrorType::kRecv);
    try {
        mapped = MysqlError(mapped.type(), mapped.message() + " during " + phase);
    } catch (...) {
    }
    if (detail::invalidates_mysql_connection(io_error)) {
        set_error(std::move(mapped));
        return;
    }
    m_state.result = std::unexpected(std::move(mapped));
    m_state.phase = Phase::Invalid;
}

void MysqlConnectAwaitable::Machine::complete_success() noexcept
{
    if (m_state.client != nullptr) {
        m_state.client->set_closed(false);
        m_state.client->update_status_flags(protocol::SERVER_STATUS_AUTOCOMMIT);
    }
    m_state.connected = true;
    m_state.phase = Phase::Done;
    m_state.result = std::optional<bool>(true);
    try {
        MYSQL_LOG_INFO("[client]", "MySQL connected successfully to {}:{}",
                       m_state.config.host, m_state.config.port);
    } catch (...) {
    }
}

bool MysqlConnectAwaitable::Machine::prepare_read_window()
{
    MysqlError error(MysqlErrorType::kInternal, "");
    if (!detail::prepare_client_read_window(
            *m_state.client, m_state.read_iovecs, m_state.read_iov_count, error)) {
        set_error(std::move(error));
        return false;
    }
    return true;
}

galay::kernel::MachineAction<MysqlConnectAwaitable::Result>
MysqlConnectAwaitable::Machine::advance()
{
    using Action = galay::kernel::MachineAction<result_type>;
    try {
        if (m_state.result.has_value()) {
            return Action::complete(std::move(*m_state.result));
        }
        if (!m_has_io_scheduler) {
            return Action::fail(IOError(galay::kernel::kNotRunningOnIOScheduler, 0));
        }
        if (m_state.client == nullptr) {
            set_error(MysqlError(MysqlErrorType::kInternal, "Connect machine has null client"));
            return Action::complete(std::move(*m_state.result));
        }

        switch (m_state.phase) {
        case Phase::Invalid:
            set_error(MysqlError(MysqlErrorType::kInternal, "Connect machine entered invalid state"));
            return Action::complete(std::move(*m_state.result));
        case Phase::Connect:
            m_state.client->clear_tls();
            m_state.client->ring_buffer().clear();
            m_state.client->reset_inbound_frame_state();
            m_state.client->set_closed(true);
            m_state.client->m_socket_used = true;
            return Action::wait_connect(m_state.host);
        case Phase::HandshakeRead: {
            auto parsed = parse_handshake_from_ring_buffer();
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
            return Action::wait_readv(m_state.read_iovecs.data(), m_state.read_iov_count);
        }
        case Phase::SslRequestWrite:
            if (m_state.sent >= m_state.auth_packet.size()) {
                m_state.sent = 0;
                m_state.auth_packet.clear();
                if (auto tls_init = m_state.client->init_tls(m_state.config); !tls_init) {
                    set_error(std::move(tls_init.error()));
                    return Action::complete(std::move(*m_state.result));
                }
                m_state.phase = Phase::TlsHandshake;
                return Action::continue_();
            }
            return Action::wait_write(m_state.auth_packet.data() + m_state.sent,
                                      m_state.auth_packet.size() - m_state.sent);
        case Phase::TlsHandshake: {
            if (m_state.sent < m_state.auth_packet.size()) {
                return Action::wait_write(m_state.auth_packet.data() + m_state.sent,
                                          m_state.auth_packet.size() - m_state.sent);
            }
            m_state.auth_packet.clear();
            m_state.sent = 0;
#if defined(GALAY_SSL_FEATURE_ENABLED)
            auto* tls = m_state.client->tls_state();
            if (tls == nullptr) {
                set_error(MysqlError(MysqlErrorType::kConnection, "MySQL TLS state missing"));
                return Action::complete(std::move(*m_state.result));
            }
            auto step = tls->advance_handshake(m_state.auth_packet);
            if (!step) {
                set_error(MysqlError(MysqlErrorType::kConnection,
                                     "MySQL TLS handshake failed: " + step.error().message()));
                return Action::complete(std::move(*m_state.result));
            }
            if (*step == galay::ssl::SslHandshakeStep::kNeedFlushOrRead) {
                if (!m_state.auth_packet.empty()) {
                    return Action::wait_write(m_state.auth_packet.data(), m_state.auth_packet.size());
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
            std::string encrypted_resp = std::move(m_state.pending_handshake_response);
            if (auto enc = detail::encrypt_client_outbound(*m_state.client, encrypted_resp); !enc) {
                set_error(std::move(enc.error()));
                return Action::complete(std::move(*m_state.result));
            }
            m_state.auth_packet.append(encrypted_resp);
            m_state.sent = 0;
            m_state.phase = Phase::AuthWrite;
            return Action::continue_();
#else
            set_error(MysqlError(MysqlErrorType::kConnection,
                                 "MySQL TLS requested but galay-ssl is not compiled"));
            return Action::complete(std::move(*m_state.result));
#endif
        }
        case Phase::AuthWrite:
            if (m_state.sent >= m_state.auth_packet.size()) {
                m_state.sent = 0;
                m_state.phase = Phase::AuthResultRead;
                return Action::continue_();
            }
            return Action::wait_write(m_state.auth_packet.data() + m_state.sent,
                                      m_state.auth_packet.size() - m_state.sent);
        case Phase::AuthResultRead:
            return detail::advance_receive_phase<result_type>(
                m_state,
                [this] { return parse_auth_result_from_ring_buffer(); },
                [this] { return prepare_read_window(); },
                [this](MysqlError err) { set_error(std::move(err)); });
        case Phase::Done:
            if (!m_state.result.has_value()) {
                complete_success();
            }
            return Action::complete(std::move(*m_state.result));
        }

        set_error(MysqlError(MysqlErrorType::kInternal, "Unknown connect machine state"));
        return Action::complete(std::move(*m_state.result));
    } catch (...) {
        fail_internal_error();
        return Action::complete(std::move(*m_state.result));
    }
}

void MysqlConnectAwaitable::Machine::on_connect(std::expected<void, IOError> result)
{
    try {
        if (m_state.result.has_value()) {
            return;
        }
        if (m_state.client == nullptr) {
            fail_internal_error();
            return;
        }
        if (!result.has_value()) {
            set_connect_error(result.error());
            return;
        }
        if (auto nonblock = m_state.client->socket().option().handle_non_block(); !nonblock) {
            set_error(MysqlError(MysqlErrorType::kConnection,
                                 "Failed to keep non-blocking after connect: " + nonblock.error().message()));
            return;
        }
        m_state.phase = Phase::HandshakeRead;
    } catch (...) {
        fail_internal_error();
    }
}

void MysqlConnectAwaitable::Machine::on_read(std::expected<size_t, IOError> result)
{
    try {
        if (m_state.result.has_value()) {
            return;
        }
        if (m_state.client == nullptr) {
            fail_internal_error();
            return;
        }
        const char* phase_name = m_state.phase == Phase::HandshakeRead ? "handshake" : "auth";
        if (!result.has_value()) {
            set_recv_error(phase_name, result.error());
            return;
        }
        const size_t n = result.value();
        if (n == 0) {
            set_error(MysqlError(MysqlErrorType::kConnectionClosed,
                                 std::string("Connection closed during ") + phase_name));
            return;
        }
#if defined(GALAY_SSL_FEATURE_ENABLED)
        if (m_state.phase == Phase::TlsHandshake) {
            auto* tls = m_state.client->tls_state();
            if (tls == nullptr) {
                set_error(MysqlError(MysqlErrorType::kConnection, "MySQL TLS state missing"));
                return;
            }
            if (auto fed = detail::feed_tls_ciphertext(*tls, n); !fed) {
                set_error(std::move(fed.error()));
            }
            return;
        }
#endif
        if (auto consumed = detail::consume_client_read_bytes(*m_state.client, n); !consumed) {
            set_error(std::move(consumed.error()));
        }
    } catch (...) {
        fail_internal_error();
    }
}

void MysqlConnectAwaitable::Machine::on_write(std::expected<size_t, IOError> result)
{
    try {
        if (m_state.result.has_value()) {
            return;
        }
        if (m_state.client == nullptr) {
            fail_internal_error();
            return;
        }
        if (detail::try_handle_tls_rx_write(
                *m_state.client,
                result,
                [this](const IOError& err) { set_send_error(err); },
                [this](MysqlError err) { set_error(std::move(err)); })) {
            return;
        }
        if (!result.has_value()) {
            set_send_error(result.error());
            return;
        }
        if (result.value() == 0) {
            set_error(MysqlError(MysqlErrorType::kSend, "Send returned 0 bytes"));
            return;
        }
        m_state.sent += result.value();
        if (m_state.phase == Phase::AuthWrite && m_state.sent >= m_state.auth_packet.size()) {
            m_state.sent = 0;
            m_state.phase = Phase::AuthResultRead;
        }
    } catch (...) {
        fail_internal_error();
    }
}

std::expected<bool, MysqlError> MysqlConnectAwaitable::Machine::parse_handshake_from_ring_buffer()
{
    size_t consumed = 0;
    auto pkt_opt = detail::extract_next_packet(*m_state.client, consumed);
    if (!pkt_opt) {
        return std::unexpected(std::move(pkt_opt.error()));
    }
    if (!pkt_opt->has_value()) {
        return false;
    }
    const auto pkt = **pkt_opt;
    if (pkt.payload_len == 0) {
        m_state.client->consume_extracted_packet(consumed);
        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Empty handshake packet"));
    }

    if (static_cast<uint8_t>(pkt.payload[0]) == 0xFF) {
        return std::unexpected(detail::parse_err_and_consume(
            *m_state.client, pkt, protocol::CLIENT_PROTOCOL_41, consumed,
            MysqlErrorType::kServer, MysqlErrorType::kProtocol,
            "Failed to parse handshake ERR packet"));
    }

    auto hs = m_state.client->parser().parse_handshake(pkt.payload, pkt.payload_len);
    m_state.client->consume_extracted_packet(consumed);
    if (!hs) {
        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse handshake packet body"));
    }
    m_state.handshake = std::move(hs.value());
    m_state.auth_plugin_name = m_state.handshake.auth_plugin_name;
    m_state.auth_plugin_data = m_state.handshake.auth_plugin_data;

    protocol::HandshakeResponse41 resp;
    resp.capability_flags = protocol::CLIENT_PROTOCOL_41
        | protocol::CLIENT_SECURE_CONNECTION
        | protocol::CLIENT_PLUGIN_AUTH
        | protocol::CLIENT_TRANSACTIONS
        | protocol::CLIENT_MULTI_RESULTS
        | protocol::CLIENT_PS_MULTI_RESULTS
        | protocol::CLIENT_DEPRECATE_EOF
        | protocol::CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA;
    if (m_state.config.multi_statements) {
        resp.capability_flags |= protocol::CLIENT_MULTI_STATEMENTS;
    }
    if (!m_state.config.database.empty()) {
        resp.capability_flags |= protocol::CLIENT_CONNECT_WITH_DB;
    }
    resp.capability_flags &= m_state.handshake.capability_flags;
    m_state.client->set_server_capabilities(resp.capability_flags);
    const size_t eff_max = m_state.client->effective_max_packet_size();
    resp.max_packet_size = eff_max > 0xFFFFFFFFULL
        ? 0xFFFFFFFFU
        : static_cast<uint32_t>(eff_max);
    auto charset_id = protocol::resolve_charset_id(m_state.config.charset);
    if (!charset_id) {
        return std::unexpected(std::move(charset_id.error()));
    }
    resp.character_set = *charset_id;
    resp.username = m_state.config.username;
    resp.database = m_state.config.database;
    resp.auth_plugin_name = m_state.auth_plugin_name;

    if (auto initial_auth = protocol::AuthPlugin::auth_response_for_plugin(
            m_state.auth_plugin_name, m_state.config.password, m_state.auth_plugin_data)) {
        resp.auth_response = std::move(initial_auth.value());
    } else {
        resp.auth_response = protocol::AuthPlugin::native_password_auth(
            m_state.config.password, m_state.handshake.auth_plugin_data);
        resp.auth_plugin_name = "mysql_native_password";
        m_state.auth_plugin_name = resp.auth_plugin_name;
    }

    m_state.auth_stage = AuthStage::InitialResponse;
    if (m_state.config.ssl_mode != MysqlSslMode::kDisable) {
        if ((m_state.handshake.capability_flags & protocol::CLIENT_SSL) != 0) {
            if (m_state.client->ring_buffer().readable() != 0 ||
                m_state.client->has_pending_large_frame()) {
                return std::unexpected(MysqlError(
                    MysqlErrorType::kProtocol,
                    "Unexpected plaintext bytes buffered before MySQL TLS handshake"));
            }
            resp.capability_flags |= protocol::CLIENT_SSL;
            m_state.client->set_server_capabilities(resp.capability_flags);
            m_state.pending_handshake_response =
                m_state.client->encoder().encode_handshake_response(resp, static_cast<uint8_t>(pkt.sequence_id + 2));
            m_state.auth_packet = m_state.client->encoder().encode_ssl_request(
                resp.capability_flags, resp.max_packet_size, resp.character_set, static_cast<uint8_t>(pkt.sequence_id + 1));
            if (m_state.pending_handshake_response.empty() || m_state.auth_packet.empty()) {
                return std::unexpected(MysqlError(
                    MysqlErrorType::kInvalidParam,
                    "Failed to encode MySQL handshake response packet"));
            }
            m_state.sent = 0;
            m_state.phase = Phase::SslRequestWrite;
            return true;
        }
        if (m_state.config.ssl_mode != MysqlSslMode::kPrefer) {
            return std::unexpected(MysqlError(MysqlErrorType::kConnection,
                                              "MySQL server does not advertise CLIENT_SSL"));
        }
    }

    m_state.auth_packet = m_state.client->encoder().encode_handshake_response(
        resp, static_cast<uint8_t>(pkt.sequence_id + 1));
    if (m_state.auth_packet.empty()) {
        return std::unexpected(MysqlError(
            MysqlErrorType::kInvalidParam,
            "Failed to encode MySQL handshake response packet"));
    }
    m_state.sent = 0;
    m_state.phase = Phase::AuthWrite;
    return true;
}

std::expected<bool, MysqlError> MysqlConnectAwaitable::Machine::parse_auth_result_from_ring_buffer()
{
    auto send_auth_reply = [this](std::string_view payload, uint8_t seq, AuthStage next_stage)
        -> std::expected<bool, MysqlError> {
        m_state.auth_packet = protocol::wrap_mysql_payload(
            payload, seq, m_state.client->effective_max_packet_size());
        if (m_state.auth_packet.empty()) {
            return std::unexpected(MysqlError(
                MysqlErrorType::kBufferOverflow, "Auth response packet exceeds max_packet_size"));
        }
        if (auto enc = detail::encrypt_client_outbound(*m_state.client, m_state.auth_packet); !enc) {
            return std::unexpected(std::move(enc.error()));
        }
        m_state.sent = 0;
        m_state.auth_stage = next_stage;
        m_state.phase = Phase::AuthWrite;
        return true;
    };

    while (true) {
        size_t consumed = 0;
        auto pkt_opt = detail::extract_next_packet(*m_state.client, consumed);
        if (!pkt_opt) {
            return std::unexpected(std::move(pkt_opt.error()));
        }
        if (!pkt_opt->has_value()) {
            return false;
        }
        const auto pkt = **pkt_opt;
        if (pkt.payload_len == 0) {
            m_state.client->consume_extracted_packet(consumed);
            return std::unexpected(
                MysqlError(MysqlErrorType::kProtocol, "Empty auth response packet"));
        }
        const uint8_t first_byte = static_cast<uint8_t>(pkt.payload[0]);
        const uint32_t caps = m_state.client->server_capabilities();

        if (m_state.auth_stage == AuthStage::AwaitPublicKey) {
            if (first_byte == 0xFF) {
                return std::unexpected(detail::parse_err_and_consume(
                    *m_state.client, pkt, caps, consumed,
                    MysqlErrorType::kAuth, MysqlErrorType::kAuth, "Public key request failed"));
            }
            std::string_view public_key(pkt.payload, pkt.payload_len);
            if (!public_key.empty() && static_cast<uint8_t>(public_key.front()) == 0x01) {
                public_key.remove_prefix(1);
            }
            auto encrypted = protocol::AuthPlugin::caching_sha2_full_auth(
                m_state.config.password, m_state.auth_plugin_data, public_key);
            m_state.client->consume_extracted_packet(consumed);
            if (!encrypted) {
                return std::unexpected(MysqlError(MysqlErrorType::kAuth, encrypted.error()));
            }
            return send_auth_reply(*encrypted, static_cast<uint8_t>(pkt.sequence_id + 1), AuthStage::AwaitFinalResult);
        }

        if (first_byte == 0x00) {
            auto ok = m_state.client->parser().parse_ok(pkt.payload, pkt.payload_len, caps);
            m_state.client->consume_extracted_packet(consumed);
            if (!ok) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse auth OK packet"));
            }
            complete_success();
            m_state.client->update_status_flags(ok->status_flags);
            return true;
        }

        if (first_byte == 0xFF) {
            return std::unexpected(detail::parse_err_and_consume(
                *m_state.client, pkt, caps, consumed,
                MysqlErrorType::kAuth, MysqlErrorType::kAuth, "Authentication failed"));
        }

        if (!protocol::accepts_auth_continuation(m_state.auth_stage, first_byte,
                                                 m_state.auth_plugin_name)) {
            m_state.client->consume_extracted_packet(consumed);
            return std::unexpected(MysqlError(MysqlErrorType::kAuth, "Unexpected auth continuation"));
        }

        if (first_byte == 0x01) {
            const uint8_t sub_code = pkt.payload_len == 2 ? static_cast<uint8_t>(pkt.payload[1]) : 0;
            m_state.client->consume_extracted_packet(consumed);
            if (sub_code == 0x03) {
                m_state.auth_stage = AuthStage::AwaitFinalResult;
                continue;
            }
            if (sub_code == 0x04) {
                if (m_state.client->is_tls_active()) {
                    if (m_state.config.password.find('\0') != std::string::npos) {
                        return std::unexpected(MysqlError(
                            MysqlErrorType::kAuth, "Password contains embedded NUL"));
                    }
                    std::string plain_pw = m_state.config.password;
                    plain_pw.push_back('\0');
                    return send_auth_reply(plain_pw, static_cast<uint8_t>(pkt.sequence_id + 1), AuthStage::AwaitFinalResult);
                }
                static const std::string kPublicKeyRequest(1, '\x02');
                return send_auth_reply(kPublicKeyRequest, static_cast<uint8_t>(pkt.sequence_id + 1), AuthStage::AwaitPublicKey);
            }
            return std::unexpected(MysqlError(
                MysqlErrorType::kAuth,
                "Full authentication not supported, use mysql_native_password"));
        }

        auto auth_switch = m_state.client->parser().parse_auth_switch_request(
            pkt.payload, pkt.payload_len);
        m_state.client->consume_extracted_packet(consumed);
        if (!auth_switch) {
            return std::unexpected(MysqlError(MysqlErrorType::kAuth, "Failed to parse auth switch request"));
        }
        m_state.auth_plugin_name = std::move(auth_switch->auth_plugin_name);
        m_state.auth_plugin_data = std::move(auth_switch->auth_plugin_data);
        auto switched_auth = protocol::AuthPlugin::auth_response_for_plugin(
            m_state.auth_plugin_name, m_state.config.password, m_state.auth_plugin_data);
        if (!switched_auth) {
            return std::unexpected(MysqlError(MysqlErrorType::kAuth, switched_auth.error()));
        }
        return send_auth_reply(*switched_auth, static_cast<uint8_t>(pkt.sequence_id + 1), AuthStage::SwitchedPlugin);
    }
}

// ======================== MysqlQueryAwaitable ========================

MysqlQueryAwaitable MysqlQueryAwaitable::make_error(MysqlError error) noexcept
{
    return MysqlQueryAwaitable(PresetErrorTag{}, std::move(error));
}

MysqlQueryAwaitable::MysqlQueryAwaitable(PresetErrorTag tag, MysqlError error) noexcept
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  nullptr,
                  Machine(SharedState(tag, std::move(error))))
                  .build())
    , m_cfg_timeout(std::chrono::milliseconds(-1))
{
}

MysqlQueryAwaitable::MysqlQueryAwaitable(
    AsyncMysqlClient& client,
    std::string_view sql,
    MysqlRowViewCallback row_view_callback)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  nullptr,
                  Machine(SharedState(client, sql, std::move(row_view_callback))))
                  .build())
    , m_cfg_timeout(compute_configured_op_timeout(client.async_config(), true))
{
}

MysqlQueryAwaitable::MysqlQueryAwaitable(
    AsyncMysqlClient& client,
    EncodedCommandTag tag,
    std::string encoded_cmd,
    bool expect_response)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  nullptr,
                  Machine(SharedState(client, tag, std::move(encoded_cmd), expect_response)))
                  .build())
    , m_cfg_timeout(compute_configured_op_timeout(client.async_config(), expect_response))
{
}

MysqlQueryAwaitable MysqlQueryAwaitable::from_encoded(
    AsyncMysqlClient& client,
    std::string encoded_cmd,
    bool expect_response)
{
    return MysqlQueryAwaitable(client, EncodedCommandTag{}, std::move(encoded_cmd), expect_response);
}

bool MysqlQueryAwaitable::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

MysqlQueryAwaitable::SharedState::SharedState(PresetErrorTag, MysqlError error) noexcept
    : client(nullptr)
    , result(std::unexpected(std::move(error)))
    , phase(Phase::Invalid)
{
}

MysqlQueryAwaitable::SharedState::SharedState(
    AsyncMysqlClient& client_in,
    std::string_view sql,
    MysqlRowViewCallback row_view_callback_in)
    : client(&client_in)
    , expected_generation(client_in.m_close_generation.load(std::memory_order_acquire))
    , row_view_callback(std::move(row_view_callback_in))
{
    try {
        encoded_cmd = detail::build_single_command_packet(
            client_in, protocol::CommandType::COM_QUERY, sql);
        if (!detail::init_outbound_command_state(
                client_in, encoded_cmd, "MySQL query exceeds max_packet_size",
                result, phase, Phase::Invalid)) {
            client = nullptr;
            return;
        }
        if (!row_view_callback && client_in.async_config().result_row_reserve_hint > 0) {
            result_set.reserve_rows(client_in.async_config().result_row_reserve_hint);
        }
    } catch (...) {
        client = nullptr;
        result = std::unexpected(MysqlError(MysqlErrorType::kInternal, detail::kAwaitableInternalErrorMsg));
        phase = Phase::Invalid;
    }
}

MysqlQueryAwaitable::SharedState::SharedState(
    AsyncMysqlClient& client_in,
    EncodedCommandTag,
    std::string encoded_cmd_in,
    bool expect_response_in)
    : client(&client_in)
    , expected_generation(client_in.m_close_generation.load(std::memory_order_acquire))
    , encoded_cmd(std::move(encoded_cmd_in))
    , expect_response(expect_response_in)
{
    try {
        if (!detail::init_outbound_command_state(
                client_in, encoded_cmd, "Empty encoded MySQL command",
                result, phase, Phase::Invalid)) {
            client = nullptr;
            return;
        }
    } catch (...) {
        client = nullptr;
        result = std::unexpected(MysqlError(MysqlErrorType::kInternal, detail::kAwaitableInternalErrorMsg));
        phase = Phase::Invalid;
    }
}

MysqlQueryAwaitable::SharedState::SharedState(SharedState&& other) noexcept
    : client(std::exchange(other.client, nullptr))
    , expected_generation(other.expected_generation)
    , encoded_cmd(std::move(other.encoded_cmd))
    , result_set(std::move(other.result_set))
    , drain_result(std::move(other.drain_result))
    , row_view_callback(std::move(other.row_view_callback))
    , read_iovecs(other.read_iovecs)
    , result(std::move(other.result))
    , column_count(other.column_count)
    , sent(other.sent)
    , columns_received(other.columns_received)
    , read_iov_count(other.read_iov_count)
    , phase(other.phase)
    , expect_response(other.expect_response)
    , outbound_ready(std::exchange(other.outbound_ready, false))
    , draining_more_results(other.draining_more_results)
{
}

MysqlQueryAwaitable::SharedState&
MysqlQueryAwaitable::SharedState::operator=(SharedState&& other) noexcept
{
    if (this != &other) {
        poison_if_unfinished();
        client = std::exchange(other.client, nullptr);
        expected_generation = other.expected_generation;
        encoded_cmd = std::move(other.encoded_cmd);
        result_set = std::move(other.result_set);
        drain_result = std::move(other.drain_result);
        row_view_callback = std::move(other.row_view_callback);
        read_iovecs = other.read_iovecs;
        result = std::move(other.result);
        column_count = other.column_count;
        sent = other.sent;
        columns_received = other.columns_received;
        read_iov_count = other.read_iov_count;
        phase = other.phase;
        expect_response = other.expect_response;
        outbound_ready = std::exchange(other.outbound_ready, false);
        draining_more_results = other.draining_more_results;
    }
    return *this;
}

MysqlQueryAwaitable::SharedState::~SharedState() noexcept
{
    poison_if_unfinished();
}

void MysqlQueryAwaitable::SharedState::poison_if_unfinished() noexcept
{
    detail::poison_command_state_if_unfinished(*this, Phase::Done);
}

MysqlQueryAwaitable::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

bool MysqlQueryAwaitable::Machine::bind_controller_on_io_scheduler(
    galay::kernel::IOController*& controller_out) noexcept
{
    return detail::bind_command_controller_on_io_scheduler(m_state, Phase::Invalid, controller_out);
}

void MysqlQueryAwaitable::Machine::fail_not_on_io_scheduler() noexcept
{
    detail::fail_command_not_on_io_scheduler(m_state, Phase::Invalid);
}

void MysqlQueryAwaitable::Machine::fail_internal_error() noexcept
{
    detail::fail_command_internal_error(m_state, Phase::Invalid);
}

void MysqlQueryAwaitable::Machine::set_error(MysqlError error) noexcept
{
    detail::set_machine_error(m_state, std::move(error), Phase::Invalid);
}

void MysqlQueryAwaitable::Machine::set_send_error(const IOError& io_error) noexcept
{
    try {
        MYSQL_LOG_DEBUG("[client]", "send query failed: {}", io_error.message());
    } catch (...) {
    }
    detail::set_machine_io_error(m_state, io_error, MysqlErrorType::kSend, Phase::Invalid);
}

void MysqlQueryAwaitable::Machine::set_recv_error(const IOError& io_error) noexcept
{
    try {
        MYSQL_LOG_DEBUG("[client]", "recv query failed: {}", io_error.message());
    } catch (...) {
    }
    detail::set_machine_io_error(m_state, io_error, MysqlErrorType::kRecv, Phase::Invalid);
}

bool MysqlQueryAwaitable::Machine::prepare_read_window()
{
    return detail::prepare_machine_read_window(m_state, Phase::Invalid);
}

galay::kernel::MachineAction<MysqlQueryAwaitable::Result>
MysqlQueryAwaitable::Machine::advance()
{
    return detail::advance_single_command_machine<result_type>(
        m_state, m_has_io_scheduler, Phase::Invalid, Phase::SendCommand, Phase::Done,
        "Query machine entered invalid state",
        [this] {
            if (!m_state.expect_response) {
                m_state.phase = Phase::Done;
            } else {
                m_state.phase = Phase::ReceivingHeader;
            }
        },
        [this] { return try_parse_from_ring_buffer(); },
        [this] { return prepare_read_window(); },
        [this](MysqlError err) { set_error(std::move(err)); },
        [this] {
            if (!m_state.result.has_value()) {
                m_state.result = std::optional<MysqlResultSet>(std::move(m_state.result_set));
            }
        });
}

void MysqlQueryAwaitable::Machine::on_read(std::expected<size_t, IOError> result)
{
    detail::handle_machine_read(
        std::move(result), m_state, Phase::Invalid,
        [this](const IOError& err) { set_recv_error(err); },
        [this](MysqlError err) { set_error(std::move(err)); });
}

void MysqlQueryAwaitable::Machine::on_write(std::expected<size_t, IOError> result)
{
    detail::handle_machine_write(
        std::move(result), m_state, Phase::Invalid,
        [this] {
            if (!m_state.expect_response) {
                m_state.phase = Phase::Done;
            } else {
                m_state.phase = Phase::ReceivingHeader;
            }
        },
        [this](const IOError& err) { set_send_error(err); },
        [this](MysqlError err) { set_error(std::move(err)); });
}

std::expected<bool, MysqlError> MysqlQueryAwaitable::Machine::try_parse_from_ring_buffer()
{
    while (true) {
        size_t consumed = 0;
        auto pkt_opt = detail::extract_next_packet(*m_state.client, consumed);
        if (!pkt_opt) {
            return std::unexpected(std::move(pkt_opt.error()));
        }
        if (!pkt_opt->has_value()) {
            return false;
        }

        MysqlResultSet& target_rs = m_state.draining_more_results
            ? m_state.drain_result
            : m_state.result_set;
        auto step = detail::step_result_set_packet(
            *m_state.client, **pkt_opt, consumed,
            m_state.phase, Phase::ReceivingHeader, Phase::ReceivingColumns,
            Phase::ReceivingColumnEof, Phase::ReceivingRows,
            target_rs, m_state.column_count, m_state.columns_received,
            !m_state.draining_more_results, "Query failed", "Error during row fetch",
            [this](const protocol::MysqlParser::PacketView& pkt, size_t pkt_consumed)
                -> std::expected<void, MysqlError> {
                auto& scratch = m_state.client->row_view_scratch();
                if (m_state.draining_more_results) {
                    const auto err = m_state.client->parser().parse_text_row_view_into(
                        pkt.payload, pkt.payload_len, static_cast<size_t>(m_state.column_count), scratch);
                    m_state.client->consume_extracted_packet(pkt_consumed);
                    if (err != protocol::ParseError::kSuccess) {
                        return std::unexpected(
                            MysqlError(MysqlErrorType::kProtocol, "Failed to parse trailing text row"));
                    }
                    return {};
                }
                if (m_state.row_view_callback) {
                    const auto err = m_state.client->parser().parse_text_row_view_into(
                        pkt.payload, pkt.payload_len, static_cast<size_t>(m_state.column_count), scratch);
                    if (err != protocol::ParseError::kSuccess) {
                        m_state.client->consume_extracted_packet(pkt_consumed);
                        return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse text row"));
                    }
                    // Invoke callback while pkt.payload in ring_buffer / large_buf is still live, then consume.
                    try {
                        m_state.row_view_callback(std::span<const std::optional<std::string_view>>(scratch));
                    } catch (...) {
                        m_state.client->consume_extracted_packet(pkt_consumed);
                        m_state.client->set_closed(true);
                        return std::unexpected(MysqlError(MysqlErrorType::kInternal, "callback threw"));
                    }
                    m_state.client->consume_extracted_packet(pkt_consumed);
                    return {};
                }
                return detail::parse_and_add_text_row(
                    *m_state.client, pkt, pkt_consumed, m_state.column_count, m_state.result_set);
            });
        if (!step) {
            if (!m_state.client->has_more_results()) {
                return std::unexpected(std::move(step.error()));
            }
            // If server flagged more results on an ERR (rare), connection cannot continue safely
            m_state.client->set_closed(true);
            return std::unexpected(std::move(step.error()));
        }
        if (*step == detail::ResultSetPacketStep::kComplete) {
            m_state.result_set.set_status_flags(m_state.client->status_flags());
            if (m_state.client->has_more_results()) {
                m_state.draining_more_results = true;
                m_state.drain_result = MysqlResultSet{};
                m_state.column_count = 0;
                m_state.columns_received = 0;
                m_state.phase = Phase::ReceivingHeader;
                continue;
            }
            m_state.phase = Phase::Done;
            return true;
        }
    }
}

// ======================== MysqlPrepareAwaitable ========================

MysqlPrepareAwaitable MysqlPrepareAwaitable::make_error(MysqlError error) noexcept
{
    return MysqlPrepareAwaitable(PresetErrorTag{}, std::move(error));
}

MysqlPrepareAwaitable::MysqlPrepareAwaitable(PresetErrorTag tag, MysqlError error) noexcept
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  nullptr,
                  Machine(SharedState(tag, std::move(error))))
                  .build())
    , m_cfg_timeout(std::chrono::milliseconds(-1))
{
}

MysqlPrepareAwaitable::MysqlPrepareAwaitable(AsyncMysqlClient& client, std::string_view sql)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  nullptr,
                  Machine(SharedState(client, sql)))
                  .build())
    , m_cfg_timeout(compute_configured_op_timeout(client.async_config(), true))
{
}

bool MysqlPrepareAwaitable::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

MysqlPrepareAwaitable::SharedState::SharedState(PresetErrorTag, MysqlError error) noexcept
    : client(nullptr)
    , result(std::unexpected(std::move(error)))
    , phase(Phase::Invalid)
{
}

MysqlPrepareAwaitable::SharedState::SharedState(AsyncMysqlClient& client_in, std::string_view sql)
    : client(&client_in)
    , expected_generation(client_in.m_close_generation.load(std::memory_order_acquire))
{
    try {
        encoded_cmd = detail::build_single_command_packet(
            client_in, protocol::CommandType::COM_STMT_PREPARE, sql);
        if (!detail::init_outbound_command_state(
                client_in, encoded_cmd, "MySQL prepare exceeds max_packet_size",
                result, phase, Phase::Invalid)) {
            client = nullptr;
            return;
        }
    } catch (...) {
        client = nullptr;
        result = std::unexpected(MysqlError(MysqlErrorType::kInternal, detail::kAwaitableInternalErrorMsg));
        phase = Phase::Invalid;
    }
}

MysqlPrepareAwaitable::SharedState::SharedState(SharedState&& other) noexcept
    : client(std::exchange(other.client, nullptr))
    , expected_generation(other.expected_generation)
    , encoded_cmd(std::move(other.encoded_cmd))
    , prepare_result(std::move(other.prepare_result))
    , read_iovecs(other.read_iovecs)
    , result(std::move(other.result))
    , sent(other.sent)
    , params_received(other.params_received)
    , columns_received(other.columns_received)
    , read_iov_count(other.read_iov_count)
    , phase(other.phase)
    , outbound_ready(std::exchange(other.outbound_ready, false))
{
}

MysqlPrepareAwaitable::SharedState&
MysqlPrepareAwaitable::SharedState::operator=(SharedState&& other) noexcept
{
    if (this != &other) {
        poison_if_unfinished();
        client = std::exchange(other.client, nullptr);
        expected_generation = other.expected_generation;
        encoded_cmd = std::move(other.encoded_cmd);
        prepare_result = std::move(other.prepare_result);
        read_iovecs = other.read_iovecs;
        result = std::move(other.result);
        sent = other.sent;
        params_received = other.params_received;
        columns_received = other.columns_received;
        read_iov_count = other.read_iov_count;
        phase = other.phase;
        outbound_ready = std::exchange(other.outbound_ready, false);
    }
    return *this;
}

MysqlPrepareAwaitable::SharedState::~SharedState() noexcept
{
    poison_if_unfinished();
}

void MysqlPrepareAwaitable::SharedState::poison_if_unfinished() noexcept
{
    detail::poison_command_state_if_unfinished(*this, Phase::Done);
}

MysqlPrepareAwaitable::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

bool MysqlPrepareAwaitable::Machine::bind_controller_on_io_scheduler(
    galay::kernel::IOController*& controller_out) noexcept
{
    return detail::bind_command_controller_on_io_scheduler(m_state, Phase::Invalid, controller_out);
}

void MysqlPrepareAwaitable::Machine::fail_not_on_io_scheduler() noexcept
{
    detail::fail_command_not_on_io_scheduler(m_state, Phase::Invalid);
}

void MysqlPrepareAwaitable::Machine::fail_internal_error() noexcept
{
    detail::fail_command_internal_error(m_state, Phase::Invalid);
}

void MysqlPrepareAwaitable::Machine::set_error(MysqlError error) noexcept
{
    detail::set_machine_error(m_state, std::move(error), Phase::Invalid);
}

void MysqlPrepareAwaitable::Machine::set_send_error(const IOError& io_error) noexcept
{
    detail::set_machine_io_error(m_state, io_error, MysqlErrorType::kSend, Phase::Invalid);
}

void MysqlPrepareAwaitable::Machine::set_recv_error(const IOError& io_error) noexcept
{
    detail::set_machine_io_error(m_state, io_error, MysqlErrorType::kRecv, Phase::Invalid);
}

bool MysqlPrepareAwaitable::Machine::prepare_read_window()
{
    return detail::prepare_machine_read_window(m_state, Phase::Invalid);
}

galay::kernel::MachineAction<MysqlPrepareAwaitable::Result>
MysqlPrepareAwaitable::Machine::advance()
{
    return detail::advance_single_command_machine<result_type>(
        m_state, m_has_io_scheduler, Phase::Invalid, Phase::SendCommand, Phase::Done,
        "Prepare machine entered invalid state",
        [this] {
            m_state.phase = Phase::ReceivingPrepareOk;
        },
        [this] { return try_parse_from_ring_buffer(); },
        [this] { return prepare_read_window(); },
        [this](MysqlError err) { set_error(std::move(err)); },
        [this] {
            if (!m_state.result.has_value()) {
                m_state.result = std::optional<PrepareResult>(std::move(m_state.prepare_result));
            }
        });
}

void MysqlPrepareAwaitable::Machine::on_read(std::expected<size_t, IOError> result)
{
    detail::handle_machine_read(
        std::move(result), m_state, Phase::Invalid,
        [this](const IOError& err) { set_recv_error(err); },
        [this](MysqlError err) { set_error(std::move(err)); });
}

void MysqlPrepareAwaitable::Machine::on_write(std::expected<size_t, IOError> result)
{
    detail::handle_machine_write(
        std::move(result), m_state, Phase::Invalid,
        [this] {
            m_state.phase = Phase::ReceivingPrepareOk;
        },
        [this](const IOError& err) { set_send_error(err); },
        [this](MysqlError err) { set_error(std::move(err)); });
}

std::expected<bool, MysqlError> MysqlPrepareAwaitable::Machine::try_parse_from_ring_buffer()
{
    while (true) {
        size_t consumed = 0;
        auto pkt_opt = detail::extract_next_packet(*m_state.client, consumed);
        if (!pkt_opt) {
            return std::unexpected(std::move(pkt_opt.error()));
        }
        if (!pkt_opt->has_value()) {
            return false;
        }
        const auto pkt = **pkt_opt;
        if (pkt.payload_len == 0) {
            m_state.client->consume_extracted_packet(consumed);
            return std::unexpected(
                MysqlError(MysqlErrorType::kProtocol, "Empty prepare response packet"));
        }
        const uint8_t first_byte = static_cast<uint8_t>(pkt.payload[0]);
        const uint32_t caps = m_state.client->server_capabilities();
        const bool deprecate_eof = (caps & protocol::CLIENT_DEPRECATE_EOF) != 0;

        if (m_state.phase == Phase::ReceivingPrepareOk) {
            if (first_byte == 0xFF) {
                return std::unexpected(detail::parse_err_and_consume(
                    *m_state.client, pkt, caps, consumed,
                    MysqlErrorType::kPreparedStmt, MysqlErrorType::kPreparedStmt, "Prepare failed"));
            }
            auto ok = m_state.client->parser().parse_stmt_prepare_ok(pkt.payload, pkt.payload_len);
            m_state.client->consume_extracted_packet(consumed);
            if (!ok) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse COM_STMT_PREPARE OK"));
            }
            m_state.prepare_result.statement_id = ok->statement_id;
            m_state.prepare_result.num_params = ok->num_params;
            m_state.prepare_result.num_columns = ok->num_columns;
            m_state.prepare_result.param_fields.reserve(ok->num_params);
            m_state.prepare_result.column_fields.reserve(ok->num_columns);
            m_state.params_received = 0;
            m_state.columns_received = 0;

            if (ok->num_params > 0) {
                m_state.phase = Phase::ReceivingParamDefs;
                continue;
            }
            if (ok->num_columns > 0) {
                m_state.phase = Phase::ReceivingColumnDefs;
                continue;
            }
            m_state.phase = Phase::Done;
            return true;
        }

        if (m_state.phase == Phase::ReceivingParamDefs || m_state.phase == Phase::ReceivingColumnDefs) {
            const bool is_param = (m_state.phase == Phase::ReceivingParamDefs);
            auto col = m_state.client->parser().parse_column_definition(pkt.payload, pkt.payload_len);
            m_state.client->consume_extracted_packet(consumed);
            if (!col) {
                return std::unexpected(MysqlError(
                    MysqlErrorType::kProtocol,
                    is_param ? "Parse parameter definition failed" : "Parse column definition failed"));
            }
            if (is_param) {
                m_state.prepare_result.param_fields.push_back(detail::make_mysql_field(std::move(*col), false));
                if (++m_state.params_received >= m_state.prepare_result.num_params) {
                    if (deprecate_eof) {
                        if (m_state.prepare_result.num_columns > 0) {
                            m_state.phase = Phase::ReceivingColumnDefs;
                        } else {
                            m_state.phase = Phase::Done;
                            return true;
                        }
                    } else {
                        m_state.phase = Phase::ReceivingParamEof;
                    }
                }
            } else {
                m_state.prepare_result.column_fields.push_back(detail::make_mysql_field(std::move(*col), false));
                if (++m_state.columns_received >= m_state.prepare_result.num_columns) {
                    if (deprecate_eof) {
                        m_state.phase = Phase::Done;
                        return true;
                    }
                    m_state.phase = Phase::ReceivingColumnEof;
                }
            }
            continue;
        }

        if (m_state.phase == Phase::ReceivingParamEof) {
            auto eof = m_state.client->parser().parse_eof(pkt.payload, pkt.payload_len);
            m_state.client->consume_extracted_packet(consumed);
            if (!eof) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse parameter EOF"));
            }
            m_state.client->update_status_flags(eof->status_flags);
            if (m_state.prepare_result.num_columns > 0) {
                m_state.phase = Phase::ReceivingColumnDefs;
                continue;
            }
            m_state.phase = Phase::Done;
            return true;
        }

        if (m_state.phase == Phase::ReceivingColumnEof) {
            auto eof = m_state.client->parser().parse_eof(pkt.payload, pkt.payload_len);
            m_state.client->consume_extracted_packet(consumed);
            if (!eof) {
                return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Failed to parse column EOF"));
            }
            m_state.client->update_status_flags(eof->status_flags);
            m_state.phase = Phase::Done;
            return true;
        }

        return std::unexpected(MysqlError(MysqlErrorType::kInternal, "Invalid prepare parser state"));
    }
}

// ======================== MysqlStmtExecuteAwaitable ========================

MysqlStmtExecuteAwaitable MysqlStmtExecuteAwaitable::make_error(MysqlError error) noexcept
{
    return MysqlStmtExecuteAwaitable(PresetErrorTag{}, std::move(error));
}

MysqlStmtExecuteAwaitable::MysqlStmtExecuteAwaitable(PresetErrorTag tag, MysqlError error) noexcept
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  nullptr,
                  Machine(SharedState(tag, std::move(error))))
                  .build())
    , m_cfg_timeout(std::chrono::milliseconds(-1))
{
}

MysqlStmtExecuteAwaitable::MysqlStmtExecuteAwaitable(AsyncMysqlClient& client, std::string encoded_cmd)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  nullptr,
                  Machine(SharedState(client, std::move(encoded_cmd))))
                  .build())
    , m_cfg_timeout(compute_configured_op_timeout(client.async_config(), true))
{
}

bool MysqlStmtExecuteAwaitable::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

MysqlStmtExecuteAwaitable::SharedState::SharedState(PresetErrorTag, MysqlError error) noexcept
    : client(nullptr)
    , result(std::unexpected(std::move(error)))
    , phase(Phase::Invalid)
{
}

MysqlStmtExecuteAwaitable::SharedState::SharedState(AsyncMysqlClient& client_in, std::string encoded_cmd_in)
    : client(&client_in)
    , expected_generation(client_in.m_close_generation.load(std::memory_order_acquire))
    , encoded_cmd(std::move(encoded_cmd_in))
{
    try {
        if (!detail::init_outbound_command_state(
                client_in, encoded_cmd, "MySQL statement execute invalid or exceeds max_packet_size",
                result, phase, Phase::Invalid)) {
            client = nullptr;
            return;
        }
        if (client_in.async_config().result_row_reserve_hint > 0) {
            result_set.reserve_rows(client_in.async_config().result_row_reserve_hint);
        }
    } catch (...) {
        client = nullptr;
        result = std::unexpected(MysqlError(MysqlErrorType::kInternal, detail::kAwaitableInternalErrorMsg));
        phase = Phase::Invalid;
    }
}

MysqlStmtExecuteAwaitable::SharedState::SharedState(SharedState&& other) noexcept
    : client(std::exchange(other.client, nullptr))
    , expected_generation(other.expected_generation)
    , encoded_cmd(std::move(other.encoded_cmd))
    , result_set(std::move(other.result_set))
    , drain_result(std::move(other.drain_result))
    , read_iovecs(other.read_iovecs)
    , result(std::move(other.result))
    , column_count(other.column_count)
    , sent(other.sent)
    , columns_received(other.columns_received)
    , read_iov_count(other.read_iov_count)
    , phase(other.phase)
    , outbound_ready(std::exchange(other.outbound_ready, false))
    , draining_more_results(other.draining_more_results)
{
}

MysqlStmtExecuteAwaitable::SharedState&
MysqlStmtExecuteAwaitable::SharedState::operator=(SharedState&& other) noexcept
{
    if (this != &other) {
        poison_if_unfinished();
        client = std::exchange(other.client, nullptr);
        expected_generation = other.expected_generation;
        encoded_cmd = std::move(other.encoded_cmd);
        result_set = std::move(other.result_set);
        drain_result = std::move(other.drain_result);
        read_iovecs = other.read_iovecs;
        result = std::move(other.result);
        column_count = other.column_count;
        sent = other.sent;
        columns_received = other.columns_received;
        read_iov_count = other.read_iov_count;
        phase = other.phase;
        outbound_ready = std::exchange(other.outbound_ready, false);
        draining_more_results = other.draining_more_results;
    }
    return *this;
}

MysqlStmtExecuteAwaitable::SharedState::~SharedState() noexcept
{
    poison_if_unfinished();
}

void MysqlStmtExecuteAwaitable::SharedState::poison_if_unfinished() noexcept
{
    detail::poison_command_state_if_unfinished(*this, Phase::Done);
}

MysqlStmtExecuteAwaitable::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

bool MysqlStmtExecuteAwaitable::Machine::bind_controller_on_io_scheduler(
    galay::kernel::IOController*& controller_out) noexcept
{
    return detail::bind_command_controller_on_io_scheduler(m_state, Phase::Invalid, controller_out);
}

void MysqlStmtExecuteAwaitable::Machine::fail_not_on_io_scheduler() noexcept
{
    detail::fail_command_not_on_io_scheduler(m_state, Phase::Invalid);
}

void MysqlStmtExecuteAwaitable::Machine::fail_internal_error() noexcept
{
    detail::fail_command_internal_error(m_state, Phase::Invalid);
}

void MysqlStmtExecuteAwaitable::Machine::set_error(MysqlError error) noexcept
{
    detail::set_machine_error(m_state, std::move(error), Phase::Invalid);
}

void MysqlStmtExecuteAwaitable::Machine::set_send_error(const IOError& io_error) noexcept
{
    detail::set_machine_io_error(m_state, io_error, MysqlErrorType::kSend, Phase::Invalid);
}

void MysqlStmtExecuteAwaitable::Machine::set_recv_error(const IOError& io_error) noexcept
{
    detail::set_machine_io_error(m_state, io_error, MysqlErrorType::kRecv, Phase::Invalid);
}

bool MysqlStmtExecuteAwaitable::Machine::prepare_read_window()
{
    return detail::prepare_machine_read_window(m_state, Phase::Invalid);
}

galay::kernel::MachineAction<MysqlStmtExecuteAwaitable::Result>
MysqlStmtExecuteAwaitable::Machine::advance()
{
    return detail::advance_single_command_machine<result_type>(
        m_state, m_has_io_scheduler, Phase::Invalid, Phase::SendCommand, Phase::Done,
        "StmtExecute machine entered invalid state",
        [this] {
            m_state.phase = Phase::ReceivingHeader;
        },
        [this] { return try_parse_from_ring_buffer(); },
        [this] { return prepare_read_window(); },
        [this](MysqlError err) { set_error(std::move(err)); },
        [this] {
            if (!m_state.result.has_value()) {
                m_state.result = std::optional<MysqlResultSet>(std::move(m_state.result_set));
            }
        });
}

void MysqlStmtExecuteAwaitable::Machine::on_read(std::expected<size_t, IOError> result)
{
    detail::handle_machine_read(
        std::move(result), m_state, Phase::Invalid,
        [this](const IOError& err) { set_recv_error(err); },
        [this](MysqlError err) { set_error(std::move(err)); });
}

void MysqlStmtExecuteAwaitable::Machine::on_write(std::expected<size_t, IOError> result)
{
    detail::handle_machine_write(
        std::move(result), m_state, Phase::Invalid,
        [this] {
            m_state.phase = Phase::ReceivingHeader;
        },
        [this](const IOError& err) { set_send_error(err); },
        [this](MysqlError err) { set_error(std::move(err)); });
}

std::expected<bool, MysqlError> MysqlStmtExecuteAwaitable::Machine::try_parse_from_ring_buffer()
{
    while (true) {
        size_t consumed = 0;
        auto pkt_opt = detail::extract_next_packet(*m_state.client, consumed);
        if (!pkt_opt) {
            return std::unexpected(std::move(pkt_opt.error()));
        }
        if (!pkt_opt->has_value()) {
            return false;
        }

        MysqlResultSet& target_rs = m_state.draining_more_results
            ? m_state.drain_result
            : m_state.result_set;
        auto step = detail::step_result_set_packet(
            *m_state.client, **pkt_opt, consumed,
            m_state.phase, Phase::ReceivingHeader, Phase::ReceivingColumns,
            Phase::ReceivingColumnEof, Phase::ReceivingRows,
            target_rs, m_state.column_count, m_state.columns_received,
            false, "Execute failed", "Error during row fetch",
            [this, &target_rs](const protocol::MysqlParser::PacketView& pkt, size_t pkt_consumed)
                -> std::expected<void, MysqlError> {
                if (m_state.draining_more_results) {
                    auto row = m_state.client->parser().parse_binary_row(
                        pkt.payload, pkt.payload_len, target_rs.fields());
                    if (!row) {
                        // Stored procedure trailing resultset may also use text rows in some modes
                        auto& scratch = m_state.client->row_view_scratch();
                        const auto terr = m_state.client->parser().parse_text_row_view_into(
                            pkt.payload, pkt.payload_len, target_rs.field_count(), scratch);
                        m_state.client->consume_extracted_packet(pkt_consumed);
                        if (terr != protocol::ParseError::kSuccess) {
                            return std::unexpected(
                                MysqlError(MysqlErrorType::kProtocol, "Parse trailing row failed"));
                        }
                        return {};
                    }
                    m_state.client->consume_extracted_packet(pkt_consumed);
                    return {};
                }
                const auto err = m_state.client->parser().parse_binary_row_into_result(
                    pkt.payload, pkt.payload_len, m_state.result_set.fields(), m_state.result_set);
                m_state.client->consume_extracted_packet(pkt_consumed);
                if (err != protocol::ParseError::kSuccess) {
                    return std::unexpected(MysqlError(MysqlErrorType::kProtocol, "Parse binary row failed"));
                }
                return {};
            });
        if (!step) {
            if (m_state.client->has_more_results()) {
                m_state.client->set_closed(true);
            }
            return std::unexpected(std::move(step.error()));
        }
        if (*step == detail::ResultSetPacketStep::kComplete) {
            m_state.result_set.set_status_flags(m_state.client->status_flags());
            if (m_state.client->has_more_results()) {
                m_state.draining_more_results = true;
                m_state.drain_result = MysqlResultSet{};
                m_state.column_count = 0;
                m_state.columns_received = 0;
                m_state.phase = Phase::ReceivingHeader;
                continue;
            }
            m_state.phase = Phase::Done;
            return true;
        }
    }
}

// ======================== MysqlPipelineAwaitable ========================

MysqlPipelineAwaitable MysqlPipelineAwaitable::make_error(MysqlError error) noexcept
{
    return MysqlPipelineAwaitable(PresetErrorTag{}, std::move(error));
}

MysqlPipelineAwaitable::MysqlPipelineAwaitable(PresetErrorTag tag, MysqlError error) noexcept
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  nullptr,
                  Machine(SharedState(tag, std::move(error))))
                  .build())
    , m_cfg_timeout(std::chrono::milliseconds(-1))
{
}

MysqlPipelineAwaitable::MysqlPipelineAwaitable(
    AsyncMysqlClient& client,
    std::span<const protocol::MysqlCommandView> commands)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  nullptr,
                  Machine(SharedState(client, commands)))
                  .build())
    , m_cfg_timeout(compute_configured_op_timeout(client.async_config(), !commands.empty()))
{
}

MysqlPipelineAwaitable::MysqlPipelineAwaitable(
    AsyncMysqlClient& client,
    protocol::MysqlEncodedBatch batch)
    : m_inner(galay::kernel::AwaitableBuilder<Result>::from_state_machine(
                  nullptr,
                  Machine(SharedState(client, std::move(batch))))
                  .build())
    , m_cfg_timeout(compute_configured_op_timeout(client.async_config(), batch.expected_responses > 0))
{
}

bool MysqlPipelineAwaitable::is_invalid() const
{
    return m_inner.machine().is_invalid();
}

MysqlPipelineAwaitable::SharedState::SharedState(PresetErrorTag, MysqlError error) noexcept
    : client(nullptr)
    , result(std::unexpected(std::move(error)))
    , phase(Phase::Invalid)
{
}

MysqlPipelineAwaitable::SharedState::SharedState(
    AsyncMysqlClient& client_in,
    std::span<const protocol::MysqlCommandView> commands)
    : client(&client_in)
    , expected_generation(client_in.m_close_generation.load(std::memory_order_acquire))
    , expected_results(commands.size())
    , phase(commands.empty() ? Phase::Done : Phase::SendCommands)
{
    try {
        if (commands.empty()) {
            client = nullptr;
            result = std::optional<std::vector<MysqlResultSet>>(std::vector<MysqlResultSet>{});
            return;
        }
        if (client_in.is_closed()) {
            client = nullptr;
            result = std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                                "MySQL connection is closed"));
            phase = Phase::Invalid;
            return;
        }
        if (expected_results > results.max_size()) {
            client = nullptr;
            result = std::unexpected(MysqlError(MysqlErrorType::kInvalidParam,
                                                "Pipeline command count exceeds maximum"));
            phase = Phase::Invalid;
            return;
        }

        size_t encoded_bytes = 0;
        for (const auto& cmd : commands) {
            if (cmd.encoded.empty()) {
                client = nullptr;
                result = std::unexpected(
                    MysqlError(MysqlErrorType::kInvalidParam, "Pipeline command encoded payload is empty"));
                phase = Phase::Invalid;
                return;
            }
            const uint8_t raw_cmd = cmd.encoded.size() > protocol::MYSQL_PACKET_HEADER_SIZE
                ? static_cast<uint8_t>(cmd.encoded[protocol::MYSQL_PACKET_HEADER_SIZE])
                : 0;
            if (cmd.kind == protocol::MysqlCommandKind::StmtPrepare ||
                cmd.kind == protocol::MysqlCommandKind::Quit ||
                raw_cmd == static_cast<uint8_t>(protocol::CommandType::COM_STMT_PREPARE) ||
                raw_cmd == static_cast<uint8_t>(protocol::CommandType::COM_QUIT)) {
                client = nullptr;
                result = std::unexpected(MysqlError(
                    MysqlErrorType::kInvalidParam,
                    "Pipeline command kind is unsupported for text result-set batch()"));
                phase = Phase::Invalid;
                return;
            }
            if (encoded_bytes > std::numeric_limits<size_t>::max() - cmd.encoded.size()) {
                client = nullptr;
                result = std::unexpected(MysqlError(
                    MysqlErrorType::kInvalidParam,
                    "Pipeline total encoded size overflows"));
                phase = Phase::Invalid;
                return;
            }
            encoded_bytes += cmd.encoded.size();
        }

        results.reserve(expected_results);
        if (client_in.async_config().result_row_reserve_hint > 0) {
            current_result.reserve_rows(client_in.async_config().result_row_reserve_hint);
        }
        encoded_cmd.reserve(encoded_bytes);
        for (const auto& cmd : commands) {
            encoded_cmd.append(cmd.encoded.data(), cmd.encoded.size());
        }
    } catch (...) {
        client = nullptr;
        result = std::unexpected(MysqlError(MysqlErrorType::kInternal, detail::kAwaitableInternalErrorMsg));
        phase = Phase::Invalid;
    }
}

MysqlPipelineAwaitable::SharedState::SharedState(
    AsyncMysqlClient& client_in,
    protocol::MysqlEncodedBatch batch)
    : client(&client_in)
    , expected_generation(client_in.m_close_generation.load(std::memory_order_acquire))
    , expected_results(batch.expected_responses)
    , encoded_cmd(std::move(batch.encoded))
    , phase(batch.expected_responses == 0 ? Phase::Done : Phase::SendCommands)
{
    try {
        if (expected_results == 0) {
            client = nullptr;
            result = std::optional<std::vector<MysqlResultSet>>(std::vector<MysqlResultSet>{});
            return;
        }
        if (client_in.is_closed()) {
            client = nullptr;
            result = std::unexpected(MysqlError(MysqlErrorType::kConnectionClosed,
                                                "MySQL connection is closed"));
            phase = Phase::Invalid;
            return;
        }
        if (encoded_cmd.empty()) {
            client = nullptr;
            result = std::unexpected(
                MysqlError(MysqlErrorType::kInvalidParam, "Pipeline command encoded payload is empty"));
            phase = Phase::Invalid;
            return;
        }
        if (expected_results > results.max_size() ||
            expected_results > encoded_cmd.size()) {
            client = nullptr;
            result = std::unexpected(
                MysqlError(MysqlErrorType::kInvalidParam, "Pipeline expected_responses exceeds encoded payload"));
            phase = Phase::Invalid;
            return;
        }

        results.reserve(expected_results);
        if (client_in.async_config().result_row_reserve_hint > 0) {
            current_result.reserve_rows(client_in.async_config().result_row_reserve_hint);
        }
    } catch (...) {
        client = nullptr;
        result = std::unexpected(MysqlError(MysqlErrorType::kInternal, detail::kAwaitableInternalErrorMsg));
        phase = Phase::Invalid;
    }
}

MysqlPipelineAwaitable::SharedState::SharedState(SharedState&& other) noexcept
    : client(std::exchange(other.client, nullptr))
    , expected_generation(other.expected_generation)
    , expected_results(other.expected_results)
    , encoded_cmd(std::move(other.encoded_cmd))
    , sent(other.sent)
    , results(std::move(other.results))
    , current_result(std::move(other.current_result))
    , drain_result(std::move(other.drain_result))
    , first_error(std::move(other.first_error))
    , read_iovecs(other.read_iovecs)
    , result(std::move(other.result))
    , column_count(other.column_count)
    , columns_received(other.columns_received)
    , completed_results(other.completed_results)
    , read_iov_count(other.read_iov_count)
    , phase(other.phase)
    , outbound_ready(std::exchange(other.outbound_ready, false))
    , draining_more_results(other.draining_more_results)
{
}

MysqlPipelineAwaitable::SharedState&
MysqlPipelineAwaitable::SharedState::operator=(SharedState&& other) noexcept
{
    if (this != &other) {
        poison_if_unfinished();
        client = std::exchange(other.client, nullptr);
        expected_generation = other.expected_generation;
        expected_results = other.expected_results;
        encoded_cmd = std::move(other.encoded_cmd);
        sent = other.sent;
        results = std::move(other.results);
        current_result = std::move(other.current_result);
        drain_result = std::move(other.drain_result);
        first_error = std::move(other.first_error);
        read_iovecs = other.read_iovecs;
        result = std::move(other.result);
        column_count = other.column_count;
        columns_received = other.columns_received;
        completed_results = other.completed_results;
        read_iov_count = other.read_iov_count;
        phase = other.phase;
        outbound_ready = std::exchange(other.outbound_ready, false);
        draining_more_results = other.draining_more_results;
    }
    return *this;
}

MysqlPipelineAwaitable::SharedState::~SharedState() noexcept
{
    poison_if_unfinished();
}

void MysqlPipelineAwaitable::SharedState::poison_if_unfinished() noexcept
{
    detail::poison_command_state_if_unfinished(*this, Phase::Done);
}

MysqlPipelineAwaitable::Machine::Machine(SharedState state)
    : m_state(std::move(state))
{
}

bool MysqlPipelineAwaitable::Machine::bind_controller_on_io_scheduler(
    galay::kernel::IOController*& controller_out) noexcept
{
    return detail::bind_command_controller_on_io_scheduler(m_state, Phase::Invalid, controller_out);
}

void MysqlPipelineAwaitable::Machine::fail_not_on_io_scheduler() noexcept
{
    detail::fail_command_not_on_io_scheduler(m_state, Phase::Invalid);
}

void MysqlPipelineAwaitable::Machine::fail_internal_error() noexcept
{
    detail::fail_command_internal_error(m_state, Phase::Invalid);
}

void MysqlPipelineAwaitable::Machine::set_error(MysqlError error) noexcept
{
    detail::set_machine_error(m_state, std::move(error), Phase::Invalid);
}

void MysqlPipelineAwaitable::Machine::set_send_error(const IOError& io_error) noexcept
{
    detail::set_machine_io_error(m_state, io_error, MysqlErrorType::kSend, Phase::Invalid);
}

void MysqlPipelineAwaitable::Machine::set_recv_error(const IOError& io_error) noexcept
{
    detail::set_machine_io_error(m_state, io_error, MysqlErrorType::kRecv, Phase::Invalid);
}

bool MysqlPipelineAwaitable::Machine::prepare_read_window()
{
    return detail::prepare_machine_read_window(m_state, Phase::Invalid);
}

void MysqlPipelineAwaitable::Machine::reset_current_result()
{
    m_state.phase = Phase::ReceivingHeader;
    m_state.current_result = MysqlResultSet{};
    m_state.drain_result = MysqlResultSet{};
    m_state.draining_more_results = false;
    if (m_state.client->async_config().result_row_reserve_hint > 0) {
        m_state.current_result.reserve_rows(m_state.client->async_config().result_row_reserve_hint);
    }
    m_state.column_count = 0;
    m_state.columns_received = 0;
}

void MysqlPipelineAwaitable::Machine::finalize_current_result()
{
    if (!m_state.first_error.has_value()) {
        m_state.results.push_back(std::move(m_state.current_result));
    }
    if (++m_state.completed_results >= m_state.expected_results) {
        m_state.phase = Phase::Done;
    } else {
        reset_current_result();
    }
}

galay::kernel::MachineAction<MysqlPipelineAwaitable::Result>
MysqlPipelineAwaitable::Machine::advance()
{
    return detail::advance_single_command_machine<result_type>(
        m_state, m_has_io_scheduler, Phase::Invalid, Phase::SendCommands, Phase::Done,
        "Pipeline machine entered invalid state",
        [this] {
            m_state.phase = Phase::ReceivingHeader;
        },
        [this] { return try_parse_from_ring_buffer(); },
        [this] { return prepare_read_window(); },
        [this](MysqlError err) { set_error(std::move(err)); },
        [this] {
            if (!m_state.result.has_value()) {
                if (m_state.first_error.has_value()) {
                    m_state.result = std::unexpected(std::move(*m_state.first_error));
                } else {
                    m_state.result =
                        std::optional<std::vector<MysqlResultSet>>(std::move(m_state.results));
                }
            }
        });
}

void MysqlPipelineAwaitable::Machine::on_read(std::expected<size_t, IOError> result)
{
    detail::handle_machine_read(
        std::move(result), m_state, Phase::Invalid,
        [this](const IOError& err) { set_recv_error(err); },
        [this](MysqlError err) { set_error(std::move(err)); });
}

void MysqlPipelineAwaitable::Machine::on_write(std::expected<size_t, IOError> result)
{
    detail::handle_machine_write(
        std::move(result), m_state, Phase::Invalid,
        [this] {
            m_state.phase = Phase::ReceivingHeader;
        },
        [this](const IOError& err) { set_send_error(err); },
        [this](MysqlError err) { set_error(std::move(err)); });
}

std::expected<bool, MysqlError> MysqlPipelineAwaitable::Machine::try_parse_from_ring_buffer()
{
    while (m_state.completed_results < m_state.expected_results) {
        size_t consumed = 0;
        auto pkt_opt = detail::extract_next_packet(*m_state.client, consumed);
        if (!pkt_opt) {
            m_state.client->set_closed(true);
            return std::unexpected(std::move(pkt_opt.error()));
        }
        if (!pkt_opt->has_value()) {
            return false;
        }

        MysqlResultSet& target_rs = m_state.draining_more_results
            ? m_state.drain_result
            : m_state.current_result;
        auto step = detail::step_result_set_packet(
            *m_state.client, **pkt_opt, consumed,
            m_state.phase, Phase::ReceivingHeader, Phase::ReceivingColumns,
            Phase::ReceivingColumnEof, Phase::ReceivingRows,
            target_rs, m_state.column_count, m_state.columns_received,
            !m_state.draining_more_results, "Pipeline query failed", "Pipeline row fetch failed",
            [this](const protocol::MysqlParser::PacketView& pkt, size_t pkt_consumed)
                -> std::expected<void, MysqlError> {
                if (m_state.draining_more_results) {
                    auto& scratch = m_state.client->row_view_scratch();
                    const auto err = m_state.client->parser().parse_text_row_view_into(
                        pkt.payload, pkt.payload_len, static_cast<size_t>(m_state.column_count), scratch);
                    m_state.client->consume_extracted_packet(pkt_consumed);
                    if (err != protocol::ParseError::kSuccess) {
                        return std::unexpected(
                            MysqlError(MysqlErrorType::kProtocol, "Failed to parse trailing pipeline row"));
                    }
                    return {};
                }
                return detail::parse_and_add_text_row(
                    *m_state.client, pkt, pkt_consumed, m_state.column_count, m_state.current_result);
            });
        if (!step) {
            if (step.error().type() == MysqlErrorType::kServer && !m_state.client->has_more_results()) {
                if (!m_state.first_error.has_value()) {
                    m_state.first_error.emplace(std::move(step.error()));
                }
                if (++m_state.completed_results >= m_state.expected_results) {
                    m_state.phase = Phase::Done;
                    return true;
                }
                reset_current_result();
                continue;
            }
            m_state.client->set_closed(true);
            return std::unexpected(std::move(step.error()));
        }
        if (*step == detail::ResultSetPacketStep::kComplete) {
            m_state.current_result.set_status_flags(m_state.client->status_flags());
            if (m_state.client->has_more_results()) {
                m_state.draining_more_results = true;
                m_state.drain_result = MysqlResultSet{};
                m_state.column_count = 0;
                m_state.columns_received = 0;
                m_state.phase = Phase::ReceivingHeader;
                continue;
            }
            finalize_current_result();
            if (m_state.phase == Phase::Done) {
                return true;
            }
        }
    }

    m_state.phase = Phase::Done;
    return true;
}

} // namespace details
} // namespace galay::mysql

#endif // GALAY_MYSQL_DETAILS_AWAITABLE_INL
