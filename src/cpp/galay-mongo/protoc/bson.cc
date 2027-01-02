#include "bson.h"
#include "../base/wire_codec.h"

#include <array>
#include <charconv>
#include <cstring>
#include <limits>
#include <new>

namespace galay::mongo::protocol
{

namespace
{

std::expected<int32_t, std::string> validate_bson_container_frame(const char* data,
                                                                  size_t len,
                                                                  size_t depth)
{
    if (depth > BsonCodec::kMaxBsonDepth) {
        return std::unexpected("BSON nesting depth exceeds maximum allowed");
    }
    if (data == nullptr || len < 5) {
        return std::unexpected("BSON document too short");
    }

    const int32_t total_len = detail::read_int32_le(data);
    if (total_len < 5) {
        return std::unexpected("Invalid BSON length");
    }
    if (static_cast<size_t>(total_len) > len) {
        return std::unexpected("Incomplete BSON document");
    }
    if (data[total_len - 1] != '\0') {
        return std::unexpected("BSON document is not null terminated");
    }
    return total_len;
}

std::expected<void, std::string> append_length_prefixed_string_element(std::string& out,
                                                                       BsonType type,
                                                                       std::string_view key,
                                                                       std::string_view text,
                                                                       const char* overflow_msg)
{
    if (text.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max()) - 1) {
        return std::unexpected(overflow_msg);
    }
    if (!key.empty() && std::memchr(key.data(), '\0', key.size()) != nullptr) {
        return std::unexpected("BSON CString must not contain embedded NUL bytes");
    }
    out.push_back(static_cast<char>(type));
    out.append(key.data(), key.size());
    out.push_back('\0');
    detail::append_int32_le(out, static_cast<int32_t>(text.size() + 1));
    out.append(text.data(), text.size());
    out.push_back('\0');
    return {};
}

std::expected<std::string, std::string> decode_length_prefixed_string(const char* data,
                                                                      size_t len,
                                                                      size_t& pos,
                                                                      const char* invalid_len_msg,
                                                                      const char* out_of_range_msg,
                                                                      const char* non_null_msg)
{
    if (pos + 4 > len) {
        return std::unexpected("readInt32 out of range");
    }
    const int32_t str_len = detail::read_int32_le(data + pos);
    if (str_len <= 0) {
        return std::unexpected(invalid_len_msg);
    }
    pos += 4;
    if (pos + static_cast<size_t>(str_len) > len) {
        return std::unexpected(out_of_range_msg);
    }
    if (data[pos + str_len - 1] != '\0') {
        return std::unexpected(non_null_msg);
    }
    std::string text(data + pos, static_cast<size_t>(str_len - 1));
    pos += static_cast<size_t>(str_len);
    return text;
}

} // namespace

std::expected<std::string, std::string> BsonCodec::encode_document(const MongoDocument& document)
{
    try {
        std::string out;
        out.reserve(64);
        auto appended = append_document(out, document);
        if (!appended) {
            return std::unexpected(appended.error());
        }
        return out;
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_error_string());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_error_string(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_error_string());
    }
}

std::expected<void, std::string> BsonCodec::append_document(std::string& out,
                                                           const MongoDocument& document)
{
    const size_t base = out.size();
    try {
        return append_document_impl(out, document, 0);
    } catch (const std::bad_alloc&) {
        out.resize(base);
        return std::unexpected(detail::make_oom_error_string());
    } catch (const std::exception& e) {
        out.resize(base);
        return std::unexpected(detail::make_exception_error_string(e));
    } catch (...) {
        out.resize(base);
        return std::unexpected(detail::make_unknown_error_string());
    }
}

std::expected<void, std::string> BsonCodec::append_document_impl(std::string& out,
                                                                 const MongoDocument& document,
                                                                 size_t depth)
{
    if (depth > kMaxBsonDepth) {
        return std::unexpected("BSON nesting depth exceeds maximum allowed");
    }

    const size_t base = out.size();
    out.resize(base + 4, '\0');

    for (const auto& [key, value] : document.fields()) {
        auto encoded = encode_element(out, key, value, depth);
        if (!encoded) {
            out.resize(base);
            return std::unexpected(encoded.error());
        }
    }

    out.push_back('\0');

    const size_t raw_len = out.size() - base;
    if (raw_len > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        out.resize(base);
        return std::unexpected("BSON document exceeds maximum int32 length");
    }
    detail::write_int32_le_at(out, base, static_cast<int32_t>(raw_len));
    return {};
}

std::expected<void, std::string> BsonCodec::append_document_with_database(std::string& out,
                                                                       const MongoDocument& document,
                                                                       std::string_view database)
{
    const size_t base = out.size();
    try {
        out.resize(base + 4, '\0');

        bool has_db = false;
        for (const auto& [key, value] : document.fields()) {
            if (!has_db && key == "$db") {
                has_db = true;
            }
            auto encoded = encode_element(out, key, value, 0);
            if (!encoded) {
                out.resize(base);
                return std::unexpected(encoded.error());
            }
        }

        if (!has_db) {
            auto written = append_length_prefixed_string_element(
                out,
                BsonType::String,
                "$db",
                database,
                "BSON database name exceeds maximum int32 length");
            if (!written) {
                out.resize(base);
                return std::unexpected(written.error());
            }
        }

        out.push_back('\0');

        const size_t raw_len = out.size() - base;
        if (raw_len > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
            out.resize(base);
            return std::unexpected("BSON document exceeds maximum int32 length");
        }
        detail::write_int32_le_at(out, base, static_cast<int32_t>(raw_len));
        return {};
    } catch (const std::bad_alloc&) {
        out.resize(base);
        return std::unexpected(detail::make_oom_error_string());
    } catch (const std::exception& e) {
        out.resize(base);
        return std::unexpected(detail::make_exception_error_string(e));
    } catch (...) {
        out.resize(base);
        return std::unexpected(detail::make_unknown_error_string());
    }
}

std::expected<MongoDocument, std::string> BsonCodec::decode_document(const char* data, size_t len)
{
    size_t consumed = 0;
    return decode_document(data, len, consumed);
}

std::expected<MongoDocument, std::string>
BsonCodec::decode_document(const char* data, size_t len, size_t& consumed)
{
    try {
        return decode_document_impl(data, len, consumed, 0);
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_error_string());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_error_string(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_error_string());
    }
}

std::expected<MongoDocument, std::string>
BsonCodec::decode_document_impl(const char* data, size_t len, size_t& consumed, size_t depth)
{
    auto total_len_or_err = validate_bson_container_frame(data, len, depth);
    if (!total_len_or_err) {
        return std::unexpected(total_len_or_err.error());
    }

    const int32_t total_len = total_len_or_err.value();
    const size_t content_end = static_cast<size_t>(total_len - 1);
    MongoDocument document;
    size_t pos = 4;

    while (pos < content_end) {
        const uint8_t raw_type = static_cast<uint8_t>(data[pos++]);
        if (raw_type == 0) {
            return std::unexpected("Unexpected early EOO byte in BSON document");
        }
        const auto type = static_cast<BsonType>(raw_type);

        auto key_or_err = read_c_string(data, content_end, pos);
        if (!key_or_err) {
            return std::unexpected(key_or_err.error());
        }

        auto value_or_err = decode_element_value(type, data, content_end, pos, depth);
        if (!value_or_err) {
            return std::unexpected(value_or_err.error());
        }

        document.append(std::move(key_or_err.value()), std::move(value_or_err.value()));
    }

    if (pos != content_end) {
        return std::unexpected("BSON element overran document EOO boundary");
    }

    consumed = static_cast<size_t>(total_len);
    return std::move(document);
}

std::expected<MongoArray, std::string>
BsonCodec::decode_array(const char* data, size_t len, size_t& consumed, size_t depth)
{
    auto total_len_or_err = validate_bson_container_frame(data, len, depth);
    if (!total_len_or_err) {
        return std::unexpected(total_len_or_err.error());
    }

    const int32_t total_len = total_len_or_err.value();
    const size_t content_end = static_cast<size_t>(total_len - 1);
    MongoArray array;
    size_t pos = 4;

    while (pos < content_end) {
        const uint8_t raw_type = static_cast<uint8_t>(data[pos++]);
        if (raw_type == 0) {
            return std::unexpected("Unexpected early EOO byte in BSON array");
        }
        const auto type = static_cast<BsonType>(raw_type);

        auto skipped = skip_c_string(data, content_end, pos);
        if (!skipped) {
            return std::unexpected(skipped.error());
        }

        auto value_or_err = decode_element_value(type, data, content_end, pos, depth);
        if (!value_or_err) {
            return std::unexpected(value_or_err.error());
        }

        array.append(std::move(value_or_err.value()));
    }

    if (pos != content_end) {
        return std::unexpected("BSON element overran array EOO boundary");
    }

    consumed = static_cast<size_t>(total_len);
    return array;
}

std::expected<void, std::string> BsonCodec::write_c_string(std::string& out, std::string_view value)
{
    if (!value.empty() && std::memchr(value.data(), '\0', value.size()) != nullptr) {
        return std::unexpected("BSON CString must not contain embedded NUL bytes");
    }
    out.append(value.data(), value.size());
    out.push_back('\0');
    return {};
}

std::expected<int32_t, std::string> BsonCodec::read_int32(const char* data, size_t len, size_t pos)
{
    if (pos + 4 > len) {
        return std::unexpected("readInt32 out of range");
    }
    return detail::read_int32_le(data + pos);
}

std::expected<int64_t, std::string> BsonCodec::read_int64(const char* data, size_t len, size_t pos)
{
    if (pos + 8 > len) {
        return std::unexpected("readInt64 out of range");
    }
    return detail::read_int64_le(data + pos);
}

std::expected<double, std::string> BsonCodec::read_double(const char* data, size_t len, size_t pos)
{
    auto bits_or_err = read_int64(data, len, pos);
    if (!bits_or_err) {
        return std::unexpected(bits_or_err.error());
    }

    const uint64_t bits = static_cast<uint64_t>(bits_or_err.value());
    double value = 0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

std::expected<std::string, std::string> BsonCodec::read_c_string(const char* data, size_t len, size_t& pos)
{
    if (pos >= len) {
        return std::unexpected("readCString out of range");
    }

    const void* term = std::memchr(data + pos, '\0', len - pos);
    if (term == nullptr) {
        pos = len;
        return std::unexpected("CString terminator not found");
    }

    const size_t end = static_cast<size_t>(static_cast<const char*>(term) - data);
    std::string value(data + pos, end - pos);
    pos = end + 1;
    return value;
}

std::expected<void, std::string> BsonCodec::skip_c_string(const char* data, size_t len, size_t& pos)
{
    if (pos >= len) {
        return std::unexpected("readCString out of range");
    }
    const void* term = std::memchr(data + pos, '\0', len - pos);
    if (term == nullptr) {
        pos = len;
        return std::unexpected("CString terminator not found");
    }
    pos = static_cast<size_t>(static_cast<const char*>(term) - data) + 1;
    return {};
}

std::expected<void, std::string> BsonCodec::encode_element(std::string& out,
                                                          std::string_view key,
                                                          const MongoValue& value,
                                                          size_t depth)
{
    switch (value.type()) {
    case MongoValueType::Double:
        out.push_back(static_cast<char>(BsonType::Double));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        detail::append_double_le(out, value.to_double());
        break;
    case MongoValueType::String: {
        auto written = append_length_prefixed_string_element(
            out,
            BsonType::String,
            key,
            value.to_string(),
            "BSON string exceeds maximum int32 length");
        if (!written) return std::unexpected(written.error());
        break;
    }
    case MongoValueType::Document: {
        out.push_back(static_cast<char>(BsonType::Document));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        if (auto appended = append_document_impl(out, value.to_document(), depth + 1); !appended) {
            return std::unexpected(appended.error());
        }
        break;
    }
    case MongoValueType::Array: {
        if (depth + 1 > kMaxBsonDepth) {
            return std::unexpected("BSON nesting depth exceeds maximum allowed");
        }
        out.push_back(static_cast<char>(BsonType::Array));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        const size_t base = out.size();
        out.resize(base + 4, '\0');
        const auto& values = value.to_array().values();
        for (size_t i = 0; i < values.size(); ++i) {
            std::array<char, 24> key_buf{};
            const auto result =
                std::to_chars(key_buf.data(), key_buf.data() + key_buf.size(), i);
            if (result.ec != std::errc()) {
                return std::unexpected("failed to encode BSON array index");
            }
            const std::string_view index_key(
                key_buf.data(),
                static_cast<size_t>(result.ptr - key_buf.data()));
            if (auto encoded = encode_element(out, index_key, values[i], depth + 1); !encoded) {
                return std::unexpected(encoded.error());
            }
        }
        out.push_back('\0');
        const size_t raw_len = out.size() - base;
        if (raw_len > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
            return std::unexpected("BSON array exceeds maximum int32 length");
        }
        detail::write_int32_le_at(out, base, static_cast<int32_t>(raw_len));
        break;
    }
    case MongoValueType::Binary: {
        const auto& binary = value.to_binary();
        const uint8_t subtype = value.binary_subtype();
        if (subtype == MongoBinary::kSubtypeBinaryLegacy) {
            if (binary.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max()) - 4) {
                return std::unexpected("BSON legacy binary exceeds maximum int32 length");
            }
            out.push_back(static_cast<char>(BsonType::Binary));
            if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
            detail::append_int32_le(out, static_cast<int32_t>(binary.size() + 4));
            out.push_back(static_cast<char>(subtype));
            detail::append_int32_le(out, static_cast<int32_t>(binary.size()));
            if (!binary.empty()) {
                out.append(reinterpret_cast<const char*>(binary.data()), binary.size());
            }
        } else {
            if (binary.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
                return std::unexpected("BSON binary exceeds maximum int32 length");
            }
            out.push_back(static_cast<char>(BsonType::Binary));
            if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
            detail::append_int32_le(out, static_cast<int32_t>(binary.size()));
            out.push_back(static_cast<char>(subtype));
            if (!binary.empty()) {
                out.append(reinterpret_cast<const char*>(binary.data()), binary.size());
            }
        }
        break;
    }
    case MongoValueType::Bool:
        out.push_back(static_cast<char>(BsonType::Bool));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        out.push_back(value.to_bool(false) ? 1 : 0);
        break;
    case MongoValueType::Null:
        out.push_back(static_cast<char>(BsonType::Null));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        break;
    case MongoValueType::Int32:
        out.push_back(static_cast<char>(BsonType::Int32));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        detail::append_int32_le(out, value.to_int32());
        break;
    case MongoValueType::Int64:
        out.push_back(static_cast<char>(BsonType::Int64));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        detail::append_int64_le(out, value.to_int64());
        break;
    case MongoValueType::ObjectId: {
        out.push_back(static_cast<char>(BsonType::ObjectId));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        const auto& bytes = value.to_object_id_bytes();
        out.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        break;
    }
    case MongoValueType::DateTime:
        out.push_back(static_cast<char>(BsonType::DateTime));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        detail::append_int64_le(out, value.to_int64());
        break;
    case MongoValueType::Timestamp:
        out.push_back(static_cast<char>(BsonType::Timestamp));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        detail::append_int64_le(out, value.to_int64());
        break;
    case MongoValueType::Decimal128: {
        out.push_back(static_cast<char>(BsonType::Decimal128));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        const auto& bytes = value.to_decimal128_bytes();
        out.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        break;
    }
    case MongoValueType::Regex: {
        const auto& regex = value.to_regex();
        out.push_back(static_cast<char>(BsonType::Regex));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        if (auto written = write_c_string(out, regex.pattern); !written) return std::unexpected(written.error());
        if (auto written = write_c_string(out, regex.options); !written) return std::unexpected(written.error());
        break;
    }
    case MongoValueType::MinKey:
        out.push_back(static_cast<char>(BsonType::MinKey));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        break;
    case MongoValueType::MaxKey:
        out.push_back(static_cast<char>(BsonType::MaxKey));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        break;
    case MongoValueType::Undefined:
        out.push_back(static_cast<char>(BsonType::Undefined));
        if (auto written = write_c_string(out, key); !written) return std::unexpected(written.error());
        break;
    case MongoValueType::JavaScript: {
        auto written = append_length_prefixed_string_element(
            out,
            BsonType::JavaScript,
            key,
            value.to_javascript(),
            "BSON JavaScript exceeds maximum int32 length");
        if (!written) return std::unexpected(written.error());
        break;
    }
    }
    return {};
}

std::expected<MongoValue, std::string> BsonCodec::decode_element_value(BsonType type,
                                                                      const char* data,
                                                                      size_t len,
                                                                      size_t& pos,
                                                                      size_t depth)
{
    switch (type) {
    case BsonType::Double: {
        auto d = read_double(data, len, pos);
        if (!d) return std::unexpected(d.error());
        pos += 8;
        return MongoValue(d.value());
    }
    case BsonType::String: {
        auto text = decode_length_prefixed_string(
            data,
            len,
            pos,
            "Invalid BSON string length",
            "BSON string out of range",
            "BSON string not null terminated");
        if (!text) return std::unexpected(text.error());
        return MongoValue(std::move(*text));
    }
    case BsonType::Document: {
        size_t consumed = 0;
        auto doc_or_err = decode_document_impl(data + pos, len - pos, consumed, depth + 1);
        if (!doc_or_err) {
            return std::unexpected(doc_or_err.error());
        }
        pos += consumed;
        return MongoValue(std::move(doc_or_err.value()));
    }
    case BsonType::Array: {
        size_t consumed = 0;
        auto arr_or_err = decode_array(data + pos, len - pos, consumed, depth + 1);
        if (!arr_or_err) {
            return std::unexpected(arr_or_err.error());
        }
        pos += consumed;
        return MongoValue(std::move(arr_or_err.value()));
    }
    case BsonType::Binary: {
        auto blob_len_or_err = read_int32(data, len, pos);
        if (!blob_len_or_err) {
            return std::unexpected(blob_len_or_err.error());
        }
        const int32_t blob_len = blob_len_or_err.value();
        if (blob_len < 0) {
            return std::unexpected("Invalid BSON binary length");
        }
        pos += 4;
        if (pos + 1 + static_cast<size_t>(blob_len) > len) {
            return std::unexpected("BSON binary out of range");
        }
        const uint8_t subtype = static_cast<uint8_t>(data[pos++]);
        if (subtype == MongoBinary::kSubtypeBinaryLegacy) {
            if (blob_len < 4) {
                return std::unexpected("Invalid BSON legacy binary outer length");
            }
            auto inner_len_or_err = read_int32(data, len, pos);
            if (!inner_len_or_err) {
                return std::unexpected(inner_len_or_err.error());
            }
            const int32_t inner_len = inner_len_or_err.value();
            if (inner_len < 0 || inner_len != blob_len - 4) {
                return std::unexpected("BSON legacy binary inner length mismatch");
            }
            pos += 4;
            MongoValue::Binary binary(static_cast<size_t>(inner_len));
            if (inner_len > 0) {
                std::memcpy(binary.data(), data + pos, static_cast<size_t>(inner_len));
            }
            pos += static_cast<size_t>(inner_len);
            return MongoValue(std::move(binary), subtype);
        }
        MongoValue::Binary binary(static_cast<size_t>(blob_len));
        if (blob_len > 0) {
            std::memcpy(binary.data(), data + pos, static_cast<size_t>(blob_len));
        }
        pos += static_cast<size_t>(blob_len);
        return MongoValue(std::move(binary), subtype);
    }
    case BsonType::Undefined:
        return MongoValue::from_undefined();
    case BsonType::ObjectId: {
        if (pos + 12 > len) {
            return std::unexpected("BSON ObjectId out of range");
        }
        MongoValue::ObjectIdBytes oid{};
        std::memcpy(oid.data(), data + pos, oid.size());
        pos += 12;
        return MongoValue::from_object_id_bytes(oid);
    }
    case BsonType::Bool: {
        if (pos + 1 > len) {
            return std::unexpected("BSON bool out of range");
        }
        const uint8_t raw_bool = static_cast<uint8_t>(data[pos]);
        if (raw_bool > 1u) {
            return std::unexpected("Invalid BSON bool byte value");
        }
        ++pos;
        return MongoValue(raw_bool == 1u);
    }
    case BsonType::DateTime: {
        auto ts = read_int64(data, len, pos);
        if (!ts) return std::unexpected(ts.error());
        pos += 8;
        return MongoValue::from_date_time(ts.value());
    }
    case BsonType::Null:
        return MongoValue(nullptr);
    case BsonType::Regex: {
        auto pattern = read_c_string(data, len, pos);
        if (!pattern) return std::unexpected(pattern.error());
        auto options = read_c_string(data, len, pos);
        if (!options) return std::unexpected(options.error());
        return MongoValue::from_regex(std::move(*pattern), std::move(*options));
    }
    case BsonType::JavaScript: {
        auto code = decode_length_prefixed_string(
            data,
            len,
            pos,
            "Invalid BSON JavaScript length",
            "BSON JavaScript out of range",
            "BSON JavaScript not null terminated");
        if (!code) return std::unexpected(code.error());
        return MongoValue::from_javascript(std::move(*code));
    }
    case BsonType::Int32: {
        auto i32 = read_int32(data, len, pos);
        if (!i32) return std::unexpected(i32.error());
        pos += 4;
        return MongoValue(i32.value());
    }
    case BsonType::Timestamp: {
        auto ts = read_int64(data, len, pos);
        if (!ts) return std::unexpected(ts.error());
        pos += 8;
        return MongoValue::from_timestamp(static_cast<uint64_t>(ts.value()));
    }
    case BsonType::Int64: {
        auto i64 = read_int64(data, len, pos);
        if (!i64) return std::unexpected(i64.error());
        pos += 8;
        return MongoValue(i64.value());
    }
    case BsonType::Decimal128: {
        if (pos + 16 > len) {
            return std::unexpected("BSON Decimal128 out of range");
        }
        MongoValue::Decimal128Bytes bytes{};
        std::memcpy(bytes.data(), data + pos, bytes.size());
        pos += 16;
        return MongoValue::from_decimal128(bytes);
    }
    case BsonType::MaxKey:
        return MongoValue::from_max_key();
    case BsonType::MinKey:
        return MongoValue::from_min_key();
    default:
        return std::unexpected("Unsupported BSON type: " + std::to_string(static_cast<int>(type)));
    }
}

} // namespace galay::mongo::protocol
