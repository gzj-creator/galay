#include "mongo_value.h"
#include "wire_codec.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <string_view>

namespace galay::mongo
{

namespace
{

bool parse_hex_object_id(std::string_view oid, MongoValue::ObjectIdBytes& out) noexcept
{
    if (oid.size() != 24) {
        return false;
    }
    for (size_t i = 0; i < 12; ++i) {
        const int hi = detail::decode_hex_nibble(oid[i * 2]);
        const int lo = detail::decode_hex_nibble(oid[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

} // namespace

const std::string MongoValue::kEmptyString{};
const MongoBinary MongoValue::kEmptyMongoBinary{};
const MongoValue::ObjectIdBytes MongoValue::kEmptyObjectId{};
const MongoValue::Decimal128Bytes MongoValue::kEmptyDecimal128{};
const MongoRegex MongoValue::kEmptyRegex{};

MongoValue::MongoValue() noexcept
    : m_storage(nullptr)
    , m_type_tag(MongoValueType::Null)
{
}

MongoValue::MongoValue(std::nullptr_t) noexcept
    : m_storage(nullptr)
    , m_type_tag(MongoValueType::Null)
{
}

MongoValue::MongoValue(bool value) noexcept
    : m_storage(value)
    , m_type_tag(MongoValueType::Bool)
{
}

MongoValue::MongoValue(int32_t value) noexcept
    : m_storage(value)
    , m_type_tag(MongoValueType::Int32)
{
}

MongoValue::MongoValue(int64_t value) noexcept
    : m_storage(value)
    , m_type_tag(MongoValueType::Int64)
{
}

MongoValue::MongoValue(double value) noexcept
    : m_storage(value)
    , m_type_tag(MongoValueType::Double)
{
}

MongoValue::MongoValue(std::string value) noexcept
    : m_storage(std::move(value))
    , m_type_tag(MongoValueType::String)
{
}

MongoValue::MongoValue(const char* value)
    : m_storage(std::string(value == nullptr ? "" : value))
    , m_type_tag(MongoValueType::String)
{
}

MongoValue::MongoValue(Binary value) noexcept
    : m_storage(MongoBinary{std::move(value), MongoBinary::kSubtypeGeneric})
    , m_type_tag(MongoValueType::Binary)
{
}

MongoValue::MongoValue(Binary value, uint8_t subtype) noexcept
    : m_storage(MongoBinary{std::move(value), subtype})
    , m_type_tag(MongoValueType::Binary)
{
}

MongoValue::MongoValue(MongoBinary value) noexcept
    : m_storage(std::move(value))
    , m_type_tag(MongoValueType::Binary)
{
}

MongoValue::MongoValue(MongoDocument value)
    : m_storage(std::make_unique<MongoDocument>(std::move(value)))
    , m_type_tag(MongoValueType::Document)
{
}

MongoValue::MongoValue(MongoArray value)
    : m_storage(std::make_unique<MongoArray>(std::move(value)))
    , m_type_tag(MongoValueType::Array)
{
}

MongoValue::MongoValue(MongoRegex value)
    : m_storage(std::make_unique<MongoRegex>(std::move(value)))
    , m_type_tag(MongoValueType::Regex)
{
}

MongoValue::MongoValue(MongoDecimal128 value) noexcept
    : m_storage(value.bytes)
    , m_type_tag(MongoValueType::Decimal128)
{
}

MongoValue::~MongoValue() noexcept = default;

MongoValue::MongoValue(MongoValue&& other) noexcept
    : m_storage(std::move(other.m_storage))
    , m_type_tag(other.m_type_tag)
{
    other.m_storage = nullptr;
    other.m_type_tag = MongoValueType::Null;
}

MongoValue& MongoValue::operator=(MongoValue&& other) noexcept
{
    if (this != &other) {
        m_storage = std::move(other.m_storage);
        m_type_tag = other.m_type_tag;
        other.m_storage = nullptr;
        other.m_type_tag = MongoValueType::Null;
    }
    return *this;
}

MongoValue::MongoValue(ObjectIdTag, ObjectIdBytes oid) noexcept
    : m_storage(oid)
    , m_type_tag(MongoValueType::ObjectId)
{
}

MongoValue::MongoValue(DateTimeTag, int64_t millis) noexcept
    : m_storage(millis)
    , m_type_tag(MongoValueType::DateTime)
{
}

MongoValue::MongoValue(TimestampTag, uint64_t ts) noexcept
    : m_storage(static_cast<int64_t>(ts))
    , m_type_tag(MongoValueType::Timestamp)
{
}

MongoValue::MongoValue(Decimal128Tag, Decimal128Bytes bytes) noexcept
    : m_storage(bytes)
    , m_type_tag(MongoValueType::Decimal128)
{
}

MongoValue::MongoValue(JavaScriptTag, std::string code) noexcept
    : m_storage(std::move(code))
    , m_type_tag(MongoValueType::JavaScript)
{
}

MongoValue::MongoValue(SentinelTag, MongoValueType sentinel_type) noexcept
    : m_storage(nullptr)
    , m_type_tag(sentinel_type)
{
}

MongoValue MongoValue::from_binary(Binary bytes, uint8_t subtype) noexcept
{
    return MongoValue(MongoBinary{std::move(bytes), subtype});
}

std::expected<MongoValue, std::string> MongoValue::from_object_id(std::string_view oid)
{
    try {
        ObjectIdBytes bytes{};
        if (!parse_hex_object_id(oid, bytes)) {
            return std::unexpected("ObjectId must be a 24-character hex string");
        }
        return MongoValue(ObjectIdTag{}, bytes);
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_error_string());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_error_string(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_error_string());
    }
}

MongoValue MongoValue::from_object_id_bytes(const ObjectIdBytes& bytes) noexcept
{
    return MongoValue(ObjectIdTag{}, bytes);
}

MongoValue MongoValue::from_date_time(int64_t millis) noexcept
{
    return MongoValue(DateTimeTag{}, millis);
}

MongoValue MongoValue::from_timestamp(uint64_t ts) noexcept
{
    return MongoValue(TimestampTag{}, ts);
}

MongoValue MongoValue::from_decimal128(const Decimal128Bytes& bytes) noexcept
{
    return MongoValue(Decimal128Tag{}, bytes);
}

MongoValue MongoValue::from_decimal128(uint64_t low_le, uint64_t high_le) noexcept
{
    Decimal128Bytes bytes{};
    for (size_t i = 0; i < 8; ++i) {
        bytes[i] = static_cast<uint8_t>((low_le >> (8 * i)) & 0xFFu);
        bytes[8 + i] = static_cast<uint8_t>((high_le >> (8 * i)) & 0xFFu);
    }
    return MongoValue(Decimal128Tag{}, bytes);
}

MongoValue MongoValue::from_regex(std::string pattern, std::string options)
{
    return MongoValue(MongoRegex{std::move(pattern), std::move(options)});
}

MongoValue MongoValue::from_javascript(std::string code) noexcept
{
    return MongoValue(JavaScriptTag{}, std::move(code));
}

MongoValue MongoValue::from_min_key() noexcept
{
    return MongoValue(SentinelTag{}, MongoValueType::MinKey);
}

MongoValue MongoValue::from_max_key() noexcept
{
    return MongoValue(SentinelTag{}, MongoValueType::MaxKey);
}

MongoValue MongoValue::from_undefined() noexcept
{
    return MongoValue(SentinelTag{}, MongoValueType::Undefined);
}

MongoValue MongoValue::clone() const
{
    switch (m_type_tag) {
    case MongoValueType::Null:
        return MongoValue(nullptr);
    case MongoValueType::Bool:
        return MongoValue(std::get<bool>(m_storage));
    case MongoValueType::Int32:
        return MongoValue(std::get<int32_t>(m_storage));
    case MongoValueType::Int64:
        return MongoValue(std::get<int64_t>(m_storage));
    case MongoValueType::Double:
        return MongoValue(std::get<double>(m_storage));
    case MongoValueType::String:
        return MongoValue(std::get<std::string>(m_storage));
    case MongoValueType::Binary:
        return MongoValue(std::get<MongoBinary>(m_storage));
    case MongoValueType::Document:
        return MongoValue(to_document().clone());
    case MongoValueType::Array:
        return MongoValue(to_array().clone());
    case MongoValueType::ObjectId:
        return MongoValue(ObjectIdTag{}, std::get<ObjectIdBytes>(m_storage));
    case MongoValueType::DateTime:
        return MongoValue(DateTimeTag{}, std::get<int64_t>(m_storage));
    case MongoValueType::Timestamp:
        return MongoValue(TimestampTag{}, static_cast<uint64_t>(std::get<int64_t>(m_storage)));
    case MongoValueType::Decimal128:
        return MongoValue(Decimal128Tag{}, std::get<Decimal128Bytes>(m_storage));
    case MongoValueType::Regex:
        return MongoValue(to_regex());
    case MongoValueType::MinKey:
        return from_min_key();
    case MongoValueType::MaxKey:
        return from_max_key();
    case MongoValueType::Undefined:
        return from_undefined();
    case MongoValueType::JavaScript:
        return MongoValue(JavaScriptTag{}, std::get<std::string>(m_storage));
    }
    return MongoValue(nullptr);
}

bool MongoValue::to_bool(bool default_value) const
{
    if (is_bool()) return std::get<bool>(m_storage);
    if (is_int32()) return std::get<int32_t>(m_storage) != 0;
    if (is_int64()) return std::get<int64_t>(m_storage) != 0;
    if (is_double()) return std::fabs(std::get<double>(m_storage)) > 1e-12;
    return default_value;
}

int32_t MongoValue::to_int32(int32_t default_value) const
{
    if (is_int32()) return std::get<int32_t>(m_storage);
    if (is_int64() || is_date_time() || is_timestamp()) {
        const int64_t v = std::get<int64_t>(m_storage);
        if (v < std::numeric_limits<int32_t>::min() || v > std::numeric_limits<int32_t>::max()) {
            return default_value;
        }
        return static_cast<int32_t>(v);
    }
    if (is_double()) {
        const double d = std::get<double>(m_storage);
        if (!std::isfinite(d) || d <= -2147483649.0 || d >= 2147483648.0) {
            return default_value;
        }
        return static_cast<int32_t>(d);
    }
    if (is_bool()) return std::get<bool>(m_storage) ? 1 : 0;
    return default_value;
}

int64_t MongoValue::to_int64(int64_t default_value) const
{
    if (is_int64() || is_date_time() || is_timestamp()) {
        return std::get<int64_t>(m_storage);
    }
    if (is_int32()) return std::get<int32_t>(m_storage);
    if (is_double()) {
        const double d = std::get<double>(m_storage);
        // -2^63 is exact in IEEE-754 double; 2^63 (9223372036854775808.0) is the first double > INT64_MAX.
        if (!std::isfinite(d) || d < -9223372036854775808.0 || d >= 9223372036854775808.0) {
            return default_value;
        }
        return static_cast<int64_t>(d);
    }
    if (is_bool()) return std::get<bool>(m_storage) ? 1 : 0;
    return default_value;
}

uint64_t MongoValue::to_timestamp(uint64_t default_value) const noexcept
{
    if (is_timestamp()) {
        return static_cast<uint64_t>(std::get<int64_t>(m_storage));
    }
    return default_value;
}

double MongoValue::to_double(double default_value) const
{
    if (is_double()) return std::get<double>(m_storage);
    if (is_int64() || is_date_time() || is_timestamp()) {
        return static_cast<double>(std::get<int64_t>(m_storage));
    }
    if (is_int32()) return static_cast<double>(std::get<int32_t>(m_storage));
    if (is_bool()) return std::get<bool>(m_storage) ? 1.0 : 0.0;
    return default_value;
}

const std::string& MongoValue::to_string() const
{
    if (is_string() || is_javascript()) return std::get<std::string>(m_storage);
    return kEmptyString;
}

const std::string& MongoValue::to_javascript() const noexcept
{
    if (is_javascript()) return std::get<std::string>(m_storage);
    return kEmptyString;
}

const MongoValue::Binary& MongoValue::to_binary() const
{
    if (is_binary()) return std::get<MongoBinary>(m_storage).bytes;
    return kEmptyMongoBinary.bytes;
}

uint8_t MongoValue::binary_subtype() const noexcept
{
    if (is_binary()) return std::get<MongoBinary>(m_storage).subtype;
    return MongoBinary::kSubtypeGeneric;
}

const MongoBinary& MongoValue::to_mongo_binary() const noexcept
{
    if (is_binary()) return std::get<MongoBinary>(m_storage);
    return kEmptyMongoBinary;
}

const MongoDocument& MongoValue::to_document() const
{
    if (is_document()) {
        const auto& ptr = std::get<DocumentPtr>(m_storage);
        if (ptr) return *ptr;
    }
    static const MongoDocument kEmptyDocument;
    return kEmptyDocument;
}

const MongoArray& MongoValue::to_array() const
{
    if (is_array()) {
        const auto& ptr = std::get<ArrayPtr>(m_storage);
        if (ptr) return *ptr;
    }
    static const MongoArray kEmptyArray;
    return kEmptyArray;
}

const MongoValue::ObjectIdBytes& MongoValue::to_object_id_bytes() const noexcept
{
    if (is_object_id()) {
        return std::get<ObjectIdBytes>(m_storage);
    }
    return kEmptyObjectId;
}

std::string MongoValue::to_object_id_hex() const
{
    if (!is_object_id()) {
        return {};
    }
    static constexpr char kHex[] = "0123456789abcdef";
    const auto& bytes = std::get<ObjectIdBytes>(m_storage);
    std::string out(24, '\0');
    for (size_t i = 0; i < 12; ++i) {
        out[i * 2] = kHex[bytes[i] >> 4];
        out[i * 2 + 1] = kHex[bytes[i] & 0x0F];
    }
    return out;
}

const MongoValue::Decimal128Bytes& MongoValue::to_decimal128_bytes() const noexcept
{
    if (is_decimal128()) {
        return std::get<Decimal128Bytes>(m_storage);
    }
    return kEmptyDecimal128;
}

MongoDecimal128 MongoValue::to_decimal128() const noexcept
{
    return MongoDecimal128{to_decimal128_bytes()};
}

const MongoRegex& MongoValue::to_regex() const noexcept
{
    if (is_regex()) {
        const auto& ptr = std::get<RegexPtr>(m_storage);
        if (ptr) return *ptr;
    }
    return kEmptyRegex;
}

MongoDocument& MongoValue::as_document()
{
    if (!is_document() ||
        !std::holds_alternative<DocumentPtr>(m_storage) ||
        !std::get<DocumentPtr>(m_storage)) {
        m_storage = std::make_unique<MongoDocument>();
        m_type_tag = MongoValueType::Document;
    }
    return *std::get<DocumentPtr>(m_storage);
}

MongoArray& MongoValue::as_array()
{
    if (!is_array() ||
        !std::holds_alternative<ArrayPtr>(m_storage) ||
        !std::get<ArrayPtr>(m_storage)) {
        m_storage = std::make_unique<MongoArray>();
        m_type_tag = MongoValueType::Array;
    }
    return *std::get<ArrayPtr>(m_storage);
}

MongoArray::MongoArray(std::vector<MongoValue> values)
    : m_values(std::move(values))
{
}

MongoArray MongoArray::clone() const
{
    MongoArray copy;
    copy.reserve(m_values.size());
    for (const auto& value : m_values) {
        copy.append(value.clone());
    }
    return copy;
}

void MongoArray::append(MongoValue value)
{
    m_values.push_back(std::move(value));
}

void MongoArray::reserve(size_t n)
{
    m_values.reserve(n);
}

size_t MongoArray::size() const
{
    return m_values.size();
}

bool MongoArray::empty() const
{
    return m_values.empty();
}

std::expected<std::reference_wrapper<const MongoValue>, std::string> MongoArray::at(size_t index) const
{
    try {
        if (index >= m_values.size()) {
            return std::unexpected("MongoArray index out of range");
        }
        return std::cref(m_values[index]);
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_error_string());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_error_string(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_error_string());
    }
}

const MongoValue& MongoArray::operator[](size_t index) const
{
    return m_values[index];
}

const std::vector<MongoValue>& MongoArray::values() const
{
    return m_values;
}

std::vector<MongoValue>& MongoArray::values()
{
    return m_values;
}

MongoDocument::MongoDocument(std::vector<Field> fields)
    : m_fields(std::move(fields))
{
}

MongoDocument MongoDocument::clone() const
{
    MongoDocument copy;
    copy.fields().reserve(m_fields.size());
    for (const auto& [name, value] : m_fields) {
        copy.append(name, value.clone());
    }
    return copy;
}

void MongoDocument::append(std::string key, MongoValue value)
{
    m_fields.emplace_back(std::move(key), std::move(value));
}

void MongoDocument::set(std::string key, MongoValue value)
{
    for (auto& [name, existing] : m_fields) {
        if (name == key) {
            existing = std::move(value);
            return;
        }
    }
    append(std::move(key), std::move(value));
}

bool MongoDocument::has(std::string_view key) const noexcept
{
    return find(key) != nullptr;
}

const MongoValue* MongoDocument::find(std::string_view key) const noexcept
{
    for (const auto& [name, value] : m_fields) {
        if (name == key) {
            return &value;
        }
    }
    return nullptr;
}

MongoValue* MongoDocument::find(std::string_view key) noexcept
{
    for (auto& [name, value] : m_fields) {
        if (name == key) {
            return &value;
        }
    }
    return nullptr;
}

std::expected<std::reference_wrapper<const MongoValue>, std::string>
MongoDocument::at(std::string_view key) const
{
    try {
        const auto* value = find(key);
        if (!value) {
            std::string message = "MongoDocument key not found: ";
            message.append(key.data(), key.size());
            return std::unexpected(std::move(message));
        }
        return std::cref(*value);
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_error_string());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_error_string(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_error_string());
    }
}

std::string MongoDocument::get_string(std::string_view key, std::string_view default_value) const
{
    const auto* value = find(key);
    if (!value || !value->is_string()) {
        return std::string(default_value);
    }
    return value->to_string();
}

int32_t MongoDocument::get_int32(std::string_view key, int32_t default_value) const
{
    const auto* value = find(key);
    return value ? value->to_int32(default_value) : default_value;
}

int64_t MongoDocument::get_int64(std::string_view key, int64_t default_value) const
{
    const auto* value = find(key);
    return value ? value->to_int64(default_value) : default_value;
}

double MongoDocument::get_double(std::string_view key, double default_value) const
{
    const auto* value = find(key);
    return value ? value->to_double(default_value) : default_value;
}

bool MongoDocument::get_bool(std::string_view key, bool default_value) const
{
    const auto* value = find(key);
    return value ? value->to_bool(default_value) : default_value;
}

size_t MongoDocument::size() const
{
    return m_fields.size();
}

bool MongoDocument::empty() const
{
    return m_fields.empty();
}

const std::vector<MongoDocument::Field>& MongoDocument::fields() const
{
    return m_fields;
}

std::vector<MongoDocument::Field>& MongoDocument::fields()
{
    return m_fields;
}

MongoReply::MongoReply(MongoDocument document, int32_t flags) noexcept
    : m_document(std::move(document))
    , m_flags(flags)
{
}

MongoReply MongoReply::clone() const
{
    return MongoReply(m_document.clone(), m_flags);
}

const MongoDocument& MongoReply::document() const
{
    return m_document;
}

MongoDocument& MongoReply::document()
{
    return m_document;
}

bool MongoReply::ok() const
{
    const auto* ok_field = m_document.find("ok");
    if (!ok_field) {
        return false;
    }
    if (ok_field->is_bool()) {
        return ok_field->to_bool(false);
    }
    return ok_field->to_double(0.0) >= 1.0;
}

bool MongoReply::has_command_error() const
{
    return !ok();
}

int32_t MongoReply::error_code() const
{
    return m_document.get_int32("code", 0);
}

std::string MongoReply::error_message() const
{
    const auto message = m_document.get_string("errmsg", "");
    if (!message.empty()) {
        return message;
    }
    return m_document.get_string("$err", "");
}

} // namespace galay::mongo
