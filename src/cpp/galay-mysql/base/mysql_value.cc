#include "mysql_value.h"

#if defined(__APPLE__) && defined(__MACH__)
#include <galay/thirdparty/fast_float/include/fast_float/fast_float.h>
#endif

#include <charconv>
#include <limits>
#include <string_view>

namespace galay::mysql
{

namespace {

std::string_view trim_leading_ws(std::string_view sv) noexcept
{
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\n' || sv.front() == '\r')) {
        sv.remove_prefix(1);
    }
    return sv;
}

} // namespace

// ======================== MysqlField ========================

MysqlField::MysqlField(std::string name, MysqlFieldType type, uint16_t flags,
                       uint32_t column_length, uint8_t decimals)
    : m_name(std::move(name))
    , m_column_length(column_length)
    , m_flags(flags)
    , m_type(type)
    , m_decimals(decimals)
{
}

MysqlField MysqlField::clone() const
{
    MysqlField copy;
    copy.m_catalog = m_catalog;
    copy.m_schema = m_schema;
    copy.m_table = m_table;
    copy.m_org_table = m_org_table;
    copy.m_name = m_name;
    copy.m_org_name = m_org_name;
    copy.m_column_length = m_column_length;
    copy.m_character_set = m_character_set;
    copy.m_flags = m_flags;
    copy.m_type = m_type;
    copy.m_decimals = m_decimals;
    return copy;
}

// ======================== MysqlRow ========================

MysqlRow::MysqlRow(MysqlRow&& other) noexcept
    : m_arena(std::exchange(other.m_arena, nullptr))
    , m_cell_offset(std::exchange(other.m_cell_offset, 0))
    , m_col_count(std::exchange(other.m_col_count, 0))
    , m_values_materialized(std::exchange(other.m_values_materialized, true))
    , m_values(std::move(other.m_values))
{
    other.m_values.clear();
}

MysqlRow& MysqlRow::operator=(MysqlRow&& other) noexcept
{
    if (this != &other) {
        m_arena = std::exchange(other.m_arena, nullptr);
        m_cell_offset = std::exchange(other.m_cell_offset, 0);
        m_col_count = std::exchange(other.m_col_count, 0);
        m_values_materialized = std::exchange(other.m_values_materialized, true);
        m_values = std::move(other.m_values);
        other.m_values.clear();
    }
    return *this;
}

MysqlRow::MysqlRow(std::vector<std::optional<std::string>> values)
    : m_arena(nullptr)
    , m_cell_offset(0)
    , m_col_count(static_cast<uint32_t>(values.size()))
    , m_values_materialized(true)
    , m_values(std::move(values))
{
}

void MysqlRow::ensure_materialized() const
{
    if (m_values_materialized) {
        return;
    }
    m_values.clear();
    if (m_arena != nullptr && m_col_count > 0) {
        m_values.reserve(m_col_count);
        for (uint32_t i = 0; i < m_col_count; ++i) {
            const auto& cell = m_arena->cells[m_cell_offset + i];
            if (cell.is_null) {
                m_values.emplace_back(std::nullopt);
            } else {
                const std::string_view sv = m_arena->cell_view(cell);
                m_values.emplace_back(std::string(sv.data(), sv.size()));
            }
        }
    }
    m_values_materialized = true;
}

MysqlRow MysqlRow::clone() const
{
    const size_t n = size();
    std::vector<std::optional<std::string>> copied;
    copied.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        auto sv = get_string_view(i);
        if (!sv.has_value()) {
            copied.emplace_back(std::nullopt);
        } else {
            copied.emplace_back(std::string(sv->data(), sv->size()));
        }
    }
    return MysqlRow(std::move(copied));
}

const std::vector<std::optional<std::string>>& MysqlRow::values() const
{
    ensure_materialized();
    return m_values;
}

const std::optional<std::string>& MysqlRow::operator[](size_t index) const
{
    ensure_materialized();
    return m_values[index];
}

const std::optional<std::string>* MysqlRow::try_at(size_t index) const noexcept
{
    if (index >= size()) {
        return nullptr;
    }
    try {
        ensure_materialized();
    } catch (...) {
        return nullptr;
    }
    return &m_values[index];
}

bool MysqlRow::is_null(size_t index) const noexcept
{
    if (m_arena != nullptr) {
        if (index >= m_col_count) {
            return true;
        }
        return m_arena->cells[m_cell_offset + static_cast<uint32_t>(index)].is_null;
    }
    if (index >= m_values.size()) {
        return true;
    }
    return !m_values[index].has_value();
}

std::optional<std::string_view> MysqlRow::get_string_view(size_t index) const noexcept
{
    if (m_arena != nullptr) {
        if (index >= m_col_count) {
            return std::nullopt;
        }
        const auto& cell = m_arena->cells[m_cell_offset + static_cast<uint32_t>(index)];
        if (cell.is_null) {
            return std::nullopt;
        }
        return m_arena->cell_view(cell);
    }
    if (index >= m_values.size() || !m_values[index].has_value()) {
        return std::nullopt;
    }
    return std::string_view(*m_values[index]);
}

std::string MysqlRow::get_string(size_t index, const std::string& default_val) const
{
    const auto sv = get_string_view(index);
    if (!sv.has_value()) {
        return default_val;
    }
    return std::string(sv->data(), sv->size());
}

int64_t MysqlRow::get_int64(size_t index, int64_t default_val) const noexcept
{
    const auto raw = get_string_view(index);
    if (!raw.has_value()) {
        return default_val;
    }
    const std::string_view sv = trim_leading_ws(*raw);
    if (sv.empty()) {
        return default_val;
    }
    int64_t value = default_val;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    return (ec == std::errc{} && ptr == sv.data() + sv.size()) ? value : default_val;
}

uint64_t MysqlRow::get_uint64(size_t index, uint64_t default_val) const noexcept
{
    const auto raw = get_string_view(index);
    if (!raw.has_value()) {
        return default_val;
    }
    const std::string_view sv = trim_leading_ws(*raw);
    if (sv.empty()) {
        return default_val;
    }
    uint64_t value = default_val;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    return (ec == std::errc{} && ptr == sv.data() + sv.size()) ? value : default_val;
}

double MysqlRow::get_double(size_t index, double default_val) const noexcept
{
    const auto raw = get_string_view(index);
    if (!raw.has_value()) {
        return default_val;
    }
    const std::string_view sv = trim_leading_ws(*raw);
    if (sv.empty()) {
        return default_val;
    }
    double value = default_val;
#if defined(__APPLE__) && defined(__MACH__)
    const auto [ptr, ec] = fast_float::from_chars(sv.data(), sv.data() + sv.size(), value);
#else
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
#endif
    return (ec == std::errc{} && ptr == sv.data() + sv.size()) ? value : default_val;
}

// ======================== MysqlResultSet ========================

MysqlResultSet MysqlResultSet::clone() const
{
    MysqlResultSet copy;
    if (m_arena != nullptr) {
        copy.m_arena = m_arena->clone();
    }
    copy.m_fields.reserve(m_fields.size());
    for (const auto& field : m_fields) {
        copy.m_fields.push_back(field.clone());
    }
    copy.m_rows.reserve(m_rows.size());
    for (const auto& row : m_rows) {
        if (row.m_arena != nullptr && copy.m_arena != nullptr) {
            copy.m_rows.push_back(MysqlRow(copy.m_arena.get(), row.m_cell_offset, row.m_col_count));
        } else {
            copy.m_rows.push_back(row.clone());
        }
    }
    copy.m_info = m_info;
    copy.m_affected_rows = m_affected_rows;
    copy.m_last_insert_id = m_last_insert_id;
    copy.m_warnings = m_warnings;
    copy.m_status_flags = m_status_flags;
    return copy;
}

void MysqlResultSet::add_field(MysqlField field)
{
    m_fields.push_back(std::move(field));
}

const MysqlField& MysqlResultSet::field(size_t index) const noexcept
{
    return m_fields[index];
}

const MysqlField* MysqlResultSet::try_field(size_t index) const noexcept
{
    return index < m_fields.size() ? &m_fields[index] : nullptr;
}

void MysqlResultSet::add_row(MysqlRow row)
{
    m_rows.push_back(std::move(row));
}

galay::utils::ResultArena& MysqlResultSet::ensure_arena()
{
    if (m_arena == nullptr) {
        m_arena = std::make_unique<galay::utils::ResultArena>();
    }
    return *m_arena;
}

void MysqlResultSet::commit_arena_row(uint32_t cell_offset, uint32_t col_count)
{
    m_rows.push_back(MysqlRow(m_arena.get(), cell_offset, col_count));
}

void MysqlResultSet::add_arena_row(std::span<const std::optional<std::string_view>> cells)
{
    auto& arena = ensure_arena();
    const uint32_t offset = static_cast<uint32_t>(arena.cells.size());
    arena.reserve_cells(arena.cells.size() + cells.size());
    for (const auto& cell : cells) {
        if (!cell.has_value()) {
            arena.append_null();
        } else {
            arena.append_bytes(cell->data(), cell->size());
        }
    }
    commit_arena_row(offset, static_cast<uint32_t>(cells.size()));
}

void MysqlResultSet::reserve_rows(size_t n)
{
    if (n == 0 || n > m_rows.max_size()) {
        return;
    }
    try {
        m_rows.reserve(n);
        if (!m_fields.empty()) {
            const size_t field_count = m_fields.size();
            if (n <= std::numeric_limits<size_t>::max() / field_count) {
                auto& arena = ensure_arena();
                const size_t total_cells = n * field_count;
                if (total_cells <= arena.cells.max_size()) {
                    arena.reserve_cells(total_cells);
                }
            }
        }
    } catch (...) {
        // Capacity hint is best-effort and must not throw or overflow
    }
}

const MysqlRow& MysqlResultSet::row(size_t index) const noexcept
{
    return m_rows[index];
}

const MysqlRow* MysqlResultSet::try_row(size_t index) const noexcept
{
    return index < m_rows.size() ? &m_rows[index] : nullptr;
}

int MysqlResultSet::find_field(std::string_view name) const noexcept
{
    for (size_t i = 0; i < m_fields.size(); ++i) {
        if (m_fields[i].name() == name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

} // namespace galay::mysql
