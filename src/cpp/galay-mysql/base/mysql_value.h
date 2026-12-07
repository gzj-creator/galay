/**
 * @file mysql_value.h
 * @brief MySQL字段类型、字段定义、行数据和结果集
 * @author galay-mysql
 * @version 1.0.0
 *
 * @details 定义了MySQL协议中的字段类型枚举、字段标志、列定义(MysqlField)、
 *          行数据(MysqlRow)和完整结果集(MysqlResultSet)。
 */

#ifndef GALAY_MYSQL_VALUE_H
#define GALAY_MYSQL_VALUE_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace galay::mysql
{

class MysqlResultSet;

namespace detail
{

struct MysqlArenaCell
{
    uint32_t block_idx = 0;
    uint32_t offset = 0;
    uint32_t length = 0;
    bool is_null = true;
};

struct MysqlResultArena
{
    std::vector<std::string> blocks;
    std::vector<MysqlArenaCell> cells;
    size_t next_block_capacity = 4096;

    void reserve_cells(size_t total_cells)
    {
        if (cells.capacity() < total_cells) {
            cells.reserve(total_cells);
        }
    }

    void append_null()
    {
        cells.push_back(MysqlArenaCell{0, 0, 0, true});
    }

    void append_bytes(const char* data, size_t len)
    {
        if (len == 0) {
            cells.push_back(MysqlArenaCell{0, 0, 0, false});
            return;
        }
        if (blocks.empty() || blocks.back().size() + len > blocks.back().capacity()) {
            const size_t cap = len > next_block_capacity ? len : next_block_capacity;
            std::string block;
            block.reserve(cap);
            blocks.push_back(std::move(block));
            if (next_block_capacity < (1ULL << 20)) {
                next_block_capacity <<= 1;
            }
        }
        std::string& cur = blocks.back();
        const uint32_t block_idx = static_cast<uint32_t>(blocks.size() - 1);
        const uint32_t offset = static_cast<uint32_t>(cur.size());
        cur.append(data, len);
        cells.push_back(MysqlArenaCell{block_idx, offset, static_cast<uint32_t>(len), false});
    }

    [[nodiscard]] std::string_view cell_view(const MysqlArenaCell& cell) const noexcept
    {
        if (cell.is_null || cell.length == 0) {
            return {};
        }
        const std::string& blk = blocks[cell.block_idx];
        return std::string_view(blk.data() + cell.offset, cell.length);
    }

    [[nodiscard]] std::unique_ptr<MysqlResultArena> clone() const
    {
        auto copy = std::make_unique<MysqlResultArena>();
        copy->blocks.reserve(blocks.size());
        for (const auto& blk : blocks) {
            std::string dup;
            dup.reserve(blk.size());
            dup.assign(blk.data(), blk.size());
            copy->blocks.push_back(std::move(dup));
        }
        copy->cells = cells;
        copy->next_block_capacity = next_block_capacity;
        return copy;
    }
};

} // namespace detail

/**
 * @brief MySQL字段类型枚举
 * @details 对应MySQL协议中的MySQLType值
 */
enum class MysqlFieldType : uint8_t
{
    DECIMAL     = 0x00,  ///< DECIMAL类型
    TINY        = 0x01,  ///< TINYINT类型
    SHORT       = 0x02,  ///< SMALLINT类型
    LONG        = 0x03,  ///< INT类型
    FLOAT       = 0x04,  ///< FLOAT类型
    DOUBLE      = 0x05,  ///< DOUBLE类型
    NULL_TYPE   = 0x06,  ///< NULL类型
    TIMESTAMP   = 0x07,  ///< TIMESTAMP类型
    LONGLONG    = 0x08,  ///< BIGINT类型
    INT24       = 0x09,  ///< MEDIUMINT类型
    DATE        = 0x0a,  ///< DATE类型
    TIME        = 0x0b,  ///< TIME类型
    DATETIME    = 0x0c,  ///< DATETIME类型
    YEAR        = 0x0d,  ///< YEAR类型
    NEWDATE     = 0x0e,  ///< NEWDATE类型
    VARCHAR     = 0x0f,  ///< VARCHAR类型
    BIT         = 0x10,  ///< BIT类型
    JSON        = 0xf5,  ///< JSON类型
    NEWDECIMAL  = 0xf6,  ///< NEWDECIMAL类型
    ENUM        = 0xf7,  ///< ENUM类型
    SET         = 0xf8,  ///< SET类型
    TINY_BLOB   = 0xf9,  ///< TINYBLOB类型
    MEDIUM_BLOB = 0xfa,  ///< MEDIUMBLOB类型
    LONG_BLOB   = 0xfb,  ///< LONGBLOB类型
    BLOB        = 0xfc,  ///< BLOB类型
    VAR_STRING  = 0xfd,  ///< VAR_STRING类型
    STRING      = 0xfe,  ///< STRING类型
    GEOMETRY    = 0xff,  ///< GEOMETRY类型
};

/**
 * @brief MySQL字段标志位
 * @details 对应MySQL协议中ColumnDefinition的flags字段
 */
enum MysqlFieldFlags : uint16_t
{
    NOT_NULL_FLAG       = 0x0001, ///< 不允许NULL值
    PRI_KEY_FLAG        = 0x0002, ///< 主键字段
    UNIQUE_KEY_FLAG     = 0x0004, ///< 唯一键字段
    MULTIPLE_KEY_FLAG   = 0x0008, ///< 非唯一键字段
    BLOB_FLAG           = 0x0010, ///< BLOB字段
    UNSIGNED_FLAG       = 0x0020, ///< 无符号字段
    ZEROFILL_FLAG       = 0x0040, ///< 零填充字段
    BINARY_FLAG         = 0x0080, ///< 二进制字段
    ENUM_FLAG           = 0x0100, ///< ENUM字段
    AUTO_INCREMENT_FLAG = 0x0200, ///< 自增字段
    TIMESTAMP_FLAG      = 0x0400, ///< TIMESTAMP字段
    SET_FLAG            = 0x0800, ///< SET字段
    NUM_FLAG            = 0x8000, ///< 数值字段
};

/**
 * @brief 列定义
 * @details 表示MySQL结果集中一列的元数据信息，包括列名、类型、标志等。
 */
class MysqlField
{
public:
    MysqlField() = default;
    MysqlField(MysqlField&&) noexcept = default;
    MysqlField& operator=(MysqlField&&) noexcept = default;

    /**
     * @brief 构造列定义
     * @param name 列名
     * @param type 字段类型
     * @param flags 字段标志
     * @param column_length 列长度
     * @param decimals 小数位数
     */
    MysqlField(std::string name, MysqlFieldType type, uint16_t flags,
               uint32_t column_length, uint8_t decimals);

    /**
     * @brief 显式复制列定义
     * @return 拥有独立字符串存储的新列定义
     */
    [[nodiscard]] MysqlField clone() const;

    const std::string& name() const { return m_name; }
    MysqlFieldType type() const { return m_type; }
    uint16_t flags() const { return m_flags; }
    uint32_t column_length() const { return m_column_length; }
    uint8_t decimals() const { return m_decimals; }

    void set_catalog(std::string catalog) { m_catalog = std::move(catalog); }
    void set_schema(std::string schema) { m_schema = std::move(schema); }
    void set_table(std::string table) { m_table = std::move(table); }
    void set_org_table(std::string org_table) { m_org_table = std::move(org_table); }
    void set_org_name(std::string org_name) { m_org_name = std::move(org_name); }
    void set_character_set(uint16_t cs) { m_character_set = cs; }

    const std::string& catalog() const { return m_catalog; }
    const std::string& schema() const { return m_schema; }
    const std::string& table() const { return m_table; }
    const std::string& org_table() const { return m_org_table; }
    const std::string& org_name() const { return m_org_name; }
    uint16_t character_set() const { return m_character_set; }

    bool is_not_null() const { return m_flags & NOT_NULL_FLAG; }
    bool is_primary_key() const { return m_flags & PRI_KEY_FLAG; }
    bool is_auto_increment() const { return m_flags & AUTO_INCREMENT_FLAG; }
    bool is_unsigned() const { return m_flags & UNSIGNED_FLAG; }

private:
    std::string m_catalog;                              ///< 目录名
    std::string m_schema;                               ///< 数据库名
    std::string m_table;                                ///< 表名
    std::string m_org_table;                            ///< 原始表名
    std::string m_name;                                 ///< 列名
    std::string m_org_name;                             ///< 原始列名
    uint32_t m_column_length = 0;                       ///< 列长度
    uint16_t m_character_set = 0;                       ///< 字符集编码
    uint16_t m_flags = 0;                               ///< 字段标志位
    MysqlFieldType m_type = MysqlFieldType::NULL_TYPE;  ///< 字段类型
    uint8_t m_decimals = 0;                             ///< 小数位数

    MysqlField(const MysqlField&) = delete;
    MysqlField& operator=(const MysqlField&) = delete;
};

/**
 * @brief 单行数据
 * @details 表示MySQL结果集中的一行。支持紧凑连续内存池(MysqlResultArena)后端存储，
 *          按需延迟物化 optional<string> 数组以消除逐单元格小内存分配。
 */
class MysqlRow
{
public:
    MysqlRow() = default;
    MysqlRow(MysqlRow&& other) noexcept;
    MysqlRow& operator=(MysqlRow&& other) noexcept;

    /**
     * @brief 构造指定列值的行
     * @param values 列值数组
     */
    explicit MysqlRow(std::vector<std::optional<std::string>> values);

    /**
     * @brief 显式复制行数据
     * @return 拥有独立列值字符串存储的新行
     */
    [[nodiscard]] MysqlRow clone() const;

    /**
     * @brief 获取列数
     * @return 对应的大小或数量
     */
    size_t size() const noexcept
    {
        return m_arena != nullptr ? static_cast<size_t>(m_col_count) : m_values.size();
    }

    /**
     * @brief 判断是否为空行
     * @return 为空时返回 true，否则返回 false
     */
    bool empty() const noexcept { return size() == 0; }

    /**
     * @brief 通过索引访问列值
     * @param index 列索引
     * @return 列值，NULL时为nullopt
     */
    const std::optional<std::string>& operator[](size_t index) const;

    /**
     * @brief 通过索引安全访问列值（无异常边界检查）
     * @param index 列索引
     * @return 索引有效时返回指向列值的指针，越界返回 nullptr
     */
    const std::optional<std::string>* try_at(size_t index) const noexcept;

    /**
     * @brief 判断指定列是否为NULL
     * @param index 列索引
     * @return 为NULL时返回true
     */
    bool is_null(size_t index) const noexcept;

    /**
     * @brief 零拷贝读取指定列的字符串视图
     * @param index 列索引
     * @return 非NULL时返回列内容视图，越界或NULL返回 nullopt
     */
    std::optional<std::string_view> get_string_view(size_t index) const noexcept;

    /**
     * @brief 获取指定列的字符串值
     * @param index 列索引
     * @param default_val 列为NULL时的默认值
     * @return 字符串值
     */
    std::string get_string(size_t index, const std::string& default_val = "") const;

    /**
     * @brief 获取指定列的有符号64位整数值
     * @param index 列索引
     * @param default_val 列为NULL或转换失败时的默认值
     * @return 整数值
     */
    int64_t get_int64(size_t index, int64_t default_val = 0) const noexcept;

    /**
     * @brief 获取指定列的无符号64位整数值
     * @param index 列索引
     * @param default_val 列为NULL或转换失败时的默认值
     * @return 整数值
     */
    uint64_t get_uint64(size_t index, uint64_t default_val = 0) const noexcept;

    /**
     * @brief 获取指定列的双精度浮点值
     * @param index 列索引
     * @param default_val 列为NULL或转换失败时的默认值
     * @return 浮点值
     */
    double get_double(size_t index, double default_val = 0.0) const noexcept;

    /**
     * @brief 获取所有列值的引用
     * @return 列值数组的常量引用
     */
    const std::vector<std::optional<std::string>>& values() const;

private:
    friend class MysqlResultSet;

    MysqlRow(const detail::MysqlResultArena* arena,
             uint32_t cell_offset,
             uint32_t col_count) noexcept
        : m_arena(arena)
        , m_cell_offset(cell_offset)
        , m_col_count(col_count)
        , m_values_materialized(false)
    {
    }

    void rebind_arena(const detail::MysqlResultArena* arena) noexcept
    {
        m_arena = arena;
    }

    void ensure_materialized() const;

    const detail::MysqlResultArena* m_arena = nullptr;
    uint32_t m_cell_offset = 0;
    uint32_t m_col_count = 0;
    mutable bool m_values_materialized = true;
    mutable std::vector<std::optional<std::string>> m_values; ///< 列值数组（按需物化或独立持有）

    MysqlRow(const MysqlRow&) = delete;
    MysqlRow& operator=(const MysqlRow&) = delete;
};

/**
 * @brief 完整结果集
 * @details 包含查询结果的列定义、行数据以及OK包信息（影响行数、最后插入ID等）。
 *          如果没有列定义（has_result_set()为false），则表示仅包含OK包的响应。
 */
class MysqlResultSet
{
public:
    MysqlResultSet() = default;
    MysqlResultSet(MysqlResultSet&&) noexcept = default;
    MysqlResultSet& operator=(MysqlResultSet&&) noexcept = default;

    /**
     * @brief 显式复制完整结果集
     * @return 拥有独立列定义、行数据和OK信息字符串的新结果集
     */
    [[nodiscard]] MysqlResultSet clone() const;

    void add_field(MysqlField field);
    void reserve_fields(size_t n) { m_fields.reserve(n); }
    size_t field_count() const { return m_fields.size(); }
    const MysqlField& field(size_t index) const noexcept;
    const MysqlField* try_field(size_t index) const noexcept;
    const std::vector<MysqlField>& fields() const { return m_fields; }

    void add_row(MysqlRow row);
    void add_arena_row(std::span<const std::optional<std::string_view>> cells);
    void reserve_rows(size_t n);
    size_t row_count() const { return m_rows.size(); }
    const MysqlRow& row(size_t index) const noexcept;
    const MysqlRow* try_row(size_t index) const noexcept;
    const std::vector<MysqlRow>& rows() const { return m_rows; }

    int find_field(std::string_view name) const noexcept;

    void set_affected_rows(uint64_t n) { m_affected_rows = n; }
    void set_last_insert_id(uint64_t id) { m_last_insert_id = id; }
    void set_warnings(uint16_t w) { m_warnings = w; }
    void set_status_flags(uint16_t f) { m_status_flags = f; }
    void set_info(std::string info) { m_info = std::move(info); }

    uint64_t affected_rows() const { return m_affected_rows; }
    uint64_t last_insert_id() const { return m_last_insert_id; }
    uint16_t warnings() const { return m_warnings; }
    uint16_t status_flags() const { return m_status_flags; }
    const std::string& info() const { return m_info; }

    bool has_result_set() const { return !m_fields.empty(); }

    /** @brief 获取或延迟创建底层连续单元格内存池（内部解析器快速路径使用）。 */
    detail::MysqlResultArena& ensure_arena();
    /** @brief 提交由 ensure_arena() 写入的一行单元格。 */
    void commit_arena_row(uint32_t cell_offset, uint32_t col_count);

private:
    std::unique_ptr<detail::MysqlResultArena> m_arena; ///< 连续单元格字符串存储池
    std::vector<MysqlField> m_fields;                  ///< 列定义数组
    std::vector<MysqlRow> m_rows;                      ///< 行数据数组
    std::string m_info;                                ///< 附加信息
    uint64_t m_affected_rows = 0;                      ///< 影响行数
    uint64_t m_last_insert_id = 0;                     ///< 最后插入ID
    uint16_t m_warnings = 0;                           ///< 警告数
    uint16_t m_status_flags = 0;                       ///< 状态标志

    MysqlResultSet(const MysqlResultSet&) = delete;
    MysqlResultSet& operator=(const MysqlResultSet&) = delete;
};

} // namespace galay::mysql

#endif // GALAY_MYSQL_VALUE_H
