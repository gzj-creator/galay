/**
 * @file ws_conn.h
 * @brief WebSocket 连接，封装底层资源和回显功能
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 WsConnImpl 模板类，封装 WebSocket 连接的底层 Socket 和 RingBuffer，
 *          支持读取器/写入器获取和零拷贝回显操作。
 */

#ifndef GALAY_WS_CONN_H
#define GALAY_WS_CONN_H

#include "ws_reader.h"
#include "ws_writer.h"
#include "../../galay-http/kernel/http_conn.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/core/task.h"
#include "ws_ring_buffer.h"

namespace galay::websocket
{

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class WsConnImpl;

namespace detail {

inline size_t encode_server_echo_header(char out[10], WsOpcode opcode, size_t payload_size) noexcept {
    size_t header_size = 0;
    out[header_size++] = static_cast<char>(0x80 | (static_cast<uint8_t>(opcode) & 0x0F));
    if (payload_size < 126) {
        out[header_size++] = static_cast<char>(payload_size);
        return header_size;
    }

    if (payload_size <= 0xFFFF) {
        out[header_size++] = 126;
        out[header_size++] = static_cast<char>((payload_size >> 8) & 0xFF);
        out[header_size++] = static_cast<char>(payload_size & 0xFF);
        return header_size;
    }

    out[header_size++] = 127;
    for (int i = 7; i >= 0; --i) {
        out[header_size++] = static_cast<char>((static_cast<uint64_t>(payload_size) >> (i * 8)) & 0xFF);
    }
    return header_size;
}

struct WsEchoDirectSendState {
    char header[10] = {0};
    size_t header_size = 0;
    size_t consume_bytes = 0;
    char* data = nullptr;
    size_t total_bytes = 0;
    size_t sent_bytes = 0;
    galay::kernel::IoVecCursor cursor;

    WsEchoDirectSendState() noexcept = default;
    WsEchoDirectSendState(const WsEchoDirectSendState&) = delete;
    WsEchoDirectSendState& operator=(const WsEchoDirectSendState&) = delete;

    WsEchoDirectSendState(WsEchoDirectSendState&& other) noexcept {
        move_from(std::move(other));
    }

    WsEchoDirectSendState& operator=(WsEchoDirectSendState&& other) noexcept {
        if (this != &other) {
            move_from(std::move(other));
        }
        return *this;
    }

    bool use_contiguous() const noexcept { return data != nullptr && total_bytes > 0; }
    bool use_cursor() const noexcept { return !cursor.empty(); }
    bool active() const noexcept { return use_contiguous() || use_cursor(); }
    bool has_partial_progress() const noexcept {
        return sent_bytes > 0 && (use_contiguous() ? sent_bytes < total_bytes : use_cursor());
    }

    void reset() noexcept {
        header_size = 0;
        consume_bytes = 0;
        data = nullptr;
        total_bytes = 0;
        sent_bytes = 0;
        cursor.clear();
    }

private:
    void move_from(WsEchoDirectSendState&& other) noexcept {
        std::memcpy(header, other.header, sizeof(header));
        header_size = std::exchange(other.header_size, 0);
        consume_bytes = std::exchange(other.consume_bytes, 0);
        data = std::exchange(other.data, nullptr);
        total_bytes = std::exchange(other.total_bytes, 0);
        sent_bytes = std::exchange(other.sent_bytes, 0);
        cursor = std::move(other.cursor);
        if (auto* first = cursor.data(); first != nullptr && first->iov_len <= header_size) {
            const size_t offset = header_size - first->iov_len;
            if (first->iov_base == other.header + offset) {
                first->iov_base = header + offset;
            }
        }
        other.cursor.clear();
    }
};

struct WsEchoWriteLockGuard {
    bool held = false;

    WsEchoWriteLockGuard() noexcept = default;
    WsEchoWriteLockGuard(const WsEchoWriteLockGuard&) = delete;
    WsEchoWriteLockGuard& operator=(const WsEchoWriteLockGuard&) = delete;
    WsEchoWriteLockGuard(WsEchoWriteLockGuard&& other) noexcept
        : held(std::exchange(other.held, false)) {}
    WsEchoWriteLockGuard& operator=(WsEchoWriteLockGuard&& other) noexcept {
        held = std::exchange(other.held, false);
        return *this;
    }

    bool acquire(galay::kernel::AsyncMutex* mtx) noexcept {
        if (held || mtx == nullptr) {
            return true;
        }
        if (!mtx->try_lock()) {
            return false;
        }
        held = true;
        return true;
    }

    void release(galay::kernel::AsyncMutex* mtx) noexcept {
        if (held) {
            held = false;
            if (mtx != nullptr) {
                mtx->unlock();
            }
        }
    }
};

template<typename ConnT>
inline bool try_prepare_ws_echo_zero_copy(ConnT* conn,
                                          const WsReaderSetting& reader_setting,
                                          bool first_frame,
                                          WsEchoDirectSendState& direct_send,
                                          std::string& message,
                                          WsOpcode& opcode) {
    if (!conn->m_is_server || !first_frame) {
        return false;
    }

    auto read_iovecs = galay::kernel::borrow_read_iovecs(conn->m_ring_buffer);
    WsConsumeFastPathView view;
    if (!bind_ws_consume_fast_path_view(read_iovecs.data(), read_iovecs.size(), conn->m_is_server, view)) {
        return false;
    }

    if (view.payload_length > reader_setting.max_frame_size ||
        view.payload_length > reader_setting.max_message_size) {
        return false;
    }

    if (view.opcode == WsOpcode::Text &&
        ((view.payload_iovecs.size() == 1)
             ? !ws_is_valid_utf8_masked_span(view.payload_data, view.payload_length, view.masking_key)
             : !ws_is_valid_utf8_masked_iovecs(view.payload_iovecs.data(),
                                               view.payload_iovecs.size(),
                                               view.masking_key))) {
        return false;
    }

    const size_t header_size = encode_server_echo_header(
        direct_send.header,
        view.opcode,
        view.payload_length);

    if (view.payload_iovecs.size() == 1 &&
        view.payload_data != nullptr &&
        view.contiguous_headroom >= header_size) {
        ws_apply_mask_in_place(view.payload_data, view.payload_length, view.masking_key);
        std::memcpy(view.payload_data - header_size, direct_send.header, header_size);

        opcode = view.opcode;
        message.clear();
        ++conn->m_echo_counters.composite_hits;
        ++conn->m_echo_counters.zero_copy_hits;
        direct_send.reset();
        direct_send.data = view.payload_data - header_size;
        direct_send.total_bytes = header_size + view.payload_length;
        direct_send.sent_bytes = 0;
        direct_send.consume_bytes = view.frame_length;
        return true;
    }

    ws_apply_mask_iovecs_in_place(view.payload_iovecs.data(), view.payload_iovecs.size(), view.masking_key);

    opcode = view.opcode;
    message.clear();
    ++conn->m_echo_counters.composite_hits;
    ++conn->m_echo_counters.zero_copy_hits;
    direct_send.reset();
    direct_send.header_size = header_size;
    direct_send.consume_bytes = view.frame_length;
    direct_send.cursor.reserve(3);
    direct_send.cursor.append({
        direct_send.header,
        direct_send.header_size,
    });
    for (size_t i = 0; i < view.payload_iovecs.size(); ++i) {
        direct_send.cursor.append(view.payload_iovecs[i]);
    }
    return true;
}

template<typename SocketType,
         RingBufferBackendStrategy Strategy>
struct WsEchoCore {
    static constexpr bool kIsSsl = is_ssl_socket_v<SocketType>;
    using result_type = std::expected<bool, WsError>;
    static constexpr auto kSequenceOwnerDomain = galay::kernel::SequenceOwnerDomain::ReadWrite;
    using DirectSendState = WsEchoDirectSendState;
#ifdef GALAY_SSL_FEATURE_ENABLED
    using ActionType = std::conditional_t<
        kIsSsl,
        galay::ssl::SslMachineAction<result_type>,
        galay::kernel::MachineAction<result_type>>;
#else
    using ActionType = galay::kernel::MachineAction<result_type>;
#endif

    static WsWriterSetting resolve_writer_setting(WsConnImpl<SocketType, Strategy>* conn,
                                                  WsWriterSetting setting) {
        setting.use_mask = !conn->m_is_server;
        return setting;
    }

    WsEchoCore(WsConnImpl<SocketType, Strategy>* conn,
               const WsReaderSetting& reader_setting,
               WsWriterSetting writer_setting,
               std::string& message,
               WsOpcode& opcode,
               bool preserve_message = true,
               bool loop_until_close = false)
        : m_conn(conn)
        , m_reader_setting(reader_setting)
        , m_read_state(conn->m_ring_buffer,
                       m_reader_setting,
                       message,
                       opcode,
                       conn->m_is_server,
                       true,
                       conn->ensure_fragment_progress())
        , m_writer(resolve_writer_setting(conn, writer_setting),
                   conn->m_socket,
                   conn->ensure_write_mutex(),
                   conn->ensure_write_poisoned())
        , m_message_ptr(&message)
        , m_opcode_ptr(&opcode)
        , m_preserve_message(preserve_message)
        , m_loop_until_close(loop_until_close) {}

    WsEchoCore(const WsEchoCore&) = delete;
    WsEchoCore& operator=(const WsEchoCore&) = delete;

    WsEchoCore(WsEchoCore&& other) noexcept
        : m_conn(std::exchange(other.m_conn, nullptr))
        , m_reader_setting(std::move(other.m_reader_setting))
        , m_read_state(std::move(other.m_read_state))
        , m_writer(std::move(other.m_writer))
        , m_message_ptr(other.m_message_ptr)
        , m_opcode_ptr(other.m_opcode_ptr)
        , m_preserve_message(other.m_preserve_message)
        , m_loop_until_close(other.m_loop_until_close)
        , m_close_after_send(other.m_close_after_send)
        , m_writer_using_writev(other.m_writer_using_writev)
        , m_write_lock(std::move(other.m_write_lock))
        , m_echo_coalesce_buf(std::move(other.m_echo_coalesce_buf))
        , m_direct_send(std::move(other.m_direct_send))
        , m_direct_iovec(other.m_direct_iovec)
        , m_stage(other.m_stage)
        , m_result(std::move(other.m_result)) {}

    WsEchoCore& operator=(WsEchoCore&& other) noexcept {
        if (this != &other) {
            teardown_write_state();
            m_conn = std::exchange(other.m_conn, nullptr);
            m_reader_setting = std::move(other.m_reader_setting);
            m_read_state = std::move(other.m_read_state);
            m_writer = std::move(other.m_writer);
            m_message_ptr = other.m_message_ptr;
            m_opcode_ptr = other.m_opcode_ptr;
            m_preserve_message = other.m_preserve_message;
            m_loop_until_close = other.m_loop_until_close;
            m_close_after_send = other.m_close_after_send;
            m_writer_using_writev = other.m_writer_using_writev;
            m_write_lock = std::move(other.m_write_lock);
            m_echo_coalesce_buf = std::move(other.m_echo_coalesce_buf);
            m_direct_send = std::move(other.m_direct_send);
            m_direct_iovec = other.m_direct_iovec;
            m_stage = other.m_stage;
            m_result = std::move(other.m_result);
        }
        return *this;
    }

    ~WsEchoCore() noexcept {
        teardown_write_state();
    }

    ActionType advance() {
        if (m_conn != nullptr) {
            ++m_conn->m_echo_counters.composite_advance_calls;
        }
        if (m_result.has_value()) {
            return ActionType::complete(std::move(*m_result));
        }

        try {
            while (true) {
                if (m_stage == Stage::kRead) {
                    if (!m_preserve_message && try_prepare_zero_copy()) {
                        m_stage = Stage::kWrite;
                        continue;
                    }

                    if (m_read_state.parse_from_buffer()) {
                        auto parsed = m_read_state.take_result();
                        if (!parsed.has_value()) {
                            m_result = std::unexpected(parsed.error());
                            return ActionType::complete(std::move(*m_result));
                        }

                        if (*m_opcode_ptr == WsOpcode::Text || *m_opcode_ptr == WsOpcode::Binary) {
                            ++m_conn->m_echo_counters.composite_hits;
                            if constexpr (kIsSsl) {
                                ++m_conn->m_echo_counters.ssl_direct_message_hits;
                                if (m_preserve_message) {
                                    m_writer.prepare_ssl_message(*m_opcode_ptr, *m_message_ptr);
                                } else {
                                    m_writer.prepare_ssl_message(*m_opcode_ptr, std::move(*m_message_ptr));
                                }
                            } else {
                                auto frame = (*m_opcode_ptr == WsOpcode::Text)
                                    ? (m_preserve_message
                                           ? WsFrameParser::create_text_frame(*m_message_ptr)
                                           : WsFrameParser::create_text_frame(std::move(*m_message_ptr)))
                                    : (m_preserve_message
                                           ? WsFrameParser::create_binary_frame(*m_message_ptr)
                                           : WsFrameParser::create_binary_frame(std::move(*m_message_ptr)));
                                m_writer.prepare_send_frame(std::move(frame));
                            }
                            m_stage = Stage::kWrite;
                            continue;
                        }

                        if (m_loop_until_close) {
                            if (*m_opcode_ptr == WsOpcode::Ping) {
                                if constexpr (kIsSsl) {
                                    m_writer.prepare_ssl_message(WsOpcode::Pong, *m_message_ptr);
                                } else {
                                    m_writer.prepare_send_frame(
                                        WsFrameParser::create_pong_frame(*m_message_ptr));
                                }
                                m_stage = Stage::kWrite;
                                continue;
                            }
                            if (*m_opcode_ptr == WsOpcode::Close) {
                                if (m_conn->m_fragment_progress != nullptr) {
                                    m_conn->m_fragment_progress->reset();
                                }
                                m_writer.prepare_send_frame(
                                    WsFrameParser::create_close_frame(WsCloseCode::Normal));
                                m_close_after_send = true;
                                m_stage = Stage::kWrite;
                                continue;
                            }
                            finish_loop_message();
                            continue;
                        }

                        ++m_conn->m_echo_counters.composite_fallbacks;
                        m_result = true;
                        return ActionType::complete(true);
                    }

                    if constexpr (kIsSsl) {
#ifdef GALAY_SSL_FEATURE_ENABLED
                        char* recv_buffer = nullptr;
                        size_t recv_length = 0;
                        if (!m_read_state.prepare_recv_window(recv_buffer, recv_length)) {
                            m_result = m_read_state.take_result();
                            return ActionType::complete(std::move(*m_result));
                        }
                        return ActionType::recv(recv_buffer, recv_length);
#endif
                    } else {
                        if (!m_read_state.prepare_recv_window()) {
                            m_result = m_read_state.take_result();
                            return ActionType::complete(std::move(*m_result));
                        }
                        return ActionType::wait_readv(
                            m_read_state.recv_iovecs_data(),
                            m_read_state.recv_iovecs_count());
                    }
                }

                if (m_writer.is_write_poisoned()) {
                    abort_direct_send();
                    release_echo_coalesce_buf();
                    m_writer.reset_pending_state();
                    release_echo_write_lock();
                    m_result = std::unexpected(WsError(
                        kWsSendError, "WebSocket write stream poisoned after partial frame abort"));
                    return ActionType::complete(std::move(*m_result));
                }
                if (!acquire_echo_write_lock()) {
                    abort_direct_send();
                    release_echo_coalesce_buf();
                    m_writer.reset_pending_state();
                    m_result = std::unexpected(WsError(
                        kWsSendError, "WebSocket write lock busy during echo"));
                    return ActionType::complete(std::move(*m_result));
                }

                if (m_direct_send.active()) {
                    if (m_direct_send.use_contiguous()) {
                        if (m_direct_send.sent_bytes >= m_direct_send.total_bytes) {
                            m_conn->m_ring_buffer.consume(m_direct_send.consume_bytes);
                            m_direct_send.reset();
                            release_echo_write_lock();
                            if (m_loop_until_close) {
                                finish_loop_message();
                                continue;
                            }
                            m_result = true;
                            return ActionType::complete(true);
                        }

                        char* const ptr = m_direct_send.data + m_direct_send.sent_bytes;
                        const size_t len = m_direct_send.total_bytes - m_direct_send.sent_bytes;
                        if constexpr (kIsSsl) {
#ifdef GALAY_SSL_FEATURE_ENABLED
                            return ActionType::send(ptr, len);
#endif
                        } else {
                            m_direct_iovec = {ptr, len};
                            return ActionType::wait_writev(&m_direct_iovec, 1);
                        }
                    }

                    if (m_direct_send.cursor.empty()) {
                        m_conn->m_ring_buffer.consume(m_direct_send.consume_bytes);
                        m_direct_send.reset();
                        release_echo_write_lock();
                        if (m_loop_until_close) {
                            finish_loop_message();
                            continue;
                        }
                        m_result = true;
                        return ActionType::complete(true);
                    }

                    if constexpr (kIsSsl) {
#ifdef GALAY_SSL_FEATURE_ENABLED
                        const auto* direct_iov = m_direct_send.cursor.data();
                        return ActionType::send(
                            static_cast<const char*>(direct_iov->iov_base),
                            direct_iov->iov_len);
#endif
                    } else {
                        return ActionType::wait_writev(
                            m_direct_send.cursor.data(),
                            m_direct_send.cursor.count());
                    }
                }

                if (m_writer.get_remaining_bytes() == 0) {
                    release_echo_coalesce_buf();
                    release_echo_write_lock();
                    if (m_loop_until_close && !m_close_after_send) {
                        finish_loop_message();
                        continue;
                    }
                    m_result = true;
                    return ActionType::complete(true);
                }

                const auto* iov_data = m_writer.get_iovecs_data();
                const size_t iov_count = m_writer.get_iovecs_count();
                if constexpr (kIsSsl) {
#ifdef GALAY_SSL_FEATURE_ENABLED
                    if (iov_data != nullptr && iov_count > 0) {
                        m_writer_using_writev = true;
                        if (iov_count == 1 ||
                            iov_data[0].iov_len >= galay::ssl::detail::kSslBatchCoalesceCap) {
                            return ActionType::send(
                                static_cast<const char*>(iov_data[0].iov_base),
                                iov_data[0].iov_len);
                        }
                        if (!m_echo_coalesce_buf) {
                            m_echo_coalesce_buf =
                                galay::ssl::detail::thread_local_ssl_coalesce_pool().acquire();
                        }
                        const auto sel = galay::ssl::detail::select_ssl_coalesced_chunk(
                            std::span<const struct iovec>(iov_data, iov_count),
                            std::span<char>(
                                m_echo_coalesce_buf.get(),
                                m_echo_coalesce_buf ? galay::ssl::detail::kSslBatchCoalesceCap : 0));
                        if (sel.invalid_segment) {
                            release_echo_coalesce_buf();
                            release_echo_write_lock();
                            m_result =
                                std::unexpected(WsError(kWsSendError, "Invalid SSL writev segment"));
                            return ActionType::complete(std::move(*m_result));
                        }
                        if (sel.chunk.empty()) {
                            release_echo_coalesce_buf();
                            release_echo_write_lock();
                            if (m_loop_until_close && !m_close_after_send) {
                                finish_loop_message();
                                continue;
                            }
                            m_result = true;
                            return ActionType::complete(true);
                        }
                        return ActionType::send(sel.chunk.data(), sel.chunk.size());
                    }

                    m_writer_using_writev = false;
                    return ActionType::send(
                        m_writer.buffer_data() + m_writer.sent_bytes(),
                        m_writer.get_remaining_bytes());
#endif
                } else {
                    if (iov_data == nullptr || iov_count == 0) {
                        release_echo_write_lock();
                        m_result = std::unexpected(WsError(kWsSendError, "No remaining iovec to write"));
                        return ActionType::complete(std::move(*m_result));
                    }
                    return ActionType::wait_writev(iov_data, iov_count);
                }
            }
        } catch (const std::length_error& e) {
            abort_direct_send();
            release_echo_coalesce_buf();
            m_writer.reset_pending_state();
            release_echo_write_lock();
            m_result = std::unexpected(WsError(kWsMessageTooLarge, e.what()));
            return ActionType::complete(std::move(*m_result));
        } catch (const std::bad_alloc&) {
            abort_direct_send();
            release_echo_coalesce_buf();
            m_writer.reset_pending_state();
            release_echo_write_lock();
            m_result = std::unexpected(WsError(kWsConnectionError, "Out of memory during WebSocket echo"));
            return ActionType::complete(std::move(*m_result));
        } catch (const std::exception& e) {
            abort_direct_send();
            release_echo_coalesce_buf();
            m_writer.reset_pending_state();
            release_echo_write_lock();
            m_result = std::unexpected(WsError(kWsUnknownError, e.what()));
            return ActionType::complete(std::move(*m_result));
        } catch (...) {
            abort_direct_send();
            release_echo_coalesce_buf();
            m_writer.reset_pending_state();
            release_echo_write_lock();
            m_result = std::unexpected(WsError(kWsUnknownError, "Unexpected error during WebSocket echo"));
            return ActionType::complete(std::move(*m_result));
        }
    }

    void on_read(std::expected<size_t, galay::kernel::IOError> result) {
        if (!result) {
            m_read_state.set_recv_error(result.error());
            m_result = m_read_state.take_result();
            return;
        }
        if (result.value() == 0) {
            m_read_state.on_peer_closed();
            m_result = m_read_state.take_result();
            return;
        }
        m_read_state.on_bytes_received(result.value());
    }

    void on_write(std::expected<size_t, galay::kernel::IOError> result) {
        handle_write_result(result);
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    void on_handshake(std::expected<void, galay::ssl::SslError>) {}

    void on_recv(std::expected<size_t, galay::ssl::SslError> result) {
        if (!result) {
            m_read_state.set_ssl_recv_error(result.error());
            m_result = m_read_state.take_result();
            return;
        }
        if (result.value() == 0) {
            m_read_state.on_peer_closed();
            m_result = m_read_state.take_result();
            return;
        }
        m_read_state.on_bytes_received(result.value());
    }

    void on_send(std::expected<size_t, galay::ssl::SslError> result) {
        handle_write_result(result);
    }

    void on_shutdown(std::expected<void, galay::ssl::SslError>) {}
#endif

protected:
    void rebind_storage(std::string& message, WsOpcode& opcode) noexcept {
        m_message_ptr = &message;
        m_opcode_ptr = &opcode;
        m_read_state.rebind_storage(message, opcode);
    }

private:
    enum class Stage : uint8_t {
        kRead,
        kWrite,
    };

    void mark_ssl_echo_write_corrupted_and_poisoned() noexcept {
#ifdef GALAY_SSL_FEATURE_ENABLED
        if constexpr (kIsSsl) {
            if (m_conn != nullptr && m_conn->m_socket.engine() != nullptr) {
                m_conn->m_socket.engine()->mark_write_corrupted();
            }
        }
#endif
        m_writer.mark_write_poisoned();
    }

    void poison_if_ssl_echo_write_dirty() noexcept {
#ifdef GALAY_SSL_FEATURE_ENABLED
        if constexpr (kIsSsl) {
            if (m_conn != nullptr && m_conn->m_socket.engine() != nullptr) {
                auto* eng = m_conn->m_socket.engine();
                if (eng->is_write_corrupted() || eng->pending_encrypted_output() > 0) {
                    eng->mark_write_corrupted();
                    m_writer.mark_write_poisoned();
                }
            }
        }
#endif
    }

    template<typename IoResultT>
    void handle_write_result(const IoResultT& result) {
        constexpr const char* kZeroWriteMsg =
            kIsSsl ? "SSL send returned zero bytes" : "TCP writev returned zero bytes";
        if (m_direct_send.active()) {
            if (!result) {
                if (m_direct_send.has_partial_progress()) {
                    mark_ssl_echo_write_corrupted_and_poisoned();
                } else {
                    poison_if_ssl_echo_write_dirty();
                }
                abort_direct_send();
                release_echo_write_lock();
                m_result = std::unexpected(WsError(result.error()));
                return;
            }
            if (result.value() == 0) {
                if (m_direct_send.has_partial_progress()) {
                    mark_ssl_echo_write_corrupted_and_poisoned();
                } else {
                    poison_if_ssl_echo_write_dirty();
                }
                abort_direct_send();
                release_echo_write_lock();
                m_result = std::unexpected(WsError(kWsSendError, kZeroWriteMsg));
                return;
            }

            if (m_direct_send.use_contiguous()) {
                m_direct_send.sent_bytes += result.value();
            } else {
                m_direct_send.sent_bytes += result.value();
                m_direct_send.cursor.advance(result.value());
            }

            if ((m_direct_send.use_contiguous() && m_direct_send.sent_bytes >= m_direct_send.total_bytes) ||
                (m_direct_send.use_cursor() && m_direct_send.cursor.empty())) {
                m_conn->m_ring_buffer.consume(m_direct_send.consume_bytes);
                m_direct_send.reset();
                release_echo_write_lock();
                if (m_loop_until_close) {
                    finish_loop_message();
                } else {
                    m_result = true;
                }
            }
            return;
        }

        if (!result) {
            if (m_writer.sent_bytes() > 0 && m_writer.get_remaining_bytes() > 0) {
                mark_ssl_echo_write_corrupted_and_poisoned();
            } else {
                poison_if_ssl_echo_write_dirty();
            }
            release_echo_coalesce_buf();
            m_writer.reset_pending_state();
            release_echo_write_lock();
            m_result = std::unexpected(WsError(result.error()));
            return;
        }

        const size_t written = result.value();
        if (written == 0) {
            if (m_writer.sent_bytes() > 0 && m_writer.get_remaining_bytes() > 0) {
                mark_ssl_echo_write_corrupted_and_poisoned();
            } else {
                poison_if_ssl_echo_write_dirty();
            }
            release_echo_coalesce_buf();
            m_writer.reset_pending_state();
            release_echo_write_lock();
            m_result = std::unexpected(WsError(kWsSendError, kZeroWriteMsg));
            return;
        }

        if constexpr (kIsSsl) {
            if (m_writer_using_writev) {
                m_writer.update_remaining_writev(written);
            } else {
                m_writer.update_remaining(written);
            }
        } else {
            m_writer.update_remaining_writev(written);
        }

        if (m_writer.get_remaining_bytes() == 0) {
            release_echo_coalesce_buf();
            release_echo_write_lock();
            if (m_loop_until_close && !m_close_after_send) {
                finish_loop_message();
            } else {
                m_result = true;
            }
            return;
        }

        if constexpr (!kIsSsl) {
            if (m_writer.get_iovecs_data() == nullptr || m_writer.get_iovecs_count() == 0) {
                if (m_writer.sent_bytes() > 0) {
                    m_writer.mark_write_poisoned();
                }
                m_writer.reset_pending_state();
                release_echo_write_lock();
                m_result = std::unexpected(WsError(kWsSendError, "No remaining iovec to write"));
            }
        }
    }

    bool try_prepare_zero_copy() {
        return try_prepare_ws_echo_zero_copy(
            m_conn,
            m_reader_setting,
            m_read_state.m_first_frame,
            m_direct_send,
            *m_message_ptr,
            *m_opcode_ptr);
    }

    bool acquire_echo_write_lock() noexcept {
        return m_write_lock.acquire(m_conn != nullptr ? m_conn->ensure_write_mutex() : nullptr);
    }

    void release_echo_write_lock() noexcept {
        m_write_lock.release(m_conn != nullptr ? m_conn->m_write_mutex.get() : nullptr);
    }

    void teardown_write_state() noexcept {
        if (m_write_lock.held && (m_direct_send.active() || m_writer.get_remaining_bytes() > 0)) {
            if constexpr (kIsSsl) {
                mark_ssl_echo_write_corrupted_and_poisoned();
            } else if (m_direct_send.has_partial_progress() ||
                       (m_writer.sent_bytes() > 0 && m_writer.get_remaining_bytes() > 0)) {
                mark_ssl_echo_write_corrupted_and_poisoned();
            }
        }
        abort_direct_send();
        release_echo_coalesce_buf();
        release_echo_write_lock();
    }

    void abort_direct_send() noexcept {
        if (m_direct_send.consume_bytes > 0 && m_conn != nullptr) {
            m_conn->m_ring_buffer.consume(m_direct_send.consume_bytes);
        }
        m_direct_send.reset();
    }

    void finish_loop_message() {
        release_echo_write_lock();
        m_close_after_send = false;
        m_writer_using_writev = false;
        release_echo_coalesce_buf();
        m_writer.reset_pending_state();
        m_stage = Stage::kRead;
        m_read_state.reset_for_next_message();
    }

    void release_echo_coalesce_buf() noexcept {
#ifdef GALAY_SSL_FEATURE_ENABLED
        if constexpr (kIsSsl) {
            if (m_echo_coalesce_buf) {
                galay::ssl::detail::thread_local_ssl_coalesce_pool().release(
                    std::move(m_echo_coalesce_buf));
            }
        }
#endif
    }

    WsConnImpl<SocketType, Strategy>* m_conn;
    WsReaderSetting m_reader_setting;
    WsMessageReadState<Strategy> m_read_state;
    WsWriterImpl<SocketType> m_writer;
    std::string* m_message_ptr;
    WsOpcode* m_opcode_ptr;
    bool m_preserve_message = true;
    bool m_loop_until_close = false;
    bool m_close_after_send = false;
    bool m_writer_using_writev = false;
    WsEchoWriteLockGuard m_write_lock;
    std::unique_ptr<char[]> m_echo_coalesce_buf;
    DirectSendState m_direct_send;
    struct iovec m_direct_iovec{};
    Stage m_stage = Stage::kRead;
    std::optional<result_type> m_result;
};

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using WsEchoMachine = WsEchoCore<SocketType, Strategy>;

struct WsOwnedEchoStorage {
    std::string m_message;
    WsOpcode m_opcode = WsOpcode::Close;
};

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsEchoLoopCore : WsOwnedEchoStorage, WsEchoCore<SocketType, Strategy> {
    explicit WsEchoLoopCore(WsConnImpl<SocketType, Strategy>* conn,
                            const WsReaderSetting& reader_setting,
                            WsWriterSetting writer_setting)
        : WsOwnedEchoStorage{}
        , WsEchoCore<SocketType, Strategy>(
              conn, reader_setting, writer_setting, this->m_message, this->m_opcode, false, true) {}

    WsEchoLoopCore(const WsEchoLoopCore&) = delete;
    WsEchoLoopCore& operator=(const WsEchoLoopCore&) = delete;

    WsEchoLoopCore(WsEchoLoopCore&& other) noexcept
        : WsOwnedEchoStorage(std::move(static_cast<WsOwnedEchoStorage&>(other)))
        , WsEchoCore<SocketType, Strategy>(
              std::move(static_cast<WsEchoCore<SocketType, Strategy>&>(other))) {
        this->rebind_storage(this->m_message, this->m_opcode);
    }

    WsEchoLoopCore& operator=(WsEchoLoopCore&& other) noexcept {
        if (this != &other) {
            static_cast<WsOwnedEchoStorage&>(*this) =
                std::move(static_cast<WsOwnedEchoStorage&>(other));
            static_cast<WsEchoCore<SocketType, Strategy>&>(*this) =
                std::move(static_cast<WsEchoCore<SocketType, Strategy>&>(other));
            this->rebind_storage(this->m_message, this->m_opcode);
        }
        return *this;
    }
};

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using WsEchoLoopMachine = WsEchoLoopCore<SocketType, Strategy>;

#ifdef GALAY_SSL_FEATURE_ENABLED
template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using WsSslEchoMachine = WsEchoCore<SocketType, Strategy>;

template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using WsSslEchoLoopMachine = WsEchoLoopCore<SocketType, Strategy>;
#endif

} // namespace detail

/**
 * @brief WebSocket连接模板类
 * @tparam SocketType Socket类型（AsyncTcpSocket 或 SslSocket）
 * @details 封装WebSocket连接的底层资源，不持有reader/writer，通过接口构造返回
 */
template<typename SocketType, RingBufferBackendStrategy Strategy>
class WsConnImpl
{
public:
    using RingBufferType = WsRingBufferOf<Strategy>;
    /**
     * @brief 回显操作统计计数器
     */
    struct EchoCounters {
        size_t composite_awaitables_started = 0;  ///< 回显协程启动次数
        size_t composite_hits = 0;                 ///< Text/Binary 帧命中次数
        size_t composite_fallbacks = 0;            ///< 非 Text/Binary 帧回退次数
        size_t composite_advance_calls = 0;        ///< 状态机推进调用次数
        size_t ssl_direct_message_hits = 0;        ///< SSL 直接消息命中次数
        size_t zero_copy_hits = 0;                 ///< 零拷贝命中次数
    };

    /**
     * @brief 从HttpConn构造（用于升级场景）
     * @param http_conn 用于升级的 HTTP 连接
     * @param is_server 是否按服务端规则处理帧
     * @return 接管原 HTTP 连接 socket 和缓冲区的 WebSocket 连接
     * @note 升级之后HttpConn不再可用
     */
    static WsConnImpl<SocketType, Strategy> from(
        galay::http::HttpConnImpl<SocketType>&& http_conn,
        bool is_server = true)
    {
        if constexpr (Strategy == RingBufferBackendStrategy::Vector) {
            return WsConnImpl<SocketType, Strategy>(
                std::move(http_conn.m_socket),
                std::move(http_conn.m_ring_buffer),
                is_server);
        } else {
            const size_t capacity = std::max<size_t>(http_conn.m_ring_buffer.capacity(), 8192);
            RingBufferType ws_ring_buffer(capacity);
            if (http_conn.m_ring_buffer.readable() > 0) {
                std::array<std::span<const std::byte>, 2> spans{};
                const size_t span_count = http_conn.m_ring_buffer.read_spans(spans);
                for (size_t i = 0; i < span_count; ++i) {
                    const size_t written = ws_ring_buffer.try_write_batch(spans[i]);
                    http_conn.m_ring_buffer.consume(written);
                }
            }
            return WsConnImpl<SocketType, Strategy>(
                std::move(http_conn.m_socket),
                std::move(ws_ring_buffer),
                is_server);
        }
    }

    /**
     * @brief 直接构造
     * @param socket 底层 socket
     * @param ring_buffer 环形缓冲区
     * @param is_server 是否按服务端规则处理帧
     */
    WsConnImpl(SocketType&& socket, RingBufferType&& ring_buffer, bool is_server = true)
        : m_socket(std::move(socket))
        , m_ring_buffer(std::move(ring_buffer))
        , m_is_server(is_server)
        , m_write_mutex(std::make_unique<galay::kernel::AsyncMutex>())
        , m_write_poisoned(std::make_shared<std::atomic<bool>>(false))
        , m_fragment_progress(std::make_shared<detail::WsFragmentProgress>())
        , m_ssl_io_gate(make_initial_ssl_io_gate())
    {
    }

    /**
     * @brief 构造函数（只持有socket）
     * @param socket 底层 socket
     * @param is_server 是否按服务端规则处理帧
     */
    WsConnImpl(SocketType&& socket, bool is_server = true)
        : m_socket(std::move(socket))
        , m_ring_buffer(8192)  // 默认8KB buffer
        , m_is_server(is_server)
        , m_write_mutex(std::make_unique<galay::kernel::AsyncMutex>())
        , m_write_poisoned(std::make_shared<std::atomic<bool>>(false))
        , m_fragment_progress(std::make_shared<detail::WsFragmentProgress>())
        , m_ssl_io_gate(make_initial_ssl_io_gate())
    {
    }

    ~WsConnImpl() = default;

    // 禁用拷贝
    WsConnImpl(const WsConnImpl&) = delete;
    WsConnImpl& operator=(const WsConnImpl&) = delete;

    // 启用移动
    WsConnImpl(WsConnImpl&&) = default;
    WsConnImpl& operator=(WsConnImpl&&) = default;

    /**
     * @brief 关闭连接
     * @return 异步操作等待体，通过 co_await 取得结果
     */
    auto close() {
        return m_socket.close();
    }

    /**
     * @brief 获取底层Socket引用
     * @return SocketType& 引用
     */
    SocketType& socket() { return m_socket; }

    /**
     * @brief 获取RingBuffer引用
     * @return RingBufferType& 引用
     */
    RingBufferType& ring_buffer() { return m_ring_buffer; }

    /**
     * @brief 获取WsReader
     * @param setting WsReaderSetting配置
     * @return WsReaderImpl<SocketType, Strategy> Reader对象
     */
    WsReaderImpl<SocketType, Strategy> get_reader(const WsReaderSetting& setting = WsReaderSetting()) {
        return WsReaderImpl<SocketType, Strategy>(
            m_ring_buffer,
            setting,
            m_socket,
            m_is_server,
            ensure_fragment_progress(),
            ensure_ssl_io_gate());
    }

    /**
     * @brief 获取WsWriter
     * @param setting WsWriterSetting配置
     * @return WsWriterImpl<SocketType> Writer对象
     */
    WsWriterImpl<SocketType> get_writer(WsWriterSetting setting) {
        // 客户端需要mask，服务器不需要
        setting.use_mask = !m_is_server;
        return WsWriterImpl<SocketType>(
            setting,
            m_socket,
            ensure_write_mutex(),
            ensure_write_poisoned(),
            ensure_ssl_io_gate());
    }

    /**
     * @brief 执行一次回显操作（读取并原样发送回消息）
     * @param message 消息内容引用
     * @param opcode 消息操作码引用
     * @param reader_setting 读取器配置
     * @param writer_setting 写入器配置
     * @return 可 co_await 的异步操作，成功返回 true，失败返回 WsError
     */
    auto echo_once(std::string& message,
                  WsOpcode& opcode,
                  const WsReaderSetting& reader_setting = WsReaderSetting(),
                  WsWriterSetting writer_setting = WsWriterSetting::by_server()) {
        return build_echo_operation(message, opcode, reader_setting, writer_setting, true);
    }

    /**
     * @brief 单次回显并允许消费 message 缓冲
     * @param message 消息
     * @param opcode 帧操作码
     * @param reader_setting 读取器配置
     * @param writer_setting 写入器配置
     * @return 异步操作等待体，通过 co_await 取得结果
     * @details 仅适合调用方在返回后不再依赖 text/binary payload 内容的场景。
     */
    auto echo_once_consume(std::string& message,
                         WsOpcode& opcode,
                         const WsReaderSetting& reader_setting = WsReaderSetting(),
                         WsWriterSetting writer_setting = WsWriterSetting::by_server()) {
        return build_echo_operation(message, opcode, reader_setting, writer_setting, false);
    }

    auto echo_loop_consume(const WsReaderSetting& reader_setting = WsReaderSetting(),
                         WsWriterSetting writer_setting = WsWriterSetting::by_server()) {
        ++m_echo_counters.composite_awaitables_started;
        using ResultType = std::expected<bool, WsError>;
        if constexpr (is_ssl_socket_v<SocketType>) {
#ifdef GALAY_SSL_FEATURE_ENABLED
            return galay::ssl::SslAwaitableBuilder<ResultType>::from_state_machine(
                       m_socket.controller(),
                       &m_socket,
                       detail::WsEchoLoopCore<SocketType, Strategy>(this, reader_setting, writer_setting))
                .build();
#else
            static_assert(!sizeof(SocketType), "SSL support is disabled");
#endif
        } else {
            return galay::kernel::AwaitableBuilder<ResultType>::from_state_machine(
                       m_socket.controller(),
                       detail::WsEchoLoopCore<SocketType, Strategy>(
                           this,
                           reader_setting,
                           writer_setting))
                .build();
        }
    }

    /**
     * @brief 是否为服务器端连接
     * @return 为服务端连接时返回 true，否则返回 false
     */
    bool is_server() const { return m_is_server; }

    /**
     * @brief 读取下一条应用消息，并自动处理 Ping/Pong 空闲心跳与超时断连
     * @param message 输出消息内容
     * @param opcode 输出消息操作码
     * @param heartbeat 心跳与超时策略配置
     * @param reader_setting 读取器配置
     * @param writer_setting 写入器配置（会自动按 m_is_server 同步 mask 标志）
     * @return 成功读取应用消息返回 true，心跳超时返回 kWsTimeout，其它失败返回对应 WsError
     */
    galay::kernel::Task<std::expected<bool, WsError>> read_message_with_heartbeat(
        std::string& message,
        WsOpcode& opcode,
        WsHeartbeatConfig heartbeat,
        WsReaderSetting reader_setting = WsReaderSetting(),
        WsWriterSetting writer_setting = WsWriterSetting::by_server())
    {
        auto reader = get_reader(reader_setting);
        auto writer = get_writer(writer_setting);
        auto res = co_await read_ws_message_with_heartbeat(
            reader, writer, message, opcode, std::move(heartbeat));
        if (!res) {
            co_return std::unexpected(WsError(kWsConnectionError, "WebSocket heartbeat task failed"));
        }
        co_return std::move(*res);
    }

    /**
     * @brief 在已持有的 reader/writer 上执行带 Ping/Pong 心跳与超时断连的消息读取
     */
    static galay::kernel::Task<std::expected<bool, WsError>> read_ws_message_with_heartbeat(
        WsReaderImpl<SocketType, Strategy>& reader,
        WsWriterImpl<SocketType>& writer,
        std::string& message,
        WsOpcode& opcode,
        WsHeartbeatConfig config)
    {
        if (config.ping_payload.size() > 125) {
            co_return std::unexpected(
                WsError(kWsControlFrameTooLarge, "Heartbeat ping payload exceeds 125 bytes"));
        }

        const bool idle_ping_enabled = config.ping_interval > std::chrono::milliseconds::zero();
        const auto pong_timeout = config.pong_timeout > std::chrono::milliseconds::zero()
            ? config.pong_timeout
            : config.ping_interval;
        constexpr auto kDefaultControlWriteTimeout = std::chrono::milliseconds(5000);
        const auto control_write_timeout = pong_timeout > std::chrono::milliseconds::zero()
            ? pong_timeout
            : kDefaultControlWriteTimeout;

        bool awaiting_pong = false;
        std::chrono::steady_clock::time_point pong_deadline{};
        std::string control_payload;
        WsOpcode control_opcode = WsOpcode::Close;
        while (true) {
            bool is_control = false;
            control_payload.clear();
            std::expected<bool, WsError> read_res = false;
            if (awaiting_pong) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= pong_deadline) {
                    read_res = std::unexpected(WsError(kWsTimeout, "Operation timed out"));
                } else {
                    const auto remaining_pong_budget =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            pong_deadline - now + std::chrono::nanoseconds(999'999));
                    read_res = co_await reader
                        .get_message_or_control(
                            message, opcode, control_payload, control_opcode, is_control)
                        .timeout(remaining_pong_budget);
                }
            } else if (idle_ping_enabled) {
                read_res = co_await reader
                    .get_message_or_control(message, opcode, control_payload, control_opcode, is_control)
                    .timeout(config.ping_interval);
            } else {
                read_res = co_await reader
                    .get_message_or_control(message, opcode, control_payload, control_opcode, is_control);
            }

            if (!read_res) {
                if (read_res.error().code() == kWsTimeout) {
                    if (awaiting_pong) {
                        reader.reset_fragment_progress();
                        if (config.close_on_timeout) {
                            auto close_res = co_await writer
                                .send_close(WsCloseCode::GoingAway, "heartbeat timeout")
                                .timeout(control_write_timeout);
                            if (!close_res) {
                                co_return std::unexpected(WsError(
                                    kWsTimeout,
                                    "WebSocket heartbeat pong timeout (close send failed: " +
                                        close_res.error().message() + ")"));
                            }
                        }
                        co_return std::unexpected(
                            WsError(kWsTimeout, "WebSocket heartbeat pong timeout"));
                    }
                    auto ping_res = co_await writer
                        .send_ping(config.ping_payload)
                        .timeout(control_write_timeout);
                    if (!ping_res) {
                        reader.reset_fragment_progress();
                        co_return std::unexpected(std::move(ping_res.error()));
                    }
                    awaiting_pong = true;
                    pong_deadline = std::chrono::steady_clock::now() + pong_timeout;
                    continue;
                }
                co_return std::unexpected(std::move(read_res.error()));
            }

            if (!read_res.value()) {
                continue;
            }

            if (is_control) {
                if (control_opcode == WsOpcode::Ping) {
                    if (config.auto_reply_pong) {
                        auto pong_res = co_await writer
                            .send_pong(control_payload)
                            .timeout(control_write_timeout);
                        if (!pong_res) {
                            reader.reset_fragment_progress();
                            co_return std::unexpected(std::move(pong_res.error()));
                        }
                        continue;
                    }
                    awaiting_pong = false;
                    message = std::move(control_payload);
                    opcode = WsOpcode::Ping;
                    co_return true;
                }

                if (control_opcode == WsOpcode::Pong) {
                    if (control_payload == config.ping_payload) {
                        awaiting_pong = false;
                    }
                    continue;
                }

                reader.reset_fragment_progress();
                message = std::move(control_payload);
                opcode = control_opcode;
                co_return true;
            }

            awaiting_pong = false;
            co_return true;
        }
    }

    friend struct detail::WsEchoCore<SocketType, Strategy>;
    friend struct detail::WsEchoLoopCore<SocketType, Strategy>;

private:
    auto build_echo_operation(std::string& message,
                              WsOpcode& opcode,
                              const WsReaderSetting& reader_setting,
                              WsWriterSetting writer_setting,
                              bool preserve_message) {
        ++m_echo_counters.composite_awaitables_started;
        using ResultType = std::expected<bool, WsError>;
        if constexpr (is_ssl_socket_v<SocketType>) {
#ifdef GALAY_SSL_FEATURE_ENABLED
            return galay::ssl::SslAwaitableBuilder<ResultType>::from_state_machine(
                       m_socket.controller(),
                       &m_socket,
                       detail::WsEchoCore<SocketType, Strategy>(
                           this, reader_setting, writer_setting, message, opcode, preserve_message))
                .build();
#else
            static_assert(!sizeof(SocketType), "SSL support is disabled");
#endif
        } else {
            return galay::kernel::AwaitableBuilder<ResultType>::from_state_machine(
                       m_socket.controller(),
                       detail::WsEchoCore<SocketType, Strategy>(
                           this, reader_setting, writer_setting, message, opcode, preserve_message))
                .build();
        }
    }

    static std::shared_ptr<detail::WsSslIoGate> make_initial_ssl_io_gate() {
        if constexpr (is_ssl_socket_v<SocketType>) {
            return std::make_shared<detail::WsSslIoGate>();
        } else {
            return nullptr;
        }
    }

    galay::kernel::AsyncMutex* ensure_write_mutex() {
        if (!m_write_mutex) {
            m_write_mutex = std::make_unique<galay::kernel::AsyncMutex>();
        }
        return m_write_mutex.get();
    }

    const std::shared_ptr<std::atomic<bool>>& ensure_write_poisoned() {
        if (!m_write_poisoned) {
            m_write_poisoned = std::make_shared<std::atomic<bool>>(false);
        }
        return m_write_poisoned;
    }

    const std::shared_ptr<detail::WsFragmentProgress>& ensure_fragment_progress() {
        if (!m_fragment_progress) {
            m_fragment_progress = std::make_shared<detail::WsFragmentProgress>();
        }
        return m_fragment_progress;
    }

    const std::shared_ptr<detail::WsSslIoGate>& ensure_ssl_io_gate() {
        if constexpr (is_ssl_socket_v<SocketType>) {
            if (!m_ssl_io_gate) {
                m_ssl_io_gate = std::make_shared<detail::WsSslIoGate>();
            }
        }
        return m_ssl_io_gate;
    }

    friend bool detail::try_prepare_ws_echo_zero_copy<WsConnImpl<SocketType, Strategy>>(
        WsConnImpl<SocketType, Strategy>*,
        const WsReaderSetting&,
        bool,
        detail::WsEchoDirectSendState&,
        std::string&,
        WsOpcode&);

    SocketType m_socket;
    RingBufferType m_ring_buffer;
    bool m_is_server;
    std::unique_ptr<galay::kernel::AsyncMutex> m_write_mutex;
    std::shared_ptr<std::atomic<bool>> m_write_poisoned;
    std::shared_ptr<detail::WsFragmentProgress> m_fragment_progress;
    std::shared_ptr<detail::WsSslIoGate> m_ssl_io_gate;
    EchoCounters m_echo_counters;
};

// 类型别名 - WebSocket over TCP
using WsConn = WsConnImpl<galay::async::AsyncTcpSocket>;

} // namespace galay::websocket

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/async/ssl_socket.h"
namespace galay::websocket {
using WssConn = WsConnImpl<galay::ssl::SslSocket>;
} // namespace galay::websocket
#endif

#endif // GALAY_WS_CONN_H
