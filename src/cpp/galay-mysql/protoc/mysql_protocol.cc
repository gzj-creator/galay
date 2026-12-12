#include "mysql_protocol.h"

#if defined(__APPLE__) && defined(__MACH__)
#include <galay/thirdparty/fast_float/include/fast_float/fast_float.h>
#endif

#include <algorithm>
#include <charconv>
#include <concepts>
#include <cstdio>
#include <cstring>
#include <limits>

namespace galay::mysql::protocol
{

// ======================== 辅助函数实现 ========================

uint16_t read_uint16(const char* data)
{
    return static_cast<uint8_t>(data[0]) |
           (static_cast<uint16_t>(static_cast<uint8_t>(data[1])) << 8);
}

uint32_t read_uint24(const char* data)
{
    return static_cast<uint8_t>(data[0]) |
           (static_cast<uint32_t>(static_cast<uint8_t>(data[1])) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(data[2])) << 16);
}

uint32_t read_uint32(const char* data)
{
    return static_cast<uint8_t>(data[0]) |
           (static_cast<uint32_t>(static_cast<uint8_t>(data[1])) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(data[2])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(data[3])) << 24);
}

uint64_t read_uint64(const char* data)
{
    uint64_t lo = read_uint32(data);
    uint64_t hi = read_uint32(data + 4);
    return lo | (hi << 32);
}

void write_uint16(std::string& buf, uint16_t val)
{
    buf.push_back(static_cast<char>(val & 0xFF));
    buf.push_back(static_cast<char>((val >> 8) & 0xFF));
}

void write_uint24(std::string& buf, uint32_t val)
{
    buf.push_back(static_cast<char>(val & 0xFF));
    buf.push_back(static_cast<char>((val >> 8) & 0xFF));
    buf.push_back(static_cast<char>((val >> 16) & 0xFF));
}

void write_uint32(std::string& buf, uint32_t val)
{
    buf.push_back(static_cast<char>(val & 0xFF));
    buf.push_back(static_cast<char>((val >> 8) & 0xFF));
    buf.push_back(static_cast<char>((val >> 16) & 0xFF));
    buf.push_back(static_cast<char>((val >> 24) & 0xFF));
}

void write_uint64(std::string& buf, uint64_t val)
{
    write_uint32(buf, static_cast<uint32_t>(val & 0xFFFFFFFF));
    write_uint32(buf, static_cast<uint32_t>((val >> 32) & 0xFFFFFFFF));
}

void write_len_enc_int(std::string& buf, uint64_t val)
{
    if (val < 251) {
        buf.push_back(static_cast<char>(val));
    } else if (val < 0x10000) {
        buf.push_back(static_cast<char>(0xFC));
        write_uint16(buf, static_cast<uint16_t>(val));
    } else if (val < 0x1000000) {
        buf.push_back(static_cast<char>(0xFD));
        write_uint24(buf, static_cast<uint32_t>(val));
    } else {
        buf.push_back(static_cast<char>(0xFE));
        write_uint64(buf, val);
    }
}

void write_len_enc_string(std::string& buf, std::string_view str)
{
    write_len_enc_int(buf, str.size());
    buf.append(str.data(), str.size());
}

std::string wrap_mysql_payload(std::string_view payload,
                               uint8_t sequence_id,
                               size_t max_packet_size)
{
    if (payload.size() > max_packet_size) {
        return {};
    }

    const size_t full_chunks = payload.size() / MYSQL_MAX_PACKET_SIZE;
    const size_t rem = payload.size() % MYSQL_MAX_PACKET_SIZE;
    const size_t total_headers = (full_chunks + 1) * MYSQL_PACKET_HEADER_SIZE;
    if (payload.size() > std::numeric_limits<size_t>::max() - total_headers) {
        return {};
    }

    std::string packet;
    packet.reserve(total_headers + payload.size());
    size_t offset = 0;
    uint8_t seq = sequence_id;
    for (size_t c = 0; c < full_chunks; ++c) {
        write_uint24(packet, MYSQL_MAX_PACKET_SIZE);
        packet.push_back(static_cast<char>(seq++));
        packet.append(payload.data() + offset, MYSQL_MAX_PACKET_SIZE);
        offset += MYSQL_MAX_PACKET_SIZE;
    }
    write_uint24(packet, static_cast<uint32_t>(rem));
    packet.push_back(static_cast<char>(seq));
    if (rem > 0) {
        packet.append(payload.data() + offset, rem);
    }
    return packet;
}

std::expected<uint64_t, ParseError> read_len_enc_int(const char* data, size_t len, size_t& consumed)
{
    if (len < 1) return std::unexpected(ParseError::kIncomplete);

    uint8_t first = static_cast<uint8_t>(data[0]);
    if (first < 0xFB) {
        consumed = 1;
        return first;
    } else if (first == 0xFB) {
        return std::unexpected(ParseError::kInvalidFormat);
    } else if (first == 0xFC) {
        if (len < 3) return std::unexpected(ParseError::kIncomplete);
        consumed = 3;
        return read_uint16(data + 1);
    } else if (first == 0xFD) {
        if (len < 4) return std::unexpected(ParseError::kIncomplete);
        consumed = 4;
        return read_uint24(data + 1);
    } else if (first == 0xFE) {
        if (len < 9) return std::unexpected(ParseError::kIncomplete);
        consumed = 9;
        return read_uint64(data + 1);
    }
    return std::unexpected(ParseError::kInvalidFormat);
}

std::expected<std::string, ParseError> read_len_enc_string(const char* data, size_t len, size_t& consumed)
{
    auto view_result = read_len_enc_string_view(data, len, consumed);
    if (!view_result) return std::unexpected(view_result.error());

    const std::string_view view = view_result.value();
    return std::string(view.data(), view.size());
}

std::expected<std::string_view, ParseError> read_len_enc_string_view(const char* data, size_t len, size_t& consumed)
{
    size_t int_consumed = 0;
    auto int_result = read_len_enc_int(data, len, int_consumed);
    if (!int_result) return std::unexpected(int_result.error());

    uint64_t str_len = int_result.value();
    if (str_len > std::numeric_limits<size_t>::max()) {
        return std::unexpected(ParseError::kBufferOverflow);
    }
    const size_t str_size = static_cast<size_t>(str_len);
    if (str_size > std::numeric_limits<size_t>::max() - int_consumed) {
        return std::unexpected(ParseError::kBufferOverflow);
    }
    if (str_size > len - int_consumed) return std::unexpected(ParseError::kIncomplete);

    consumed = int_consumed + str_size;
    return std::string_view(data + int_consumed, str_size);
}

std::expected<std::string, ParseError> read_null_term_string(const char* data, size_t len, size_t& consumed)
{
    const char* end = static_cast<const char*>(memchr(data, '\0', len));
    if (!end) return std::unexpected(ParseError::kIncomplete);

    size_t str_len = static_cast<size_t>(end - data);
    consumed = str_len + 1;
    return std::string(data, str_len);
}

// ======================== MysqlParser 实现 ========================

std::expected<PacketHeader, ParseError> MysqlParser::parse_header(const char* data, size_t len)
{
    if (len < MYSQL_PACKET_HEADER_SIZE) {
        return std::unexpected(ParseError::kIncomplete);
    }

    PacketHeader header;
    header.length = read_uint24(data);
    header.sequence_id = static_cast<uint8_t>(data[3]);
    return header;
}

std::expected<MysqlParser::PacketView, ParseError>
MysqlParser::extract_packet(const char* data, size_t len, size_t& consumed)
{
    auto header_result = parse_header(data, len);
    if (!header_result) return std::unexpected(header_result.error());

    auto& header = header_result.value();
    size_t total = MYSQL_PACKET_HEADER_SIZE + static_cast<size_t>(header.length);
    if (len < total) return std::unexpected(ParseError::kIncomplete);

    consumed = total;
    return PacketView{
        data + MYSQL_PACKET_HEADER_SIZE,
        static_cast<size_t>(header.length),
        header.sequence_id
    };
}

std::expected<HandshakeV10, ParseError>
MysqlParser::parse_handshake(const char* data, size_t len)
{
    if (len < 1) return std::unexpected(ParseError::kIncomplete);

    HandshakeV10 hs;
    size_t pos = 0;

    hs.protocol_version = static_cast<uint8_t>(data[pos++]);
    if (hs.protocol_version != 10) {
        return std::unexpected(ParseError::kInvalidFormat);
    }

    size_t consumed = 0;
    auto sv = read_null_term_string(data + pos, len - pos, consumed);
    if (!sv) return std::unexpected(sv.error());
    hs.server_version = std::move(sv.value());
    pos += consumed;

    if (pos + 4 > len) return std::unexpected(ParseError::kIncomplete);
    hs.connection_id = read_uint32(data + pos);
    pos += 4;

    if (pos + 8 > len) return std::unexpected(ParseError::kIncomplete);
    hs.auth_plugin_data.assign(data + pos, 8);
    pos += 8;

    if (pos + 1 > len) return std::unexpected(ParseError::kIncomplete);
    pos += 1;

    if (pos + 2 > len) return std::unexpected(ParseError::kIncomplete);
    hs.capability_flags = read_uint16(data + pos);
    pos += 2;

    if (pos >= len) {
        return hs;
    }

    hs.character_set = static_cast<uint8_t>(data[pos++]);

    if (pos + 2 > len) return std::unexpected(ParseError::kIncomplete);
    hs.status_flags = read_uint16(data + pos);
    pos += 2;

    if (pos + 2 > len) return std::unexpected(ParseError::kIncomplete);
    hs.capability_flags |= (static_cast<uint32_t>(read_uint16(data + pos)) << 16);
    pos += 2;

    if (pos + 1 > len) return std::unexpected(ParseError::kIncomplete);
    uint8_t auth_plugin_data_len = static_cast<uint8_t>(data[pos++]);

    if (pos + 10 > len) return std::unexpected(ParseError::kIncomplete);
    pos += 10;

    if (hs.capability_flags & CLIENT_SECURE_CONNECTION) {
        size_t part2_len = static_cast<size_t>(std::max(13, static_cast<int>(auth_plugin_data_len) - 8));
        if (pos + part2_len > len) return std::unexpected(ParseError::kIncomplete);
        size_t actual_len = part2_len;
        if (actual_len > 0 && data[pos + actual_len - 1] == '\0') {
            actual_len--;
        }
        hs.auth_plugin_data.append(data + pos, actual_len);
        pos += part2_len;
    }

    if (hs.capability_flags & CLIENT_PLUGIN_AUTH) {
        auto apn = read_null_term_string(data + pos, len - pos, consumed);
        if (apn) {
            hs.auth_plugin_name = std::move(apn.value());
            pos += consumed;
        }
    }

    return hs;
}

std::expected<AuthSwitchRequest, ParseError>
MysqlParser::parse_auth_switch_request(const char* data, size_t len)
{
    if (len < 2) return std::unexpected(ParseError::kIncomplete);
    if (static_cast<uint8_t>(data[0]) != 0xFE) {
        return std::unexpected(ParseError::kInvalidType);
    }

    size_t consumed = 0;
    auto plugin_name = read_null_term_string(data + 1, len - 1, consumed);
    if (!plugin_name) return std::unexpected(plugin_name.error());

    const size_t salt_pos = 1 + consumed;
    AuthSwitchRequest request;
    request.auth_plugin_name = std::move(plugin_name.value());
    if (salt_pos < len) {
        request.auth_plugin_data.assign(data + salt_pos, len - salt_pos);
        if (!request.auth_plugin_data.empty() && request.auth_plugin_data.back() == '\0') {
            request.auth_plugin_data.pop_back();
        }
    }
    return request;
}

ResponseType MysqlParser::identify_response(uint8_t first_byte, size_t payload_len)
{
    if (first_byte == 0x00 && payload_len >= 7) {
        return ResponseType::OK;
    } else if (first_byte == 0xFF) {
        return ResponseType::ERR;
    } else if (first_byte == 0xFE && payload_len < 9) {
        return ResponseType::EOF_PKT;
    } else if (first_byte == 0xFB) {
        return ResponseType::LOCAL_INFILE;
    }
    return ResponseType::OK;
}

std::expected<OkPacket, ParseError>
MysqlParser::parse_ok(const char* data, size_t len, uint32_t capabilities)
{
    if (len < 1) return std::unexpected(ParseError::kIncomplete);

    OkPacket ok;
    size_t pos = 1;
    size_t consumed = 0;

    auto ar = read_len_enc_int(data + pos, len - pos, consumed);
    if (!ar) return std::unexpected(ar.error());
    ok.affected_rows = ar.value();
    pos += consumed;

    auto li = read_len_enc_int(data + pos, len - pos, consumed);
    if (!li) return std::unexpected(li.error());
    ok.last_insert_id = li.value();
    pos += consumed;

    if (capabilities & CLIENT_PROTOCOL_41) {
        if (pos + 4 > len) return std::unexpected(ParseError::kIncomplete);
        ok.status_flags = read_uint16(data + pos);
        pos += 2;
        ok.warnings = read_uint16(data + pos);
        pos += 2;
    }

    if (pos < len) {
        ok.info.assign(data + pos, len - pos);
    }

    return ok;
}

std::expected<ErrPacket, ParseError>
MysqlParser::parse_err(const char* data, size_t len, uint32_t capabilities)
{
    if (len < 3) return std::unexpected(ParseError::kIncomplete);

    ErrPacket err;
    size_t pos = 1;

    err.error_code = read_uint16(data + pos);
    pos += 2;

    if ((capabilities & CLIENT_PROTOCOL_41) != 0 && pos < len && data[pos] == '#') {
        if (pos + 6 > len) return std::unexpected(ParseError::kIncomplete);
        pos += 1;
        err.sql_state.assign(data + pos, 5);
        pos += 5;
    }

    if (pos < len) {
        err.error_message.assign(data + pos, len - pos);
    }

    return err;
}

std::expected<EofPacket, ParseError>
MysqlParser::parse_eof(const char* data, size_t len)
{
    if (len < 1) return std::unexpected(ParseError::kIncomplete);
    if (static_cast<uint8_t>(data[0]) != 0xFE) {
        return std::unexpected(ParseError::kInvalidType);
    }

    EofPacket eof;
    size_t pos = 1;

    if (pos + 4 <= len) {
        eof.warnings = read_uint16(data + pos);
        pos += 2;
        eof.status_flags = read_uint16(data + pos);
        pos += 2;
    } else if (pos != len) {
        return std::unexpected(ParseError::kIncomplete);
    }

    return eof;
}

std::expected<ColumnDefinitionPacket, ParseError>
MysqlParser::parse_column_definition(const char* data, size_t len)
{
    ColumnDefinitionPacket col;
    size_t pos = 0;
    size_t consumed = 0;

    auto cat = read_len_enc_string(data + pos, len - pos, consumed);
    if (!cat) return std::unexpected(cat.error());
    col.catalog = std::move(cat.value());
    pos += consumed;

    auto sch = read_len_enc_string(data + pos, len - pos, consumed);
    if (!sch) return std::unexpected(sch.error());
    col.schema = std::move(sch.value());
    pos += consumed;

    auto tbl = read_len_enc_string(data + pos, len - pos, consumed);
    if (!tbl) return std::unexpected(tbl.error());
    col.table = std::move(tbl.value());
    pos += consumed;

    auto otbl = read_len_enc_string(data + pos, len - pos, consumed);
    if (!otbl) return std::unexpected(otbl.error());
    col.org_table = std::move(otbl.value());
    pos += consumed;

    auto nm = read_len_enc_string(data + pos, len - pos, consumed);
    if (!nm) return std::unexpected(nm.error());
    col.name = std::move(nm.value());
    pos += consumed;

    auto onm = read_len_enc_string(data + pos, len - pos, consumed);
    if (!onm) return std::unexpected(onm.error());
    col.org_name = std::move(onm.value());
    pos += consumed;

    if (pos + 1 > len) return std::unexpected(ParseError::kIncomplete);
    pos += 1;

    if (pos + 12 > len) return std::unexpected(ParseError::kIncomplete);
    col.character_set = read_uint16(data + pos); pos += 2;
    col.column_length = read_uint32(data + pos); pos += 4;
    col.column_type = static_cast<uint8_t>(data[pos]); pos += 1;
    col.flags = read_uint16(data + pos); pos += 2;
    col.decimals = static_cast<uint8_t>(data[pos]); pos += 1;
    pos += 2;

    return col;
}

std::expected<std::vector<std::optional<std::string>>, ParseError>
MysqlParser::parse_text_row(const char* data, size_t len, size_t column_count)
{
    std::vector<std::optional<std::string>> row;
    row.reserve(column_count);
    size_t pos = 0;

    for (size_t i = 0; i < column_count; ++i) {
        if (pos >= len) return std::unexpected(ParseError::kIncomplete);

        if (static_cast<uint8_t>(data[pos]) == 0xFB) {
            row.push_back(std::nullopt);
            pos += 1;
        } else {
            size_t consumed = 0;
            auto val = read_len_enc_string_view(data + pos, len - pos, consumed);
            if (!val) return std::unexpected(val.error());
            const std::string_view view = val.value();
            row.emplace_back(std::string(view.data(), view.size()));
            pos += consumed;
        }
    }

    return row;
}

ParseError MysqlParser::parse_text_row_view_into(
    const char* data,
    size_t len,
    size_t column_count,
    std::vector<std::optional<std::string_view>>& out)
{
    out.clear();
    if (out.capacity() < column_count) {
        out.reserve(column_count);
    }
    size_t pos = 0;
    for (size_t i = 0; i < column_count; ++i) {
        if (pos >= len) {
            out.clear();
            return ParseError::kIncomplete;
        }
        if (static_cast<uint8_t>(data[pos]) == 0xFB) {
            out.emplace_back(std::nullopt);
            pos += 1;
        } else {
            size_t consumed = 0;
            auto val = read_len_enc_string_view(data + pos, len - pos, consumed);
            if (!val) {
                out.clear();
                return val.error();
            }
            out.emplace_back(val.value());
            pos += consumed;
        }
    }
    return ParseError::kSuccess;
}

std::expected<std::vector<std::optional<std::string_view>>, ParseError>
MysqlParser::parse_text_row_view(const char* data, size_t len, size_t column_count)
{
    std::vector<std::optional<std::string_view>> row;
    const ParseError err = parse_text_row_view_into(data, len, column_count, row);
    if (err != ParseError::kSuccess) {
        return std::unexpected(err);
    }
    return row;
}

namespace {

struct ArenaCheckpoint
{
    size_t cells_size = 0;
    size_t blocks_size = 0;
    size_t last_block_size = 0;

    static ArenaCheckpoint capture(const detail::MysqlResultArena& arena) noexcept
    {
        return ArenaCheckpoint{
            arena.cells.size(),
            arena.blocks.size(),
            arena.blocks.empty() ? 0 : arena.blocks.back().size()
        };
    }

    void rollback(detail::MysqlResultArena& arena) const noexcept
    {
        arena.cells.resize(cells_size);
        while (arena.blocks.size() > blocks_size) {
            arena.blocks.pop_back();
        }
        if (!arena.blocks.empty() && blocks_size > 0) {
            arena.blocks.back().resize(last_block_size);
        }
    }
};

template <typename EmitNullFn, typename EmitBytesFn>
ParseError decode_binary_row_cells(const char* data,
                                   size_t len,
                                   const std::vector<MysqlField>& fields,
                                   EmitNullFn&& emit_null,
                                   EmitBytesFn&& emit_bytes)
{
    const size_t column_count = fields.size();
    const size_t null_bitmap_len = (column_count + 7 + 2) / 8;
    if (len < 1 + null_bitmap_len) {
        return ParseError::kIncomplete;
    }
    if (static_cast<uint8_t>(data[0]) != 0x00) {
        return ParseError::kInvalidFormat;
    }

    const auto* null_bitmap = reinterpret_cast<const uint8_t*>(data + 1);
    size_t pos = 1 + null_bitmap_len;

    for (size_t i = 0; i < column_count; ++i) {
        const size_t bit_index = i + 2;
        if ((null_bitmap[bit_index >> 3] & (1u << (bit_index & 7))) != 0) {
            emit_null();
            continue;
        }

        const MysqlFieldType type = fields[i].type();
        const bool is_unsigned = (fields[i].flags() & UNSIGNED_FLAG) != 0;

        switch (type) {
        case MysqlFieldType::NULL_TYPE:
            emit_null();
            break;

        case MysqlFieldType::TINY: {
            if (pos + 1 > len) return ParseError::kIncomplete;
            const uint8_t raw = static_cast<uint8_t>(data[pos++]);
            char buf[16];
            if (is_unsigned) {
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), static_cast<unsigned int>(raw));
                emit_bytes(buf, ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0);
            } else {
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), static_cast<int>(static_cast<int8_t>(raw)));
                emit_bytes(buf, ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0);
            }
            break;
        }

        case MysqlFieldType::SHORT:
        case MysqlFieldType::YEAR: {
            if (pos + 2 > len) return ParseError::kIncomplete;
            const uint16_t raw = read_uint16(data + pos);
            pos += 2;
            char buf[16];
            if (is_unsigned || type == MysqlFieldType::YEAR) {
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), raw);
                emit_bytes(buf, ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0);
            } else {
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), static_cast<int16_t>(raw));
                emit_bytes(buf, ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0);
            }
            break;
        }

        case MysqlFieldType::LONG:
        case MysqlFieldType::INT24: {
            if (pos + 4 > len) return ParseError::kIncomplete;
            const uint32_t raw = read_uint32(data + pos);
            pos += 4;
            char buf[24];
            if (is_unsigned) {
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), raw);
                emit_bytes(buf, ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0);
            } else {
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), static_cast<int32_t>(raw));
                emit_bytes(buf, ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0);
            }
            break;
        }

        case MysqlFieldType::LONGLONG: {
            if (pos + 8 > len) return ParseError::kIncomplete;
            const uint64_t raw = read_uint64(data + pos);
            pos += 8;
            char buf[32];
            if (is_unsigned) {
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), raw);
                emit_bytes(buf, ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0);
            } else {
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), static_cast<int64_t>(raw));
                emit_bytes(buf, ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0);
            }
            break;
        }

        case MysqlFieldType::FLOAT: {
            if (pos + 4 > len) return ParseError::kIncomplete;
            const uint32_t bits = read_uint32(data + pos);
            pos += 4;
            float val = 0.0f;
            std::memcpy(&val, &bits, sizeof(val));
            char buf[64];
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), val);
            if (ec == std::errc{}) {
                emit_bytes(buf, static_cast<size_t>(ptr - buf));
            } else {
                const std::string s = std::to_string(val);
                emit_bytes(s.data(), s.size());
            }
            break;
        }

        case MysqlFieldType::DOUBLE: {
            if (pos + 8 > len) return ParseError::kIncomplete;
            const uint64_t bits = read_uint64(data + pos);
            pos += 8;
            double val = 0.0;
            std::memcpy(&val, &bits, sizeof(val));
            char buf[64];
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), val);
            if (ec == std::errc{}) {
                emit_bytes(buf, static_cast<size_t>(ptr - buf));
            } else {
                const std::string s = std::to_string(val);
                emit_bytes(s.data(), s.size());
            }
            break;
        }

        case MysqlFieldType::DATE:
        case MysqlFieldType::NEWDATE:
        case MysqlFieldType::DATETIME:
        case MysqlFieldType::TIMESTAMP: {
            if (pos + 1 > len) return ParseError::kIncomplete;
            const uint8_t dlen = static_cast<uint8_t>(data[pos++]);
            if (pos + dlen > len) return ParseError::kIncomplete;
            const bool is_date_only = (type == MysqlFieldType::DATE || type == MysqlFieldType::NEWDATE);
            char buf[64];
            int n = 0;
            if (dlen == 0) {
                n = std::snprintf(buf, sizeof(buf),
                    is_date_only ? "0000-00-00" : "0000-00-00 00:00:00");
            } else if (dlen == 4) {
                const uint16_t year = read_uint16(data + pos);
                const uint8_t month = static_cast<uint8_t>(data[pos + 2]);
                const uint8_t day = static_cast<uint8_t>(data[pos + 3]);
                if (is_date_only) {
                    n = std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u", year, month, day);
                } else {
                    n = std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u 00:00:00", year, month, day);
                }
            } else if (dlen == 7) {
                const uint16_t year = read_uint16(data + pos);
                const uint8_t month = static_cast<uint8_t>(data[pos + 2]);
                const uint8_t day = static_cast<uint8_t>(data[pos + 3]);
                const uint8_t hour = static_cast<uint8_t>(data[pos + 4]);
                const uint8_t minute = static_cast<uint8_t>(data[pos + 5]);
                const uint8_t second = static_cast<uint8_t>(data[pos + 6]);
                n = std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u",
                                  year, month, day, hour, minute, second);
            } else if (dlen == 11) {
                const uint16_t year = read_uint16(data + pos);
                const uint8_t month = static_cast<uint8_t>(data[pos + 2]);
                const uint8_t day = static_cast<uint8_t>(data[pos + 3]);
                const uint8_t hour = static_cast<uint8_t>(data[pos + 4]);
                const uint8_t minute = static_cast<uint8_t>(data[pos + 5]);
                const uint8_t second = static_cast<uint8_t>(data[pos + 6]);
                const uint32_t micro = read_uint32(data + pos + 7);
                n = std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u.%06u",
                                  year, month, day, hour, minute, second, micro);
            } else {
                return ParseError::kInvalidFormat;
            }
            pos += dlen;
            emit_bytes(buf, n > 0 ? static_cast<size_t>(n) : 0);
            break;
        }

        case MysqlFieldType::TIME: {
            if (pos + 1 > len) return ParseError::kIncomplete;
            const uint8_t tlen = static_cast<uint8_t>(data[pos++]);
            if (pos + tlen > len) return ParseError::kIncomplete;
            char buf[64];
            int n = 0;
            if (tlen == 0) {
                n = std::snprintf(buf, sizeof(buf), "00:00:00");
            } else if (tlen == 8 || tlen == 12) {
                const bool negative = static_cast<uint8_t>(data[pos]) != 0;
                const uint32_t days = read_uint32(data + pos + 1);
                const uint8_t hour = static_cast<uint8_t>(data[pos + 5]);
                const uint8_t minute = static_cast<uint8_t>(data[pos + 6]);
                const uint8_t second = static_cast<uint8_t>(data[pos + 7]);
                const uint64_t total_hours = static_cast<uint64_t>(days) * 24ULL + hour;
                if (tlen == 12) {
                    const uint32_t micro = read_uint32(data + pos + 8);
                    n = std::snprintf(buf, sizeof(buf), "%s%02llu:%02u:%02u.%06u",
                                      negative ? "-" : "",
                                      static_cast<unsigned long long>(total_hours),
                                      minute, second, micro);
                } else {
                    n = std::snprintf(buf, sizeof(buf), "%s%02llu:%02u:%02u",
                                      negative ? "-" : "",
                                      static_cast<unsigned long long>(total_hours),
                                      minute, second);
                }
            } else {
                return ParseError::kInvalidFormat;
            }
            pos += tlen;
            emit_bytes(buf, n > 0 ? static_cast<size_t>(n) : 0);
            break;
        }

        default: {
            size_t consumed = 0;
            auto val = read_len_enc_string_view(data + pos, len - pos, consumed);
            if (!val) return val.error();
            emit_bytes(val->data(), val->size());
            pos += consumed;
            break;
        }
        }
    }

    if (pos != len) {
        return ParseError::kInvalidFormat;
    }
    return ParseError::kSuccess;
}

} // namespace

ParseError MysqlParser::parse_text_row_into_result(const char* data,
                                                   size_t len,
                                                   size_t column_count,
                                                   MysqlResultSet& result)
{
    auto& arena = result.ensure_arena();
    const ArenaCheckpoint ckpt = ArenaCheckpoint::capture(arena);
    const uint32_t row_offset = static_cast<uint32_t>(arena.cells.size());
    size_t pos = 0;

    for (size_t i = 0; i < column_count; ++i) {
        if (pos >= len) {
            ckpt.rollback(arena);
            return ParseError::kIncomplete;
        }
        if (static_cast<uint8_t>(data[pos]) == 0xFB) {
            arena.append_null();
            pos += 1;
        } else {
            size_t consumed = 0;
            auto val = read_len_enc_string_view(data + pos, len - pos, consumed);
            if (!val) {
                ckpt.rollback(arena);
                return val.error();
            }
            arena.append_bytes(val->data(), val->size());
            pos += consumed;
        }
    }

    result.commit_arena_row(row_offset, static_cast<uint32_t>(column_count));
    return ParseError::kSuccess;
}

std::expected<std::vector<std::optional<std::string>>, ParseError>
MysqlParser::parse_binary_row(const char* data, size_t len, const std::vector<MysqlField>& fields)
{
    std::vector<std::optional<std::string>> row;
    row.reserve(fields.size());
    const ParseError err = decode_binary_row_cells(
        data,
        len,
        fields,
        [&]() { row.emplace_back(std::nullopt); },
        [&](const char* bytes, size_t n) { row.emplace_back(std::string(bytes, n)); });
    if (err != ParseError::kSuccess) {
        return std::unexpected(err);
    }
    return row;
}

ParseError MysqlParser::parse_binary_row_into_result(const char* data,
                                                     size_t len,
                                                     const std::vector<MysqlField>& fields,
                                                     MysqlResultSet& result)
{
    auto& arena = result.ensure_arena();
    const ArenaCheckpoint ckpt = ArenaCheckpoint::capture(arena);
    const uint32_t row_offset = static_cast<uint32_t>(arena.cells.size());
    const ParseError err = decode_binary_row_cells(
        data,
        len,
        fields,
        [&]() { arena.append_null(); },
        [&](const char* bytes, size_t n) { arena.append_bytes(bytes, n); });
    if (err != ParseError::kSuccess) {
        ckpt.rollback(arena);
        return err;
    }
    result.commit_arena_row(row_offset, static_cast<uint32_t>(fields.size()));
    return ParseError::kSuccess;
}

std::expected<StmtPrepareOkPacket, ParseError>
MysqlParser::parse_stmt_prepare_ok(const char* data, size_t len)
{
    if (len < 12) return std::unexpected(ParseError::kIncomplete);

    StmtPrepareOkPacket pkt;
    size_t pos = 1;

    pkt.statement_id = read_uint32(data + pos); pos += 4;
    pkt.num_columns = read_uint16(data + pos); pos += 2;
    pkt.num_params = read_uint16(data + pos); pos += 2;
    pos += 1;
    pkt.warning_count = read_uint16(data + pos); pos += 2;

    return pkt;
}

// ======================== MysqlEncoder 实现 ========================

namespace {

template<typename ParamSpan>
concept StmtExecuteParamSpan = requires(const ParamSpan& params, size_t i) {
    { params.empty() } -> std::convertible_to<bool>;
    { params.size() } -> std::convertible_to<size_t>;
    { params[i].has_value() } -> std::convertible_to<bool>;
    { *params[i] } -> std::convertible_to<std::string_view>;
};

bool parse_exact_u32(std::string_view sv, uint32_t& out) noexcept
{
    if (sv.empty()) return false;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
    return ec == std::errc{} && ptr == sv.data() + sv.size();
}

bool parse_microseconds_6(std::string_view sv, uint32_t& micro) noexcept
{
    if (sv.empty() || sv.size() > 6) return false;
    uint32_t raw = 0;
    if (!parse_exact_u32(sv, raw)) return false;
    for (size_t k = sv.size(); k < 6; ++k) {
        raw *= 10U;
    }
    micro = raw;
    return true;
}

bool encode_binary_datetime_param(std::string_view sv, std::string& out)
{
    if (sv.size() < 10 || sv[4] != '-' || sv[7] != '-') {
        return false;
    }
    uint32_t year = 0;
    uint32_t month = 0;
    uint32_t day = 0;
    if (!parse_exact_u32(sv.substr(0, 4), year) || year > 9999U ||
        !parse_exact_u32(sv.substr(5, 2), month) || month > 12U ||
        !parse_exact_u32(sv.substr(8, 2), day) || day > 31U) {
        return false;
    }
    if (sv.size() == 10) {
        if (year == 0 && month == 0 && day == 0) {
            out.push_back(0);
            return true;
        }
        out.push_back(4);
        write_uint16(out, static_cast<uint16_t>(year));
        out.push_back(static_cast<char>(month));
        out.push_back(static_cast<char>(day));
        return true;
    }
    if (sv.size() < 19 || (sv[10] != ' ' && sv[10] != 'T') || sv[13] != ':' || sv[16] != ':') {
        return false;
    }
    uint32_t hour = 0;
    uint32_t minute = 0;
    uint32_t second = 0;
    if (!parse_exact_u32(sv.substr(11, 2), hour) || hour > 23U ||
        !parse_exact_u32(sv.substr(14, 2), minute) || minute > 59U ||
        !parse_exact_u32(sv.substr(17, 2), second) || second > 59U) {
        return false;
    }
    if (sv.size() == 19) {
        if (year == 0 && month == 0 && day == 0 && hour == 0 && minute == 0 && second == 0) {
            out.push_back(0);
            return true;
        }
        out.push_back(7);
        write_uint16(out, static_cast<uint16_t>(year));
        out.push_back(static_cast<char>(month));
        out.push_back(static_cast<char>(day));
        out.push_back(static_cast<char>(hour));
        out.push_back(static_cast<char>(minute));
        out.push_back(static_cast<char>(second));
        return true;
    }
    if (sv[19] != '.') {
        return false;
    }
    uint32_t micro = 0;
    if (!parse_microseconds_6(sv.substr(20), micro)) {
        return false;
    }
    out.push_back(11);
    write_uint16(out, static_cast<uint16_t>(year));
    out.push_back(static_cast<char>(month));
    out.push_back(static_cast<char>(day));
    out.push_back(static_cast<char>(hour));
    out.push_back(static_cast<char>(minute));
    out.push_back(static_cast<char>(second));
    write_uint32(out, micro);
    return true;
}

bool encode_binary_time_param(std::string_view sv, std::string& out)
{
    if (sv.empty()) return false;
    uint8_t negative = 0;
    if (sv.front() == '-') {
        negative = 1;
        sv.remove_prefix(1);
    }
    const size_t c1 = sv.find(':');
    if (c1 == std::string_view::npos) return false;
    const size_t c2 = sv.find(':', c1 + 1);
    if (c2 == std::string_view::npos) return false;

    uint32_t total_hours = 0;
    uint32_t minute = 0;
    if (!parse_exact_u32(sv.substr(0, c1), total_hours) ||
        !parse_exact_u32(sv.substr(c1 + 1, c2 - c1 - 1), minute) || minute > 59U) {
        return false;
    }
    std::string_view sec_part = sv.substr(c2 + 1);
    uint32_t second = 0;
    uint32_t micro = 0;
    bool has_micro = false;
    const size_t dot = sec_part.find('.');
    if (dot == std::string_view::npos) {
        if (!parse_exact_u32(sec_part, second) || second > 59U) return false;
    } else {
        has_micro = true;
        if (!parse_exact_u32(sec_part.substr(0, dot), second) || second > 59U ||
            !parse_microseconds_6(sec_part.substr(dot + 1), micro)) {
            return false;
        }
    }

    const uint32_t days = total_hours / 24U;
    const uint8_t hour = static_cast<uint8_t>(total_hours % 24U);
    if (days == 0 && hour == 0 && minute == 0 && second == 0 && micro == 0) {
        out.push_back(0);
        return true;
    }
    if (has_micro && micro != 0) {
        out.push_back(12);
        out.push_back(static_cast<char>(negative));
        write_uint32(out, days);
        out.push_back(static_cast<char>(hour));
        out.push_back(static_cast<char>(minute));
        out.push_back(static_cast<char>(second));
        write_uint32(out, micro);
    } else {
        out.push_back(8);
        out.push_back(static_cast<char>(negative));
        write_uint32(out, days);
        out.push_back(static_cast<char>(hour));
        out.push_back(static_cast<char>(minute));
        out.push_back(static_cast<char>(second));
    }
    return true;
}

bool encode_typed_stmt_param(MysqlFieldType declared_type,
                             std::string_view sv,
                             uint8_t& wire_type_out,
                             uint8_t& unsigned_flag_out,
                             std::string& payload)
{
    wire_type_out = static_cast<uint8_t>(declared_type);
    unsigned_flag_out = 0x00;

    switch (declared_type) {
    case MysqlFieldType::NULL_TYPE:
        return false;

    case MysqlFieldType::TINY: {
        if (sv.empty()) return false;
        int64_t signed_val = 0;
        auto [sptr, sec] = std::from_chars(sv.data(), sv.data() + sv.size(), signed_val);
        if (sec == std::errc{} && sptr == sv.data() + sv.size()) {
            if (signed_val >= -128 && signed_val <= 127) {
                payload.push_back(static_cast<char>(static_cast<int8_t>(signed_val)));
                return true;
            }
            if (signed_val >= 0 && signed_val <= 255) {
                unsigned_flag_out = 0x80;
                payload.push_back(static_cast<char>(static_cast<uint8_t>(signed_val)));
                return true;
            }
        }
        return false;
    }

    case MysqlFieldType::SHORT: {
        if (sv.empty()) return false;
        int64_t signed_val = 0;
        auto [sptr, sec] = std::from_chars(sv.data(), sv.data() + sv.size(), signed_val);
        if (sec == std::errc{} && sptr == sv.data() + sv.size()) {
            if (signed_val >= -32768 && signed_val <= 32767) {
                write_uint16(payload, static_cast<uint16_t>(static_cast<int16_t>(signed_val)));
                return true;
            }
            if (signed_val >= 0 && signed_val <= 65535) {
                unsigned_flag_out = 0x80;
                write_uint16(payload, static_cast<uint16_t>(signed_val));
                return true;
            }
        }
        return false;
    }

    case MysqlFieldType::YEAR: {
        uint32_t year_val = 0;
        if (!parse_exact_u32(sv, year_val) || year_val > 65535U) {
            return false;
        }
        unsigned_flag_out = 0x80;
        write_uint16(payload, static_cast<uint16_t>(year_val));
        return true;
    }

    case MysqlFieldType::LONG:
    case MysqlFieldType::INT24: {
        if (sv.empty()) return false;
        wire_type_out = static_cast<uint8_t>(MysqlFieldType::LONG);
        int64_t signed_val = 0;
        auto [sptr, sec] = std::from_chars(sv.data(), sv.data() + sv.size(), signed_val);
        if (sec == std::errc{} && sptr == sv.data() + sv.size()) {
            if (signed_val >= std::numeric_limits<int32_t>::min() &&
                signed_val <= std::numeric_limits<int32_t>::max()) {
                write_uint32(payload, static_cast<uint32_t>(static_cast<int32_t>(signed_val)));
                return true;
            }
            if (signed_val >= 0 && signed_val <= std::numeric_limits<uint32_t>::max()) {
                unsigned_flag_out = 0x80;
                write_uint32(payload, static_cast<uint32_t>(signed_val));
                return true;
            }
        }
        return false;
    }

    case MysqlFieldType::LONGLONG: {
        if (sv.empty()) return false;
        int64_t signed_val = 0;
        auto [sptr, sec] = std::from_chars(sv.data(), sv.data() + sv.size(), signed_val);
        if (sec == std::errc{} && sptr == sv.data() + sv.size()) {
            write_uint64(payload, static_cast<uint64_t>(signed_val));
            return true;
        }
        if (sv.front() != '-') {
            uint64_t unsigned_val = 0;
            auto [uptr, uec] = std::from_chars(sv.data(), sv.data() + sv.size(), unsigned_val);
            if (uec == std::errc{} && uptr == sv.data() + sv.size()) {
                unsigned_flag_out = 0x80;
                write_uint64(payload, unsigned_val);
                return true;
            }
        }
        return false;
    }

    case MysqlFieldType::FLOAT: {
        if (sv.empty()) return false;
        float val = 0.0f;
#if defined(__APPLE__) && defined(__MACH__)
        auto [ptr, ec] = fast_float::from_chars(sv.data(), sv.data() + sv.size(), val);
#else
        auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
#endif
        if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
            return false;
        }
        uint32_t bits = 0;
        std::memcpy(&bits, &val, sizeof(bits));
        write_uint32(payload, bits);
        return true;
    }

    case MysqlFieldType::DOUBLE: {
        if (sv.empty()) return false;
        double val = 0.0;
#if defined(__APPLE__) && defined(__MACH__)
        auto [ptr, ec] = fast_float::from_chars(sv.data(), sv.data() + sv.size(), val);
#else
        auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
#endif
        if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
            return false;
        }
        uint64_t bits = 0;
        std::memcpy(&bits, &val, sizeof(bits));
        write_uint64(payload, bits);
        return true;
    }

    case MysqlFieldType::DATE:
    case MysqlFieldType::NEWDATE:
    case MysqlFieldType::DATETIME:
    case MysqlFieldType::TIMESTAMP:
        if (declared_type == MysqlFieldType::NEWDATE) {
            wire_type_out = static_cast<uint8_t>(MysqlFieldType::DATE);
        }
        return encode_binary_datetime_param(sv, payload);

    case MysqlFieldType::TIME:
        return encode_binary_time_param(sv, payload);

    case MysqlFieldType::DECIMAL:
    case MysqlFieldType::NEWDECIMAL:
    case MysqlFieldType::VARCHAR:
    case MysqlFieldType::BIT:
    case MysqlFieldType::JSON:
    case MysqlFieldType::ENUM:
    case MysqlFieldType::SET:
    case MysqlFieldType::TINY_BLOB:
    case MysqlFieldType::MEDIUM_BLOB:
    case MysqlFieldType::LONG_BLOB:
    case MysqlFieldType::BLOB:
    case MysqlFieldType::VAR_STRING:
    case MysqlFieldType::STRING:
    case MysqlFieldType::GEOMETRY:
        write_len_enc_string(payload, sv);
        return true;
    }

    return false;
}

template<StmtExecuteParamSpan ParamSpan>
std::string encode_stmt_execute_impl(uint32_t stmt_id,
                                     ParamSpan params,
                                     std::span<const uint8_t> param_types,
                                     uint8_t sequence_id,
                                     size_t max_packet_size)
{
    auto len_enc_size = [](size_t n) -> size_t {
        if (n < 251) return 1;
        if (n < (1ULL << 16)) return 3;
        if (n < (1ULL << 24)) return 4;
        return 9;
    };

    size_t payload_reserve = 10;
    if (!params.empty()) {
        const size_t null_bitmap_len = (params.size() + 7) / 8;
        payload_reserve += null_bitmap_len + 1 + params.size() * 2;
        for (const auto& param : params) {
            if (param.has_value()) {
                const std::string_view value = *param;
                payload_reserve += len_enc_size(value.size()) + value.size();
            }
        }
    }

    std::string payload;
    payload.reserve(payload_reserve);
    payload.push_back(static_cast<char>(CommandType::COM_STMT_EXECUTE));
    write_uint32(payload, stmt_id);
    payload.push_back(0x00);
    write_uint32(payload, 1);

    if (!params.empty()) {
        const size_t null_bitmap_len = (params.size() + 7) / 8;
        const size_t null_bitmap_pos = payload.size();
        payload.append(null_bitmap_len, '\0');
        for (size_t i = 0; i < params.size(); ++i) {
            if (!params[i].has_value()) {
                payload[null_bitmap_pos + (i / 8)] |= static_cast<char>(1u << (i % 8));
            }
        }

        payload.push_back(0x01);

        const size_t types_pos = payload.size();
        payload.append(params.size() * 2, '\0');

        for (size_t i = 0; i < params.size(); ++i) {
            const MysqlFieldType declared = (i < param_types.size())
                ? static_cast<MysqlFieldType>(param_types[i])
                : MysqlFieldType::VAR_STRING;
            if (!params[i].has_value()) {
                const uint8_t null_type = (i < param_types.size())
                    ? param_types[i]
                    : static_cast<uint8_t>(MysqlFieldType::NULL_TYPE);
                payload[types_pos + i * 2] = static_cast<char>(null_type);
                payload[types_pos + i * 2 + 1] = 0x00;
                continue;
            }
            uint8_t wire_type = static_cast<uint8_t>(declared);
            uint8_t unsigned_flag = 0x00;
            if (!encode_typed_stmt_param(declared,
                                         std::string_view(*params[i]),
                                         wire_type,
                                         unsigned_flag,
                                         payload)) {
                return {};
            }
            payload[types_pos + i * 2] = static_cast<char>(wire_type);
            payload[types_pos + i * 2 + 1] = static_cast<char>(unsigned_flag);
        }
    }

    return wrap_mysql_payload(payload, sequence_id, max_packet_size);
}

} // namespace

std::string MysqlEncoder::wrap_packet(std::string_view payload, uint8_t sequence_id)
{
    return wrap_mysql_payload(payload, sequence_id, m_max_packet_size);
}

std::string MysqlEncoder::encode_raw_packet(std::string_view payload, uint8_t sequence_id)
{
    return wrap_packet(payload, sequence_id);
}

std::string MysqlEncoder::encode_simple_command(CommandType cmd, std::string_view payload, uint8_t sequence_id)
{
    if (m_max_packet_size < 1U || payload.size() > m_max_packet_size - 1U) {
        return {};
    }

    const size_t total_len = 1U + payload.size();
    if (total_len < MYSQL_MAX_PACKET_SIZE) {
        std::string packet;
        packet.reserve(MYSQL_PACKET_HEADER_SIZE + total_len);
        write_uint24(packet, static_cast<uint32_t>(total_len));
        packet.push_back(static_cast<char>(sequence_id));
        packet.push_back(static_cast<char>(cmd));
        packet.append(payload.data(), payload.size());
        return packet;
    }

    const size_t full_chunks = total_len / MYSQL_MAX_PACKET_SIZE;
    const size_t rem = total_len % MYSQL_MAX_PACKET_SIZE;
    const size_t total_headers = (full_chunks + 1) * MYSQL_PACKET_HEADER_SIZE;
    if (total_len > std::numeric_limits<size_t>::max() - total_headers) {
        return {};
    }

    std::string packet;
    packet.reserve(total_headers + total_len);

    uint8_t seq = sequence_id;
    // First full packet: 1-byte cmd + (0xFFFFFF - 1) bytes of payload
    write_uint24(packet, MYSQL_MAX_PACKET_SIZE);
    packet.push_back(static_cast<char>(seq++));
    packet.push_back(static_cast<char>(cmd));
    const size_t first_payload_chunk = MYSQL_MAX_PACKET_SIZE - 1U;
    packet.append(payload.data(), first_payload_chunk);
    size_t offset = first_payload_chunk;

    for (size_t c = 1; c < full_chunks; ++c) {
        write_uint24(packet, MYSQL_MAX_PACKET_SIZE);
        packet.push_back(static_cast<char>(seq++));
        packet.append(payload.data() + offset, MYSQL_MAX_PACKET_SIZE);
        offset += MYSQL_MAX_PACKET_SIZE;
    }

    write_uint24(packet, static_cast<uint32_t>(rem));
    packet.push_back(static_cast<char>(seq));
    if (rem > 0) {
        packet.append(payload.data() + offset, rem);
    }
    return packet;
}

std::string MysqlEncoder::encode_ssl_request(uint32_t capabilities,
                                             uint32_t max_packet_size,
                                             uint8_t charset,
                                             uint8_t sequence_id)
{
    std::string payload;
    payload.reserve(32);
    write_uint32(payload, capabilities | CLIENT_SSL);
    write_uint32(payload, max_packet_size);
    payload.push_back(static_cast<char>(charset));
    payload.append(23, '\0');
    return wrap_packet(payload, sequence_id);
}

std::string MysqlEncoder::encode_handshake_response(const HandshakeResponse41& resp, uint8_t sequence_id)
{
    if (resp.username.find('\0') != std::string::npos) {
        return {};
    }
    if ((resp.capability_flags & CLIENT_CONNECT_WITH_DB) &&
        resp.database.find('\0') != std::string::npos) {
        return {};
    }
    if ((resp.capability_flags & CLIENT_PLUGIN_AUTH) &&
        resp.auth_plugin_name.find('\0') != std::string::npos) {
        return {};
    }
    if (!(resp.capability_flags & CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA)) {
        if (resp.capability_flags & CLIENT_SECURE_CONNECTION) {
            if (resp.auth_response.size() > 255U) {
                return {};
            }
        } else if (resp.auth_response.find('\0') != std::string::npos) {
            return {};
        }
    }

    std::string payload;
    payload.reserve(128 + resp.username.size() + resp.auth_response.size() +
                    resp.database.size() + resp.auth_plugin_name.size());

    write_uint32(payload, resp.capability_flags);
    write_uint32(payload, resp.max_packet_size);
    payload.push_back(static_cast<char>(resp.character_set));
    payload.append(23, '\0');

    payload.append(resp.username);
    payload.push_back('\0');

    if (resp.capability_flags & CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA) {
        write_len_enc_string(payload, resp.auth_response);
    } else if (resp.capability_flags & CLIENT_SECURE_CONNECTION) {
        payload.push_back(static_cast<char>(resp.auth_response.size()));
        payload.append(resp.auth_response);
    } else {
        payload.append(resp.auth_response);
        payload.push_back('\0');
    }

    if (resp.capability_flags & CLIENT_CONNECT_WITH_DB) {
        payload.append(resp.database);
        payload.push_back('\0');
    }

    if (resp.capability_flags & CLIENT_PLUGIN_AUTH) {
        payload.append(resp.auth_plugin_name);
        payload.push_back('\0');
    }

    return wrap_packet(payload, sequence_id);
}

std::string MysqlEncoder::encode_query(std::string_view sql, uint8_t sequence_id)
{
    return encode_simple_command(CommandType::COM_QUERY, sql, sequence_id);
}

std::string MysqlEncoder::encode_stmt_prepare(std::string_view sql, uint8_t sequence_id)
{
    return encode_simple_command(CommandType::COM_STMT_PREPARE, sql, sequence_id);
}

std::string MysqlEncoder::encode_stmt_execute(uint32_t stmt_id,
                                              std::span<const std::optional<std::string>> params,
                                              std::span<const uint8_t> param_types,
                                              uint8_t sequence_id)
{
    return encode_stmt_execute_impl(stmt_id, params, param_types, sequence_id, m_max_packet_size);
}

std::string MysqlEncoder::encode_stmt_execute(uint32_t stmt_id,
                                              std::span<const std::optional<std::string_view>> params,
                                              std::span<const uint8_t> param_types,
                                              uint8_t sequence_id)
{
    return encode_stmt_execute_impl(stmt_id, params, param_types, sequence_id, m_max_packet_size);
}

std::string MysqlEncoder::encode_stmt_close(uint32_t stmt_id, uint8_t sequence_id)
{
    std::string payload;
    payload.reserve(5);
    payload.push_back(static_cast<char>(CommandType::COM_STMT_CLOSE));
    write_uint32(payload, stmt_id);
    return wrap_packet(payload, sequence_id);
}

std::string MysqlEncoder::encode_quit(uint8_t sequence_id)
{
    return encode_simple_command(CommandType::COM_QUIT, "", sequence_id);
}

std::string MysqlEncoder::encode_ping(uint8_t sequence_id)
{
    return encode_simple_command(CommandType::COM_PING, "", sequence_id);
}

std::string MysqlEncoder::encode_init_db(std::string_view database, uint8_t sequence_id)
{
    return encode_simple_command(CommandType::COM_INIT_DB, database, sequence_id);
}

std::string MysqlEncoder::encode_reset_connection(uint8_t sequence_id)
{
    return encode_simple_command(CommandType::COM_RESET_CONNECTION, "", sequence_id);
}

} // namespace galay::mysql::protocol
