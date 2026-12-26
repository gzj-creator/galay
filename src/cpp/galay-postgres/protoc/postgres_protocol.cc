#include "postgres_protocol.h"

#include <array>
#include <bit>
#include <charconv>
#include <cstring>
#include <limits>
#include <utility>

namespace galay::postgres::protocol
{

namespace
{

bool has_embedded_null(std::string_view value) noexcept
{
    return value.find('\0') != std::string_view::npos;
}

bool valid_message_payload_size(size_t size) noexcept
{
    constexpr size_t kMaxPayload =
        static_cast<size_t>(std::numeric_limits<int32_t>::max()) - kLengthFieldSize;
    return size <= kMaxPayload;
}

void patch_int32_at(std::string& out, size_t offset, uint32_t value) noexcept
{
    out[offset]     = static_cast<char>((value >> 24) & 0xff);
    out[offset + 1] = static_cast<char>((value >> 16) & 0xff);
    out[offset + 2] = static_cast<char>((value >> 8) & 0xff);
    out[offset + 3] = static_cast<char>(value & 0xff);
}

void reserve_additional_geometric(std::string& out, size_t additional)
{
    const size_t needed = out.size() + additional;
    if (needed <= out.capacity()) {
        return;
    }
    const size_t doubled = out.capacity() > (std::numeric_limits<size_t>::max() / 2)
        ? std::numeric_limits<size_t>::max()
        : out.capacity() * 2;
    out.reserve(std::max({needed, doubled, size_t{64}}));
}

int16_t read_signed_int16(const char* data) noexcept
{
    return std::bit_cast<int16_t>(read_int16(data));
}

int32_t read_signed_int32(const char* data) noexcept
{
    return std::bit_cast<int32_t>(read_int32(data));
}

std::expected<void, ParseError> parse_empty_payload(size_t length)
{
    if (length != 0) {
        return std::unexpected(ParseError::kInvalidLength);
    }
    return {};
}

template <typename ParameterSpan>
bool encode_bind_into_impl(std::string& out,
                           std::string_view portal_name,
                           std::string_view statement_name,
                           ParameterSpan parameters)
{
    if (has_embedded_null(portal_name) || has_embedded_null(statement_name) ||
        parameters.size() > static_cast<size_t>(std::numeric_limits<int16_t>::max())) {
        return false;
    }

    size_t payload_size = portal_name.size() + 1 + statement_name.size() + 1 + 2 + 2 + 2;
    for (const auto& parameter : parameters) {
        if (!parameter.has_value()) {
            payload_size += 4;
            continue;
        }
        const std::string_view value = *parameter;
        if (value.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max()) ||
            payload_size > std::numeric_limits<size_t>::max() - (4 + value.size())) {
            return false;
        }
        payload_size += 4 + value.size();
    }
    if (!valid_message_payload_size(payload_size)) {
        return false;
    }

    const size_t total_msg = kMessageHeaderSize + payload_size;
    reserve_additional_geometric(out, total_msg);
    out.push_back(kMsgBind);
    write_int32(out, static_cast<uint32_t>(kLengthFieldSize + payload_size));
    write_c_string(out, portal_name);
    write_c_string(out, statement_name);
    write_int16(out, 0);
    write_int16(out, static_cast<uint16_t>(parameters.size()));
    for (const auto& parameter : parameters) {
        if (!parameter.has_value()) {
            write_int32(out, std::numeric_limits<uint32_t>::max());
            continue;
        }
        const std::string_view value = *parameter;
        write_int32(out, static_cast<uint32_t>(value.size()));
        out.append(value.data(), value.size());
    }
    write_int16(out, 0);
    return true;
}

struct ArenaCheckpoint
{
    size_t cells_size = 0;
    size_t blocks_size = 0;
    size_t last_block_size = 0;

    static ArenaCheckpoint capture(const detail::PostgresResultArena& arena) noexcept
    {
        return ArenaCheckpoint{
            arena.cells.size(),
            arena.blocks.size(),
            arena.blocks.empty() ? 0 : arena.blocks.back().size()
        };
    }

    void rollback(detail::PostgresResultArena& arena) const noexcept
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

} // namespace

uint16_t read_int16(const char* data) noexcept
{
    return (static_cast<uint16_t>(static_cast<uint8_t>(data[0])) << 8) |
           static_cast<uint8_t>(data[1]);
}

uint32_t read_int32(const char* data) noexcept
{
    return (static_cast<uint32_t>(static_cast<uint8_t>(data[0])) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(data[1])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(data[2])) << 8) |
           static_cast<uint8_t>(data[3]);
}

void write_int16(std::string& output, uint16_t value)
{
    output.push_back(static_cast<char>((value >> 8) & 0xff));
    output.push_back(static_cast<char>(value & 0xff));
}

void write_int32(std::string& output, uint32_t value)
{
    output.push_back(static_cast<char>((value >> 24) & 0xff));
    output.push_back(static_cast<char>((value >> 16) & 0xff));
    output.push_back(static_cast<char>((value >> 8) & 0xff));
    output.push_back(static_cast<char>(value & 0xff));
}

std::expected<std::string, ParseError> read_c_string(const char* data,
                                                     size_t length,
                                                     size_t& consumed)
{
    if (length == 0) {
        return std::unexpected(ParseError::kIncomplete);
    }
    const void* terminator = std::memchr(data, '\0', length);
    if (terminator == nullptr) {
        return std::unexpected(ParseError::kIncomplete);
    }
    const auto* end = static_cast<const char*>(terminator);
    const size_t string_length = static_cast<size_t>(end - data);
    consumed = string_length + 1;
    return std::string(data, string_length);
}

void write_c_string(std::string& output, std::string_view value)
{
    output.append(value.data(), value.size());
    output.push_back('\0');
}

std::expected<MessageHeader, ParseError>
PostgresParser::parse_header(const char* data, size_t length) const
{
    if (length < kMessageHeaderSize) {
        return std::unexpected(ParseError::kIncomplete);
    }
    const uint32_t message_length = read_int32(data + 1);
    if (message_length < kLengthFieldSize ||
        message_length > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
        return std::unexpected(ParseError::kInvalidLength);
    }
    return MessageHeader{.type = data[0], .length = message_length};
}

std::expected<MessageView, ParseError>
PostgresParser::extract_message(const char* data, size_t length) const
{
    auto header = parse_header(data, length);
    if (!header) {
        return std::unexpected(header.error());
    }
    const size_t total_length = 1 + static_cast<size_t>(header->length);
    if (length < total_length) {
        return std::unexpected(ParseError::kIncomplete);
    }
    return MessageView{
        .payload = data + kMessageHeaderSize,
        .consumed = total_length,
        .payload_len = header->length - static_cast<uint32_t>(kLengthFieldSize),
        .type = header->type,
    };
}

std::expected<AuthenticationRequest, ParseError>
PostgresParser::parse_authentication_request(const char* data, size_t length) const
{
    if (length < 4) {
        return std::unexpected(ParseError::kIncomplete);
    }

    const uint32_t raw_kind = read_int32(data);
    AuthenticationRequest request;
    switch (raw_kind) {
    case 0: request.kind = AuthRequestKind::Ok; break;
    case 2: request.kind = AuthRequestKind::KerberosV5; break;
    case 3: request.kind = AuthRequestKind::CleartextPassword; break;
    case 5: request.kind = AuthRequestKind::Md5Password; break;
    case 7: request.kind = AuthRequestKind::Gss; break;
    case 8: request.kind = AuthRequestKind::GssContinue; break;
    case 9: request.kind = AuthRequestKind::Sspi; break;
    case 10: request.kind = AuthRequestKind::Sasl; break;
    case 11: request.kind = AuthRequestKind::SaslContinue; break;
    case 12: request.kind = AuthRequestKind::SaslFinal; break;
    default: return std::unexpected(ParseError::kInvalidType);
    }

    if (request.kind == AuthRequestKind::Sasl) {
        size_t position = 4;
        while (position < length) {
            size_t consumed = 0;
            auto mechanism = read_c_string(data + position, length - position, consumed);
            if (!mechanism) {
                return std::unexpected(mechanism.error());
            }
            position += consumed;
            if (mechanism->empty()) {
                if (request.mechanisms.empty() || position != length) {
                    return std::unexpected(ParseError::kInvalidFormat);
                }
                return request;
            }
            request.mechanisms.push_back(std::move(*mechanism));
        }
        return std::unexpected(ParseError::kIncomplete);
    }

    if (request.kind == AuthRequestKind::SaslContinue ||
        request.kind == AuthRequestKind::SaslFinal ||
        request.kind == AuthRequestKind::GssContinue) {
        request.data.assign(data + 4, length - 4);
        return request;
    }

    const size_t expected_length = request.kind == AuthRequestKind::Md5Password ? 8 : 4;
    if (length != expected_length) {
        return std::unexpected(ParseError::kInvalidLength);
    }
    if (request.kind == AuthRequestKind::Md5Password) {
        request.data.assign(data + 4, 4);
    }
    return request;
}

std::expected<ErrorFields, ParseError>
PostgresParser::parse_error_response(const char* data, size_t length) const
{
    if (length == 0) {
        return std::unexpected(ParseError::kIncomplete);
    }

    ErrorFields fields;
    std::array<bool, 256> seen{};
    bool has_nonlocalized_severity = false;
    size_t position = 0;
    while (position < length) {
        const auto tag = static_cast<uint8_t>(data[position++]);
        if (tag == 0) {
            if (position != length) {
                return std::unexpected(ParseError::kInvalidFormat);
            }
            return fields;
        }
        if (seen[tag]) {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        seen[tag] = true;

        size_t consumed = 0;
        auto value = read_c_string(data + position, length - position, consumed);
        if (!value) {
            return std::unexpected(value.error());
        }
        position += consumed;

        switch (static_cast<char>(tag)) {
        case 'S':
            if (!has_nonlocalized_severity) fields.severity = std::move(*value);
            break;
        case 'V': fields.severity = std::move(*value); has_nonlocalized_severity = true; break;
        case 'C': fields.sql_state = std::move(*value); break;
        case 'M': fields.message = std::move(*value); break;
        case 'D': fields.detail = std::move(*value); break;
        case 'H': fields.hint = std::move(*value); break;
        case 'P': fields.position = std::move(*value); break;
        case 'p': fields.internal_position = std::move(*value); break;
        case 'q': fields.internal_query = std::move(*value); break;
        case 'W': fields.where = std::move(*value); break;
        case 's': fields.schema_name = std::move(*value); break;
        case 't': fields.table_name = std::move(*value); break;
        case 'c': fields.column_name = std::move(*value); break;
        case 'd': fields.data_type_name = std::move(*value); break;
        case 'n': fields.constraint_name = std::move(*value); break;
        case 'F': fields.file = std::move(*value); break;
        case 'L': fields.line = std::move(*value); break;
        case 'R': fields.routine = std::move(*value); break;
        default: break;
        }
    }
    return std::unexpected(ParseError::kIncomplete);
}

std::expected<std::vector<RowDescriptionField>, ParseError>
PostgresParser::parse_row_description(const char* data, size_t length) const
{
    if (length < 2) {
        return std::unexpected(ParseError::kIncomplete);
    }
    const int16_t signed_count = read_signed_int16(data);
    if (signed_count < 0) {
        return std::unexpected(ParseError::kInvalidLength);
    }
    const size_t count = static_cast<size_t>(signed_count);
    if (count > (length - 2) / 19) {
        return std::unexpected(ParseError::kIncomplete);
    }

    std::vector<RowDescriptionField> fields;
    fields.reserve(count);
    size_t position = 2;
    for (size_t index = 0; index < count; ++index) {
        size_t consumed = 0;
        auto name = read_c_string(data + position, length - position, consumed);
        if (!name) {
            return std::unexpected(name.error());
        }
        position += consumed;
        if (length - position < 18) {
            return std::unexpected(ParseError::kIncomplete);
        }

        RowDescriptionField field;
        field.name = std::move(*name);
        field.table_oid = read_int32(data + position); position += 4;
        field.column_index = read_signed_int16(data + position); position += 2;
        field.type_oid = read_int32(data + position); position += 4;
        field.type_size = read_signed_int16(data + position); position += 2;
        field.type_modifier = read_signed_int32(data + position); position += 4;
        field.format = read_signed_int16(data + position); position += 2;
        if (field.format != 0 && field.format != 1) {
            return std::unexpected(ParseError::kInvalidFormat);
        }
        fields.push_back(std::move(field));
    }
    if (position != length) {
        return std::unexpected(ParseError::kInvalidLength);
    }
    return fields;
}

namespace
{

template <typename Value>
std::expected<std::vector<std::optional<Value>>, ParseError>
parse_data_row_values(const char* data, size_t length)
{
    if (length < 2) {
        return std::unexpected(ParseError::kIncomplete);
    }
    const int16_t signed_count = read_signed_int16(data);
    if (signed_count < 0) {
        return std::unexpected(ParseError::kInvalidLength);
    }
    const size_t count = static_cast<size_t>(signed_count);
    if (count > (length - 2) / 4) {
        return std::unexpected(ParseError::kIncomplete);
    }

    std::vector<std::optional<Value>> values(count);
    size_t position = 2;
    for (size_t index = 0; index < count; ++index) {
        if (length - position < 4) {
            return std::unexpected(ParseError::kIncomplete);
        }
        const int32_t value_length = read_signed_int32(data + position);
        position += 4;
        if (value_length == -1) {
            continue;
        }
        if (value_length < -1) {
            return std::unexpected(ParseError::kInvalidLength);
        }
        const size_t value_size = static_cast<size_t>(value_length);
        if (value_size > length - position) {
            return std::unexpected(ParseError::kIncomplete);
        }
        values[index].emplace(data + position, value_size);
        position += value_size;
    }
    if (position != length) {
        return std::unexpected(ParseError::kInvalidLength);
    }
    return values;
}

} // namespace

std::expected<std::vector<std::optional<std::string_view>>, ParseError>
PostgresParser::parse_data_row_view(const char* data, size_t length) const
{
    std::vector<std::optional<std::string_view>> values;
    auto parsed = parse_data_row_view_into(data, length, values);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    return values;
}

std::expected<void, ParseError>
PostgresParser::parse_data_row_view_into(
    const char* data,
    size_t length,
    std::vector<std::optional<std::string_view>>& out) const
{
    if (length < 2) {
        return std::unexpected(ParseError::kIncomplete);
    }
    const int16_t signed_count = read_signed_int16(data);
    if (signed_count < 0) {
        return std::unexpected(ParseError::kInvalidLength);
    }
    const size_t count = static_cast<size_t>(signed_count);
    if (count > (length - 2) / 4) {
        return std::unexpected(ParseError::kIncomplete);
    }

    out.clear();
    if (out.capacity() < count) {
        out.reserve(count);
    }
    size_t position = 2;
    for (size_t index = 0; index < count; ++index) {
        if (length - position < 4) {
            out.clear();
            return std::unexpected(ParseError::kIncomplete);
        }
        const int32_t value_length = read_signed_int32(data + position);
        position += 4;
        if (value_length == -1) {
            out.emplace_back(std::nullopt);
            continue;
        }
        if (value_length < -1) {
            out.clear();
            return std::unexpected(ParseError::kInvalidLength);
        }
        const size_t value_size = static_cast<size_t>(value_length);
        if (value_size > length - position) {
            out.clear();
            return std::unexpected(ParseError::kIncomplete);
        }
        out.emplace_back(std::string_view(data + position, value_size));
        position += value_size;
    }
    if (position != length) {
        out.clear();
        return std::unexpected(ParseError::kInvalidLength);
    }
    return {};
}

std::expected<PostgresRow, ParseError>
PostgresParser::parse_data_row(const char* data, size_t length) const
{
    auto values = parse_data_row_values<std::string>(data, length);
    if (!values) {
        return std::unexpected(values.error());
    }
    return PostgresRow(std::move(*values));
}

std::expected<void, ParseError>
PostgresParser::parse_data_row_into_result(const char* data,
                                           size_t length,
                                           PostgresResultSet& result) const
{
    if (length < 2) {
        return std::unexpected(ParseError::kIncomplete);
    }
    const int16_t signed_count = read_signed_int16(data);
    if (signed_count < 0) {
        return std::unexpected(ParseError::kInvalidLength);
    }
    const size_t count = static_cast<size_t>(signed_count);
    if (result.field_count() != 0 && count != result.field_count()) {
        return std::unexpected(ParseError::kInvalidFormat);
    }
    if (count > (length - 2) / 4) {
        return std::unexpected(ParseError::kIncomplete);
    }

    auto& arena = result.ensure_arena();
    const ArenaCheckpoint ckpt = ArenaCheckpoint::capture(arena);
    const uint32_t row_offset = static_cast<uint32_t>(arena.cells.size());

    size_t position = 2;
    for (size_t index = 0; index < count; ++index) {
        if (length - position < 4) {
            ckpt.rollback(arena);
            return std::unexpected(ParseError::kIncomplete);
        }
        const int32_t value_length = read_signed_int32(data + position);
        position += 4;
        if (value_length == -1) {
            arena.append_null();
            continue;
        }
        if (value_length < -1) {
            ckpt.rollback(arena);
            return std::unexpected(ParseError::kInvalidLength);
        }
        const size_t value_size = static_cast<size_t>(value_length);
        if (value_size > length - position) {
            ckpt.rollback(arena);
            return std::unexpected(ParseError::kIncomplete);
        }
        arena.append_bytes(data + position, value_size);
        position += value_size;
    }
    if (position != length) {
        ckpt.rollback(arena);
        return std::unexpected(ParseError::kInvalidLength);
    }
    result.commit_arena_row(row_offset, static_cast<uint32_t>(count));
    return {};
}

std::expected<CommandCompleteInfo, ParseError>
PostgresParser::parse_command_complete(const char* data, size_t length) const
{
    size_t consumed = 0;
    auto tag = read_c_string(data, length, consumed);
    if (!tag) {
        return std::unexpected(tag.error());
    }
    if (consumed != length || tag->empty()) {
        return std::unexpected(ParseError::kInvalidFormat);
    }

    CommandCompleteInfo info;
    info.tag = std::move(*tag);
    const size_t separator = info.tag.rfind(' ');
    const std::string_view numeric = separator == std::string::npos
        ? std::string_view(info.tag)
        : std::string_view(info.tag).substr(separator + 1);
    uint64_t affected_rows = 0;
    const auto parsed = std::from_chars(numeric.data(),
                                        numeric.data() + numeric.size(),
                                        affected_rows);
    if (parsed.ec == std::errc{} && parsed.ptr == numeric.data() + numeric.size()) {
        info.affected_rows = affected_rows;
    }
    return info;
}

std::expected<ReadyForQueryInfo, ParseError>
PostgresParser::parse_ready_for_query(const char* data, size_t length) const
{
    if (length < 1) {
        return std::unexpected(ParseError::kIncomplete);
    }
    if (length != 1) {
        return std::unexpected(ParseError::kInvalidLength);
    }
    if (data[0] != 'I' && data[0] != 'T' && data[0] != 'E') {
        return std::unexpected(ParseError::kInvalidFormat);
    }
    return ReadyForQueryInfo{.transaction_status = data[0]};
}

std::expected<ParameterStatusInfo, ParseError>
PostgresParser::parse_parameter_status(const char* data, size_t length) const
{
    size_t first_consumed = 0;
    auto name = read_c_string(data, length, first_consumed);
    if (!name) {
        return std::unexpected(name.error());
    }
    size_t second_consumed = 0;
    auto value = read_c_string(data + first_consumed,
                               length - first_consumed,
                               second_consumed);
    if (!value) {
        return std::unexpected(value.error());
    }
    if (first_consumed + second_consumed != length || name->empty()) {
        return std::unexpected(ParseError::kInvalidFormat);
    }
    return ParameterStatusInfo{.name = std::move(*name), .value = std::move(*value)};
}

std::expected<BackendKeyDataInfo, ParseError>
PostgresParser::parse_backend_key_data(const char* data, size_t length) const
{
    if (length < 8) {
        return std::unexpected(ParseError::kIncomplete);
    }
    if (length != 8) {
        return std::unexpected(ParseError::kInvalidLength);
    }
    return BackendKeyDataInfo{
        .process_id = read_int32(data),
        .secret_key = read_int32(data + 4),
    };
}

std::expected<NotificationResponseInfo, ParseError>
PostgresParser::parse_notification_response(const char* data, size_t length) const
{
    if (length < 6) {
        return std::unexpected(ParseError::kIncomplete);
    }
    const uint32_t pid = read_int32(data);
    size_t pos = 4;
    size_t c1 = 0;
    auto channel = read_c_string(data + pos, length - pos, c1);
    if (!channel) {
        return std::unexpected(channel.error());
    }
    pos += c1;
    size_t c2 = 0;
    auto payload = read_c_string(data + pos, length - pos, c2);
    if (!payload) {
        return std::unexpected(payload.error());
    }
    pos += c2;
    if (pos != length || channel->empty()) {
        return std::unexpected(ParseError::kInvalidFormat);
    }
    return NotificationResponseInfo{
        .process_id = pid,
        .channel = std::move(*channel),
        .payload = std::move(*payload),
    };
}

std::expected<std::vector<uint32_t>, ParseError>
PostgresParser::parse_parameter_description(const char* data, size_t length) const
{
    if (length < 2) {
        return std::unexpected(ParseError::kIncomplete);
    }
    const int16_t signed_count = read_signed_int16(data);
    if (signed_count < 0) {
        return std::unexpected(ParseError::kInvalidLength);
    }
    const size_t count = static_cast<size_t>(signed_count);
    if (count > (length - 2) / 4) {
        return std::unexpected(ParseError::kIncomplete);
    }
    if (length != 2 + count * 4) {
        return std::unexpected(ParseError::kInvalidLength);
    }

    std::vector<uint32_t> oids;
    oids.reserve(count);
    size_t position = 2;
    for (size_t index = 0; index < count; ++index) {
        oids.push_back(read_int32(data + position));
        position += 4;
    }
    return oids;
}

std::expected<void, ParseError>
PostgresParser::parse_parse_complete(const char*, size_t length) const
{
    return parse_empty_payload(length);
}

std::expected<void, ParseError>
PostgresParser::parse_bind_complete(const char*, size_t length) const
{
    return parse_empty_payload(length);
}

std::expected<void, ParseError>
PostgresParser::parse_close_complete(const char*, size_t length) const
{
    return parse_empty_payload(length);
}

std::expected<void, ParseError>
PostgresParser::parse_no_data(const char*, size_t length) const
{
    return parse_empty_payload(length);
}

std::expected<void, ParseError>
PostgresParser::parse_portal_suspended(const char*, size_t length) const
{
    return parse_empty_payload(length);
}

std::expected<bool, ParseError>
PostgresParser::parse_ssl_response(char response_byte) const noexcept
{
    if (response_byte == 'S') {
        return true;
    }
    if (response_byte == 'N') {
        return false;
    }
    return std::unexpected(ParseError::kInvalidType);
}

// ======================== PostgresEncoder Single-Buffer APIs ========================

bool PostgresEncoder::encode_query_into(std::string& out, std::string_view sql) const
{
    if (has_embedded_null(sql) || !valid_message_payload_size(sql.size() + 1)) {
        return false;
    }
    const size_t payload_size = sql.size() + 1;
    reserve_additional_geometric(out, kMessageHeaderSize + payload_size);
    out.push_back(kMsgQuery);
    write_int32(out, static_cast<uint32_t>(kLengthFieldSize + payload_size));
    out.append(sql.data(), sql.size());
    out.push_back('\0');
    return true;
}

bool PostgresEncoder::encode_terminate_into(std::string& out) const
{
    static constexpr char kTerminateBytes[5] = {kMsgTerminate, 0, 0, 0, 4};
    out.append(kTerminateBytes, sizeof(kTerminateBytes));
    return true;
}

bool PostgresEncoder::encode_parse_into(std::string& out,
                                        std::string_view statement_name,
                                        std::string_view sql,
                                        std::span<const uint32_t> parameter_type_oids) const
{
    if (has_embedded_null(statement_name) || has_embedded_null(sql) ||
        parameter_type_oids.size() > static_cast<size_t>(std::numeric_limits<int16_t>::max())) {
        return false;
    }
    const size_t payload_size =
        statement_name.size() + 1 + sql.size() + 1 + 2 + parameter_type_oids.size() * 4;
    if (!valid_message_payload_size(payload_size)) {
        return false;
    }
    reserve_additional_geometric(out, kMessageHeaderSize + payload_size);
    out.push_back(kMsgParse);
    write_int32(out, static_cast<uint32_t>(kLengthFieldSize + payload_size));
    write_c_string(out, statement_name);
    write_c_string(out, sql);
    write_int16(out, static_cast<uint16_t>(parameter_type_oids.size()));
    for (uint32_t oid : parameter_type_oids) {
        write_int32(out, oid);
    }
    return true;
}

bool PostgresEncoder::encode_bind_into(
    std::string& out,
    std::string_view portal_name,
    std::string_view statement_name,
    std::span<const std::optional<std::string_view>> parameters) const
{
    return encode_bind_into_impl(out, portal_name, statement_name, parameters);
}

bool PostgresEncoder::encode_bind_into(
    std::string& out,
    std::string_view portal_name,
    std::string_view statement_name,
    std::span<const std::optional<std::string>> parameters) const
{
    return encode_bind_into_impl(out, portal_name, statement_name, parameters);
}

bool PostgresEncoder::encode_describe_statement_into(std::string& out,
                                                     std::string_view statement_name) const
{
    if (has_embedded_null(statement_name) || !valid_message_payload_size(statement_name.size() + 2)) {
        return false;
    }
    const size_t payload_size = statement_name.size() + 2;
    reserve_additional_geometric(out, kMessageHeaderSize + payload_size);
    out.push_back(kMsgDescribe);
    write_int32(out, static_cast<uint32_t>(kLengthFieldSize + payload_size));
    out.push_back('S');
    write_c_string(out, statement_name);
    return true;
}

bool PostgresEncoder::encode_describe_portal_into(std::string& out,
                                                  std::string_view portal_name) const
{
    if (has_embedded_null(portal_name) || !valid_message_payload_size(portal_name.size() + 2)) {
        return false;
    }
    const size_t payload_size = portal_name.size() + 2;
    reserve_additional_geometric(out, kMessageHeaderSize + payload_size);
    out.push_back(kMsgDescribe);
    write_int32(out, static_cast<uint32_t>(kLengthFieldSize + payload_size));
    out.push_back('P');
    write_c_string(out, portal_name);
    return true;
}

bool PostgresEncoder::encode_execute_into(std::string& out,
                                          std::string_view portal_name,
                                          uint32_t max_rows) const
{
    if (has_embedded_null(portal_name) ||
        max_rows > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()) ||
        !valid_message_payload_size(portal_name.size() + 5)) {
        return false;
    }
    const size_t payload_size = portal_name.size() + 5;
    reserve_additional_geometric(out, kMessageHeaderSize + payload_size);
    out.push_back(kMsgExecute);
    write_int32(out, static_cast<uint32_t>(kLengthFieldSize + payload_size));
    write_c_string(out, portal_name);
    write_int32(out, max_rows);
    return true;
}

bool PostgresEncoder::encode_sync_into(std::string& out) const
{
    static constexpr char kSyncBytes[5] = {kMsgSync, 0, 0, 0, 4};
    out.append(kSyncBytes, sizeof(kSyncBytes));
    return true;
}

bool PostgresEncoder::encode_close_statement_into(std::string& out,
                                                  std::string_view statement_name) const
{
    if (has_embedded_null(statement_name) || !valid_message_payload_size(statement_name.size() + 2)) {
        return false;
    }
    const size_t payload_size = statement_name.size() + 2;
    reserve_additional_geometric(out, kMessageHeaderSize + payload_size);
    out.push_back(kMsgClose);
    write_int32(out, static_cast<uint32_t>(kLengthFieldSize + payload_size));
    out.push_back('S');
    write_c_string(out, statement_name);
    return true;
}

bool PostgresEncoder::encode_close_portal_into(std::string& out,
                                               std::string_view portal_name) const
{
    if (has_embedded_null(portal_name) || !valid_message_payload_size(portal_name.size() + 2)) {
        return false;
    }
    const size_t payload_size = portal_name.size() + 2;
    reserve_additional_geometric(out, kMessageHeaderSize + payload_size);
    out.push_back(kMsgClose);
    write_int32(out, static_cast<uint32_t>(kLengthFieldSize + payload_size));
    out.push_back('P');
    write_c_string(out, portal_name);
    return true;
}

// ======================== PostgresEncoder Value APIs ========================

std::string PostgresEncoder::wrap_message(char type, std::string_view payload) const
{
    if (!valid_message_payload_size(payload.size())) {
        return {};
    }
    std::string message;
    message.reserve(1 + kLengthFieldSize + payload.size());
    message.push_back(type);
    write_int32(message, static_cast<uint32_t>(kLengthFieldSize + payload.size()));
    message.append(payload.data(), payload.size());
    return message;
}

std::string PostgresEncoder::encode_ssl_request() const
{
    std::string message;
    message.reserve(8);
    write_int32(message, 8);
    write_int32(message, kSslRequestCode);
    return message;
}

std::string PostgresEncoder::encode_startup_message(const PostgresConfig& config) const
{
    if (config.username.empty() || has_embedded_null(config.username) ||
        has_embedded_null(config.database) || has_embedded_null(config.application_name)) {
        return {};
    }

    std::string message;
    message.reserve(64 + config.username.size() + config.database.size() + config.application_name.size());
    write_int32(message, 0); // length placeholder
    write_int32(message, kProtocolVersion3);
    write_c_string(message, "user");
    write_c_string(message, config.username);
    if (!config.database.empty()) {
        write_c_string(message, "database");
        write_c_string(message, config.database);
    }
    if (!config.application_name.empty()) {
        write_c_string(message, "application_name");
        write_c_string(message, config.application_name);
    }
    message.push_back('\0');

    if (message.size() > kMaxStartupPacketLength ||
        message.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        return {};
    }
    patch_int32_at(message, 0, static_cast<uint32_t>(message.size()));
    return message;
}

std::string PostgresEncoder::encode_sasl_initial_response(std::string_view mechanism,
                                                          std::string_view client_first) const
{
    if (mechanism.empty() || has_embedded_null(mechanism) ||
        client_first.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        return {};
    }
    const size_t payload_size = mechanism.size() + 1 + 4 + client_first.size();
    if (!valid_message_payload_size(payload_size)) {
        return {};
    }
    std::string message;
    message.reserve(kMessageHeaderSize + payload_size);
    message.push_back(kMsgPassword);
    write_int32(message, static_cast<uint32_t>(kLengthFieldSize + payload_size));
    write_c_string(message, mechanism);
    write_int32(message, static_cast<uint32_t>(client_first.size()));
    message.append(client_first.data(), client_first.size());
    return message;
}

std::string PostgresEncoder::encode_sasl_response(std::string_view client_final) const
{
    return wrap_message(kMsgPassword, client_final);
}

std::string PostgresEncoder::encode_password_message(std::string_view password) const
{
    if (has_embedded_null(password) || !valid_message_payload_size(password.size() + 1)) {
        return {};
    }
    const size_t payload_size = password.size() + 1;
    std::string message;
    message.reserve(kMessageHeaderSize + payload_size);
    message.push_back(kMsgPassword);
    write_int32(message, static_cast<uint32_t>(kLengthFieldSize + payload_size));
    message.append(password.data(), password.size());
    message.push_back('\0');
    return message;
}

std::string PostgresEncoder::encode_query(std::string_view sql) const
{
    std::string out;
    if (!encode_query_into(out, sql)) {
        return {};
    }
    return out;
}

std::string PostgresEncoder::encode_terminate() const
{
    std::string out;
    out.reserve(5);
    (void)encode_terminate_into(out);
    return out;
}

std::string PostgresEncoder::encode_parse(std::string_view statement_name,
                                          std::string_view sql,
                                          std::span<const uint32_t> parameter_type_oids) const
{
    std::string out;
    if (!encode_parse_into(out, statement_name, sql, parameter_type_oids)) {
        return {};
    }
    return out;
}

std::string PostgresEncoder::encode_bind(
    std::string_view portal_name,
    std::string_view statement_name,
    std::span<const std::optional<std::string_view>> parameters) const
{
    std::string out;
    if (!encode_bind_into(out, portal_name, statement_name, parameters)) {
        return {};
    }
    return out;
}

std::string PostgresEncoder::encode_bind(
    std::string_view portal_name,
    std::string_view statement_name,
    std::span<const std::optional<std::string>> parameters) const
{
    std::string out;
    if (!encode_bind_into(out, portal_name, statement_name, parameters)) {
        return {};
    }
    return out;
}

std::string PostgresEncoder::encode_describe_statement(std::string_view statement_name) const
{
    std::string out;
    if (!encode_describe_statement_into(out, statement_name)) {
        return {};
    }
    return out;
}

std::string PostgresEncoder::encode_describe_portal(std::string_view portal_name) const
{
    std::string out;
    if (!encode_describe_portal_into(out, portal_name)) {
        return {};
    }
    return out;
}

std::string PostgresEncoder::encode_execute(std::string_view portal_name,
                                            uint32_t max_rows) const
{
    std::string out;
    if (!encode_execute_into(out, portal_name, max_rows)) {
        return {};
    }
    return out;
}

std::string PostgresEncoder::encode_sync() const
{
    std::string out;
    out.reserve(5);
    (void)encode_sync_into(out);
    return out;
}

std::string PostgresEncoder::encode_bind_describe_execute_sync(
    std::string_view statement_name,
    std::span<const std::optional<std::string_view>> parameters) const
{
    static constexpr char kDescribeExecuteSyncTail[22] = {
        kMsgDescribe, 0, 0, 0, 6, 'P', 0,
        kMsgExecute,  0, 0, 0, 9, 0, 0, 0, 0, 0,
        kMsgSync,     0, 0, 0, 4,
    };
    std::string packet;
    packet.reserve(32 + statement_name.size() + parameters.size() * 8 + sizeof(kDescribeExecuteSyncTail));
    if (!encode_bind_into(packet, {}, statement_name, parameters)) {
        return {};
    }
    packet.append(kDescribeExecuteSyncTail, sizeof(kDescribeExecuteSyncTail));
    return packet;
}

std::string PostgresEncoder::encode_bind_describe_execute_sync(
    std::string_view statement_name,
    std::span<const std::optional<std::string>> parameters) const
{
    static constexpr char kDescribeExecuteSyncTail[22] = {
        kMsgDescribe, 0, 0, 0, 6, 'P', 0,
        kMsgExecute,  0, 0, 0, 9, 0, 0, 0, 0, 0,
        kMsgSync,     0, 0, 0, 4,
    };
    std::string packet;
    packet.reserve(32 + statement_name.size() + parameters.size() * 8 + sizeof(kDescribeExecuteSyncTail));
    if (!encode_bind_into(packet, {}, statement_name, parameters)) {
        return {};
    }
    packet.append(kDescribeExecuteSyncTail, sizeof(kDescribeExecuteSyncTail));
    return packet;
}

std::string PostgresEncoder::encode_bind_execute_sync(
    std::string_view statement_name,
    std::span<const std::optional<std::string_view>> parameters) const
{
    static constexpr char kExecuteSyncTail[15] = {
        kMsgExecute,  0, 0, 0, 9, 0, 0, 0, 0, 0,
        kMsgSync,     0, 0, 0, 4,
    };
    std::string packet;
    packet.reserve(32 + statement_name.size() + parameters.size() * 8 + sizeof(kExecuteSyncTail));
    if (!encode_bind_into(packet, {}, statement_name, parameters)) {
        return {};
    }
    packet.append(kExecuteSyncTail, sizeof(kExecuteSyncTail));
    return packet;
}

std::string PostgresEncoder::encode_close_statement(std::string_view statement_name) const
{
    std::string out;
    if (!encode_close_statement_into(out, statement_name)) {
        return {};
    }
    return out;
}

std::string PostgresEncoder::encode_close_portal(std::string_view portal_name) const
{
    std::string out;
    if (!encode_close_portal_into(out, portal_name)) {
        return {};
    }
    return out;
}

} // namespace galay::postgres::protocol
