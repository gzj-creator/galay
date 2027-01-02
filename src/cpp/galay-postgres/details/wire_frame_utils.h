#ifndef GALAY_POSTGRES_DETAILS_WIRE_FRAME_UTILS_H
#define GALAY_POSTGRES_DETAILS_WIRE_FRAME_UTILS_H

#include "../base/postgres_error.h"
#include "../protoc/builder.h"
#include "../protoc/postgres_protocol.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <sys/uio.h>
#include <utility>

namespace galay::postgres::details::wire
{

inline constexpr size_t kMaxRetainedScratchBytes = 1024 * 1024;

[[nodiscard]] inline PostgresError make_protocol_error(std::string_view message)
{
    try {
        return PostgresError(PostgresErrorType::kProtocol, std::string(message));
    } catch (...) {
        return PostgresError(PostgresErrorType::kProtocol);
    }
}

[[nodiscard]] inline PostgresError make_server_error(
    protocol::ErrorFields fields,
    PostgresErrorType type = PostgresErrorType::kServer)
{
    try {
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
    } catch (...) {
        return PostgresError(type);
    }
}

template <typename RingBufT>
void consume_wire_message(RingBufT& ring_buffer,
                          std::string& parse_scratch,
                          std::string& large_frame_buf,
                          size_t& large_frame_expected,
                          const protocol::MessageView& message) noexcept
{
    if (message.consumed != 0) {
        if (ring_buffer.readable() >= message.consumed) {
            ring_buffer.consume(message.consumed);
        }
        if (!parse_scratch.empty()) {
            parse_scratch.clear();
            if (parse_scratch.capacity() > kMaxRetainedScratchBytes) {
                std::string().swap(parse_scratch);
            }
        }
    } else if (large_frame_expected != 0) {
        large_frame_buf.clear();
        large_frame_expected = 0;
        if (large_frame_buf.capacity() > kMaxRetainedScratchBytes) {
            std::string().swap(large_frame_buf);
        }
    }
}

template <typename RingBufT>
[[nodiscard]] std::expected<std::optional<protocol::MessageView>, PostgresError>
peek_wire_message(RingBufT& ring_buffer,
                  const protocol::PostgresParser& parser,
                  size_t max_packet_size,
                  std::string& parse_scratch,
                  std::string& large_frame_buf,
                  size_t& large_frame_expected) noexcept
{
    try {
        auto drain_ring_into_large_frame = [&]() {
            if (large_frame_expected == 0 ||
                large_frame_buf.size() >= large_frame_expected) {
                return;
            }
            std::array<struct iovec, 2> iovecs{};
            const size_t count = ring_buffer.get_read_iovecs(iovecs);
            if (count == 0) {
                return;
            }
            size_t remaining = large_frame_expected - large_frame_buf.size();
            size_t avail_to_take = 0;
            for (size_t i = 0; i < count && avail_to_take < remaining; ++i) {
                avail_to_take += std::min(iovecs[i].iov_len, remaining - avail_to_take);
            }
            if (avail_to_take > 0) {
                const size_t needed = large_frame_buf.size() + avail_to_take;
                if (needed > large_frame_buf.capacity()) {
                    const size_t doubled = large_frame_buf.capacity() > (large_frame_expected / 2)
                        ? large_frame_expected
                        : std::max<size_t>(kMaxRetainedScratchBytes, large_frame_buf.capacity() * 2);
                    large_frame_buf.reserve(
                        std::min(large_frame_expected, std::max(needed, doubled)));
                }
            }
            size_t consumed = 0;
            for (size_t i = 0; i < count && remaining > 0; ++i) {
                const size_t take = std::min(iovecs[i].iov_len, remaining);
                large_frame_buf.append(static_cast<const char*>(iovecs[i].iov_base), take);
                consumed += take;
                remaining -= take;
            }
            if (consumed > 0) {
                ring_buffer.consume(consumed);
            }
        };

        if (large_frame_expected != 0) {
            drain_ring_into_large_frame();
            if (large_frame_buf.size() < large_frame_expected) {
                return std::optional<protocol::MessageView>{};
            }
            const uint32_t payload_len = static_cast<uint32_t>(
                large_frame_expected - protocol::kMessageHeaderSize);
            return std::optional<protocol::MessageView>(protocol::MessageView{
                .payload = large_frame_buf.data() + protocol::kMessageHeaderSize,
                .consumed = 0,
                .payload_len = payload_len,
                .type = large_frame_buf[0],
            });
        }

        std::array<struct iovec, 2> iovecs{};
        const size_t count = ring_buffer.get_read_iovecs(iovecs);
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
            header = parser.parse_header(first_ptr, first_len);
        } else {
            char hdr_buf[protocol::kMessageHeaderSize];
            std::memcpy(hdr_buf, first_ptr, first_len);
            std::memcpy(hdr_buf + first_len,
                        iovecs[1].iov_base,
                        protocol::kMessageHeaderSize - first_len);
            header = parser.parse_header(hdr_buf, sizeof(hdr_buf));
        }
        if (!header) {
            return std::unexpected(make_protocol_error("Malformed PostgreSQL message frame"));
        }

        const uint32_t payload_len =
            header->length - static_cast<uint32_t>(protocol::kLengthFieldSize);
        if (static_cast<size_t>(payload_len) > max_packet_size) {
            return std::unexpected(PostgresError(
                PostgresErrorType::kBufferOverflow,
                "PostgreSQL message payload exceeds max_packet_size"));
        }

        const size_t total_length = 1 + static_cast<size_t>(header->length);
        if (total_length > ring_buffer.capacity()) {
            large_frame_expected = total_length;
            large_frame_buf.clear();
            large_frame_buf.reserve(std::min<size_t>(total_length, kMaxRetainedScratchBytes));
            drain_ring_into_large_frame();
            if (large_frame_buf.size() < total_length) {
                return std::optional<protocol::MessageView>{};
            }
            return std::optional<protocol::MessageView>(protocol::MessageView{
                .payload = large_frame_buf.data() + protocol::kMessageHeaderSize,
                .consumed = 0,
                .payload_len = payload_len,
                .type = large_frame_buf[0],
            });
        }

        if (total_readable < total_length) {
            return std::optional<protocol::MessageView>{};
        }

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
        parse_scratch.clear();
        parse_scratch.reserve(payload_len);
        if (first_payload_bytes > 0) {
            parse_scratch.append(first_ptr + protocol::kMessageHeaderSize, first_payload_bytes);
        }
        parse_scratch.append(static_cast<const char*>(iovecs[1].iov_base),
                             static_cast<size_t>(payload_len) - first_payload_bytes);
        return std::optional<protocol::MessageView>(protocol::MessageView{
            .payload = parse_scratch.data(),
            .consumed = total_length,
            .payload_len = payload_len,
            .type = header->type,
        });
    } catch (...) {
        large_frame_buf.clear();
        large_frame_expected = 0;
        return std::unexpected(PostgresError(PostgresErrorType::kBufferOverflow));
    }
}

[[nodiscard]] inline bool ascii_starts_with_ci(
    std::string_view text,
    std::string_view prefix) noexcept
{
    if (text.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        const unsigned char lhs = static_cast<unsigned char>(text[i]);
        const unsigned char rhs = static_cast<unsigned char>(prefix[i]);
        if (std::tolower(lhs) != std::tolower(rhs)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool sql_may_invalidate_prepared_statements(
    std::string_view sql) noexcept
{
    size_t pos = 0;
    while (pos < sql.size()) {
        while (pos < sql.size() &&
               (std::isspace(static_cast<unsigned char>(sql[pos])) != 0 || sql[pos] == ';')) {
            ++pos;
        }
        if (pos >= sql.size()) {
            break;
        }
        const std::string_view tail = sql.substr(pos);
        if (ascii_starts_with_ci(tail, "DEALLOCATE") ||
            ascii_starts_with_ci(tail, "DISCARD") ||
            ascii_starts_with_ci(tail, "PREPARE")) {
            const size_t kw_len = ascii_starts_with_ci(tail, "DEALLOCATE") ? 10 : 7;
            if (tail.size() == kw_len ||
                std::isspace(static_cast<unsigned char>(tail[kw_len])) != 0 ||
                tail[kw_len] == ';') {
                return true;
            }
        }
        const size_t semi = sql.find(';', pos);
        if (semi == std::string_view::npos) {
            break;
        }
        pos = semi + 1;
    }
    return false;
}

struct ValidatedBatchCommand
{
    protocol::PostgresCommandKind effective_kind = protocol::PostgresCommandKind::Raw;
    bool invalidates_prepared_cache = false;
};

[[nodiscard]] inline std::optional<ValidatedBatchCommand>
validate_batch_command_view(const protocol::PostgresCommandView& command,
                            size_t max_packet) noexcept
{
    if (command.encoded.size() < protocol::kMessageHeaderSize ||
        command.encoded.size() - protocol::kMessageHeaderSize > max_packet) {
        return std::nullopt;
    }

    const uint32_t length = protocol::read_int32(command.encoded.data() + 1);
    if (length < protocol::kLengthFieldSize ||
        length > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
        return std::nullopt;
    }
    if (1 + static_cast<size_t>(length) != command.encoded.size()) {
        return std::nullopt;
    }

    const std::string_view payload(
        command.encoded.data() + protocol::kMessageHeaderSize,
        command.encoded.size() - protocol::kMessageHeaderSize);

    ValidatedBatchCommand out{};
    switch (command.encoded[0]) {
    case protocol::kMsgQuery: {
        if (payload.empty() || payload.back() != '\0' ||
            std::memchr(payload.data(), '\0', payload.size() - 1) != nullptr) {
            return std::nullopt;
        }
        out.effective_kind = protocol::PostgresCommandKind::Query;
        out.invalidates_prepared_cache =
            sql_may_invalidate_prepared_statements(payload.substr(0, payload.size() - 1));
        break;
    }
    case protocol::kMsgParse: {
        const void* nul1 = std::memchr(payload.data(), '\0', payload.size());
        if (nul1 == nullptr) {
            return std::nullopt;
        }
        const size_t after1 =
            static_cast<size_t>(static_cast<const char*>(nul1) - payload.data()) + 1;
        const void* nul2 = std::memchr(payload.data() + after1, '\0', payload.size() - after1);
        if (nul2 == nullptr) {
            return std::nullopt;
        }
        const size_t after2 =
            static_cast<size_t>(static_cast<const char*>(nul2) - payload.data()) + 1;
        const size_t rem = payload.size() - after2;
        if (rem < 2) {
            return std::nullopt;
        }
        const uint16_t raw_count = protocol::read_int16(payload.data() + after2);
        if (raw_count > static_cast<uint16_t>(std::numeric_limits<int16_t>::max()) ||
            rem != 2 + static_cast<size_t>(raw_count) * 4) {
            return std::nullopt;
        }
        out.effective_kind = protocol::PostgresCommandKind::Parse;
        out.invalidates_prepared_cache = true;
        break;
    }
    case protocol::kMsgBind: {
        if (payload.size() < 8) {
            return std::nullopt;
        }
        const void* nul1 = std::memchr(payload.data(), '\0', payload.size());
        if (nul1 == nullptr) {
            return std::nullopt;
        }
        const size_t after1 =
            static_cast<size_t>(static_cast<const char*>(nul1) - payload.data()) + 1;
        const void* nul2 = std::memchr(payload.data() + after1, '\0', payload.size() - after1);
        if (nul2 == nullptr) {
            return std::nullopt;
        }
        const size_t after2 =
            static_cast<size_t>(static_cast<const char*>(nul2) - payload.data()) + 1;
        if (payload.size() - after2 < 6) {
            return std::nullopt;
        }
        out.effective_kind = protocol::PostgresCommandKind::Bind;
        break;
    }
    case protocol::kMsgDescribe: {
        if (payload.size() < 2 ||
            (payload[0] != 'S' && payload[0] != 'P') ||
            payload.back() != '\0' ||
            std::memchr(payload.data() + 1, '\0', payload.size() - 2) != nullptr) {
            return std::nullopt;
        }
        out.effective_kind = protocol::PostgresCommandKind::Describe;
        break;
    }
    case protocol::kMsgExecute: {
        if (payload.size() < 5 ||
            payload[payload.size() - 5] != '\0' ||
            std::memchr(payload.data(), '\0', payload.size() - 5) != nullptr) {
            return std::nullopt;
        }
        const uint32_t max_rows = protocol::read_int32(payload.data() + (payload.size() - 4));
        if (max_rows > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
            return std::nullopt;
        }
        out.effective_kind = protocol::PostgresCommandKind::Execute;
        break;
    }
    case protocol::kMsgSync: {
        if (!payload.empty()) {
            return std::nullopt;
        }
        out.effective_kind = protocol::PostgresCommandKind::Sync;
        break;
    }
    case protocol::kMsgClose: {
        if (payload.size() < 2 ||
            (payload[0] != 'S' && payload[0] != 'P') ||
            payload.back() != '\0' ||
            std::memchr(payload.data() + 1, '\0', payload.size() - 2) != nullptr) {
            return std::nullopt;
        }
        out.effective_kind = protocol::PostgresCommandKind::Close;
        out.invalidates_prepared_cache = (payload[0] == 'S');
        break;
    }
    default:
        return std::nullopt;
    }

    if (command.kind != protocol::PostgresCommandKind::Raw &&
        command.kind != out.effective_kind) {
        return std::nullopt;
    }
    return out;
}

} // namespace galay::postgres::details::wire

#endif // GALAY_POSTGRES_DETAILS_WIRE_FRAME_UTILS_H