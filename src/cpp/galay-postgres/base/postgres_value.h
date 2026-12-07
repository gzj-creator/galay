/**
 * @file postgres_value.h
 * @brief PostgreSQL column metadata, rows, and result sets.
 */

#ifndef GALAY_POSTGRES_VALUE_H
#define GALAY_POSTGRES_VALUE_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace galay::postgres
{

class PostgresResultSet;

namespace detail
{

struct PostgresArenaCell
{
    uint32_t block_idx = 0;
    uint32_t offset = 0;
    uint32_t length = 0;
    bool is_null = true;
};

struct PostgresResultArena
{
    std::vector<std::string> blocks;
    std::vector<PostgresArenaCell> cells;
    size_t next_block_capacity = 4096;

    void reserve_cells(size_t total_cells)
    {
        if (cells.capacity() < total_cells) {
            cells.reserve(total_cells);
        }
    }

    void append_null()
    {
        cells.push_back(PostgresArenaCell{0, 0, 0, true});
    }

    void append_bytes(const char* data, size_t len)
    {
        if (len == 0) {
            cells.push_back(PostgresArenaCell{0, 0, 0, false});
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
        cells.push_back(PostgresArenaCell{block_idx, offset, static_cast<uint32_t>(len), false});
    }

    [[nodiscard]] std::string_view cell_view(const PostgresArenaCell& cell) const noexcept
    {
        if (cell.is_null || cell.length == 0) {
            return {};
        }
        const std::string& blk = blocks[cell.block_idx];
        return std::string_view(blk.data() + cell.offset, cell.length);
    }

    [[nodiscard]] std::unique_ptr<PostgresResultArena> clone() const
    {
        auto copy = std::make_unique<PostgresResultArena>();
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

enum class PostgresOid : uint32_t
{
    BOOL = 16,
    BYTEA = 17,
    CHAR = 18,
    INT8 = 20,
    INT2 = 21,
    INT4 = 23,
    TEXT = 25,
    OID = 26,
    JSON = 114,
    FLOAT4 = 700,
    FLOAT8 = 701,
    VARCHAR = 1043,
    DATE = 1082,
    TIME = 1083,
    TIMESTAMP = 1114,
    TIMESTAMPTZ = 1184,
    NUMERIC = 1700,
    UUID = 2950,
    JSONB = 3802,
};

class PostgresField
{
public:
    PostgresField() = default;
    PostgresField(std::string name,
                  uint32_t table_oid,
                  int16_t column_index,
                  uint32_t type_oid,
                  int16_t type_size,
                  int32_t type_modifier,
                  int16_t format);
    PostgresField(PostgresField&&) noexcept = default;
    PostgresField& operator=(PostgresField&&) noexcept = default;

    [[nodiscard]] PostgresField clone() const;
    [[nodiscard]] const std::string& name() const noexcept { return m_name; }
    [[nodiscard]] uint32_t table_oid() const noexcept { return m_table_oid; }
    [[nodiscard]] uint32_t type_oid() const noexcept { return m_type_oid; }
    [[nodiscard]] int32_t type_modifier() const noexcept { return m_type_modifier; }
    [[nodiscard]] int16_t column_index() const noexcept { return m_column_index; }
    [[nodiscard]] int16_t type_size() const noexcept { return m_type_size; }
    [[nodiscard]] int16_t format() const noexcept { return m_format; }

private:
    std::string m_name;
    uint32_t m_table_oid = 0;
    uint32_t m_type_oid = 0;
    int32_t m_type_modifier = -1;
    int16_t m_column_index = 0;
    int16_t m_type_size = -1;
    int16_t m_format = 0;

    PostgresField(const PostgresField&) = delete;
    PostgresField& operator=(const PostgresField&) = delete;
};

class PostgresRow
{
public:
    PostgresRow() = default;
    explicit PostgresRow(std::vector<std::optional<std::string>> values);
    PostgresRow(PostgresRow&& other) noexcept;
    PostgresRow& operator=(PostgresRow&& other) noexcept;

    [[nodiscard]] PostgresRow clone() const;
    [[nodiscard]] size_t size() const noexcept
    {
        return m_arena != nullptr ? static_cast<size_t>(m_col_count) : m_values.size();
    }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    [[nodiscard]] const std::optional<std::string>& operator[](size_t index) const noexcept;
    [[nodiscard]] bool is_null(size_t index) const noexcept;
    [[nodiscard]] std::optional<std::string_view> get_string_view(size_t index) const noexcept;
    [[nodiscard]] std::string get_string(size_t index,
                                         const std::string& default_value = "") const;
    [[nodiscard]] int64_t get_int64(size_t index, int64_t default_value = 0) const noexcept;
    [[nodiscard]] uint64_t get_uint64(size_t index, uint64_t default_value = 0) const noexcept;
    [[nodiscard]] double get_double(size_t index, double default_value = 0.0) const noexcept;
    [[nodiscard]] const std::vector<std::optional<std::string>>& values() const noexcept;

private:
    friend class PostgresResultSet;

    PostgresRow(const detail::PostgresResultArena* arena,
                uint32_t cell_offset,
                uint32_t col_count) noexcept
        : m_arena(arena)
        , m_cell_offset(cell_offset)
        , m_col_count(col_count)
        , m_values_materialized(false)
    {
    }

    void ensure_materialized() const noexcept;

    const detail::PostgresResultArena* m_arena = nullptr;
    uint32_t m_cell_offset = 0;
    uint32_t m_col_count = 0;
    mutable bool m_values_materialized = true;
    mutable std::vector<std::optional<std::string>> m_values;

    PostgresRow(const PostgresRow&) = delete;
    PostgresRow& operator=(const PostgresRow&) = delete;
};

class PostgresResultSet
{
public:
    PostgresResultSet() = default;
    PostgresResultSet(PostgresResultSet&&) noexcept = default;
    PostgresResultSet& operator=(PostgresResultSet&&) noexcept = default;

    [[nodiscard]] PostgresResultSet clone() const;
    void add_field(PostgresField field);
    void set_shared_fields(std::shared_ptr<const std::vector<PostgresField>> shared_fields) noexcept;
    void clear_for_next_result() noexcept;
    void reserve_fields(size_t count);
    [[nodiscard]] size_t field_count() const noexcept { return fields().size(); }
    [[nodiscard]] const PostgresField& field(size_t index) const noexcept;
    [[nodiscard]] const std::vector<PostgresField>& fields() const noexcept
    {
        return m_shared_fields != nullptr ? *m_shared_fields : m_fields;
    }

    void add_row(PostgresRow row);
    void reserve_rows(size_t count);
    [[nodiscard]] size_t row_count() const noexcept { return m_rows.size(); }
    [[nodiscard]] const PostgresRow& row(size_t index) const noexcept;
    [[nodiscard]] const std::vector<PostgresRow>& rows() const noexcept { return m_rows; }
    [[nodiscard]] int find_field(std::string_view name) const noexcept;

    void set_command_tag(std::string tag) { m_command_tag = std::move(tag); }
    void set_affected_rows(uint64_t count) noexcept { m_affected_rows = count; }
    [[nodiscard]] const std::string& command_tag() const noexcept { return m_command_tag; }
    [[nodiscard]] uint64_t affected_rows() const noexcept { return m_affected_rows; }
    [[nodiscard]] bool has_result_set() const noexcept { return !fields().empty(); }

    detail::PostgresResultArena& ensure_arena();
    void commit_arena_row(uint32_t cell_offset, uint32_t col_count);

private:
    void materialize_owned_fields();

    std::unique_ptr<detail::PostgresResultArena> m_arena;
    std::shared_ptr<const std::vector<PostgresField>> m_shared_fields;
    std::vector<PostgresField> m_fields;
    std::vector<PostgresRow> m_rows;
    std::string m_command_tag;
    uint64_t m_affected_rows = 0;

    PostgresResultSet(const PostgresResultSet&) = delete;
    PostgresResultSet& operator=(const PostgresResultSet&) = delete;
};

} // namespace galay::postgres

#endif // GALAY_POSTGRES_VALUE_H
