/**
 * @file mongo_value.h
 * @brief BSON 值类型、文档与数组的 C++ 表示
 * @author galay-mongo
 * @version 1.0.0
 *
 * @details 定义 MongoDB BSON 数据模型的 C++ 抽象，包括：
 * - MongoValueType 枚举：BSON 值类型标识
 * - MongoBinary / MongoRegex / MongoDecimal128：BSON 扩展类型负载
 * - MongoValue 类：BSON 值的通用容器，支持隐式类型转换与严格类型标签同步
 * - MongoArray 类：有序的 BSON 数组
 * - MongoDocument 类：保持字段插入顺序的键值对集合（支持 string_view 透明查找）
 * - MongoReply 类：服务端响应的封装
 */

#ifndef GALAY_MONGO_VALUE_H
#define GALAY_MONGO_VALUE_H

#include <array>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace galay::mongo
{

class MongoDocument;
class MongoArray;

/**
 * @brief BSON 二进制数据（保留子类型 subtype）
 */
struct MongoBinary
{
    static constexpr uint8_t kSubtypeGeneric = 0x00;
    static constexpr uint8_t kSubtypeFunction = 0x01;
    static constexpr uint8_t kSubtypeBinaryLegacy = 0x02;
    static constexpr uint8_t kSubtypeUuidLegacy = 0x03;
    static constexpr uint8_t kSubtypeUuid = 0x04;
    static constexpr uint8_t kSubtypeMd5 = 0x05;
    static constexpr uint8_t kSubtypeEncrypted = 0x06;
    static constexpr uint8_t kSubtypeColumn = 0x07;
    static constexpr uint8_t kSubtypeUserDefined = 0x80;

    std::vector<uint8_t> bytes;
    uint8_t subtype = kSubtypeGeneric;

    bool operator==(const MongoBinary&) const = default;
};

/**
 * @brief BSON 正则表达式（pattern + options，不含内嵌 NUL）
 */
struct MongoRegex
{
    std::string pattern;
    std::string options;

    bool operator==(const MongoRegex&) const = default;
};

/**
 * @brief BSON IEEE 754-2008 128 位十进制浮点数（16 字节小端原始表示）
 */
struct MongoDecimal128
{
    std::array<uint8_t, 16> bytes{};

    bool operator==(const MongoDecimal128&) const = default;
};

/**
 * @brief BSON 值类型枚举
 */
enum class MongoValueType : uint8_t
{
    Null,       ///< 空值 (0x0A)
    Bool,       ///< 布尔值 (0x08)
    Int32,      ///< 32 位整数 (0x10)
    Int64,      ///< 64 位整数 (0x12)
    Double,     ///< 双精度浮点数 (0x01)
    String,     ///< UTF-8 字符串 (0x02)
    Binary,     ///< 二进制数据 (0x05)
    Document,   ///< 嵌套文档 (0x03)
    Array,      ///< 数组 (0x04)
    ObjectId,   ///< 12 字节 ObjectId (0x07)
    DateTime,   ///< UTC 日期时间（毫秒时间戳，0x09）
    Timestamp,  ///< MongoDB 内部时间戳 (0x11)
    Decimal128, ///< 128 位十进制浮点数 (0x13)
    Regex,      ///< 正则表达式 (0x0B)
    MinKey,     ///< 比较最小哨兵键 (0xFF)
    MaxKey,     ///< 比较最大哨兵键 (0x7F)
    Undefined,  ///< BSON Undefined（已弃用，0x06）
    JavaScript, ///< JavaScript 代码字符串 (0x0D)
};

/**
 * @brief BSON 值的通用容器
 * @details 支持全部常见及扩展 BSON 类型，嵌套 Document/Array 使用 std::unique_ptr 独占持有，
 *          并通过显式 clone() 深拷贝。m_type_tag 在所有构造、移动与可变访问路径中严格保持同步。
 */
class MongoValue
{
public:
    using Binary = std::vector<uint8_t>;              ///< 二进制字节向量别名
    using ObjectIdBytes = std::array<uint8_t, 12>;    ///< 内联 12 字节 BSON ObjectId（零堆分配）
    using Decimal128Bytes = std::array<uint8_t, 16>;  ///< 内联 16 字节 BSON Decimal128（零堆分配）

    MongoValue() noexcept;                            ///< 构造 Null 值
    MongoValue(std::nullptr_t) noexcept;              ///< 构造 Null 值
    MongoValue(bool value) noexcept;                  ///< 构造 Bool 值
    MongoValue(int32_t value) noexcept;               ///< 构造 Int32 值
    MongoValue(int64_t value) noexcept;               ///< 构造 Int64 值
    MongoValue(double value) noexcept;                ///< 构造 Double 值
    MongoValue(std::string value) noexcept;           ///< 构造 String 值
    MongoValue(const char* value);                    ///< 构造 String 值（从 C 字符串）
    MongoValue(Binary value) noexcept;                ///< 构造通用子类型(0x00) Binary 值
    MongoValue(Binary value, uint8_t subtype) noexcept; ///< 构造指定子类型的 Binary 值
    MongoValue(MongoBinary value) noexcept;           ///< 构造带子类型的 Binary 值
    MongoValue(MongoDocument value);                  ///< 构造嵌套 Document 值
    MongoValue(MongoArray value);                     ///< 构造 Array 值
    MongoValue(MongoRegex value);                     ///< 构造 Regex 值
    MongoValue(MongoDecimal128 value) noexcept;       ///< 构造 Decimal128 值

    ~MongoValue() noexcept;
    MongoValue(MongoValue&& other) noexcept;
    MongoValue& operator=(MongoValue&& other) noexcept;

    /**
     * @brief 显式深拷贝 BSON 值
     * @return 独立副本；嵌套 Document/Array 会递归 clone，不共享可变状态
     */
    [[nodiscard]] MongoValue clone() const;

    /// @name 工厂方法（用于 BSON 特殊类型，保留精确类型标签与元数据）
    /// @{
    static MongoValue from_binary(Binary bytes, uint8_t subtype = MongoBinary::kSubtypeGeneric) noexcept;
    static std::expected<MongoValue, std::string> from_object_id(std::string_view oid);
    static MongoValue from_object_id_bytes(const ObjectIdBytes& bytes) noexcept;
    static MongoValue from_date_time(int64_t millis) noexcept;
    static MongoValue from_timestamp(uint64_t ts) noexcept;
    static MongoValue from_decimal128(const Decimal128Bytes& bytes) noexcept;
    static MongoValue from_decimal128(uint64_t low_le, uint64_t high_le) noexcept;
    static MongoValue from_regex(std::string pattern, std::string options = "");
    static MongoValue from_javascript(std::string code) noexcept;
    static MongoValue from_min_key() noexcept;
    static MongoValue from_max_key() noexcept;
    static MongoValue from_undefined() noexcept;
    static MongoValue min_key() noexcept { return from_min_key(); }
    static MongoValue max_key() noexcept { return from_max_key(); }
    static MongoValue undefined() noexcept { return from_undefined(); }
    /// @}

    /**
     * @brief 返回当前值的精确 BSON 类型标签
     */
    [[nodiscard]] MongoValueType type() const noexcept { return m_type_tag; }

    /// @name 类型判断
    /// @{
    [[nodiscard]] bool is_null() const noexcept { return m_type_tag == MongoValueType::Null; }
    [[nodiscard]] bool is_bool() const noexcept { return m_type_tag == MongoValueType::Bool; }
    [[nodiscard]] bool is_int32() const noexcept { return m_type_tag == MongoValueType::Int32; }
    [[nodiscard]] bool is_int64() const noexcept { return m_type_tag == MongoValueType::Int64; }
    [[nodiscard]] bool is_double() const noexcept { return m_type_tag == MongoValueType::Double; }
    [[nodiscard]] bool is_string() const noexcept { return m_type_tag == MongoValueType::String; }
    [[nodiscard]] bool is_binary() const noexcept { return m_type_tag == MongoValueType::Binary; }
    [[nodiscard]] bool is_document() const noexcept { return m_type_tag == MongoValueType::Document; }
    [[nodiscard]] bool is_array() const noexcept { return m_type_tag == MongoValueType::Array; }
    [[nodiscard]] bool is_object_id() const noexcept { return m_type_tag == MongoValueType::ObjectId; }
    [[nodiscard]] bool is_date_time() const noexcept { return m_type_tag == MongoValueType::DateTime; }
    [[nodiscard]] bool is_timestamp() const noexcept { return m_type_tag == MongoValueType::Timestamp; }
    [[nodiscard]] bool is_decimal128() const noexcept { return m_type_tag == MongoValueType::Decimal128; }
    [[nodiscard]] bool is_regex() const noexcept { return m_type_tag == MongoValueType::Regex; }
    [[nodiscard]] bool is_min_key() const noexcept { return m_type_tag == MongoValueType::MinKey; }
    [[nodiscard]] bool is_max_key() const noexcept { return m_type_tag == MongoValueType::MaxKey; }
    [[nodiscard]] bool is_undefined() const noexcept { return m_type_tag == MongoValueType::Undefined; }
    [[nodiscard]] bool is_javascript() const noexcept { return m_type_tag == MongoValueType::JavaScript; }
    /// @}

    /// @name 值提取（类型不匹配时返回默认值或空常量引用）
    /// @{
    bool to_bool(bool default_value = false) const;
    int32_t to_int32(int32_t default_value = 0) const;
    int64_t to_int64(int64_t default_value = 0) const;
    uint64_t to_timestamp(uint64_t default_value = 0) const noexcept;
    double to_double(double default_value = 0.0) const;
    const std::string& to_string() const;
    const std::string& to_javascript() const noexcept;
    const Binary& to_binary() const;
    uint8_t binary_subtype() const noexcept;
    const MongoBinary& to_mongo_binary() const noexcept;
    const MongoDocument& to_document() const;
    const MongoArray& to_array() const;
    const ObjectIdBytes& to_object_id_bytes() const noexcept;
    std::string to_object_id_hex() const;
    const Decimal128Bytes& to_decimal128_bytes() const noexcept;
    MongoDecimal128 to_decimal128() const noexcept;
    const MongoRegex& to_regex() const noexcept;
    /// @}

    /// @name 可变引用访问（若当前非对应容器类型则重置为空容器并同步更新类型标签）
    /// @{
    MongoDocument& as_document();
    MongoArray& as_array();
    /// @}

private:
    MongoValue(const MongoValue&) = delete;
    MongoValue& operator=(const MongoValue&) = delete;

    using DocumentPtr = std::unique_ptr<MongoDocument>;
    using ArrayPtr = std::unique_ptr<MongoArray>;
    using RegexPtr = std::unique_ptr<MongoRegex>;
    using Storage = std::variant<std::nullptr_t,
                                 bool,
                                 int32_t,
                                 int64_t,
                                 double,
                                 std::string,
                                 MongoBinary,
                                 DocumentPtr,
                                 ArrayPtr,
                                 ObjectIdBytes,
                                 Decimal128Bytes,
                                 RegexPtr>;

    Storage m_storage;
    MongoValueType m_type_tag = MongoValueType::Null;

    struct ObjectIdTag {};
    struct DateTimeTag {};
    struct TimestampTag {};
    struct Decimal128Tag {};
    struct JavaScriptTag {};
    struct SentinelTag {};

    MongoValue(ObjectIdTag, ObjectIdBytes oid) noexcept;
    MongoValue(DateTimeTag, int64_t millis) noexcept;
    MongoValue(TimestampTag, uint64_t ts) noexcept;
    MongoValue(Decimal128Tag, Decimal128Bytes bytes) noexcept;
    MongoValue(JavaScriptTag, std::string code) noexcept;
    MongoValue(SentinelTag, MongoValueType sentinel_type) noexcept;

    static const std::string kEmptyString;
    static const MongoBinary kEmptyMongoBinary;
    static const ObjectIdBytes kEmptyObjectId;
    static const Decimal128Bytes kEmptyDecimal128;
    static const MongoRegex kEmptyRegex;
};

/**
 * @brief BSON 数组，有序的 MongoValue 集合
 */
class MongoArray
{
public:
    MongoArray() = default;
    MongoArray(MongoArray&&) noexcept = default;
    MongoArray& operator=(MongoArray&&) noexcept = default;

    explicit MongoArray(std::vector<MongoValue> values);

    [[nodiscard]] MongoArray clone() const;

    void append(MongoValue value);
    void reserve(size_t n);

    size_t size() const;
    bool empty() const;

    std::expected<std::reference_wrapper<const MongoValue>, std::string> at(size_t index) const;
    const MongoValue& operator[](size_t index) const;

    const std::vector<MongoValue>& values() const;
    std::vector<MongoValue>& values();

private:
    MongoArray(const MongoArray&) = delete;
    MongoArray& operator=(const MongoArray&) = delete;

    std::vector<MongoValue> m_values;
};

/**
 * @brief BSON 文档，保持字段插入顺序的键值对集合（支持 std::string_view 零分配透明查找）
 */
class MongoDocument
{
public:
    using Field = std::pair<std::string, MongoValue>;

    MongoDocument() = default;
    MongoDocument(MongoDocument&&) noexcept = default;
    MongoDocument& operator=(MongoDocument&&) noexcept = default;

    explicit MongoDocument(std::vector<Field> fields);

    [[nodiscard]] MongoDocument clone() const;

    void append(std::string key, MongoValue value);
    void set(std::string key, MongoValue value);

    [[nodiscard]] bool has(std::string_view key) const noexcept;
    [[nodiscard]] bool contains(std::string_view key) const noexcept { return has(key); }

    [[nodiscard]] const MongoValue* find(std::string_view key) const noexcept;
    [[nodiscard]] MongoValue* find(std::string_view key) noexcept;

    std::expected<std::reference_wrapper<const MongoValue>, std::string> at(std::string_view key) const;

    /// @name 便捷取值方法（键不存在或类型不匹配时返回默认值，查找过程零 std::string 分配）
    /// @{
    std::string get_string(std::string_view key, std::string_view default_value = "") const;
    int32_t get_int32(std::string_view key, int32_t default_value = 0) const;
    int64_t get_int64(std::string_view key, int64_t default_value = 0) const;
    double get_double(std::string_view key, double default_value = 0.0) const;
    bool get_bool(std::string_view key, bool default_value = false) const;
    /// @}

    size_t size() const;
    bool empty() const;

    const std::vector<Field>& fields() const;
    std::vector<Field>& fields();

private:
    MongoDocument(const MongoDocument&) = delete;
    MongoDocument& operator=(const MongoDocument&) = delete;

    std::vector<Field> m_fields;
};

/**
 * @brief MongoDB 服务端响应的封装，提供 ok/error 与 OP_MSG flags 状态判断
 */
class MongoReply
{
public:
    MongoReply() = default;
    MongoReply(MongoReply&&) noexcept = default;
    MongoReply& operator=(MongoReply&&) noexcept = default;

    explicit MongoReply(MongoDocument document, int32_t flags = 0) noexcept;

    [[nodiscard]] MongoReply clone() const;

    const MongoDocument& document() const;
    MongoDocument& document();

    bool ok() const;
    bool has_command_error() const;
    int32_t error_code() const;
    std::string error_message() const;

    [[nodiscard]] int32_t flags() const noexcept { return m_flags; }
    [[nodiscard]] bool more_to_come() const noexcept { return (static_cast<uint32_t>(m_flags) & 0x0002U) != 0; }

private:
    MongoReply(const MongoReply&) = delete;
    MongoReply& operator=(const MongoReply&) = delete;

    MongoDocument m_document;
    int32_t m_flags = 0;
};

} // namespace galay::mongo

#endif // GALAY_MONGO_VALUE_H
