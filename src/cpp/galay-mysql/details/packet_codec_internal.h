#ifndef GALAY_MYSQL_DETAILS_PACKET_CODEC_INTERNAL_H
#define GALAY_MYSQL_DETAILS_PACKET_CODEC_INTERNAL_H

#include "../base/mysql_error.h"
#include "../protoc/mysql_protocol.h"
#include "../../galay-utils/buffer/ring_buffer.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <sys/uio.h>

namespace galay::mysql::protocol::detail
{

inline void append_packet_header_bytes(std::string& out, uint32_t payload_len, uint8_t sequence_id)
{
    out.push_back(static_cast<char>(payload_len & 0xFF));
    out.push_back(static_cast<char>((payload_len >> 8) & 0xFF));
    out.push_back(static_cast<char>((payload_len >> 16) & 0xFF));
    out.push_back(static_cast<char>(sequence_id));
}

inline size_t estimate_simple_command_wire_bytes(size_t payload_size) noexcept
{
    if (payload_size == std::numeric_limits<size_t>::max()) {
        return 0;
    }
    const size_t total_len = 1U + payload_size;
    const size_t full_chunks = total_len / MYSQL_MAX_PACKET_SIZE;
    const size_t total_headers = (full_chunks + 1U) * MYSQL_PACKET_HEADER_SIZE;
    if (total_len > std::numeric_limits<size_t>::max() - total_headers) {
        return 0;
    }
    return total_headers + total_len;
}

inline bool append_simple_command_bytes(std::string& out,
                                        CommandType cmd,
                                        std::string_view payload,
                                        uint8_t sequence_id,
                                        size_t max_packet_size)
{
    if (max_packet_size < 1U || payload.size() > max_packet_size - 1U) {
        return false;
    }
    const size_t wire_bytes = estimate_simple_command_wire_bytes(payload.size());
    if (wire_bytes == 0 || out.size() > std::numeric_limits<size_t>::max() - wire_bytes) {
        return false;
    }
    if (out.capacity() < out.size() + wire_bytes) {
        out.reserve(out.size() + wire_bytes);
    }

    const size_t total_len = 1U + payload.size();
    if (total_len < MYSQL_MAX_PACKET_SIZE) {
        append_packet_header_bytes(out, static_cast<uint32_t>(total_len), sequence_id);
        out.push_back(static_cast<char>(cmd));
        if (!payload.empty()) {
            out.append(payload.data(), payload.size());
        }
        return true;
    }

    const size_t full_chunks = total_len / MYSQL_MAX_PACKET_SIZE;
    const size_t rem = total_len % MYSQL_MAX_PACKET_SIZE;
    uint8_t seq = sequence_id;

    append_packet_header_bytes(out, MYSQL_MAX_PACKET_SIZE, seq++);
    out.push_back(static_cast<char>(cmd));
    const size_t first_chunk = MYSQL_MAX_PACKET_SIZE - 1U;
    out.append(payload.data(), first_chunk);
    size_t offset = first_chunk;

    for (size_t c = 1; c < full_chunks; ++c) {
        append_packet_header_bytes(out, MYSQL_MAX_PACKET_SIZE, seq++);
        out.append(payload.data() + offset, MYSQL_MAX_PACKET_SIZE);
        offset += MYSQL_MAX_PACKET_SIZE;
    }

    append_packet_header_bytes(out, static_cast<uint32_t>(rem), seq);
    if (rem > 0) {
        out.append(payload.data() + offset, rem);
    }
    return true;
}

} // namespace galay::mysql::protocol::detail

namespace galay::mysql::detail
{

template <typename RingBufferT>
inline std::expected<std::optional<protocol::MysqlParser::PacketView>, MysqlError>
extract_next_packet_from_ring(RingBufferT& ring_buffer,
                              std::string& parse_scratch,
                              std::string& large_buf,
                              size_t& phys_rem,
                              uint8_t& large_seq,
                              bool& need_cont,
                              bool& in_large,
                              bool& ready,
                              size_t max_pkt_size,
                              size_t& consumed)
{
    if (ready) {
        consumed = 0;
        return std::optional<protocol::MysqlParser::PacketView>(
            protocol::MysqlParser::PacketView{large_buf.data(), large_buf.size(), large_seq});
    }

    while (true) {
        if (phys_rem > 0) {
            struct iovec read_iovecs[2];
            const size_t count = ring_buffer.get_read_iovecs(read_iovecs, 2);
            if (count == 0) {
                return std::optional<protocol::MysqlParser::PacketView>{};
            }
            size_t total_drained = 0;
            for (size_t i = 0; i < count && phys_rem > 0; ++i) {
                const size_t take = std::min(phys_rem, read_iovecs[i].iov_len);
                if (take > 0) {
                    if (large_buf.size() + take > large_buf.capacity()) {
                        const size_t doubled = large_buf.capacity() > (max_pkt_size / 2U)
                            ? max_pkt_size
                            : large_buf.capacity() * 2U;
                        const size_t target = std::min(
                            max_pkt_size,
                            std::max(doubled, large_buf.size() + take));
                        large_buf.reserve(target);
                    }
                    large_buf.append(static_cast<const char*>(read_iovecs[i].iov_base), take);
                    phys_rem -= take;
                    total_drained += take;
                }
            }
            if (total_drained > 0) {
                ring_buffer.consume(total_drained);
            }
            if (phys_rem > 0) {
                return std::optional<protocol::MysqlParser::PacketView>{};
            }
            if (!need_cont) {
                ready = true;
                consumed = 0;
                return std::optional<protocol::MysqlParser::PacketView>(
                    protocol::MysqlParser::PacketView{
                        large_buf.data(), large_buf.size(), large_seq});
            }
        }

        struct iovec read_iovecs[2];
        const size_t count = ring_buffer.get_read_iovecs(read_iovecs, 2);
        if (count == 0) {
            return std::optional<protocol::MysqlParser::PacketView>{};
        }
        const size_t first_len = read_iovecs[0].iov_len;
        const size_t second_len = count > 1 ? read_iovecs[1].iov_len : 0;
        const size_t total_readable = first_len + second_len;
        if (total_readable < protocol::MYSQL_PACKET_HEADER_SIZE) {
            return std::optional<protocol::MysqlParser::PacketView>{};
        }

        const char* first_ptr = static_cast<const char*>(read_iovecs[0].iov_base);
        uint32_t payload_len = 0;
        uint8_t sequence_id = 0;
        if (first_len >= protocol::MYSQL_PACKET_HEADER_SIZE) {
            payload_len = protocol::read_uint24(first_ptr);
            sequence_id = static_cast<uint8_t>(first_ptr[3]);
        } else {
            char hdr[protocol::MYSQL_PACKET_HEADER_SIZE];
            std::memcpy(hdr, first_ptr, first_len);
            std::memcpy(hdr + first_len,
                        read_iovecs[1].iov_base,
                        protocol::MYSQL_PACKET_HEADER_SIZE - first_len);
            payload_len = protocol::read_uint24(hdr);
            sequence_id = static_cast<uint8_t>(hdr[3]);
        }

        const size_t current_logical = in_large ? large_buf.size() : 0;
        if (static_cast<size_t>(payload_len) > max_pkt_size ||
            current_logical > max_pkt_size - static_cast<size_t>(payload_len)) {
            return std::unexpected(MysqlError(
                MysqlErrorType::kBufferOverflow,
                "MySQL packet exceeds configured max_packet_size"));
        }

        if (in_large && need_cont) {
            if (sequence_id != static_cast<uint8_t>(large_seq + 1U)) {
                return std::unexpected(MysqlError(
                    MysqlErrorType::kProtocol,
                    "Out-of-order MySQL multi-packet sequence id"));
            }
        }

        const size_t frame_len =
            protocol::MYSQL_PACKET_HEADER_SIZE + static_cast<size_t>(payload_len);

        // Zero-copy / scratch fast path for single packets fitting in RingBuffer
        if (!in_large &&
            payload_len < protocol::MYSQL_MAX_PACKET_SIZE &&
            frame_len <= ring_buffer.capacity()) {
            if (total_readable < frame_len) {
                return std::optional<protocol::MysqlParser::PacketView>{};
            }
            consumed = frame_len;
            if (first_len >= frame_len) {
                return std::optional<protocol::MysqlParser::PacketView>(
                    protocol::MysqlParser::PacketView{
                        first_ptr + protocol::MYSQL_PACKET_HEADER_SIZE,
                        static_cast<size_t>(payload_len),
                        sequence_id});
            }
            if (first_len < protocol::MYSQL_PACKET_HEADER_SIZE) {
                const size_t second_offset = protocol::MYSQL_PACKET_HEADER_SIZE - first_len;
                return std::optional<protocol::MysqlParser::PacketView>(
                    protocol::MysqlParser::PacketView{
                        static_cast<const char*>(read_iovecs[1].iov_base) + second_offset,
                        static_cast<size_t>(payload_len),
                        sequence_id});
            }

            parse_scratch.clear();
            parse_scratch.reserve(payload_len);
            const size_t first_payload_bytes = first_len - protocol::MYSQL_PACKET_HEADER_SIZE;
            if (first_payload_bytes > 0) {
                parse_scratch.append(first_ptr + protocol::MYSQL_PACKET_HEADER_SIZE, first_payload_bytes);
            }
            parse_scratch.append(static_cast<const char*>(read_iovecs[1].iov_base),
                                 static_cast<size_t>(payload_len) - first_payload_bytes);
            return std::optional<protocol::MysqlParser::PacketView>(
                protocol::MysqlParser::PacketView{
                    parse_scratch.data(), static_cast<size_t>(payload_len), sequence_id});
        }

        // Spillover (> RingBuffer capacity) or 0xFFFFFF multi-packet reassembly path
        ring_buffer.consume(protocol::MYSQL_PACKET_HEADER_SIZE);
        if (!in_large) {
            in_large = true;
            large_buf.clear();
            const size_t initial_reserve = std::min<size_t>(payload_len, 1ULL << 20);
            if (large_buf.capacity() < initial_reserve) {
                large_buf.reserve(initial_reserve);
            }
        }
        large_seq = sequence_id;
        phys_rem = static_cast<size_t>(payload_len);
        need_cont = (payload_len == protocol::MYSQL_MAX_PACKET_SIZE);
        if (phys_rem == 0 && !need_cont) {
            ready = true;
            consumed = 0;
            return std::optional<protocol::MysqlParser::PacketView>(
                protocol::MysqlParser::PacketView{
                    large_buf.data(), large_buf.size(), large_seq});
        }
    }
}

} // namespace galay::mysql::detail

#endif // GALAY_MYSQL_DETAILS_PACKET_CODEC_INTERNAL_H
