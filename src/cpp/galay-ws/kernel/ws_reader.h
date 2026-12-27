/**
 * @file ws_reader.h
 * @brief WebSocket 读取器，基于异步状态机从 Socket 读取并解析 WebSocket 帧
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 WsReaderImpl 模板类，支持从 AsyncTcpSocket 或 SslSocket 读取
 *          WebSocket 帧和消息。内部使用快速路径优化单帧消息的解析。
 *          支持 UTF-8 校验、掩码解掩和分片消息重组。
 */

#ifndef GALAY_WS_READER_H
#define GALAY_WS_READER_H

#include "reader_cfg.h"
#include "../../galay-http/common/iovec_utils.h"
#include "../protoc/ws_error.h"
#include "../protoc/ws_frame.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-utils/buffer/ring_buffer_scanner.hpp"
#include "ws_ring_buffer.h"
#include "../../galay-kernel/core/awaitable.h"
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <cstring>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-ssl/async/ssl_await.h"
#include "../../galay-ssl/async/ssl_socket.h"
#endif

namespace galay::websocket {

template<typename T>
struct is_ssl_socket : std::false_type {};

#ifdef GALAY_SSL_FEATURE_ENABLED
template<>
struct is_ssl_socket<galay::ssl::SslSocket> : std::true_type {};
#endif

template<typename T>
inline constexpr bool is_ssl_socket_v = is_ssl_socket<T>::value;

namespace detail {

/**
 * @brief WebSocket 消息快速路径状态
 */
enum class WsMessageFastPathStatus {
    kFallback,  ///< 回退到常规解析路径
    kNeedMore,  ///< 需要更多数据
    kContinue,  ///< 继续解析下一个帧
    kReturn,    ///< 解析完成，返回结果
};

struct WsFastPathFramePrefix {
    bool fin = false;
    WsOpcode opcode = WsOpcode::Text;
    bool mask = false;
    uint64_t payload_length = 0;
    uint8_t masking_key[4] = {0, 0, 0, 0};
    size_t payload_offset = 0;
    size_t frame_length = 0;
};

struct WsFastPathPrefixResult {
    WsMessageFastPathStatus status = WsMessageFastPathStatus::kFallback;
    WsFastPathFramePrefix prefix;
};

struct WsConsumeFastPathView {
    WsOpcode opcode = WsOpcode::Text;
    size_t payload_length = 0;
    size_t payload_offset = 0;
    size_t frame_length = 0;
    size_t contiguous_headroom = 0;
    char* payload_data = nullptr;
    uint8_t masking_key[4] = {0, 0, 0, 0};
    galay::kernel::BorrowedIovecs<2> payload_iovecs;
};

inline size_t ws_iovec_total_length(const struct iovec* iovecs, size_t iovec_count) noexcept {
    size_t total = 0;
    for (size_t i = 0; i < iovec_count; ++i) {
        total += iovecs[i].iov_len;
    }
    return total;
}

inline bool ws_read_iovec_bytes(const struct iovec* iovecs,
                             size_t iovec_count,
                             size_t offset,
                             void* dst,
                             size_t len) noexcept {
    if (len == 0) {
        return true;
    }

    auto* out = static_cast<uint8_t*>(dst);
    size_t remaining = len;
    size_t cursor = offset;

    for (size_t i = 0; i < iovec_count; ++i) {
        const auto& iov = iovecs[i];
        if (cursor >= iov.iov_len) {
            cursor -= iov.iov_len;
            continue;
        }

        const size_t available = iov.iov_len - cursor;
        const size_t take = std::min(available, remaining);
        std::memcpy(out,
                    static_cast<const uint8_t*>(iov.iov_base) + cursor,
                    take);
        out += take;
        remaining -= take;
        cursor = 0;
        if (remaining == 0) {
            return true;
        }
    }

    return false;
}

inline void ws_apply_mask_in_place(char* data, size_t len, const uint8_t masking_key[4]) noexcept {
    WsFrameParser::apply_mask_bytes(data, len, masking_key);
}

inline void ws_apply_mask32_inline(char* data, size_t len, uint32_t mask32) noexcept {
    auto* ptr = reinterpret_cast<uint8_t*>(data);
    size_t i = 0;
    if (len >= 8) {
        uint64_t mask64 = 0;
        std::memcpy(&mask64, &mask32, 4);
        std::memcpy(reinterpret_cast<char*>(&mask64) + 4, &mask32, 4);
        for (; i + 32 <= len; i += 32) {
            uint64_t c0, c1, c2, c3;
            std::memcpy(&c0, ptr + i, 8);
            std::memcpy(&c1, ptr + i + 8, 8);
            std::memcpy(&c2, ptr + i + 16, 8);
            std::memcpy(&c3, ptr + i + 24, 8);
            c0 ^= mask64;
            c1 ^= mask64;
            c2 ^= mask64;
            c3 ^= mask64;
            std::memcpy(ptr + i, &c0, 8);
            std::memcpy(ptr + i + 8, &c1, 8);
            std::memcpy(ptr + i + 16, &c2, 8);
            std::memcpy(ptr + i + 24, &c3, 8);
        }
        for (; i + 8 <= len; i += 8) {
            uint64_t c0;
            std::memcpy(&c0, ptr + i, 8);
            c0 ^= mask64;
            std::memcpy(ptr + i, &c0, 8);
        }
    }
    if (i + 4 <= len) {
        uint32_t c0;
        std::memcpy(&c0, ptr + i, 4);
        c0 ^= mask32;
        std::memcpy(ptr + i, &c0, 4);
        i += 4;
    }
    if (i < len) {
        uint8_t mk[4];
        std::memcpy(mk, &mask32, 4);
        for (size_t r = 0; i < len; ++i, ++r) {
            ptr[i] ^= mk[r];
        }
    }
}

inline bool ws_is_valid_utf8_masked_span(const char* data,
                                    size_t len,
                                    const uint8_t masking_key[4]) noexcept {
    return WsFrameParser::is_valid_utf8_masked_bytes(data, len, masking_key);
}

inline bool ws_is_valid_utf8_masked_iovecs(const struct iovec* iovecs,
                                      size_t iovec_count,
                                      const uint8_t masking_key[4]) noexcept {
    WsUtf8Validator validator;
    size_t offset = 0;
    for (size_t i = 0; i < iovec_count; ++i) {
        if (iovecs[i].iov_len == 0) {
            continue;
        }
        if (!validator.feed_masked(static_cast<const char*>(iovecs[i].iov_base),
                                   iovecs[i].iov_len,
                                   masking_key,
                                   offset)) {
            return false;
        }
        offset += iovecs[i].iov_len;
    }
    return validator.accepted();
}

inline void ws_apply_mask_iovecs_in_place(struct iovec* iovecs,
                                     size_t iovec_count,
                                     const uint8_t masking_key[4]) noexcept {
    size_t logical_index = 0;
    for (size_t i = 0; i < iovec_count; ++i) {
        const size_t len = iovecs[i].iov_len;
        if (len == 0) {
            continue;
        }
        const size_t shift = logical_index & 3U;
        const uint8_t rotated[4] = {
            masking_key[shift],
            masking_key[(shift + 1U) & 3U],
            masking_key[(shift + 2U) & 3U],
            masking_key[(shift + 3U) & 3U],
        };
        ws_apply_mask_in_place(static_cast<char*>(iovecs[i].iov_base), len, rotated);
        logical_index += len;
    }
}

inline WsFastPathPrefixResult scan_ws_message_fast_path_prefix(const struct iovec* iovecs,
                                                          size_t iovec_count,
                                                          bool is_server) noexcept {
    WsFastPathPrefixResult result;
    const size_t total_length = ws_iovec_total_length(iovecs, iovec_count);
    if (total_length < 2) {
        result.status = WsMessageFastPathStatus::kNeedMore;
        return result;
    }

    uint8_t byte1 = 0;
    uint8_t byte2 = 0;
    if (!ws_read_iovec_bytes(iovecs, iovec_count, 0, &byte1, 1) ||
        !ws_read_iovec_bytes(iovecs, iovec_count, 1, &byte2, 1)) {
        result.status = WsMessageFastPathStatus::kNeedMore;
        return result;
    }

    if ((byte1 & 0x70) != 0) {
        return result;
    }

    const uint8_t opcode_value = byte1 & 0x0F;
    if (opcode_value > 0x0A || (opcode_value > 0x02 && opcode_value < 0x08)) {
        return result;
    }

    result.prefix.fin = (byte1 & 0x80) != 0;
    result.prefix.opcode = static_cast<WsOpcode>(opcode_value);
    if (is_control_frame(result.prefix.opcode)) {
        return result;
    }

    result.prefix.mask = (byte2 & 0x80) != 0;
    if ((is_server && !result.prefix.mask) || (!is_server && result.prefix.mask)) {
        return result;
    }

    uint64_t payload_length = byte2 & 0x7F;
    size_t header_length = 2;
    if (payload_length == 126) {
        if (total_length < header_length + 2) {
            result.status = WsMessageFastPathStatus::kNeedMore;
            return result;
        }
        uint8_t len_buf[2];
        if (!ws_read_iovec_bytes(iovecs, iovec_count, header_length, len_buf, sizeof(len_buf))) {
            result.status = WsMessageFastPathStatus::kNeedMore;
            return result;
        }
        payload_length = (static_cast<uint16_t>(len_buf[0]) << 8) | len_buf[1];
        if (payload_length < 126) {
            return result;
        }
        header_length += sizeof(len_buf);
    } else if (payload_length == 127) {
        if (total_length < header_length + 8) {
            result.status = WsMessageFastPathStatus::kNeedMore;
            return result;
        }
        uint8_t len_buf[8];
        if (!ws_read_iovec_bytes(iovecs, iovec_count, header_length, len_buf, sizeof(len_buf))) {
            result.status = WsMessageFastPathStatus::kNeedMore;
            return result;
        }
        if ((len_buf[0] & 0x80) != 0) {
            return result;
        }
        payload_length = 0;
        for (size_t i = 0; i < sizeof(len_buf); ++i) {
            payload_length = (payload_length << 8) | len_buf[i];
        }
        if (payload_length <= 0xFFFF) {
            return result;
        }
        header_length += sizeof(len_buf);
    }

    if (payload_length > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        return result;
    }

    if (result.prefix.mask) {
        if (total_length < header_length + sizeof(result.prefix.masking_key)) {
            result.status = WsMessageFastPathStatus::kNeedMore;
            return result;
        }
        if (!ws_read_iovec_bytes(iovecs,
                              iovec_count,
                              header_length,
                              result.prefix.masking_key,
                              sizeof(result.prefix.masking_key))) {
            result.status = WsMessageFastPathStatus::kNeedMore;
            return result;
        }
        header_length += sizeof(result.prefix.masking_key);
    }

    const uint64_t frame_length = header_length + payload_length;
    if (frame_length > static_cast<uint64_t>(total_length)) {
        result.status = WsMessageFastPathStatus::kNeedMore;
        return result;
    }

    result.prefix.payload_length = payload_length;
    result.prefix.payload_offset = header_length;
    result.prefix.frame_length = static_cast<size_t>(frame_length);
    result.status = WsMessageFastPathStatus::kContinue;
    return result;
}

inline bool bind_ws_consume_fast_path_view(const struct iovec* iovecs,
                                      size_t iovec_count,
                                      bool is_server,
                                      WsConsumeFastPathView& view) noexcept {
    const auto prefix_result = scan_ws_message_fast_path_prefix(iovecs, iovec_count, is_server);
    if (prefix_result.status != WsMessageFastPathStatus::kContinue) {
        return false;
    }

    const auto& prefix = prefix_result.prefix;
    if (!prefix.fin || (prefix.opcode != WsOpcode::Text && prefix.opcode != WsOpcode::Binary)) {
        return false;
    }

    view.opcode = prefix.opcode;
    view.payload_length = static_cast<size_t>(prefix.payload_length);
    view.payload_offset = prefix.payload_offset;
    view.frame_length = prefix.frame_length;
    view.contiguous_headroom = 0;
    view.payload_data = nullptr;
    std::memcpy(view.masking_key, prefix.masking_key, sizeof(view.masking_key));
    view.payload_iovecs.set_count(0);

    size_t cursor = prefix.payload_offset;
    size_t remaining = view.payload_length;
    size_t out_count = 0;
    size_t first_chunk_offset = 0;
    for (size_t i = 0; i < iovec_count && remaining > 0; ++i) {
        const auto& src = iovecs[i];
        if (cursor >= src.iov_len) {
            cursor -= src.iov_len;
            continue;
        }

        if (out_count == 0) {
            first_chunk_offset = cursor;
        }
        const size_t available = src.iov_len - cursor;
        const size_t take = std::min(available, remaining);
        view.payload_iovecs.storage()[out_count++] = {
            static_cast<char*>(src.iov_base) + cursor,
            take,
        };
        remaining -= take;
        cursor = 0;
        if (out_count == view.payload_iovecs.storage().size() && remaining > 0) {
            return false;
        }
    }

    if (remaining != 0) {
        return false;
    }
    view.payload_iovecs.set_count(out_count);
    if (out_count == 1) {
        view.payload_data = static_cast<char*>(view.payload_iovecs[0].iov_base);
        view.contiguous_headroom = first_chunk_offset;
    }
    return true;
}

inline bool peek_ws_incomplete_frame_payload_length(const struct iovec* iovecs,
                                                    size_t iovec_count,
                                                    uint64_t& payload_length,
                                                    WsOpcode& opcode) noexcept {
    const size_t total_length = ws_iovec_total_length(iovecs, iovec_count);
    if (total_length < 2) {
        return false;
    }

    uint8_t header_prefix[2] = {0, 0};
    if (!ws_read_iovec_bytes(iovecs, iovec_count, 0, header_prefix, sizeof(header_prefix))) {
        return false;
    }

    opcode = static_cast<WsOpcode>(header_prefix[0] & 0x0F);
    uint64_t len = header_prefix[1] & 0x7F;
    if (len == 126) {
        if (total_length < 4) {
            return false;
        }
        uint8_t ext[2] = {0, 0};
        if (!ws_read_iovec_bytes(iovecs, iovec_count, 2, ext, sizeof(ext))) {
            return false;
        }
        len = (static_cast<uint16_t>(ext[0]) << 8) | ext[1];
    } else if (len == 127) {
        if (total_length < 10) {
            return false;
        }
        uint8_t ext[8] = {0};
        if (!ws_read_iovec_bytes(iovecs, iovec_count, 2, ext, sizeof(ext))) {
            return false;
        }
        len = 0;
        for (size_t i = 0; i < sizeof(ext); ++i) {
            len = (len << 8) | ext[i];
        }
    }

    payload_length = len;
    return true;
}

template<typename StateT>
struct WsRingBufferTcpReadMachine {
    using result_type = typename StateT::ResultType;
    static constexpr auto kSequenceOwnerDomain = galay::kernel::SequenceOwnerDomain::Read;

    explicit WsRingBufferTcpReadMachine(StateT state)
        : m_state(std::move(state)) {}

private:
    WsRingBufferTcpReadMachine(const WsRingBufferTcpReadMachine&) = delete;
    WsRingBufferTcpReadMachine& operator=(const WsRingBufferTcpReadMachine&) = delete;
public:
    WsRingBufferTcpReadMachine(WsRingBufferTcpReadMachine&&) noexcept = default;
    WsRingBufferTcpReadMachine& operator=(WsRingBufferTcpReadMachine&&) noexcept = default;

    galay::kernel::MachineAction<result_type> advance() {
        if (m_result.has_value()) {
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_result));
        }

        if (m_state.parse_from_buffer()) {
            m_result = m_state.take_result();
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_result));
        }

        if (!m_state.prepare_recv_window()) {
            m_result = m_state.take_result();
            return galay::kernel::MachineAction<result_type>::complete(std::move(*m_result));
        }

        return galay::kernel::MachineAction<result_type>::wait_readv(
            m_state.recv_iovecs_data(),
            m_state.recv_iovecs_count());
    }

    void on_read(std::expected<size_t, galay::kernel::IOError> result) {
        if (!result) {
            m_state.set_recv_error(result.error());
            m_result = m_state.take_result();
            return;
        }

        if (result.value() == 0) {
            m_state.on_peer_closed();
            m_result = m_state.take_result();
            return;
        }

        m_state.on_bytes_received(result.value());
    }

    void on_write(std::expected<size_t, galay::kernel::IOError>) {}

    StateT m_state;
    std::optional<result_type> m_result;
};

#ifdef GALAY_SSL_FEATURE_ENABLED
template<typename StateT>
struct WsRingBufferSslReadMachine {
    using result_type = typename StateT::ResultType;
    static constexpr auto kSequenceOwnerDomain = galay::kernel::SequenceOwnerDomain::Read;

    explicit WsRingBufferSslReadMachine(StateT state)
        : m_state(std::move(state)) {}

private:
    WsRingBufferSslReadMachine(const WsRingBufferSslReadMachine&) = delete;
    WsRingBufferSslReadMachine& operator=(const WsRingBufferSslReadMachine&) = delete;
public:
    WsRingBufferSslReadMachine(WsRingBufferSslReadMachine&&) noexcept = default;
    WsRingBufferSslReadMachine& operator=(WsRingBufferSslReadMachine&&) noexcept = default;

    galay::ssl::SslMachineAction<result_type> advance() {
        if (m_result.has_value()) {
            return galay::ssl::SslMachineAction<result_type>::complete(std::move(*m_result));
        }

        if (m_state.parse_from_buffer()) {
            m_result = m_state.take_result();
            return galay::ssl::SslMachineAction<result_type>::complete(std::move(*m_result));
        }

        char* recv_buffer = nullptr;
        size_t recv_length = 0;
        if (!m_state.prepare_recv_window(recv_buffer, recv_length)) {
            m_result = m_state.take_result();
            return galay::ssl::SslMachineAction<result_type>::complete(std::move(*m_result));
        }

        return galay::ssl::SslMachineAction<result_type>::recv(recv_buffer, recv_length);
    }

    void on_handshake(std::expected<void, galay::ssl::SslError>) {}

    void on_recv(std::expected<size_t, galay::ssl::SslError> result) {
        if (!result) {
            m_state.set_ssl_recv_error(result.error());
            m_result = m_state.take_result();
            return;
        }

        const size_t recv_bytes = result.value();
        if (recv_bytes == 0) {
            m_state.on_peer_closed();
            m_result = m_state.take_result();
            return;
        }

        m_state.on_bytes_received(recv_bytes);
    }

    void on_send(std::expected<size_t, galay::ssl::SslError>) {}

    void on_shutdown(std::expected<void, galay::ssl::SslError>) {}

    StateT m_state;
    std::optional<result_type> m_result;
};
#endif

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsRingBufferReadBase {
    using ResultType = std::expected<bool, WsError>;
    using RingBufferType = WsRingBufferOf<Strategy>;

    WsRingBufferReadBase(RingBufferType& ring_buffer,
                         const WsReaderSetting& setting,
                         bool is_server)
        : m_ring_buffer(&ring_buffer)
        , m_setting(setting)
        , m_is_server(is_server) {}

    WsRingBufferReadBase(const WsRingBufferReadBase&) = delete;
    WsRingBufferReadBase& operator=(const WsRingBufferReadBase&) = delete;
    WsRingBufferReadBase(WsRingBufferReadBase&&) noexcept = default;
    WsRingBufferReadBase& operator=(WsRingBufferReadBase&&) noexcept = default;

    bool prepare_window_impl() {
        m_write_iovecs = galay::kernel::borrow_write_iovecs(*m_ring_buffer);
        return !m_write_iovecs.empty();
    }

    bool prepare_window_span_impl(char*& buffer, size_t& length) {
        if (!prepare_window_impl()) {
            buffer = nullptr;
            length = 0;
            return false;
        }
        if (!galay::kernel::IoVecWindow::bind_first_non_empty(m_write_iovecs, buffer, length)) {
            buffer = nullptr;
            length = 0;
            return false;
        }
        return length > 0;
    }

    const struct iovec* recv_iovecs_data() const { return m_write_iovecs.data(); }
    size_t recv_iovecs_count() const { return m_write_iovecs.size(); }

    void on_bytes_received(size_t recv_bytes) {
        m_ring_buffer->produce(recv_bytes);
    }

    ResultType take_result() {
        if (m_ws_error.has_value()) {
            WsError err = std::move(*m_ws_error);
            m_ws_error.reset();
            return std::unexpected(std::move(err));
        }
        return true;
    }

    RingBufferType* m_ring_buffer;
    WsReaderSetting m_setting;
    bool m_is_server;
    galay::kernel::BorrowedIovecs<2> m_write_iovecs;
    std::optional<WsError> m_ws_error;
};

struct WsStreamingFrameProgress {
    bool active = false;
    WsFrameHeader header{};
    size_t remaining_payload = 0;
    size_t mask_offset = 0;

    void reset() noexcept {
        active = false;
        header = WsFrameHeader{};
        remaining_payload = 0;
        mask_offset = 0;
    }
};

struct WsSingleFrameStreamProgress {
    WsStreamingFrameProgress frame{};
    std::string payload;
    WsUtf8Validator utf8{};
    bool utf8_check = false;

    void reset() noexcept {
        frame.reset();
        payload.clear();
        utf8.reset();
        utf8_check = false;
    }
};

struct WsBatchFrameStreamProgress {
    WsStreamingFrameProgress frame{};
    std::string payload;

    void reset() noexcept {
        frame.reset();
        payload.clear();
    }
};

struct WsFragmentProgress {
    bool active = false;
    WsOpcode opcode = WsOpcode::Close;
    std::string payload;
    WsUtf8Validator utf8_validator{};
    WsStreamingFrameProgress streaming_frame{};
    bool manual_fragment_active = false;
    WsOpcode manual_fragment_opcode = WsOpcode::Close;
    WsUtf8Validator manual_utf8_validator{};
    bool frame_fragmenting = false;
    bool frame_text_fragmenting = false;
    WsUtf8Validator frame_utf8_validator{};
    WsSingleFrameStreamProgress single_stream{};
    WsBatchFrameStreamProgress batch_stream{};

    void reset() noexcept {
        active = false;
        opcode = WsOpcode::Close;
        payload.clear();
        utf8_validator.reset();
        streaming_frame.reset();
        manual_fragment_active = false;
        manual_fragment_opcode = WsOpcode::Close;
        manual_utf8_validator.reset();
        frame_fragmenting = false;
        frame_text_fragmenting = false;
        frame_utf8_validator.reset();
        single_stream.reset();
        batch_stream.reset();
    }
};

template<typename RingBufferType>
inline size_t drain_ws_ring_payload_into_string(RingBufferType& ring_buffer,
                                                std::string& target,
                                                size_t max_bytes,
                                                bool masked,
                                                const uint8_t masking_key[4],
                                                size_t& mask_offset) {
    const size_t readable = ring_buffer.readable();
    const size_t take = std::min(readable, max_bytes);
    if (take == 0) {
        return 0;
    }

    auto read_iovecs = galay::kernel::borrow_read_iovecs(ring_buffer);
    const size_t old_size = target.size();
    target.resize_and_overwrite(old_size + take, [&](char* buf, size_t total_size) noexcept {
        (void)ws_read_iovec_bytes(
            read_iovecs.data(), read_iovecs.size(), 0, buf + old_size, take);
        return total_size;
    });

    if (masked) {
        const size_t shift = mask_offset & 3U;
        const uint8_t rotated[4] = {
            masking_key[shift],
            masking_key[(shift + 1U) & 3U],
            masking_key[(shift + 2U) & 3U],
            masking_key[(shift + 3U) & 3U],
        };
        ws_apply_mask_in_place(target.data() + old_size, take, rotated);
        mask_offset += take;
    }

    ring_buffer.consume(take);
    return take;
}

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsFrameReadState : WsRingBufferReadBase<Strategy> {
    using Base = WsRingBufferReadBase<Strategy>;
    using typename Base::RingBufferType;
    using Base::m_ring_buffer;
    using Base::m_setting;
    using Base::m_is_server;
    using Base::m_ws_error;
    using Base::prepare_window_impl;
    using Base::prepare_window_span_impl;

    WsFrameReadState(RingBufferType& ring_buffer,
                     const WsReaderSetting& setting,
                     WsFrame& frame,
                     bool is_server,
                     std::shared_ptr<WsFragmentProgress> fragment_progress = nullptr)
        : Base(ring_buffer, setting, is_server)
        , m_frame(&frame)
        , m_fragment_progress(std::move(fragment_progress))
    {
        if (m_fragment_progress != nullptr && m_fragment_progress->single_stream.frame.active) {
            m_streaming_frame = m_fragment_progress->single_stream.frame;
            m_streaming_payload = std::move(m_fragment_progress->single_stream.payload);
            m_streaming_utf8 = m_fragment_progress->single_stream.utf8;
            m_streaming_utf8_check = m_fragment_progress->single_stream.utf8_check;
            m_fragment_progress->single_stream.reset();
        }
    }

    WsFrameReadState(const WsFrameReadState&) = delete;
    WsFrameReadState& operator=(const WsFrameReadState&) = delete;

    WsFrameReadState(WsFrameReadState&& other) noexcept
        : Base(std::move(static_cast<Base&>(other)))
        , m_frame(other.m_frame)
        , m_fragment_progress(std::move(other.m_fragment_progress))
        , m_streaming_frame(other.m_streaming_frame)
        , m_streaming_payload(std::move(other.m_streaming_payload))
        , m_streaming_utf8(other.m_streaming_utf8)
        , m_streaming_utf8_check(other.m_streaming_utf8_check)
        , m_discard_stream(other.m_discard_stream)
    {
        other.m_streaming_frame.reset();
        other.m_streaming_utf8.reset();
    }

    WsFrameReadState& operator=(WsFrameReadState&& other) noexcept {
        if (this != &other) {
            stash_raw_frame_progress_if_needed();
            static_cast<Base&>(*this) = std::move(static_cast<Base&>(other));
            m_frame = other.m_frame;
            m_fragment_progress = std::move(other.m_fragment_progress);
            m_streaming_frame = other.m_streaming_frame;
            m_streaming_payload = std::move(other.m_streaming_payload);
            m_streaming_utf8 = other.m_streaming_utf8;
            m_streaming_utf8_check = other.m_streaming_utf8_check;
            m_discard_stream = other.m_discard_stream;
            other.m_streaming_frame.reset();
            other.m_streaming_utf8.reset();
        }
        return *this;
    }

    ~WsFrameReadState() noexcept {
        stash_raw_frame_progress_if_needed();
    }

    void stash_raw_frame_progress_if_needed() noexcept {
        if (m_streaming_frame.active && !m_discard_stream && m_fragment_progress != nullptr) {
            m_fragment_progress->single_stream.frame = m_streaming_frame;
            m_fragment_progress->single_stream.payload = std::move(m_streaming_payload);
            m_fragment_progress->single_stream.utf8 = m_streaming_utf8;
            m_fragment_progress->single_stream.utf8_check = m_streaming_utf8_check;
            m_streaming_frame.reset();
        }
    }

    bool validate_completed_frame_utf8(bool payload_already_fed,
                                       bool text_already_validated = false) {
        const WsOpcode op = m_frame->header.opcode;
        const bool fin = m_frame->header.fin;
        if (is_control_frame(op)) {
            return true;
        }

        if (m_fragment_progress == nullptr) {
            if (op == WsOpcode::Continuation) {
                set_parse_error(WsError(kWsProtocolError, "Unexpected continuation frame"));
                return false;
            }
            if (op == WsOpcode::Text && !text_already_validated) {
                WsUtf8Validator validator = payload_already_fed ? m_streaming_utf8 : WsUtf8Validator{};
                if (!payload_already_fed &&
                    !validator.feed(m_frame->payload.data(), m_frame->payload.size())) {
                    set_parse_error(WsError(kWsInvalidUtf8));
                    return false;
                }
                if (fin && !validator.accepted()) {
                    set_parse_error(WsError(kWsInvalidUtf8));
                    return false;
                }
            }
            return true;
        }

        if (op == WsOpcode::Text) {
            if (m_fragment_progress->frame_fragmenting) {
                m_fragment_progress->frame_fragmenting = false;
                m_fragment_progress->frame_text_fragmenting = false;
                m_fragment_progress->frame_utf8_validator.reset();
                set_parse_error(WsError(kWsProtocolError, "Expected continuation frame"));
                return false;
            }
            if (fin && text_already_validated) {
                m_fragment_progress->frame_fragmenting = false;
                m_fragment_progress->frame_text_fragmenting = false;
                m_fragment_progress->frame_utf8_validator.reset();
                return true;
            }
            WsUtf8Validator validator = payload_already_fed ? m_streaming_utf8 : WsUtf8Validator{};
            if (!payload_already_fed &&
                !validator.feed(m_frame->payload.data(), m_frame->payload.size())) {
                set_parse_error(WsError(kWsInvalidUtf8));
                return false;
            }
            if (fin) {
                if (!validator.accepted()) {
                    set_parse_error(WsError(kWsInvalidUtf8));
                    return false;
                }
                m_fragment_progress->frame_fragmenting = false;
                m_fragment_progress->frame_text_fragmenting = false;
                m_fragment_progress->frame_utf8_validator.reset();
            } else {
                m_fragment_progress->frame_fragmenting = true;
                m_fragment_progress->frame_text_fragmenting = true;
                m_fragment_progress->frame_utf8_validator = validator;
            }
            return true;
        }

        if (op == WsOpcode::Binary) {
            if (m_fragment_progress->frame_fragmenting) {
                m_fragment_progress->frame_fragmenting = false;
                m_fragment_progress->frame_text_fragmenting = false;
                m_fragment_progress->frame_utf8_validator.reset();
                set_parse_error(WsError(kWsProtocolError, "Expected continuation frame"));
                return false;
            }
            if (fin) {
                m_fragment_progress->frame_fragmenting = false;
                m_fragment_progress->frame_text_fragmenting = false;
            } else {
                m_fragment_progress->frame_fragmenting = true;
                m_fragment_progress->frame_text_fragmenting = false;
                m_fragment_progress->frame_utf8_validator.reset();
            }
            return true;
        }

        if (op == WsOpcode::Continuation) {
            if (!m_fragment_progress->frame_fragmenting) {
                set_parse_error(WsError(kWsProtocolError, "Unexpected continuation frame"));
                return false;
            }
            if (m_fragment_progress->frame_text_fragmenting) {
                WsUtf8Validator validator =
                    payload_already_fed ? m_streaming_utf8 : m_fragment_progress->frame_utf8_validator;
                if (!payload_already_fed &&
                    !validator.feed(m_frame->payload.data(), m_frame->payload.size())) {
                    m_fragment_progress->frame_fragmenting = false;
                    m_fragment_progress->frame_text_fragmenting = false;
                    m_fragment_progress->frame_utf8_validator.reset();
                    set_parse_error(WsError(kWsInvalidUtf8));
                    return false;
                }
                if (fin) {
                    m_fragment_progress->frame_fragmenting = false;
                    m_fragment_progress->frame_text_fragmenting = false;
                    m_fragment_progress->frame_utf8_validator.reset();
                    if (!validator.accepted()) {
                        set_parse_error(WsError(kWsInvalidUtf8));
                        return false;
                    }
                } else {
                    m_fragment_progress->frame_utf8_validator = validator;
                }
                return true;
            }
            if (fin) {
                m_fragment_progress->frame_fragmenting = false;
                m_fragment_progress->frame_text_fragmenting = false;
            }
            return true;
        }
        return true;
    }

    bool parse_from_buffer() {
        while (true) {
            if (m_streaming_frame.active) {
                const size_t offset_before = m_streaming_payload.size();
                const size_t drained = drain_ws_ring_payload_into_string(
                    *m_ring_buffer,
                    m_streaming_payload,
                    m_streaming_frame.remaining_payload,
                    m_streaming_frame.header.mask,
                    m_streaming_frame.header.masking_key,
                    m_streaming_frame.mask_offset);
                if (drained > 0 && m_streaming_utf8_check) {
                    if (!m_streaming_utf8.feed(m_streaming_payload.data() + offset_before, drained)) {
                        m_streaming_frame.reset();
                        m_streaming_payload.clear();
                        if (m_fragment_progress != nullptr) {
                            m_fragment_progress->frame_fragmenting = false;
                            m_fragment_progress->frame_text_fragmenting = false;
                            m_fragment_progress->frame_utf8_validator.reset();
                        }
                        set_parse_error(WsError(kWsInvalidUtf8));
                        return true;
                    }
                }
                m_streaming_frame.remaining_payload -= drained;
                if (m_streaming_frame.remaining_payload > 0) {
                    return false;
                }
                m_frame->header = m_streaming_frame.header;
                m_frame->payload = std::move(m_streaming_payload);
                m_streaming_frame.reset();
                if (m_frame->header.opcode == WsOpcode::Close) {
                    if (auto valid = WsFrameParser::validate_close_payload(m_frame->payload); !valid) {
                        set_parse_error(std::move(valid.error()));
                        return true;
                    }
                }
                (void)validate_completed_frame_utf8(m_streaming_utf8_check);
                return true;
            }

            auto read_iovecs = galay::kernel::borrow_read_iovecs(*m_ring_buffer);
            if (read_iovecs.empty()) {
                return false;
            }

            auto parse_result = WsFrameParser::from_io_vec(
                read_iovecs.data(),
                read_iovecs.size(),
                *m_frame,
                m_is_server);
            if (!parse_result.has_value()) {
                WsError error = parse_result.error();
                if (error.code() == kWsIncomplete) {
                    WsFrameHeader header{};
                    size_t header_bytes = 0;
                    auto header_res = WsFrameParser::parse_header_from_io_vec(
                        read_iovecs.data(), read_iovecs.size(), header, header_bytes, m_is_server);
                    if (!header_res.has_value()) {
                        if (header_res.error().code() == kWsIncomplete) {
                            return false;
                        }
                        set_parse_error(std::move(header_res.error()));
                        return true;
                    }
                    if (header.payload_length > m_setting.max_frame_size) {
                        set_parse_error(WsError(kWsMessageTooLarge, "Frame size exceeds limit"));
                        return true;
                    }
                    const size_t payload_size = static_cast<size_t>(header.payload_length);
                    if (payload_size <= m_ring_buffer->capacity() &&
                        header_bytes <= m_ring_buffer->capacity() - payload_size) {
                        return false;
                    }

                    if ((header.opcode == WsOpcode::Text || header.opcode == WsOpcode::Binary) &&
                        m_fragment_progress != nullptr && m_fragment_progress->frame_fragmenting) {
                        m_fragment_progress->frame_fragmenting = false;
                        m_fragment_progress->frame_text_fragmenting = false;
                        m_fragment_progress->frame_utf8_validator.reset();
                        set_parse_error(WsError(kWsProtocolError, "Expected continuation frame"));
                        return true;
                    }
                    if (header.opcode == WsOpcode::Continuation &&
                        (m_fragment_progress == nullptr || !m_fragment_progress->frame_fragmenting)) {
                        set_parse_error(WsError(kWsProtocolError, "Unexpected continuation frame"));
                        return true;
                    }

                    m_streaming_payload.clear();
                    static constexpr size_t kInitialFrameReserveCap = 64 * 1024;
                    m_streaming_payload.reserve(std::min<size_t>(payload_size, kInitialFrameReserveCap));
                    m_ring_buffer->consume(header_bytes);
                    m_streaming_frame.active = true;
                    m_streaming_frame.header = header;
                    m_streaming_frame.remaining_payload = payload_size;
                    m_streaming_frame.mask_offset = 0;
                    m_streaming_utf8_check =
                        header.opcode == WsOpcode::Text ||
                        (header.opcode == WsOpcode::Continuation &&
                         m_fragment_progress != nullptr &&
                         m_fragment_progress->frame_text_fragmenting);
                    m_streaming_utf8 = (header.opcode == WsOpcode::Continuation &&
                                        m_fragment_progress != nullptr)
                        ? m_fragment_progress->frame_utf8_validator
                        : WsUtf8Validator{};
                    continue;
                }
                set_parse_error(std::move(error));
                return true;
            }

            if (m_frame->header.payload_length > m_setting.max_frame_size) {
                m_ring_buffer->consume(parse_result.value());
                set_parse_error(WsError(kWsMessageTooLarge, "Frame payload too large"));
                return true;
            }
            if (!validate_completed_frame_utf8(false, true)) {
                m_ring_buffer->consume(parse_result.value());
                return true;
            }
            m_ring_buffer->consume(parse_result.value());
            return true;
        }
    }

    bool prepare_recv_window() {
        if (!prepare_window_impl()) {
            set_parse_error(WsError(kWsConnectionError, "Ring buffer has no space for writing"));
            return false;
        }
        return true;
    }

    bool prepare_recv_window(char*& buffer, size_t& length) {
        if (!prepare_window_span_impl(buffer, length)) {
            set_parse_error(WsError(kWsConnectionError, "Ring buffer has no space for writing"));
            return false;
        }
        return true;
    }

    void fail_raw_frame_recv(WsError&& err) {
        if (err.code() != kWsTimeout) {
            m_discard_stream = true;
            m_streaming_frame.reset();
            m_streaming_payload.clear();
            if (m_fragment_progress != nullptr) {
                m_fragment_progress->single_stream.reset();
            }
        }
        m_ws_error = std::move(err);
    }

    void set_recv_error(const galay::kernel::IOError& io_error) { fail_raw_frame_recv(WsError(io_error)); }

#ifdef GALAY_SSL_FEATURE_ENABLED
    void set_ssl_recv_error(const galay::ssl::SslError& error) { fail_raw_frame_recv(WsError(error)); }
#endif

    void on_peer_closed() { set_parse_error(WsError(kWsConnectionClosed, "Connection closed by peer")); }
    void set_parse_error(WsError&& error) {
        m_discard_stream = true;
        m_streaming_frame.reset();
        m_streaming_payload.clear();
        if (m_fragment_progress != nullptr) {
            m_fragment_progress->single_stream.reset();
        }
        m_ws_error = std::move(error);
    }

    WsFrame* m_frame;
    std::shared_ptr<WsFragmentProgress> m_fragment_progress;
    WsStreamingFrameProgress m_streaming_frame{};
    std::string m_streaming_payload;
    WsUtf8Validator m_streaming_utf8{};
    bool m_streaming_utf8_check = false;
    bool m_discard_stream = false;
};

template<RingBufferBackendStrategy Strategy>
WsFrameReadState(WsRingBufferOf<Strategy>&,
                 const WsReaderSetting&,
                 WsFrame&,
                 bool,
                 std::shared_ptr<WsFragmentProgress> = nullptr) -> WsFrameReadState<Strategy>;

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsMessageReadState : WsRingBufferReadBase<Strategy> {
    using Base = WsRingBufferReadBase<Strategy>;
    using typename Base::RingBufferType;
    using Base::m_ring_buffer;
    using Base::m_setting;
    using Base::m_is_server;
    using Base::m_write_iovecs;
    using Base::m_ws_error;
    using Base::prepare_window_impl;
    using Base::prepare_window_span_impl;

    WsMessageReadState(RingBufferType& ring_buffer,
                       const WsReaderSetting& setting,
                       std::string& message,
                       WsOpcode& opcode,
                       bool is_server,
                       bool enable_fast_path = true,
                       std::shared_ptr<WsFragmentProgress> fragment_progress = nullptr,
                       std::string* control_message = nullptr,
                       WsOpcode* control_opcode = nullptr,
                       bool* is_control_frame_out = nullptr)
        : Base(ring_buffer, setting, is_server)
        , m_message(&message)
        , m_opcode(&opcode)
        , m_enable_fast_path(enable_fast_path)
        , m_fragment_progress(std::move(fragment_progress))
        , m_control_message(control_message)
        , m_control_opcode(control_opcode)
        , m_is_control_frame_out(is_control_frame_out)
    {
        if (m_is_control_frame_out != nullptr) {
            *m_is_control_frame_out = false;
        }
        if (m_fragment_progress != nullptr && m_fragment_progress->active) {
            m_first_frame = false;
            *m_opcode = m_fragment_progress->opcode;
            *m_message = std::move(m_fragment_progress->payload);
            m_utf8_validator = m_fragment_progress->utf8_validator;
            m_streaming_frame = m_fragment_progress->streaming_frame;
            m_manual_fragment_in_progress = m_fragment_progress->manual_fragment_active;
            m_manual_base_opcode = m_fragment_progress->manual_fragment_active
                ? m_fragment_progress->manual_fragment_opcode
                : m_fragment_progress->opcode;
            m_fragment_progress->active = false;
            m_fragment_progress->streaming_frame.reset();
        } else if (!m_setting.auto_fragment &&
                   m_fragment_progress != nullptr &&
                   m_fragment_progress->manual_fragment_active) {
            m_first_frame = false;
            m_manual_fragment_in_progress = true;
            m_manual_base_opcode = m_fragment_progress->manual_fragment_opcode;
            m_utf8_validator = m_fragment_progress->manual_utf8_validator;
        }
    }

    WsMessageReadState(const WsMessageReadState&) = delete;
    WsMessageReadState& operator=(const WsMessageReadState&) = delete;

    WsMessageReadState(WsMessageReadState&& other) noexcept
        : Base(std::move(static_cast<Base&>(other)))
        , m_message(other.m_message)
        , m_opcode(other.m_opcode)
        , m_first_frame(std::exchange(other.m_first_frame, true))
        , m_fast_path_frames(other.m_fast_path_frames)
        , m_enable_fast_path(other.m_enable_fast_path)
        , m_fragment_progress(std::move(other.m_fragment_progress))
        , m_control_message(std::exchange(other.m_control_message, nullptr))
        , m_control_opcode(std::exchange(other.m_control_opcode, nullptr))
        , m_is_control_frame_out(std::exchange(other.m_is_control_frame_out, nullptr))
        , m_discard_fragments(other.m_discard_fragments)
        , m_completed_delivery(std::exchange(other.m_completed_delivery, false))
        , m_manual_fragment_in_progress(std::exchange(other.m_manual_fragment_in_progress, false))
        , m_manual_base_opcode(other.m_manual_base_opcode)
        , m_utf8_validator(other.m_utf8_validator)
        , m_streaming_frame(other.m_streaming_frame) {
        other.m_utf8_validator.reset();
        other.m_streaming_frame.reset();
    }

    WsMessageReadState& operator=(WsMessageReadState&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        stash_fragment_progress_if_needed();
        static_cast<Base&>(*this) =
            std::move(static_cast<Base&>(other));
        m_message = other.m_message;
        m_opcode = other.m_opcode;
        m_first_frame = std::exchange(other.m_first_frame, true);
        m_fast_path_frames = other.m_fast_path_frames;
        m_enable_fast_path = other.m_enable_fast_path;
        m_fragment_progress = std::move(other.m_fragment_progress);
        m_control_message = std::exchange(other.m_control_message, nullptr);
        m_control_opcode = std::exchange(other.m_control_opcode, nullptr);
        m_is_control_frame_out = std::exchange(other.m_is_control_frame_out, nullptr);
        m_discard_fragments = other.m_discard_fragments;
        m_completed_delivery = std::exchange(other.m_completed_delivery, false);
        m_manual_fragment_in_progress = std::exchange(other.m_manual_fragment_in_progress, false);
        m_manual_base_opcode = other.m_manual_base_opcode;
        m_utf8_validator = other.m_utf8_validator;
        m_streaming_frame = other.m_streaming_frame;
        other.m_utf8_validator.reset();
        other.m_streaming_frame.reset();
        return *this;
    }

    ~WsMessageReadState() noexcept {
        stash_fragment_progress_if_needed();
    }

    void rebind_storage(std::string& message, WsOpcode& opcode) noexcept {
        m_message = &message;
        m_opcode = &opcode;
    }

    void stash_fragment_progress_if_needed() noexcept {
        if (m_completed_delivery) {
            return;
        }
        if (m_fragment_progress != nullptr &&
            ((m_setting.auto_fragment && !m_first_frame) || m_streaming_frame.active) &&
            !m_discard_fragments &&
            m_message != nullptr && m_opcode != nullptr) {
            m_fragment_progress->active = true;
            m_fragment_progress->opcode = *m_opcode;
            m_fragment_progress->payload = std::move(*m_message);
            m_fragment_progress->utf8_validator = m_utf8_validator;
            m_fragment_progress->streaming_frame = m_streaming_frame;
            m_first_frame = true;
            m_utf8_validator.reset();
            m_streaming_frame.reset();
        }
    }

    enum class LargeStreamStart : uint8_t {
        kNotApplicable,
        kStarted,
        kError,
    };

    LargeStreamStart try_begin_large_frame_stream(const struct iovec* iovecs, size_t iovec_count) {
        WsFrameHeader header{};
        size_t header_bytes = 0;
        auto header_res = WsFrameParser::parse_header_from_io_vec(
            iovecs, iovec_count, header, header_bytes, m_is_server);
        if (!header_res.has_value()) {
            if (header_res.error().code() == kWsIncomplete) {
                return LargeStreamStart::kNotApplicable;
            }
            set_parse_error(std::move(header_res.error()));
            return LargeStreamStart::kError;
        }

        if (header.payload_length > m_setting.max_frame_size) {
            set_parse_error(WsError(kWsMessageTooLarge, "Frame payload too large"));
            return LargeStreamStart::kError;
        }
        if (is_control_frame(header.opcode)) {
            return LargeStreamStart::kNotApplicable;
        }

        const size_t payload_size = static_cast<size_t>(header.payload_length);
        const size_t accumulated = (m_first_frame || !m_setting.auto_fragment) ? 0 : m_message->size();
        if (payload_size > m_setting.max_message_size ||
            accumulated > m_setting.max_message_size - payload_size) {
            set_parse_error(WsError(kWsMessageTooLarge, "Message size exceeds limit"));
            return LargeStreamStart::kError;
        }

        if (payload_size <= m_ring_buffer->capacity() &&
            header_bytes <= m_ring_buffer->capacity() - payload_size) {
            return LargeStreamStart::kNotApplicable;
        }

        if (m_first_frame) {
            if (header.opcode == WsOpcode::Continuation) {
                set_parse_error(WsError(kWsProtocolError, "First frame cannot be continuation"));
                return LargeStreamStart::kError;
            }
            *m_opcode = header.opcode;
            m_manual_base_opcode = header.opcode;
            m_first_frame = false;
            m_utf8_validator.reset();
            m_message->clear();
        } else if (header.opcode != WsOpcode::Continuation) {
            set_parse_error(WsError(kWsProtocolError, "Expected continuation frame"));
            return LargeStreamStart::kError;
        } else if (!m_setting.auto_fragment) {
            *m_opcode = WsOpcode::Continuation;
            m_message->clear();
        }

        static constexpr size_t kInitialFrameReserveCap = 64 * 1024;
        m_message->reserve(m_message->size() + std::min<size_t>(payload_size, kInitialFrameReserveCap));
        m_ring_buffer->consume(header_bytes);
        m_streaming_frame.active = true;
        m_streaming_frame.header = header;
        m_streaming_frame.remaining_payload = payload_size;
        m_streaming_frame.mask_offset = 0;
        return LargeStreamStart::kStarted;
    }

    bool parse_from_buffer() {
        while (true) {
            if (m_streaming_frame.active) {
                const size_t offset_before = m_message->size();
                const size_t drained = drain_ws_ring_payload_into_string(
                    *m_ring_buffer,
                    *m_message,
                    m_streaming_frame.remaining_payload,
                    m_streaming_frame.header.mask,
                    m_streaming_frame.header.masking_key,
                    m_streaming_frame.mask_offset);
                const WsOpcode effective_opcode =
                    (!m_setting.auto_fragment && m_manual_fragment_in_progress)
                        ? m_manual_base_opcode
                        : *m_opcode;
                if (drained > 0 && effective_opcode == WsOpcode::Text) {
                    if (!m_utf8_validator.feed(m_message->data() + offset_before, drained)) {
                        m_streaming_frame.reset();
                        set_parse_error(WsError(kWsInvalidUtf8));
                        return true;
                    }
                }
                m_streaming_frame.remaining_payload -= drained;
                if (m_streaming_frame.remaining_payload > 0) {
                    return false;
                }

                const bool fin = m_streaming_frame.header.fin;
                m_streaming_frame.reset();
                if (fin) {
                    if (effective_opcode == WsOpcode::Text && !m_utf8_validator.accepted()) {
                        set_parse_error(WsError(kWsInvalidUtf8));
                        return true;
                    }
                    m_utf8_validator.reset();
                    m_first_frame = true;
                    m_manual_fragment_in_progress = false;
                    if (m_fragment_progress != nullptr) {
                        m_fragment_progress->manual_fragment_active = false;
                        m_fragment_progress->manual_utf8_validator.reset();
                    }
                    if (m_is_control_frame_out != nullptr) {
                        *m_is_control_frame_out = false;
                    }
                    m_completed_delivery = true;
                    return true;
                }
                if (!m_setting.auto_fragment) {
                    m_manual_fragment_in_progress = true;
                    if (m_fragment_progress != nullptr) {
                        m_fragment_progress->manual_fragment_active = true;
                        m_fragment_progress->manual_fragment_opcode = m_manual_base_opcode;
                        m_fragment_progress->manual_utf8_validator = m_utf8_validator;
                    }
                    if (m_is_control_frame_out != nullptr) {
                        *m_is_control_frame_out = false;
                    }
                    m_completed_delivery = true;
                    return true;
                }
                if (m_ring_buffer->readable() == 0) {
                    return false;
                }
                continue;
            }

            auto read_iovecs = galay::kernel::borrow_read_iovecs(*m_ring_buffer);
            if (read_iovecs.empty()) {
                return false;
            }

            if (m_enable_fast_path) {
                switch (try_fast_path(read_iovecs.data(), read_iovecs.size())) {
                    case WsMessageFastPathStatus::kReturn:
                        return true;
                    case WsMessageFastPathStatus::kContinue:
                        if (m_ring_buffer->readable() == 0) {
                            return false;
                        }
                        continue;
                    case WsMessageFastPathStatus::kNeedMore: {
                        const auto stream_start =
                            try_begin_large_frame_stream(read_iovecs.data(), read_iovecs.size());
                        if (stream_start == LargeStreamStart::kStarted) {
                            continue;
                        }
                        if (stream_start == LargeStreamStart::kError) {
                            return true;
                        }
                        return exceeds_incomplete_frame_limits(
                            read_iovecs.data(), read_iovecs.size());
                    }
                    case WsMessageFastPathStatus::kFallback:
                        break;
                }
            }

            WsFrame frame;
            auto parse_result = WsFrameParser::from_io_vec(
                read_iovecs.data(),
                read_iovecs.size(),
                frame,
                m_is_server);
            if (!parse_result.has_value()) {
                WsError error = parse_result.error();
                if (error.code() == kWsIncomplete) {
                    const auto stream_start =
                        try_begin_large_frame_stream(read_iovecs.data(), read_iovecs.size());
                    if (stream_start == LargeStreamStart::kStarted) {
                        continue;
                    }
                    if (stream_start == LargeStreamStart::kError) {
                        return true;
                    }
                    return exceeds_incomplete_frame_limits(
                        read_iovecs.data(), read_iovecs.size());
                }
                set_parse_error(std::move(error));
                return true;
            }

            const size_t consumed = parse_result.value();
            m_ring_buffer->consume(consumed);
            if (frame.header.payload_length > m_setting.max_frame_size) {
                set_parse_error(WsError(kWsMessageTooLarge, "Frame payload too large"));
                return true;
            }

            if (is_control_frame(frame.header.opcode)) {
                if (!frame.header.fin) {
                    set_parse_error(WsError(kWsControlFrameFragmented));
                    return true;
                }
                if (m_control_message != nullptr && m_control_opcode != nullptr) {
                    *m_control_message = std::move(frame.payload);
                    *m_control_opcode = frame.header.opcode;
                    if (m_is_control_frame_out != nullptr) {
                        *m_is_control_frame_out = true;
                    }
                    stash_fragment_progress_if_needed();
                } else {
                    stash_fragment_progress_if_needed();
                    *m_message = std::move(frame.payload);
                    *m_opcode = frame.header.opcode;
                    if (m_is_control_frame_out != nullptr) {
                        *m_is_control_frame_out = true;
                    }
                }
                m_completed_delivery = true;
                return true;
            }

            if (m_first_frame) {
                if (frame.header.opcode == WsOpcode::Continuation) {
                    set_parse_error(WsError(kWsProtocolError, "First frame cannot be continuation"));
                    return true;
                }
                *m_opcode = frame.header.opcode;
                m_manual_base_opcode = frame.header.opcode;
                m_first_frame = false;
                m_utf8_validator.reset();
                if (*m_opcode == WsOpcode::Text &&
                    !m_utf8_validator.feed(frame.payload.data(), frame.payload.size())) {
                    set_parse_error(WsError(kWsInvalidUtf8));
                    return true;
                }
                *m_message = std::move(frame.payload);
            } else {
                if (frame.header.opcode != WsOpcode::Continuation) {
                    set_parse_error(WsError(kWsProtocolError, "Expected continuation frame"));
                    return true;
                }
                const WsOpcode effective_opcode =
                    (!m_setting.auto_fragment && m_manual_fragment_in_progress)
                        ? m_manual_base_opcode
                        : *m_opcode;
                if (effective_opcode == WsOpcode::Text &&
                    !m_utf8_validator.feed(frame.payload.data(), frame.payload.size())) {
                    set_parse_error(WsError(kWsInvalidUtf8));
                    return true;
                }
                if (m_setting.auto_fragment) {
                    m_message->append(frame.payload);
                } else {
                    *m_opcode = WsOpcode::Continuation;
                    *m_message = std::move(frame.payload);
                }
            }

            if (m_message->size() > m_setting.max_message_size) {
                set_parse_error(WsError(kWsMessageTooLarge, "Message size exceeds limit"));
                return true;
            }

            if (frame.header.fin) {
                const WsOpcode effective_opcode =
                    (!m_setting.auto_fragment && m_manual_fragment_in_progress)
                        ? m_manual_base_opcode
                        : *m_opcode;
                if (effective_opcode == WsOpcode::Text && !m_utf8_validator.accepted()) {
                    set_parse_error(WsError(kWsInvalidUtf8));
                    return true;
                }
                m_utf8_validator.reset();
                m_first_frame = true;
                m_manual_fragment_in_progress = false;
                if (m_fragment_progress != nullptr) {
                    m_fragment_progress->manual_fragment_active = false;
                    m_fragment_progress->manual_utf8_validator.reset();
                }
                if (m_is_control_frame_out != nullptr) {
                    *m_is_control_frame_out = false;
                }
                m_completed_delivery = true;
                return true;
            }

            if (!m_setting.auto_fragment) {
                m_manual_fragment_in_progress = true;
                if (m_fragment_progress != nullptr) {
                    m_fragment_progress->manual_fragment_active = true;
                    m_fragment_progress->manual_fragment_opcode = m_manual_base_opcode;
                    m_fragment_progress->manual_utf8_validator = m_utf8_validator;
                }
                if (m_is_control_frame_out != nullptr) {
                    *m_is_control_frame_out = false;
                }
                m_completed_delivery = true;
                return true;
            }

            if (m_ring_buffer->readable() == 0) {
                return false;
            }
        }
    }

    WsMessageFastPathStatus try_fast_path(const struct iovec* iovecs, size_t iovec_count) {
        const auto prefix_result = scan_ws_message_fast_path_prefix(iovecs, iovec_count, m_is_server);
        if (prefix_result.status != WsMessageFastPathStatus::kContinue) {
            return prefix_result.status;
        }

        const auto& prefix = prefix_result.prefix;
        if (m_first_frame) {
            if (prefix.opcode == WsOpcode::Continuation) {
                m_ring_buffer->consume(prefix.frame_length);
                set_parse_error(WsError(kWsProtocolError, "First frame cannot be continuation"));
                return WsMessageFastPathStatus::kReturn;
            }
        } else if (prefix.opcode != WsOpcode::Continuation) {
            m_ring_buffer->consume(prefix.frame_length);
            set_parse_error(WsError(kWsProtocolError, "Expected continuation frame"));
            return WsMessageFastPathStatus::kReturn;
        }

        const size_t payload_size = static_cast<size_t>(prefix.payload_length);
        const bool is_initial_fragment = m_first_frame;
        const bool replace_message = is_initial_fragment || !m_setting.auto_fragment;
        const size_t old_size = replace_message ? 0 : m_message->size();
        if (payload_size > m_setting.max_frame_size ||
            payload_size > m_setting.max_message_size ||
            old_size > m_setting.max_message_size - payload_size) {
            set_parse_error(WsError(kWsMessageTooLarge, "Message size exceeds limit"));
            return WsMessageFastPathStatus::kReturn;
        }
        const size_t write_offset = old_size;

        if (payload_size == 0) {
            m_message->resize(write_offset);
        } else {
            bool read_ok = true;
            m_message->resize_and_overwrite(
                write_offset + payload_size,
                [&](char* buf, size_t total_size) noexcept -> size_t {
                    read_ok = ws_read_iovec_bytes(
                        iovecs,
                        iovec_count,
                        prefix.payload_offset,
                        buf + write_offset,
                        payload_size);
                    return read_ok ? total_size : old_size;
                });
            if (!read_ok) {
                return WsMessageFastPathStatus::kFallback;
            }
        }

        if (prefix.mask && payload_size > 0) {
            ws_apply_mask_in_place(m_message->data() + write_offset, payload_size, prefix.masking_key);
        }

        const bool is_text_msg = is_initial_fragment
            ? (prefix.opcode == WsOpcode::Text)
            : ((!m_setting.auto_fragment && m_manual_fragment_in_progress)
                   ? (m_manual_base_opcode == WsOpcode::Text)
                   : (*m_opcode == WsOpcode::Text));
        if (is_text_msg) {
            WsUtf8Validator next_utf8 = is_initial_fragment ? WsUtf8Validator{} : m_utf8_validator;
            if (!next_utf8.feed(m_message->data() + write_offset, payload_size) ||
                (prefix.fin && !next_utf8.accepted())) {
                m_message->resize(old_size);
                set_parse_error(WsError(kWsInvalidUtf8));
                return WsMessageFastPathStatus::kReturn;
            }
            m_utf8_validator = next_utf8;
        } else if (is_initial_fragment) {
            m_utf8_validator.reset();
        }

        if (is_initial_fragment) {
            *m_opcode = prefix.opcode;
            m_manual_base_opcode = prefix.opcode;
            m_first_frame = false;
        } else if (!m_setting.auto_fragment) {
            *m_opcode = prefix.opcode;
        }

        m_ring_buffer->consume(prefix.frame_length);
        ++m_fast_path_frames;

        if (m_message->size() > m_setting.max_message_size) {
            set_parse_error(WsError(kWsMessageTooLarge, "Message size exceeds limit"));
            return WsMessageFastPathStatus::kReturn;
        }

        if (prefix.fin) {
            m_utf8_validator.reset();
            m_first_frame = true;
            m_manual_fragment_in_progress = false;
            if (m_fragment_progress != nullptr) {
                m_fragment_progress->manual_fragment_active = false;
                m_fragment_progress->manual_utf8_validator.reset();
            }
            if (m_is_control_frame_out != nullptr) {
                *m_is_control_frame_out = false;
            }
            m_completed_delivery = true;
            return WsMessageFastPathStatus::kReturn;
        }

        if (!m_setting.auto_fragment) {
            m_manual_fragment_in_progress = true;
            if (m_fragment_progress != nullptr) {
                m_fragment_progress->manual_fragment_active = true;
                m_fragment_progress->manual_fragment_opcode = m_manual_base_opcode;
                m_fragment_progress->manual_utf8_validator = m_utf8_validator;
            }
            if (m_is_control_frame_out != nullptr) {
                *m_is_control_frame_out = false;
            }
            m_completed_delivery = true;
            return WsMessageFastPathStatus::kReturn;
        }

        return WsMessageFastPathStatus::kContinue;
    }

    bool prepare_recv_window() {
        if (!prepare_window_impl()) {
            set_parse_error(WsError(kWsConnectionError, "Ring buffer has no space for writing"));
            return false;
        }
        return true;
    }

    bool prepare_recv_window(char*& buffer, size_t& length) {
        if (!prepare_window_span_impl(buffer, length)) {
            set_parse_error(WsError(kWsConnectionError, "Ring buffer has no space for writing"));
            return false;
        }
        return true;
    }

    void fail_recv(WsError&& err) {
        if (err.code() != kWsTimeout) {
            m_discard_fragments = true;
            if (m_fragment_progress != nullptr) {
                m_fragment_progress->reset();
            }
        }
        m_ws_error = std::move(err);
    }

    void set_recv_error(const galay::kernel::IOError& io_error) { fail_recv(WsError(io_error)); }

#ifdef GALAY_SSL_FEATURE_ENABLED
    void set_ssl_recv_error(const galay::ssl::SslError& error) { fail_recv(WsError(error)); }
#endif

    void on_peer_closed() { set_parse_error(WsError(kWsConnectionClosed, "Connection closed by peer")); }

    void set_parse_error(WsError&& error) {
        m_discard_fragments = true;
        m_utf8_validator.reset();
        m_streaming_frame.reset();
        if (m_fragment_progress != nullptr) {
            m_fragment_progress->reset();
        }
        m_ws_error = std::move(error);
    }

    bool exceeds_incomplete_frame_limits(const struct iovec* iovecs, size_t iovec_count) {
        uint64_t declared_len = 0;
        WsOpcode declared_opcode = WsOpcode::Close;
        if (!peek_ws_incomplete_frame_payload_length(
                iovecs, iovec_count, declared_len, declared_opcode)) {
            return false;
        }
        if (declared_len > m_setting.max_frame_size) {
            set_parse_error(WsError(kWsMessageTooLarge, "Frame payload too large"));
            return true;
        }
        if (!is_control_frame(declared_opcode)) {
            const size_t accumulated = (m_first_frame || !m_setting.auto_fragment) ? 0 : m_message->size();
            if (declared_len > m_setting.max_message_size ||
                accumulated > m_setting.max_message_size - static_cast<size_t>(declared_len)) {
                set_parse_error(WsError(kWsMessageTooLarge, "Message size exceeds limit"));
                return true;
            }
        }
        return false;
    }

    void reset_for_next_message() {
        m_fast_path_frames = 0;
        m_discard_fragments = false;
        m_completed_delivery = false;
        m_ws_error.reset();
        m_write_iovecs.set_count(0);
        if (m_fragment_progress != nullptr && m_fragment_progress->active &&
            m_message != nullptr && m_opcode != nullptr) {
            m_first_frame = false;
            *m_opcode = m_fragment_progress->opcode;
            *m_message = std::move(m_fragment_progress->payload);
            m_utf8_validator = m_fragment_progress->utf8_validator;
            m_streaming_frame = m_fragment_progress->streaming_frame;
            m_manual_fragment_in_progress = m_fragment_progress->manual_fragment_active;
            m_manual_base_opcode = m_fragment_progress->manual_fragment_active
                ? m_fragment_progress->manual_fragment_opcode
                : m_fragment_progress->opcode;
            m_fragment_progress->active = false;
            m_fragment_progress->streaming_frame.reset();
            return;
        }
        if (!m_setting.auto_fragment &&
            m_fragment_progress != nullptr &&
            m_fragment_progress->manual_fragment_active) {
            m_first_frame = false;
            m_manual_fragment_in_progress = true;
            m_manual_base_opcode = m_fragment_progress->manual_fragment_opcode;
            m_utf8_validator = m_fragment_progress->manual_utf8_validator;
            m_streaming_frame.reset();
            if (m_message != nullptr) {
                m_message->clear();
            }
            return;
        }
        m_first_frame = true;
        m_manual_fragment_in_progress = false;
        m_utf8_validator.reset();
        m_streaming_frame.reset();
        if (m_fragment_progress != nullptr) {
            m_fragment_progress->reset();
        }
        if (m_message != nullptr) {
            m_message->clear();
        }
    }

    std::string* m_message;
    WsOpcode* m_opcode;
    bool m_first_frame = true;
    size_t m_fast_path_frames = 0;
    bool m_enable_fast_path = true;
    std::shared_ptr<WsFragmentProgress> m_fragment_progress;
    std::string* m_control_message = nullptr;
    WsOpcode* m_control_opcode = nullptr;
    bool* m_is_control_frame_out = nullptr;
    bool m_discard_fragments = false;
    bool m_completed_delivery = false;
    bool m_manual_fragment_in_progress = false;
    WsOpcode m_manual_base_opcode = WsOpcode::Close;
    WsUtf8Validator m_utf8_validator{};
    WsStreamingFrameProgress m_streaming_frame{};
};

template<RingBufferBackendStrategy Strategy>
WsMessageReadState(WsRingBufferOf<Strategy>&,
                   const WsReaderSetting&,
                   std::string&,
                   WsOpcode&,
                   bool,
                   bool = true,
                   std::shared_ptr<WsFragmentProgress> = nullptr,
                   std::string* = nullptr,
                   WsOpcode* = nullptr,
                   bool* = nullptr) -> WsMessageReadState<Strategy>;

/**
 * @brief 批量帧视图读取状态机
 * @details 在一次唤醒后的同步循环中，把 RingBuffer 内所有完整帧以 WsFrameView
 *          零拷贝交付给 visitor，并逐帧 consume。WsRingBuffer 使用 mmap 双映射后端，
 *          读窗口跨回绕边界仍是单段连续内存，因此每帧都是「头长度 + payload 长度」
 *          的直接切片，既不需要拆两段，也不需要拼接。
 *          仅两种降级情况会发生一次拷贝：
 *          - 帧大于 RingBuffer 容量：消费帧头后分多次读入复用的 scratch 再交付；
 *          - mmap 创建失败降级到 vector 后端且该帧横跨回绕边界。
 *          接口不做 UTF-8 校验与分片重组：交付的是原始帧及其 FIN 位，消息语义由业务决定。
 *
 * @tparam Visitor 帧回调类型，签名 void(const WsFrameView&) 或 bool(const WsFrameView&)
 */
template<typename Visitor, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
struct WsFramesReadState : WsRingBufferReadBase<Strategy> {
    using Base = WsRingBufferReadBase<Strategy>;
    using typename Base::RingBufferType;
    using Base::m_ring_buffer;
    using Base::m_setting;
    using Base::m_is_server;
    using Base::m_ws_error;
    using Base::prepare_window_impl;
    using Base::prepare_window_span_impl;
    using ResultType = std::expected<size_t, WsError>;
    using VisitorResult = std::invoke_result_t<Visitor&, WsFrameView>;

    static_assert(std::is_void_v<VisitorResult> || std::is_same_v<VisitorResult, bool>,
                  "WsReader::get_frames visitor must return void or bool");

    WsFramesReadState(RingBufferType& ring_buffer,
                      const WsReaderSetting& setting,
                      bool is_server,
                      Visitor visitor,
                      std::shared_ptr<WsFragmentProgress> fragment_progress = nullptr)
        : Base(ring_buffer, setting, is_server)
        , m_visitor(std::move(visitor))
        , m_fragment_progress(std::move(fragment_progress))
    {
        if (m_fragment_progress != nullptr && m_fragment_progress->batch_stream.frame.active) {
            m_streaming_frame = m_fragment_progress->batch_stream.frame;
            m_scratch = std::move(m_fragment_progress->batch_stream.payload);
            m_fragment_progress->batch_stream.reset();
        }
    }

    WsFramesReadState(const WsFramesReadState&) = delete;
    WsFramesReadState& operator=(const WsFramesReadState&) = delete;

    WsFramesReadState(WsFramesReadState&& other) noexcept
        : Base(std::move(static_cast<Base&>(other)))
        , m_visitor(std::move(other.m_visitor))
        , m_scratch(std::move(other.m_scratch))
        , m_delivered(other.m_delivered)
        , m_fragment_progress(std::move(other.m_fragment_progress))
        , m_streaming_frame(other.m_streaming_frame)
        , m_discard_stream(other.m_discard_stream)
    {
        other.m_streaming_frame.reset();
    }

    WsFramesReadState& operator=(WsFramesReadState&& other) noexcept {
        if (this != &other) {
            stash_raw_frames_progress_if_needed();
            static_cast<Base&>(*this) = std::move(static_cast<Base&>(other));
            m_visitor = std::move(other.m_visitor);
            m_scratch = std::move(other.m_scratch);
            m_delivered = other.m_delivered;
            m_fragment_progress = std::move(other.m_fragment_progress);
            m_streaming_frame = other.m_streaming_frame;
            m_discard_stream = other.m_discard_stream;
            other.m_streaming_frame.reset();
        }
        return *this;
    }

    ~WsFramesReadState() noexcept {
        stash_raw_frames_progress_if_needed();
    }

    void stash_raw_frames_progress_if_needed() noexcept {
        if (m_streaming_frame.active && !m_discard_stream && m_fragment_progress != nullptr) {
            m_fragment_progress->batch_stream.frame = m_streaming_frame;
            m_fragment_progress->batch_stream.payload = std::move(m_scratch);
            m_streaming_frame.reset();
        }
    }

    ResultType take_result() {
        if (m_ws_error.has_value()) {
            WsError err = std::move(*m_ws_error);
            m_ws_error.reset();
            return std::unexpected(std::move(err));
        }
        return m_delivered;
    }

    bool prepare_recv_window() {
        if (!prepare_window_impl()) {
            set_parse_error(WsError(kWsConnectionError, "Ring buffer has no space for writing"));
            return false;
        }
        return true;
    }

    bool prepare_recv_window(char*& buffer, size_t& length) {
        if (!prepare_window_span_impl(buffer, length)) {
            set_parse_error(WsError(kWsConnectionError, "Ring buffer has no space for writing"));
            return false;
        }
        return true;
    }

    void fail_raw_frames_recv(WsError&& err) {
        if (err.code() != kWsTimeout) {
            m_discard_stream = true;
            m_streaming_frame.reset();
            if (m_fragment_progress != nullptr) {
                m_fragment_progress->batch_stream.reset();
            }
        }
        m_ws_error = std::move(err);
    }

    void set_recv_error(const galay::kernel::IOError& io_error) { fail_raw_frames_recv(WsError(io_error)); }

#ifdef GALAY_SSL_FEATURE_ENABLED
    void set_ssl_recv_error(const galay::ssl::SslError& error) { fail_raw_frames_recv(WsError(error)); }
#endif

    void on_peer_closed() { set_parse_error(WsError(kWsConnectionClosed, "Connection closed by peer")); }

    void set_parse_error(WsError&& error) {
        m_discard_stream = true;
        m_streaming_frame.reset();
        if (m_fragment_progress != nullptr) {
            m_fragment_progress->batch_stream.reset();
        }
        m_ws_error = std::move(error);
    }

    bool parse_from_buffer() {
        while (true) {
            if (m_streaming_frame.active) {
                // 超大帧：分多次读入 scratch，凑满整个 payload 后一次性交付
                const size_t drained = drain_ws_ring_payload_into_string(
                    *m_ring_buffer,
                    m_scratch,
                    m_streaming_frame.remaining_payload,
                    m_streaming_frame.header.mask,
                    m_streaming_frame.header.masking_key,
                    m_streaming_frame.mask_offset);
                m_streaming_frame.remaining_payload -= drained;
                if (m_streaming_frame.remaining_payload > 0) {
                    return false;
                }
                const WsFrameHeader header = m_streaming_frame.header;
                m_streaming_frame.reset();
                if (header.opcode == WsOpcode::Close && !m_scratch.empty()) {
                    if (auto valid = WsFrameParser::validate_close_payload(m_scratch); !valid) {
                        set_parse_error(std::move(valid.error()));
                        return true;
                    }
                }
                if (deliver_frame(header.opcode, header.fin, m_scratch.data(), m_scratch.size(), 0)) {
                    return true;
                }
                continue;
            }

            auto read_iovecs = galay::kernel::borrow_read_iovecs(*m_ring_buffer);
            if (read_iovecs.empty()) {
                return m_delivered > 0;
            }

            // 快速路径：单次借窗后直接在首段连续内存上做寄存器级内联头解析 + 内联解掩码 + 批量单次 consume
            char* const seg_base = static_cast<char*>(read_iovecs[0].iov_base);
            const size_t seg_len = read_iovecs[0].iov_len;
            size_t cursor = 0;
            while (seg_len - cursor >= 2) {
                const auto* p = reinterpret_cast<const uint8_t*>(seg_base + cursor);
                const size_t avail = seg_len - cursor;
                const uint8_t b1 = p[0];
                const uint8_t b2 = p[1];

                if ((b1 & 0x70U) != 0) {
                    break;
                }
                const uint8_t op_val = b1 & 0x0FU;
                if (((0x0707U >> op_val) & 1U) == 0) {
                    break;
                }
                const bool fin = (b1 & 0x80U) != 0;
                if ((op_val & 0x08U) != 0 && !fin) {
                    break;
                }
                const bool masked = (b2 & 0x80U) != 0;
                if (masked != m_is_server) {
                    break;
                }

                uint64_t payload_len = b2 & 0x7FU;
                size_t hdr_len = 2;
                if (payload_len == 126) {
                    if (avail < 4) {
                        break;
                    }
                    const uint16_t ext16 = (static_cast<uint16_t>(p[2]) << 8) | p[3];
                    if (ext16 < 126) {
                        break;
                    }
                    payload_len = ext16;
                    hdr_len = 4;
                } else if (payload_len == 127) {
                    if (avail < 10 || (p[2] & 0x80U) != 0) {
                        break;
                    }
                    uint64_t ext64 = 0;
                    for (size_t k = 0; k < 8; ++k) {
                        ext64 = (ext64 << 8) | p[2 + k];
                    }
                    if (ext64 <= 0xFFFFU) {
                        break;
                    }
                    payload_len = ext64;
                    hdr_len = 10;
                }

                if ((op_val & 0x08U) != 0 && payload_len > 125) {
                    break;
                }

                uint32_t mask32 = 0;
                if (masked) {
                    if (avail < hdr_len + 4) {
                        break;
                    }
                    std::memcpy(&mask32, p + hdr_len, 4);
                    hdr_len += 4;
                }

                if (payload_len > m_setting.max_frame_size || payload_len > avail - hdr_len) {
                    break;
                }

                char* const payload_ptr = seg_base + cursor + hdr_len;
                const size_t plen = static_cast<size_t>(payload_len);
                if (static_cast<WsOpcode>(op_val) == WsOpcode::Close && plen > 0) {
                    char close_buf[125];
                    std::memcpy(close_buf, payload_ptr, plen);
                    if (masked) {
                        ws_apply_mask32_inline(close_buf, plen, mask32);
                    }
                    if (!WsFrameParser::validate_close_payload(std::string_view(close_buf, plen))) {
                        break;
                    }
                    if (masked) {
                        std::memcpy(payload_ptr, close_buf, plen);
                    }
                } else if (masked && plen > 0) {
                    ws_apply_mask32_inline(payload_ptr, plen, mask32);
                }

                WsFrameView view;
                view.opcode = static_cast<WsOpcode>(op_val);
                view.fin = fin;
                view.payload = std::string_view(payload_ptr, plen);
                cursor += hdr_len + plen;
                ++m_delivered;

                if (!galay::utils::invoke_batch_visitor(m_visitor, view)) {
                    m_ring_buffer->consume(cursor);
                    return true;
                }
            }

            if (cursor > 0) {
                m_ring_buffer->consume(cursor);
                if (cursor == seg_len) {
                    if (read_iovecs.size() == 1) {
                        return true;
                    }
                    continue;
                }
                read_iovecs = galay::kernel::borrow_read_iovecs(*m_ring_buffer);
                if (read_iovecs.empty()) {
                    return true;
                }
            }

            // 慢速路径：处理半包等待、错误诊断、超大帧流式分块或 Vector 降级后端的跨边界单帧
            const size_t readable =
                ws_iovec_total_length(read_iovecs.data(), read_iovecs.size());
            if (readable == 0) {
                return m_delivered > 0;
            }

            WsFrameHeader header{};
            size_t header_bytes = 0;
            auto header_result = WsFrameParser::parse_header_from_io_vec(
                read_iovecs.data(), read_iovecs.size(), header, header_bytes, m_is_server);
            if (!header_result.has_value()) {
                if (header_result.error().code() == kWsIncomplete || m_delivered > 0) {
                    return m_delivered > 0;
                }
                set_parse_error(std::move(header_result.error()));
                return true;
            }

            if (header.payload_length > m_setting.max_frame_size) {
                if (m_delivered > 0) {
                    return true;
                }
                set_parse_error(WsError(kWsMessageTooLarge, "Frame payload too large"));
                return true;
            }

            const size_t payload_length = static_cast<size_t>(header.payload_length);
            const size_t capacity = m_ring_buffer->capacity();
            if (payload_length > capacity || header_bytes > capacity - payload_length) {
                if (m_delivered > 0) {
                    return true;
                }
                m_scratch.clear();
                static constexpr size_t kInitialFrameReserveCap = 64 * 1024;
                m_scratch.reserve(std::min<size_t>(payload_length, kInitialFrameReserveCap));
                m_ring_buffer->consume(header_bytes);
                m_streaming_frame.active = true;
                m_streaming_frame.header = header;
                m_streaming_frame.remaining_payload = payload_length;
                m_streaming_frame.mask_offset = 0;
                continue;
            }

            const size_t frame_length = header_bytes + payload_length;
            if (frame_length > readable) {
                return m_delivered > 0;
            }

            if (header.opcode == WsOpcode::Close && payload_length > 0) {
                char close_buf[125];
                if (!ws_read_iovec_bytes(
                        read_iovecs.data(), read_iovecs.size(), header_bytes, close_buf, payload_length)) {
                    set_parse_error(WsError(kWsConnectionError, "Ring buffer read window too fragmented"));
                    return true;
                }
                if (header.mask) {
                    uint32_t mask32 = 0;
                    std::memcpy(&mask32, header.masking_key, 4);
                    ws_apply_mask32_inline(close_buf, payload_length, mask32);
                }
                if (auto valid = WsFrameParser::validate_close_payload(
                        std::string_view(close_buf, payload_length));
                    !valid) {
                    if (m_delivered > 0) {
                        return true;
                    }
                    set_parse_error(std::move(valid.error()));
                    return true;
                }
            }

            char* payload_data = resolve_payload(
                read_iovecs.data(), read_iovecs.size(), header_bytes, payload_length);
            if (payload_data == nullptr) {
                set_parse_error(WsError(kWsConnectionError, "Ring buffer read window too fragmented"));
                return true;
            }
            if (header.mask && payload_length > 0) {
                uint32_t mask32 = 0;
                std::memcpy(&mask32, header.masking_key, 4);
                ws_apply_mask32_inline(payload_data, payload_length, mask32);
            }
            if (deliver_frame(header.opcode, header.fin, payload_data, payload_length, frame_length)) {
                return true;
            }
        }
    }

private:
    char* resolve_payload(const struct iovec* iovecs,
                          size_t iovec_count,
                          size_t header_bytes,
                          size_t payload_length) {
        if (payload_length == 0) {
            return m_scratch.data();
        }
        if (iovec_count == 1) {
            return static_cast<char*>(iovecs[0].iov_base) + header_bytes;
        }

        const size_t first_length = iovecs[0].iov_len;
        if (header_bytes + payload_length <= first_length) {
            return static_cast<char*>(iovecs[0].iov_base) + header_bytes;
        }
        if (header_bytes >= first_length) {
            return static_cast<char*>(iovecs[1].iov_base) + (header_bytes - first_length);
        }

        bool copied = false;
        m_scratch.resize_and_overwrite(
            payload_length, [&](char* buffer, size_t size) noexcept {
                copied = ws_read_iovec_bytes(
                    iovecs, iovec_count, header_bytes, buffer, payload_length);
                return size;
            });
        if (!copied) {
            return nullptr;
        }
        return m_scratch.data();
    }

    bool deliver_frame(WsOpcode opcode,
                       bool fin,
                       const char* data,
                       size_t length,
                       size_t frame_length) {
        WsFrameView view;
        view.opcode = opcode;
        view.fin = fin;
        view.payload = std::string_view(data, length);
        const bool keep_going = galay::utils::invoke_batch_visitor(m_visitor, view);
        m_ring_buffer->consume(frame_length);
        ++m_delivered;
        return !keep_going;
    }

    Visitor m_visitor;
    std::string m_scratch;
    size_t m_delivered = 0;
    std::shared_ptr<WsFragmentProgress> m_fragment_progress;
    WsStreamingFrameProgress m_streaming_frame{};
    bool m_discard_stream = false;
};

template<typename Visitor, RingBufferBackendStrategy Strategy>
WsFramesReadState(WsRingBufferOf<Strategy>&,
                  const WsReaderSetting&,
                  bool,
                  Visitor,
                  std::shared_ptr<WsFragmentProgress> = nullptr) -> WsFramesReadState<Visitor, Strategy>;

#ifdef GALAY_SSL_FEATURE_ENABLED
template<typename StateT>
class WsSslGatedReadAwaitable
    : public galay::kernel::TimeoutMethods<WsSslGatedReadAwaitable<StateT>> {
public:
    using result_type = typename StateT::ResultType;
    using InnerAwaitable =
        galay::ssl::SslStateMachineAwaitable<WsRingBufferSslReadMachine<StateT>>;
    static constexpr bool kSupportsPostSuspendTimeoutBind = true;

    WsSslGatedReadAwaitable(InnerAwaitable inner,
                            std::shared_ptr<WsSslIoGate> gate = nullptr) noexcept
        : m_inner(std::move(inner))
        , m_gate(std::move(gate)) {}

    WsSslGatedReadAwaitable(const WsSslGatedReadAwaitable&) = delete;
    WsSslGatedReadAwaitable& operator=(const WsSslGatedReadAwaitable&) = delete;
    WsSslGatedReadAwaitable(WsSslGatedReadAwaitable&&) noexcept = default;
    WsSslGatedReadAwaitable& operator=(WsSslGatedReadAwaitable&&) noexcept = default;

    ~WsSslGatedReadAwaitable() noexcept {
        if (m_state == GateState::kRegistered && !m_inner.m_completed) {
            auto* sched = m_inner.m_waker.get_scheduler();
            if (sched != nullptr && galay::kernel::detail::current_scheduler() == sched) {
                if (const uint8_t mask = m_inner.owned_io_slot_mask(); mask != 0) {
                    (void)galay::kernel::detail::remove_timed_out_io_registration(
                        sched, m_inner.io_registration_controller(), mask);
                }
            }
            m_inner.on_completed();
        }
        detach_from_gate();
    }

    bool await_ready() {
        return (m_gate == nullptr || !m_gate->writer_active) && m_inner.await_ready();
    }

    template<typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        if (m_gate == nullptr) {
            return m_inner.await_suspend(handle);
        }
        if (m_gate->writer_active) {
            m_deferred_waker = galay::kernel::Waker(handle);
            m_raw_handle = handle;
            m_deferred_suspend_fn = +[](WsSslGatedReadAwaitable* self, std::coroutine_handle<> h) {
                return self->m_inner.await_suspend(
                    std::coroutine_handle<Promise>::from_address(h.address()));
            };
            register_in_gate(GateState::kDeferred, true);
            return true;
        }
        if (!m_inner.await_suspend(handle)) {
            return false;
        }
        register_in_gate(GateState::kRegistered, false);
        return true;
    }

    result_type await_resume() {
        detach_from_gate();
        return m_inner.await_resume();
    }

    void bind_inline_timeout_timer(galay::kernel::InlineIoTimeoutTimer* t) noexcept { m_inner.bind_inline_timeout_timer(t); }
    void bind_timeout_timer(galay::kernel::TimeoutTimer* t) noexcept { m_inner.bind_timeout_timer(t); }
    void cancel_bound_timeout_timer() noexcept { m_inner.cancel_bound_timeout_timer(); }
    galay::kernel::IOController* io_registration_controller() const noexcept { return m_inner.io_registration_controller(); }

    uint8_t owned_io_slot_mask() const noexcept {
        return (m_state == GateState::kPreempted || m_state == GateState::kDeferred)
            ? 0
            : m_inner.owned_io_slot_mask();
    }

    bool owns_io_registration() const noexcept {
        return (m_state == GateState::kPreempted || m_state == GateState::kDeferred)
            ? !m_inner.m_completed
            : (m_inner.m_registered != 0 && !m_inner.m_completed);
    }

    void mark_timeout() {
        const bool was_deferred = (m_state == GateState::kDeferred);
        detach_from_gate();
        if (was_deferred) {
            m_inner.m_error = galay::kernel::IOError(galay::kernel::kTimeout, 0);
        } else {
            m_inner.mark_timeout();
        }
    }

    void on_completed() {
        detach_from_gate();
        m_inner.on_completed();
    }

private:
    enum class GateState : uint8_t { kDetached, kRegistered, kPreempted, kDeferred };

    void register_in_gate(GateState st, bool deferred) noexcept {
        m_state = st;
        m_gate->reader_ctx = this;
        m_gate->reader_seq = &m_inner;
        m_gate->on_preempted = +[](void* ctx) noexcept {
            static_cast<WsSslGatedReadAwaitable*>(ctx)->m_state = GateState::kPreempted;
        };
        m_gate->resume_reader = +[](void* ctx) noexcept {
            static_cast<WsSslGatedReadAwaitable*>(ctx)->resume_after_writer();
        };
        m_gate->reader_deferred = deferred;
        m_gate->reader_preempted = false;
    }

    void complete_and_wake(galay::kernel::Waker& waker,
                           std::optional<galay::kernel::IOError> err = std::nullopt) noexcept {
        auto w = std::move(waker);
        detach_from_gate();
        if (err.has_value()) {
            m_inner.m_error = std::move(*err);
        }
        m_inner.on_completed();
        w.wake_up();
    }

    void resume_after_writer() noexcept {
        const auto valid_on_owner = [this](galay::kernel::Scheduler* sched) noexcept {
            return sched != nullptr && galay::kernel::detail::current_scheduler() == sched &&
                   m_inner.m_controller != nullptr &&
                   m_inner.m_controller->m_handle != ::GHandle::invalid();
        };

        if (m_state == GateState::kDeferred) {
            if (!valid_on_owner(m_deferred_waker.get_scheduler()) || m_deferred_suspend_fn == nullptr) {
                complete_and_wake(m_deferred_waker, galay::kernel::IOError(galay::kernel::kClosed, 0));
                return;
            }
            if (!m_deferred_suspend_fn(this, m_raw_handle)) {
                complete_and_wake(m_deferred_waker);
                return;
            }
            m_deferred_waker.reset();
            m_state = GateState::kRegistered;
            return;
        }
        if (m_state != GateState::kPreempted) {
            return;
        }
        auto* sched = m_inner.m_waker.get_scheduler();
        if (!valid_on_owner(sched)) {
            complete_and_wake(m_inner.m_waker, galay::kernel::IOError(galay::kernel::kClosed, 0));
            return;
        }
        m_inner.pop_front();
        if (!m_inner.claim_requested_domain()) {
            complete_and_wake(m_inner.m_waker, galay::kernel::IOError(galay::kernel::kNotReady, 0));
            return;
        }
#ifdef USE_IOURING
        const auto progress = m_inner.prepare_for_submit();
#else
        const auto progress = m_inner.prepare_for_submit(m_inner.m_controller->m_handle);
#endif
        if (progress == galay::kernel::SequenceProgress::kCompleted) {
            complete_and_wake(m_inner.m_waker);
            return;
        }
        (void)galay::kernel::detail::sync_sequence_interest_mask(m_inner.m_controller);
        m_inner.m_in_await_suspend = true;
        const int rc = galay::kernel::detail::register_io_scheduler_event(
            sched, ::SEQUENCE, m_inner.m_controller);
        m_inner.m_in_await_suspend = false;
        if (rc == 1) {
            complete_and_wake(m_inner.m_waker);
        } else if (rc < 0) {
            complete_and_wake(
                m_inner.m_waker,
                galay::kernel::IOError(galay::kernel::kNotReady,
                                       galay::kernel::detail::normalize_awaitable_errno(rc)));
        } else {
            m_state = GateState::kRegistered;
        }
    }

    void detach_from_gate() noexcept {
        if (m_gate != nullptr) {
            m_gate->detach_reader(this);
        }
        m_state = GateState::kDetached;
    }

    InnerAwaitable m_inner;
    std::shared_ptr<WsSslIoGate> m_gate;
    galay::kernel::Waker m_deferred_waker;
    std::coroutine_handle<> m_raw_handle{};
    bool (*m_deferred_suspend_fn)(WsSslGatedReadAwaitable*, std::coroutine_handle<>) = nullptr;
    GateState m_state = GateState::kDetached;
};
#endif

template<typename SocketType, typename StateT>
auto build_read_operation(SocketType& socket,
                          StateT state,
                          std::shared_ptr<WsSslIoGate> ssl_io_gate = nullptr) {
    using ResultType = typename StateT::ResultType;
    if constexpr (is_ssl_socket_v<SocketType>) {
#ifdef GALAY_SSL_FEATURE_ENABLED
        auto inner = galay::ssl::SslAwaitableBuilder<ResultType>::from_state_machine(
                         socket.controller(),
                         &socket,
                         WsRingBufferSslReadMachine<StateT>(std::move(state)))
                         .build();
        return WsSslGatedReadAwaitable<StateT>(std::move(inner), std::move(ssl_io_gate));
#else
        static_assert(!sizeof(SocketType), "SSL support is disabled");
#endif
    } else {
        (void)ssl_io_gate;
        return galay::kernel::AwaitableBuilder<ResultType>::from_state_machine(
                   socket.controller(),
                   WsRingBufferTcpReadMachine<StateT>(std::move(state)))
            .build();
    }
}

} // namespace detail

/**
 * @brief WebSocket 读取器模板类
 * @tparam SocketType Socket 类型（AsyncTcpSocket 或 SslSocket）
 * @details 从 Socket 异步读取 WebSocket 帧和消息，
 *          支持快速路径优化、UTF-8 校验、掩码解掩和分片消息重组。
 */
template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class WsReaderImpl {
public:
    using RingBufferType = WsRingBufferOf<Strategy>;

    struct OperationCounters {
        size_t frame_awaitables_started = 0;    ///< 帧读取操作启动次数
        size_t message_awaitables_started = 0;  ///< 消息读取操作启动次数
    };

    /**
     * @brief 构造函数
     * @param ring_buffer 环形缓冲区引用
     * @param setting 读取器配置
     * @param socket Socket 引用
     * @param is_server 是否为服务器端
     */
    WsReaderImpl(RingBufferType& ring_buffer,
                 const WsReaderSetting& setting,
                 SocketType& socket,
                 bool is_server = true,
                 std::shared_ptr<detail::WsFragmentProgress> fragment_progress = nullptr,
                 std::shared_ptr<detail::WsSslIoGate> ssl_io_gate = nullptr)
        : m_ring_buffer(&ring_buffer)
        , m_setting(setting)
        , m_socket(&socket)
        , m_is_server(is_server)
        , m_fragment_progress(std::move(fragment_progress))
        , m_ssl_io_gate(std::move(ssl_io_gate)) {}

private:
    WsReaderImpl(const WsReaderImpl&) = delete;
    WsReaderImpl& operator=(const WsReaderImpl&) = delete;
public:
    WsReaderImpl(WsReaderImpl&&) noexcept = default;
    WsReaderImpl& operator=(WsReaderImpl&&) noexcept = default;

    /**
     * @brief 异步读取一个 WebSocket 帧
     * @param frame 待填充的帧对象
     * @return 可 co_await 的异步操作
     */
    auto get_frame(WsFrame& frame) {
        ++m_operation_counters.frame_awaitables_started;
        return detail::build_read_operation(
            *m_socket,
            detail::WsFrameReadState<Strategy>(
                *m_ring_buffer, m_setting, frame, m_is_server, ensure_fragment_progress()),
            m_ssl_io_gate);
    }

    /**
     * @brief 异步读取一个完整的 WebSocket 消息（自动重组分片）
     * @param message 输出消息内容
     * @param opcode 输出消息操作码
     * @return 可 co_await 的异步操作
     */
    auto get_message(std::string& message, WsOpcode& opcode) {
        ++m_operation_counters.message_awaitables_started;
        return detail::build_read_operation(
            *m_socket,
            detail::WsMessageReadState<Strategy>(
                *m_ring_buffer,
                m_setting,
                message,
                opcode,
                m_is_server,
                message_fast_path_enabled(),
                ensure_fragment_progress()),
            m_ssl_io_gate);
    }

    /**
     * @brief 异步读取完整数据消息或单个交错控制帧（保持分片状态不丢失）
     */
    auto get_message_or_control(std::string& message,
                                WsOpcode& opcode,
                                std::string& control_message,
                                WsOpcode& control_opcode,
                                bool& is_control_frame_out) {
        ++m_operation_counters.message_awaitables_started;
        return detail::build_read_operation(
            *m_socket,
            detail::WsMessageReadState<Strategy>(
                *m_ring_buffer,
                m_setting,
                message,
                opcode,
                m_is_server,
                message_fast_path_enabled(),
                ensure_fragment_progress(),
                &control_message,
                &control_opcode,
                &is_control_frame_out),
            m_ssl_io_gate);
    }

    /**
     * @brief 批量零拷贝读取当前 RingBuffer 内所有完整帧
     * @param visitor 帧回调，签名 void(const WsFrameView&) 或 bool(const WsFrameView&)；
     *                返回 false 时在消费完当前帧后提前结束本轮同步循环，剩余字节留在缓冲区
     * @return 可 co_await 的异步操作，结果为本轮交付的帧数或错误，支持 .timeout(...)
     * @note 视图仅在回调执行期间有效。WsRingBuffer 是 mmap 双映射后端，回绕不影响连续性，
     *       常态路径全部零拷贝；仅当帧大于缓冲容量（分多次读入 scratch）或 mmap 降级为
     *       vector 且帧横跨边界时发生一次拷贝。本接口不做 UTF-8 校验与分片重组。
     */
    template<typename Visitor>
    auto get_frames(Visitor&& visitor) {
        ++m_operation_counters.frame_awaitables_started;
        return detail::build_read_operation(
            *m_socket,
            detail::WsFramesReadState<std::decay_t<Visitor>, Strategy>(
                *m_ring_buffer,
                m_setting,
                m_is_server,
                std::forward<Visitor>(visitor),
                ensure_fragment_progress()),
            m_ssl_io_gate);
    }

    void reset_fragment_progress() noexcept {
        if (m_fragment_progress != nullptr) {
            m_fragment_progress->reset();
        }
    }

private:
    static constexpr bool message_fast_path_enabled() noexcept {
        return true;
    }

    const std::shared_ptr<detail::WsFragmentProgress>& ensure_fragment_progress() {
        if (m_fragment_progress == nullptr) {
            m_fragment_progress = std::make_shared<detail::WsFragmentProgress>();
        }
        return m_fragment_progress;
    }

    RingBufferType* m_ring_buffer;
    WsReaderSetting m_setting;
    SocketType* m_socket;
    bool m_is_server;
    OperationCounters m_operation_counters;
    std::shared_ptr<detail::WsFragmentProgress> m_fragment_progress;
    std::shared_ptr<detail::WsSslIoGate> m_ssl_io_gate;
};

template<typename SocketType, RingBufferBackendStrategy Strategy>
WsReaderImpl(WsRingBufferOf<Strategy>&,
             const WsReaderSetting&,
             SocketType&,
             bool = true,
             std::shared_ptr<detail::WsFragmentProgress> = nullptr,
             std::shared_ptr<detail::WsSslIoGate> = nullptr)
    -> WsReaderImpl<SocketType, Strategy>;

using WsReader = WsReaderImpl<galay::async::AsyncTcpSocket>;

} // namespace galay::websocket

#ifdef GALAY_SSL_FEATURE_ENABLED
namespace galay::websocket {
using WssReader = WsReaderImpl<galay::ssl::SslSocket>;
} // namespace galay::websocket
#endif

#endif // GALAY_WS_READER_H
