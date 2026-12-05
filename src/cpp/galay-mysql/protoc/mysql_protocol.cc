#include "mysql_protocol.h"
#include <cstring>
#include <cstdio>
#include <charconv>
#include <algorithm>
#include <concepts>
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

std::expected<uint64_t, ParseError> read_len_enc_int(const char* data, size_t len, size_t& consumed)
{
    if (len < 1) return std::unexpected(ParseError::kIncomplete);

    uint8_t first = static_cast<uint8_t>(data[0]);
    if (first < 0xFB) {
        consumed = 1;
        return first;
    } else if (first == 0xFB) {
        // NULL indicator in result set rows
        consumed = 1;
        return static_cast<uint64_t>(0xFB);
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

    size_t str_len = end - data;
    consumed = str_len + 1; // 包含null终止符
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
    size_t total = MYSQL_PACKET_HEADER_SIZE + header.length;
    if (len < total) return std::unexpected(ParseError::kIncomplete);

    consumed = total;
    return PacketView{
        data + MYSQL_PACKET_HEADER_SIZE,
        header.length,
        header.sequence_id
    };
}

std::expected<HandshakeV10, ParseError>
MysqlParser::parse_handshake(const char* data, size_t len)
{
    if (len < 1) return std::unexpected(ParseError::kIncomplete);

    HandshakeV10 hs;
    size_t pos = 0;

    // protocol_version
    hs.protocol_version = static_cast<uint8_t>(data[pos++]);
    if (hs.protocol_version != 10) {
        return std::unexpected(ParseError::kInvalidFormat);
    }

    // server_version (null-terminated)
    size_t consumed = 0;
    auto sv = read_null_term_string(data + pos, len - pos, consumed);
    if (!sv) return std::unexpected(sv.error());
    hs.server_version = std::move(sv.value());
    pos += consumed;

    // connection_id (4 bytes)
    if (pos + 4 > len) return std::unexpected(ParseError::kIncomplete);
    hs.connection_id = read_uint32(data + pos);
    pos += 4;

    // auth_plugin_data_part_1 (8 bytes)
    if (pos + 8 > len) return std::unexpected(ParseError::kIncomplete);
    hs.auth_plugin_data.assign(data + pos, 8);
    pos += 8;

    // filler (1 byte, 0x00)
    if (pos + 1 > len) return std::unexpected(ParseError::kIncomplete);
    pos += 1;

    // capability_flags_lower (2 bytes)
    if (pos + 2 > len) return std::unexpected(ParseError::kIncomplete);
    hs.capability_flags = read_uint16(data + pos);
    pos += 2;

    if (pos >= len) {
        // 最小握手包到此结束
        return hs;
    }

    // character_set (1 byte)
    hs.character_set = static_cast<uint8_t>(data[pos++]);

    // status_flags (2 bytes)
    if (pos + 2 > len) return std::unexpected(ParseError::kIncomplete);
    hs.status_flags = read_uint16(data + pos);
    pos += 2;

    // capability_flags_upper (2 bytes)
    if (pos + 2 > len) return std::unexpected(ParseError::kIncomplete);
    hs.capability_flags |= (static_cast<uint32_t>(read_uint16(data + pos)) << 16);
    pos += 2;

    // auth_plugin_data_len or 0x00 (1 byte)
    if (pos + 1 > len) return std::unexpected(ParseError::kIncomplete);
    uint8_t auth_plugin_data_len = static_cast<uint8_t>(data[pos++]);

    // reserved (10 bytes, all 0x00)
    if (pos + 10 > len) return std::unexpected(ParseError::kIncomplete);
    pos += 10;

    // auth_plugin_data_part_2 (if CLIENT_SECURE_CONNECTION)
    if (hs.capability_flags & CLIENT_SECURE_CONNECTION) {
        size_t part2_len = std::max(13, static_cast<int>(auth_plugin_data_len) - 8);
        if (pos + part2_len > len) return std::unexpected(ParseError::kIncomplete);
        // 追加到auth_plugin_data，去掉末尾的null
        size_t actual_len = part2_len;
        if (actual_len > 0 && data[pos + actual_len - 1] == '\0') {
            actual_len--;
        }
        hs.auth_plugin_data.append(data + pos, actual_len);
        pos += part2_len;
    }

    // auth_plugin_name (if CLIENT_PLUGIN_AUTH)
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

ResponseType MysqlParser::identify_response(uint8_t first_byte, uint32_t payload_len)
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
    // 否则是结果集的列数
    return ResponseType::OK; // 将作为len_enc_int处理
}

std::expected<OkPacket, ParseError>
MysqlParser::parse_ok(const char* data, size_t len, uint32_t capabilities)
{
    if (len < 1) return std::unexpected(ParseError::kIncomplete);

    OkPacket ok;
    size_t pos = 1; // 跳过0x00标识字节
    size_t consumed = 0;

    // affected_rows (len_enc_int)
    auto ar = read_len_enc_int(data + pos, len - pos, consumed);
    if (!ar) return std::unexpected(ar.error());
    ok.affected_rows = ar.value();
    pos += consumed;

    // last_insert_id (len_enc_int)
    auto li = read_len_enc_int(data + pos, len - pos, consumed);
    if (!li) return std::unexpected(li.error());
    ok.last_insert_id = li.value();
    pos += consumed;

    // status_flags + warnings (if CLIENT_PROTOCOL_41)
    if (capabilities & CLIENT_PROTOCOL_41) {
        if (pos + 4 > len) return std::unexpected(ParseError::kIncomplete);
        ok.status_flags = read_uint16(data + pos);
        pos += 2;
        ok.warnings = read_uint16(data + pos);
        pos += 2;
    }

    // info (remaining bytes)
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
    size_t pos = 1; // 跳过0xFF标识字节

    // error_code (2 bytes)
    err.error_code = read_uint16(data + pos);
    pos += 2;

    // sql_state_marker + sql_state (if CLIENT_PROTOCOL_41)
    if (capabilities & CLIENT_PROTOCOL_41) {
        if (pos + 6 > len) return std::unexpected(ParseError::kIncomplete);
        pos += 1; // '#' marker
        err.sql_state.assign(data + pos, 5);
        pos += 5;
    }

    // error_message (remaining bytes)
    if (pos < len) {
        err.error_message.assign(data + pos, len - pos);
    }

    return err;
}

std::expected<EofPacket, ParseError>
MysqlParser::parse_eof(const char* data, size_t len)
{
    if (len < 1) return std::unexpected(ParseError::kIncomplete);

    EofPacket eof;
    size_t pos = 1; // 跳过0xFE标识字节

    if (pos + 4 <= len) {
        eof.warnings = read_uint16(data + pos);
        pos += 2;
        eof.status_flags = read_uint16(data + pos);
        pos += 2;
    }

    return eof;
}

std::expected<ColumnDefinitionPacket, ParseError>
MysqlParser::parse_column_definition(const char* data, size_t len)
{
    ColumnDefinitionPacket col;
    size_t pos = 0;
    size_t consumed = 0;

    // catalog (len_enc_string)
    auto cat = read_len_enc_string(data + pos, len - pos, consumed);
    if (!cat) return std::unexpected(cat.error());
    col.catalog = std::move(cat.value());
    pos += consumed;

    // schema
    auto sch = read_len_enc_string(data + pos, len - pos, consumed);
    if (!sch) return std::unexpected(sch.error());
    col.schema = std::move(sch.value());
    pos += consumed;

    // table
    auto tbl = read_len_enc_string(data + pos, len - pos, consumed);
    if (!tbl) return std::unexpected(tbl.error());
    col.table = std::move(tbl.value());
    pos += consumed;

    // org_table
    auto otbl = read_len_enc_string(data + pos, len - pos, consumed);
    if (!otbl) return std::unexpected(otbl.error());
    col.org_table = std::move(otbl.value());
    pos += consumed;

    // name
    auto nm = read_len_enc_string(data + pos, len - pos, consumed);
    if (!nm) return std::unexpected(nm.error());
    col.name = std::move(nm.value());
    pos += consumed;

    // org_name
    auto onm = read_len_enc_string(data + pos, len - pos, consumed);
    if (!onm) return std::unexpected(onm.error());
    col.org_name = std::move(onm.value());
    pos += consumed;

    // fixed-length fields (0x0c length prefix)
    if (pos + 1 > len) return std::unexpected(ParseError::kIncomplete);
    pos += 1; // skip length of fixed-length fields (0x0c)

    if (pos + 12 > len) return std::unexpected(ParseError::kIncomplete);
    col.character_set = read_uint16(data + pos); pos += 2;
    col.column_length = read_uint32(data + pos); pos += 4;
    col.column_type = static_cast<uint8_t>(data[pos]); pos += 1;
    col.flags = read_uint16(data + pos); pos += 2;
    col.decimals = static_cast<uint8_t>(data[pos]); pos += 1;
    pos += 2; // filler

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
            // NULL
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

std::expected<std::vector<std::optional<std::string_view>>, ParseError>
MysqlParser::parse_text_row_view(const char* data, size_t len, size_t column_count)
{
    std::vector<std::optional<std::string_view>> row;
    row.reserve(column_count);
    size_t pos = 0;

    for (size_t i = 0; i < column_count; ++i) {
        if (pos >= len) return std::unexpected(ParseError::kIncomplete);

        if (static_cast<uint8_t>(data[pos]) == 0xFB) {
            // NULL
            row.push_back(std::nullopt);
            pos += 1;
        } else {
            size_t consumed = 0;
            auto val = read_len_enc_string_view(data + pos, len - pos, consumed);
            if (!val) return std::unexpected(val.error());
            row.push_back(val.value());
            pos += consumed;
        }
    }

    return row;
}

std::expected<std::vector<std::optional<std::string>>, ParseError>
MysqlParser::parse_binary_row(const char* data, size_t len, const std::vector<MysqlField>& fields)
{
    const size_t column_count = fields.size();
    const size_t null_bitmap_len = (column_count + 7 + 2) / 8;
    if (len < 1 + null_bitmap_len) {
        return std::unexpected(ParseError::kIncomplete);
    }
    if (static_cast<uint8_t>(data[0]) != 0x00) {
        return std::unexpected(ParseError::kInvalidFormat);
    }

    const auto* null_bitmap = reinterpret_cast<const uint8_t*>(data + 1);
    size_t pos = 1 + null_bitmap_len;

    std::vector<std::optional<std::string>> row;
    row.reserve(column_count);

    auto format_float = [](auto value) -> std::string {
        char buf[64];
        auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
        if (ec == std::errc{}) {
            return std::string(buf, static_cast<size_t>(ptr - buf));
        }
        return std::to_string(value);
    };

    for (size_t i = 0; i < column_count; ++i) {
        const size_t bit_index = i + 2;
        if ((null_bitmap[bit_index >> 3] & (1u << (bit_index & 7))) != 0) {
            row.push_back(std::nullopt);
            continue;
        }

        const MysqlFieldType type = fields[i].type();
        const bool is_unsigned = (fields[i].flags() & UNSIGNED_FLAG) != 0;

        switch (type) {
        case MysqlFieldType::NULL_TYPE:
            row.push_back(std::nullopt);
            break;

        case MysqlFieldType::TINY: {
            if (pos + 1 > len) return std::unexpected(ParseError::kIncomplete);
            const uint8_t raw = static_cast<uint8_t>(data[pos++]);
            if (is_unsigned) {
                row.emplace_back(std::to_string(static_cast<unsigned int>(raw)));
            } else {
                row.emplace_back(std::to_string(static_cast<int>(static_cast<int8_t>(raw))));
            }
            break;
        }

        case MysqlFieldType::SHORT:
        case MysqlFieldType::YEAR: {
            if (pos + 2 > len) return std::unexpected(ParseError::kIncomplete);
            const uint16_t raw = read_uint16(data + pos);
            pos += 2;
            if (is_unsigned || type == MysqlFieldType::YEAR) {
                row.emplace_back(std::to_string(raw));
            } else {
                row.emplace_back(std::to_string(static_cast<int16_t>(raw)));
            }
            break;
        }

        case MysqlFieldType::LONG:
        case MysqlFieldType::INT24: {
            if (pos + 4 > len) return std::unexpected(ParseError::kIncomplete);
            const uint32_t raw = read_uint32(data + pos);
            pos += 4;
            if (is_unsigned) {
                row.emplace_back(std::to_string(raw));
            } else {
                row.emplace_back(std::to_string(static_cast<int32_t>(raw)));
            }
            break;
        }

        case MysqlFieldType::LONGLONG: {
            if (pos + 8 > len) return std::unexpected(ParseError::kIncomplete);
            const uint64_t raw = read_uint64(data + pos);
            pos += 8;
            if (is_unsigned) {
                row.emplace_back(std::to_string(raw));
            } else {
                row.emplace_back(std::to_string(static_cast<int64_t>(raw)));
            }
            break;
        }

        case MysqlFieldType::FLOAT: {
            if (pos + 4 > len) return std::unexpected(ParseError::kIncomplete);
            const uint32_t bits = read_uint32(data + pos);
            pos += 4;
            float val = 0.0f;
            std::memcpy(&val, &bits, sizeof(val));
            row.emplace_back(format_float(val));
            break;
        }

        case MysqlFieldType::DOUBLE: {
            if (pos + 8 > len) return std::unexpected(ParseError::kIncomplete);
            const uint64_t bits = read_uint64(data + pos);
            pos += 8;
            double val = 0.0;
            std::memcpy(&val, &bits, sizeof(val));
            row.emplace_back(format_float(val));
            break;
        }

        case MysqlFieldType::DATE:
        case MysqlFieldType::DATETIME:
        case MysqlFieldType::TIMESTAMP: {
            if (pos + 1 > len) return std::unexpected(ParseError::kIncomplete);
            const uint8_t dlen = static_cast<uint8_t>(data[pos++]);
            if (pos + dlen > len) return std::unexpected(ParseError::kIncomplete);
            char buf[64];
            int n = 0;
            if (dlen == 0) {
                n = std::snprintf(buf, sizeof(buf),
                    type == MysqlFieldType::DATE ? "0000-00-00" : "0000-00-00 00:00:00");
            } else if (dlen >= 4) {
                const uint16_t year = read_uint16(data + pos);
                const uint8_t month = static_cast<uint8_t>(data[pos + 2]);
                const uint8_t day = static_cast<uint8_t>(data[pos + 3]);
                if (dlen >= 11) {
                    const uint8_t hour = static_cast<uint8_t>(data[pos + 4]);
                    const uint8_t minute = static_cast<uint8_t>(data[pos + 5]);
                    const uint8_t second = static_cast<uint8_t>(data[pos + 6]);
                    const uint32_t micro = read_uint32(data + pos + 7);
                    n = std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u.%06u",
                                      year, month, day, hour, minute, second, micro);
                } else if (dlen >= 7) {
                    const uint8_t hour = static_cast<uint8_t>(data[pos + 4]);
                    const uint8_t minute = static_cast<uint8_t>(data[pos + 5]);
                    const uint8_t second = static_cast<uint8_t>(data[pos + 6]);
                    n = std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u",
                                      year, month, day, hour, minute, second);
                } else {
                    n = std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u", year, month, day);
                }
            } else {
                return std::unexpected(ParseError::kInvalidFormat);
            }
            pos += dlen;
            row.emplace_back(std::string(buf, n > 0 ? static_cast<size_t>(n) : 0));
            break;
        }

        case MysqlFieldType::TIME: {
            if (pos + 1 > len) return std::unexpected(ParseError::kIncomplete);
            const uint8_t tlen = static_cast<uint8_t>(data[pos++]);
            if (pos + tlen > len) return std::unexpected(ParseError::kIncomplete);
            char buf[64];
            int n = 0;
            if (tlen == 0) {
                n = std::snprintf(buf, sizeof(buf), "00:00:00");
            } else if (tlen >= 8) {
                const bool negative = static_cast<uint8_t>(data[pos]) != 0;
                const uint32_t days = read_uint32(data + pos + 1);
                const uint8_t hour = static_cast<uint8_t>(data[pos + 5]);
                const uint8_t minute = static_cast<uint8_t>(data[pos + 6]);
                const uint8_t second = static_cast<uint8_t>(data[pos + 7]);
                const uint64_t total_hours = static_cast<uint64_t>(days) * 24ULL + hour;
                if (tlen >= 12) {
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
                return std::unexpected(ParseError::kInvalidFormat);
            }
            pos += tlen;
            row.emplace_back(std::string(buf, n > 0 ? static_cast<size_t>(n) : 0));
            break;
        }

        default: {
            size_t consumed = 0;
            auto val = read_len_enc_string_view(data + pos, len - pos, consumed);
            if (!val) return std::unexpected(val.error());
            const std::string_view view = val.value();
            row.emplace_back(std::string(view.data(), view.size()));
            pos += consumed;
            break;
        }
        }
    }

    return row;
}

std::expected<StmtPrepareOkPacket, ParseError>
MysqlParser::parse_stmt_prepare_ok(const char* data, size_t len)
{
    if (len < 12) return std::unexpected(ParseError::kIncomplete);

    StmtPrepareOkPacket pkt;
    size_t pos = 1; // 跳过0x00标识字节

    pkt.statement_id = read_uint32(data + pos); pos += 4;
    pkt.num_columns = read_uint16(data + pos); pos += 2;
    pkt.num_params = read_uint16(data + pos); pos += 2;
    pos += 1; // filler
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

template<StmtExecuteParamSpan ParamSpan>
std::string encode_stmt_execute_impl(uint32_t stmt_id,
                                  ParamSpan params,
                                  std::span<const uint8_t> param_types,
                                  uint8_t sequence_id)
{
    auto len_enc_size = [](size_t n) -> size_t {
        if (n < 251) return 1;
        if (n < (1ULL << 16)) return 3;
        if (n < (1ULL << 24)) return 4;
        return 9;
    };

    size_t payload_reserve = 10; // cmd(1) + stmt_id(4) + flags(1) + iteration_count(4)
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

    // statement_id (4 bytes)
    write_uint32(payload, stmt_id);

    // flags (1 byte) - CURSOR_TYPE_NO_CURSOR
    payload.push_back(0x00);

    // iteration_count (4 bytes) - always 1
    write_uint32(payload, 1);

    if (!params.empty()) {
        // NULL bitmap
        size_t null_bitmap_len = (params.size() + 7) / 8;
        const size_t null_bitmap_pos = payload.size();
        payload.append(null_bitmap_len, '\0');
        for (size_t i = 0; i < params.size(); ++i) {
            if (!params[i].has_value()) {
                payload[null_bitmap_pos + (i / 8)] |= static_cast<char>(1u << (i % 8));
            }
        }

        // new_params_bound_flag (1 byte)
        payload.push_back(0x01);

        // parameter types (2 bytes each)
        for (size_t i = 0; i < params.size(); ++i) {
            if (i < param_types.size()) {
                payload.push_back(static_cast<char>(param_types[i]));
            } else {
                payload.push_back(static_cast<char>(MysqlFieldType::VAR_STRING));
            }
            payload.push_back(0x00); // unsigned flag
        }

        // parameter values
        for (const auto& param : params) {
            if (param.has_value()) {
                write_len_enc_string(payload, std::string_view(*param));
            }
        }
    }

    if (payload.size() > MYSQL_MAX_PACKET_SIZE) {
        return {};
    }

    std::string packet;
    packet.reserve(MYSQL_PACKET_HEADER_SIZE + payload.size());
    write_uint24(packet, static_cast<uint32_t>(payload.size()));
    packet.push_back(static_cast<char>(sequence_id));
    packet.append(payload.data(), payload.size());
    return packet;
}

} // namespace

std::string MysqlEncoder::wrap_packet(std::string_view payload, uint8_t sequence_id)
{
    if (payload.size() > MYSQL_MAX_PACKET_SIZE) {
        return {};
    }

    std::string packet;
    packet.reserve(MYSQL_PACKET_HEADER_SIZE + payload.size());
    write_uint24(packet, static_cast<uint32_t>(payload.size()));
    packet.push_back(static_cast<char>(sequence_id));
    packet.append(payload.data(), payload.size());
    return packet;
}

std::string MysqlEncoder::encode_simple_command(CommandType cmd, std::string_view payload, uint8_t sequence_id)
{
    if (payload.size() > MYSQL_MAX_PACKET_SIZE - 1U) {
        return {};
    }

    const uint32_t payload_len = 1U + static_cast<uint32_t>(payload.size());
    std::string packet;
    packet.reserve(MYSQL_PACKET_HEADER_SIZE + payload_len);
    write_uint24(packet, payload_len);
    packet.push_back(static_cast<char>(sequence_id));
    packet.push_back(static_cast<char>(cmd));
    packet.append(payload.data(), payload.size());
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
    std::string payload;
    payload.reserve(128);

    // capability_flags (4 bytes)
    write_uint32(payload, resp.capability_flags);

    // max_packet_size (4 bytes)
    write_uint32(payload, resp.max_packet_size);

    // character_set (1 byte)
    payload.push_back(static_cast<char>(resp.character_set));

    // reserved (23 bytes, all 0x00)
    payload.append(23, '\0');

    // username (null-terminated)
    payload.append(resp.username);
    payload.push_back('\0');

    // auth_response
    if (resp.capability_flags & CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA) {
        write_len_enc_string(payload, resp.auth_response);
    } else if (resp.capability_flags & CLIENT_SECURE_CONNECTION) {
        payload.push_back(static_cast<char>(resp.auth_response.size()));
        payload.append(resp.auth_response);
    } else {
        payload.append(resp.auth_response);
        payload.push_back('\0');
    }

    // database (if CLIENT_CONNECT_WITH_DB)
    if (resp.capability_flags & CLIENT_CONNECT_WITH_DB) {
        payload.append(resp.database);
        payload.push_back('\0');
    }

    // auth_plugin_name (if CLIENT_PLUGIN_AUTH)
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
    return encode_stmt_execute_impl(stmt_id, params, param_types, sequence_id);
}

std::string MysqlEncoder::encode_stmt_execute(uint32_t stmt_id,
                                             std::span<const std::optional<std::string_view>> params,
                                             std::span<const uint8_t> param_types,
                                             uint8_t sequence_id)
{
    return encode_stmt_execute_impl(stmt_id, params, param_types, sequence_id);
}

std::string MysqlEncoder::encode_stmt_close(uint32_t stmt_id, uint8_t sequence_id)
{
    std::string payload;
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
