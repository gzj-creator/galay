/**
 * @file mongo_value.h
 * @brief BSON 值类型、文档与数组的 C++ 表示
 * @author galay-mongo
 * @version 1.0.0
 *
 * @details 定义 MongoDB BSON 数据模型的 C++ 抽象，包括：
 * - MongoValueType 枚举：BSON 值类型标识
 * - MongoValue 类：BSON 值的通用容器，支持隐式类型转换
 * - MongoArray 类：有序的 BSON 数组
 * - MongoDocument 类：保持字段插入顺序的键值对集合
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
 * @brief BSON 值类型枚举
 */
enum class MongoValueType : uint8_t
{
    Null,       ///< 空值
    Bool,       ///< 布尔值
    Int32,      ///< 32 位整数
    Int64,      ///< 64 位整数
    Double,     ///< 双精度浮点数
    String,     ///< UTF-8 字符串
    Binary,     ///< 二进制数据
    Document,   ///< 嵌套文档
    Array,      ///< 数组
    ObjectId,   ///< 12 字节 ObjectId
    DateTime,   ///< UTC 日期时间（毫秒时间戳）
    Timestamp,  ///< MongoDB 内部时间戳
};

/**
 * @brief BSON 值的通用容器
 * @details 支持 Null/Bool/Int32/Int64/Double/String/Binary/Document/Array，
 * 通过隐式构造函数可直接从 C++ 原生类型转换。
 * 使用 std::variant 存储实际值，通过类型标签区分特殊类型（ObjectId、DateTime、Timestamp）。
 */
class MongoValue
{
public:
    using Binary = std::vector<uint8_t>;          ///< 二进制数据类型
    using ObjectIdBytes = std::array<uint8_t, 12>; ///< 内联 12 字节 BSON ObjectId（零堆分配）

    MongoValue();                       ///< 构造 Null 值
    MongoValue(std::nullptr_t);         ///< 构造 Null 值
    /**
     * @brief 构造 Bool 值
     * @param value 待设置或处理的值
     */
    MongoValue(bool value);
    /**
     * @brief 构造 Int32 值
     * @param value 待设置或处理的值
     */
    MongoValue(int32_t value);
    /**
     * @brief 构造 Int64 值
     * @param value 待设置或处理的值
     */
    MongoValue(int64_t value);
    /**
     * @brief 构造 Double 值
     * @param value 待设置或处理的值
     */
    MongoValue(double value);
    /**
     * @brief 构造 String 值
     * @param value 待设置或处理的值
     */
    MongoValue(std::string value);
    /**
     * @brief 构造 String 值（从 C 字符串）
     * @param value 待设置或处理的值
     */
    MongoValue(const char* value);
    /**
     * @brief 构造 Binary 值
     * @param value 待设置或处理的值
     */
    MongoValue(Binary value);
    /**
     * @brief 构造嵌套 Document 值
     * @param value 待设置或处理的值
     */
    MongoValue(MongoDocument value);
    /**
     * @brief 构造 Array 值
     * @param value 待设置或处理的值
     */
    MongoValue(MongoArray value);
    MongoValue(MongoValue&&) noexcept = default;             ///< 移动构造，转移 BSON 值所有权
    /**
     * @brief 移动赋值，转移 BSON 值所有权
     * @return 当前对象引用
     */
    MongoValue& operator=(MongoValue&&) noexcept = default;

    /**
     * @brief 显式深拷贝 BSON 值
     * @return 独立副本；嵌套 Document/Array 会递归 clone，不共享可变状态
     */
    [[nodiscard]] MongoValue clone() const;

    /// @name 工厂方法（用于 BSON 特殊类型，保留类型信息）
    /// @{
    /**
     * @brief 从十六进制字符串创建 ObjectId 值
     * @param oid 24 字符的十六进制 ObjectId 字符串
     * @return 成功时返回类型为 ObjectId 的 MongoValue；失败时返回错误描述
     */
    static std::expected<MongoValue, std::string> from_object_id(std::string_view oid);

    /**
     * @brief 从原始 12 字节直接创建内联 ObjectId 值（零堆分配）
     * @param bytes 12 字节 ObjectId 原始字节
     * @return 类型为 ObjectId 的 MongoValue
     */
    static MongoValue from_object_id_bytes(const ObjectIdBytes& bytes) noexcept;

    /**
     * @brief 从毫秒时间戳创建 DateTime 值
     * @param millis UTC 毫秒时间戳
     * @return 类型为 DateTime 的 MongoValue
     */
    static MongoValue from_date_time(int64_t millis);

    /**
     * @brief 从时间戳创建 Timestamp 值
     * @param ts MongoDB 内部时间戳
     * @return 类型为 Timestamp 的 MongoValue
     */
    static MongoValue from_timestamp(uint64_t ts);
    /// @}

    /**
     * @brief 返回当前值的类型
     * @return BSON 值类型枚举
     */
    MongoValueType type() const;

    /// @name 类型判断
    /// @{
    /// @return 满足所检查条件时返回 true，否则返回 false
    /**
     * @brief 判断是否为 Null
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_null() const;
    /**
     * @brief 判断是否为 Bool
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_bool() const;
    /**
     * @brief 判断是否为 Int32
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_int32() const;
    /**
     * @brief 判断是否为 Int64
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_int64() const;
    /**
     * @brief 判断是否为 Double
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_double() const;
    /**
     * @brief 判断是否为 String
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_string() const;
    /**
     * @brief 判断是否为 Binary
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_binary() const;
    /**
     * @brief 判断是否为 Document
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_document() const;
    /**
     * @brief 判断是否为 Array
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_array() const;
    /**
     * @brief 判断是否为 ObjectId
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_object_id() const;
    /**
     * @brief 判断是否为 DateTime
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_date_time() const;
    /**
     * @brief 判断是否为 Timestamp
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_timestamp() const;
    /// @}

    /// @name 值提取（类型不匹配时返回默认值或空引用）
    /// @{
    /**
     * @brief 提取布尔值
     * @param default_value 类型不匹配时的默认值
     * @return 布尔值
     */
    bool to_bool(bool default_value = false) const;

    /**
     * @brief 提取 32 位整数值
     * @param default_value 类型不匹配时的默认值
     * @return 32 位整数
     */
    int32_t to_int32(int32_t default_value = 0) const;

    /**
     * @brief 提取 64 位整数值
     * @param default_value 类型不匹配时的默认值
     * @return 64 位整数
     */
    int64_t to_int64(int64_t default_value = 0) const;

    /**
     * @brief 提取双精度浮点数值
     * @param default_value 类型不匹配时的默认值
     * @return 双精度浮点数
     */
    double to_double(double default_value = 0.0) const;

    /**
     * @brief 提取字符串引用
     * @return 字符串的只读引用；类型不匹配时返回空字符串引用
     */
    const std::string& to_string() const;

    /**
     * @brief 提取二进制数据引用
     * @return 二进制数据的只读引用；类型不匹配时返回空 Binary 引用
     */
    const Binary& to_binary() const;

    /**
     * @brief 提取嵌套文档引用
     * @return 文档的只读引用
     */
    const MongoDocument& to_document() const;

    /**
     * @brief 提取数组引用
     * @return 数组的只读引用
     */
    const MongoArray& to_array() const;

    /**
     * @brief 提取 12 字节 ObjectId 原始字节引用（零分配）
     * @return 12 字节只读引用；非 ObjectId 类型返回全零常量引用
     */
    const ObjectIdBytes& to_object_id_bytes() const noexcept;

    /**
     * @brief 按需格式化 ObjectId 为 24 字符小写十六进制字符串
     * @return 24 字符十六进制字符串；非 ObjectId 类型返回空串
     */
    std::string to_object_id_hex() const;
    /// @}

    /// @name 可变引用访问（类型不匹配时行为未定义）
    /// @{
    /// @return MongoDocument& 引用
    /**
     * @brief 获取文档的可变引用
     * @return MongoDocument& 引用
     */
    MongoDocument& as_document();
    /**
     * @brief 获取数组的可变引用
     * @return MongoArray& 引用
     */
    MongoArray& as_array();
    /// @}

private:
    MongoValue(const MongoValue&) = delete;
    MongoValue& operator=(const MongoValue&) = delete;

    using DocumentPtr = std::shared_ptr<MongoDocument>;  ///< 文档共享指针类型
    using ArrayPtr = std::shared_ptr<MongoArray>;        ///< 数组共享指针类型
    using Storage = std::variant<std::nullptr_t,
                                 bool,
                                 int32_t,
                                 int64_t,
                                 double,
                                 std::string,
                                 Binary,
                                 DocumentPtr,
                                 ArrayPtr,
                                 ObjectIdBytes>;

    Storage m_storage;                              ///< 值存储
    MongoValueType m_type_tag = MongoValueType::Null; ///< 类型标签（用于区分 DateTime/Timestamp）

    struct ObjectIdTag {};    ///< ObjectId 构造标签
    struct DateTimeTag {};    ///< DateTime 构造标签
    struct TimestampTag {};   ///< Timestamp 构造标签
    /**
     * @brief ObjectId 内部构造
     * @param oid 12 字节对象标识符
     */
    MongoValue(ObjectIdTag, ObjectIdBytes oid) noexcept;
    /**
     * @brief DateTime 内部构造
     * @param millis 时间，单位为毫秒
     */
    MongoValue(DateTimeTag, int64_t millis);
    /**
     * @brief Timestamp 内部构造
     * @param ts 时间戳值
     */
    MongoValue(TimestampTag, uint64_t ts);

    static const std::string kEmptyString;   ///< 空字符串常量（类型不匹配时返回）
    static const Binary kEmptyBinary;        ///< 空 Binary 常量（类型不匹配时返回）
    static const ObjectIdBytes kEmptyObjectId; ///< 全零 ObjectId 常量（类型不匹配时返回）
};

/**
 * @brief BSON 数组，有序的 MongoValue 集合
 * @details 按索引顺序存储元素，支持追加、随机访问和容量预留
 */
class MongoArray
{
public:
    MongoArray() = default;
    MongoArray(MongoArray&&) noexcept = default;             ///< 移动构造，转移数组元素所有权
    /**
     * @brief 移动赋值，转移数组元素所有权
     * @return 当前对象引用
     */
    MongoArray& operator=(MongoArray&&) noexcept = default;

    /**
     * @brief 从已有值列表构造
     * @param values 值列表
     */
    explicit MongoArray(std::vector<MongoValue> values);

    /**
     * @brief 显式深拷贝数组
     * @return 元素递归 clone 后的新数组
     */
    [[nodiscard]] MongoArray clone() const;

    /**
     * @brief 追加一个元素
     * @param value 要追加的值
     * @return 无返回值
     */
    void append(MongoValue value);

    /**
     * @brief 预分配容量
     * @param n 预分配的元素数量
     * @return 无返回值
     */
    void reserve(size_t n);

    /**
     * @brief 返回元素数量
     * @return 数组长度
     */
    size_t size() const;

    /**
     * @brief 判断是否为空
     * @return 数组为空时返回 true
     */
    bool empty() const;

    /**
     * @brief 按索引访问（带边界检查）
     * @param index 元素索引
     * @return 成功时返回元素的只读引用；越界时返回错误描述
     */
    std::expected<std::reference_wrapper<const MongoValue>, std::string> at(size_t index) const;

    /**
     * @brief 按索引访问（不做边界检查）
     * @param index 元素索引
     * @return 元素的只读引用
     */
    const MongoValue& operator[](size_t index) const;

    /**
     * @brief 获取底层值列表的只读引用
     * @return 值列表的只读引用
     */
    const std::vector<MongoValue>& values() const;

    /**
     * @brief 获取底层值列表的可变引用
     * @return 值列表的可变引用
     */
    std::vector<MongoValue>& values();

private:
    MongoArray(const MongoArray&) = delete;
    MongoArray& operator=(const MongoArray&) = delete;

    std::vector<MongoValue> m_values;  ///< 底层值存储
};

/**
 * @brief BSON 文档，保持字段插入顺序的键值对集合
 * @details 字段按插入顺序存储，支持追加、设置、查找和便捷取值方法。
 * 不对键的唯一性做强制约束，append 不检查重复键，set 方法会更新已存在的键。
 */
class MongoDocument
{
public:
    using Field = std::pair<std::string, MongoValue>;  ///< 字段类型（键值对）

    MongoDocument() = default;
    MongoDocument(MongoDocument&&) noexcept = default;             ///< 移动构造，转移字段所有权
    /**
     * @brief 移动赋值，转移字段所有权
     * @return 当前对象引用
     */
    MongoDocument& operator=(MongoDocument&&) noexcept = default;

    /**
     * @brief 从已有字段列表构造
     * @param fields 字段列表
     */
    explicit MongoDocument(std::vector<Field> fields);

    /**
     * @brief 显式深拷贝文档
     * @return 字段值递归 clone 后的新文档
     */
    [[nodiscard]] MongoDocument clone() const;

    /**
     * @brief 追加字段（不检查重复键）
     * @param key 字段名
     * @param value 字段值
     * @return 无返回值
     */
    void append(std::string key, MongoValue value);

    /**
     * @brief 设置字段（已存在则更新，否则追加）
     * @param key 字段名
     * @param value 字段值
     * @return 无返回值
     */
    void set(std::string key, MongoValue value);

    /**
     * @brief 判断是否存在指定键
     * @param key 字段名
     * @return 存在时返回 true
     */
    bool has(const std::string& key) const;

    /**
     * @brief 查找指定键，未找到返回 nullptr
     * @param key 字段名
     * @return 值指针；未找到时为 nullptr
     */
    const MongoValue* find(const std::string& key) const;

    /**
     * @brief 查找指定键（可变版本），未找到返回 nullptr
     * @param key 字段名
     * @return 可变值指针；未找到时为 nullptr
     */
    MongoValue* find(const std::string& key);

    /**
     * @brief 按键访问
     * @param key 字段名
     * @return 成功时返回值的只读引用；键不存在时返回错误描述
     */
    std::expected<std::reference_wrapper<const MongoValue>, std::string> at(const std::string& key) const;

    /// @name 便捷取值方法（键不存在或类型不匹配时返回默认值）
    /// @{
    /// @param key 键
    /// @param default_value 默认值
    /// @return 处理后的 std::string 结果
    /**
     * @brief 获取字符串值
     * @param key 键
     * @param default_value 默认值
     * @return 处理后的 std::string 结果
     */
    std::string get_string(const std::string& key, std::string default_value = "") const;
    /**
     * @brief 获取 32 位整数值
     * @param key 键
     * @param default_value 默认值
     * @return int32_t 操作结果
     */
    int32_t get_int32(const std::string& key, int32_t default_value = 0) const;
    /**
     * @brief 获取 64 位整数值
     * @param key 键
     * @param default_value 默认值
     * @return int64_t 操作结果
     */
    int64_t get_int64(const std::string& key, int64_t default_value = 0) const;
    /**
     * @brief 获取双精度浮点数值
     * @param key 键
     * @param default_value 默认值
     * @return double 操作结果
     */
    double get_double(const std::string& key, double default_value = 0.0) const;
    /**
     * @brief 获取布尔值
     * @param key 键
     * @param default_value 默认值
     * @return 当前存储的布尔值
     */
    bool get_bool(const std::string& key, bool default_value = false) const;
    /// @}

    /**
     * @brief 返回字段数量
     * @return 字段数
     */
    size_t size() const;

    /**
     * @brief 判断是否为空
     * @return 无字段时返回 true
     */
    bool empty() const;

    /**
     * @brief 获取底层字段列表的只读引用
     * @return 字段列表的只读引用
     */
    const std::vector<Field>& fields() const;

    /**
     * @brief 获取底层字段列表的可变引用
     * @return 字段列表的可变引用
     */
    std::vector<Field>& fields();

private:
    MongoDocument(const MongoDocument&) = delete;
    MongoDocument& operator=(const MongoDocument&) = delete;

    std::vector<Field> m_fields;  ///< 底层字段存储
};

/**
 * @brief MongoDB 服务端响应的封装，提供 ok/error 状态判断
 * @details 封装原始响应文档，提供便捷方法判断响应状态和提取错误信息
 */
class MongoReply
{
public:
    MongoReply() = default;
    MongoReply(MongoReply&&) noexcept = default;             ///< 移动构造，转移响应文档所有权
    /**
     * @brief 移动赋值，转移响应文档所有权
     * @return 当前对象引用
     */
    MongoReply& operator=(MongoReply&&) noexcept = default;

    /**
     * @brief 从原始响应文档构造
     * @param document 服务端响应文档
     */
    explicit MongoReply(MongoDocument document);

    /**
     * @brief 显式深拷贝响应
     * @return 响应文档 clone 后的新响应
     */
    [[nodiscard]] MongoReply clone() const;

    /**
     * @brief 获取原始响应文档
     * @return 文档的只读引用
     */
    const MongoDocument& document() const;

    /**
     * @brief 获取原始响应文档（可变）
     * @return 文档的可变引用
     */
    MongoDocument& document();

    /**
     * @brief 判断响应是否成功（ok == 1）
     * @return 成功时返回 true
     */
    bool ok() const;

    /**
     * @brief 判断响应中是否包含命令错误
     * @return 包含错误时返回 true
     */
    bool has_command_error() const;

    /**
     * @brief 返回服务端错误码
     * @return 错误码；无错误时返回 0
     */
    int32_t error_code() const;

    /**
     * @brief 返回服务端错误消息
     * @return 错误消息字符串
     */
    std::string error_message() const;

private:
    MongoReply(const MongoReply&) = delete;
    MongoReply& operator=(const MongoReply&) = delete;

    MongoDocument m_document;  ///< 原始响应文档
};

} // namespace galay::mongo

#endif // GALAY_MONGO_VALUE_H
