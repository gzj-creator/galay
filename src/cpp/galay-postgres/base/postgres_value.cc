#include "postgres_value.h"

#if defined(__APPLE__) && defined(__MACH__)
#include <galay/thirdparty/fast_float/include/fast_float/fast_float.h>
#endif

#include <algorithm>
#include <charconv>
#include <limits>
#include <utility>

namespace galay::postgres
{

PostgresField::PostgresField(std::string name,
                             uint32_t table_oid,
                             int16_t column_index,
                             uint32_t type_oid,
                             int16_t type_size,
                             int32_t type_modifier,
                             int16_t format)
    : m_name(std::move(name))
    , m_table_oid(table_oid)
    , m_type_oid(type_oid)
    , m_type_modifier(type_modifier)
    , m_column_index(column_index)
    , m_type_size(type_size)
    , m_format(format)
{
}

PostgresField PostgresField::clone() const
{
    return PostgresField(m_name,
                         m_table_oid,
                         m_column_index,
                         m_type_oid,
                         m_type_size,
                         m_type_modifier,
                         m_format);
}

PostgresRow::PostgresRow(std::vector<std::optional<std::string>> values)
    : m_arena(nullptr)
    , m_cell_offset(0)
    , m_col_count(static_cast<uint32_t>(values.size()))
    , m_values_materialized(true)
    , m_values(std::move(values))
{
}

PostgresRow::PostgresRow(PostgresRow&& other) noexcept
    : m_arena(std::exchange(other.m_arena, nullptr))
    , m_cell_offset(std::exchange(other.m_cell_offset, 0))
    , m_col_count(std::exchange(other.m_col_count, 0))
    , m_values_materialized(std::exchange(other.m_values_materialized, true))
    , m_values(std::move(other.m_values))
{
    other.m_values.clear();
}

PostgresRow& PostgresRow::operator=(PostgresRow&& other) noexcept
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

void PostgresRow::ensure_materialized() const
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

PostgresRow PostgresRow::clone() const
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
    return PostgresRow(std::move(copied));
}

const std::vector<std::optional<std::string>>& PostgresRow::values() const
{
    ensure_materialized();
    return m_values;
}

const std::optional<std::string>& PostgresRow::operator[](size_t index) const
{
    ensure_materialized();
    return m_values[index];
}

bool PostgresRow::is_null(size_t index) const noexcept
{
    if (m_arena != nullptr) {
        if (index >= m_col_count) {
            return true;
        }
        return m_arena->cells[m_cell_offset + static_cast<uint32_t>(index)].is_null;
    }
    return index >= m_values.size() || !m_values[index].has_value();
}

std::optional<std::string_view> PostgresRow::get_string_view(size_t index) const noexcept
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

std::string PostgresRow::get_string(size_t index, const std::string& default_value) const
{
    const auto sv = get_string_view(index);
    if (!sv.has_value()) {
        return default_value;
    }
    return std::string(sv->data(), sv->size());
}

int64_t PostgresRow::get_int64(size_t index, int64_t default_value) const noexcept
{
    const auto sv = get_string_view(index);
    if (!sv.has_value() || sv->empty()) {
        return default_value;
    }
    int64_t parsed = 0;
    const auto result = std::from_chars(sv->data(), sv->data() + sv->size(), parsed);
    return result.ec == std::errc{} && result.ptr == sv->data() + sv->size()
        ? parsed
        : default_value;
}

uint64_t PostgresRow::get_uint64(size_t index, uint64_t default_value) const noexcept
{
    const auto sv = get_string_view(index);
    if (!sv.has_value() || sv->empty()) {
        return default_value;
    }
    uint64_t parsed = 0;
    const auto result = std::from_chars(sv->data(), sv->data() + sv->size(), parsed);
    return result.ec == std::errc{} && result.ptr == sv->data() + sv->size()
        ? parsed
        : default_value;
}

double PostgresRow::get_double(size_t index, double default_value) const noexcept
{
    const auto sv = get_string_view(index);
    if (!sv.has_value() || sv->empty()) {
        return default_value;
    }
    double parsed = 0.0;
#if defined(__APPLE__) && defined(__MACH__)
    const auto result = fast_float::from_chars(sv->data(), sv->data() + sv->size(), parsed);
#else
    const auto result = std::from_chars(sv->data(), sv->data() + sv->size(), parsed);
#endif
    return result.ec == std::errc{} && result.ptr == sv->data() + sv->size()
        ? parsed : default_value;
}

PostgresResultSet::PostgresResultSet(PostgresResultSet&& other) noexcept
    : m_arena(std::move(other.m_arena))
    , m_shared_fields(std::move(other.m_shared_fields))
    , m_fields(std::move(other.m_fields))
    , m_rows(std::move(other.m_rows))
    , m_command_tag(std::move(other.m_command_tag))
    , m_affected_rows(std::exchange(other.m_affected_rows, 0))
{
    other.m_fields.clear();
    other.m_rows.clear();
    other.m_command_tag.clear();
}

PostgresResultSet& PostgresResultSet::operator=(PostgresResultSet&& other) noexcept
{
    if (this != &other) {
        m_arena = std::move(other.m_arena);
        m_shared_fields = std::move(other.m_shared_fields);
        m_fields = std::move(other.m_fields);
        m_rows = std::move(other.m_rows);
        m_command_tag = std::move(other.m_command_tag);
        m_affected_rows = std::exchange(other.m_affected_rows, 0);
        other.m_fields.clear();
        other.m_rows.clear();
        other.m_command_tag.clear();
    }
    return *this;
}

PostgresResultSet PostgresResultSet::clone() const
{
    PostgresResultSet copy;
    if (m_arena != nullptr) {
        copy.m_arena = m_arena->clone();
    }
    const auto& src_fields = fields();
    copy.m_fields.reserve(src_fields.size());
    for (const PostgresField& field : src_fields) {
        copy.m_fields.push_back(field.clone());
    }
    copy.m_rows.reserve(m_rows.size());
    for (const PostgresRow& row : m_rows) {
        if (row.m_arena != nullptr && copy.m_arena != nullptr) {
            copy.m_rows.push_back(PostgresRow(copy.m_arena.get(), row.m_cell_offset, row.m_col_count));
        } else {
            copy.m_rows.push_back(row.clone());
        }
    }
    copy.m_command_tag = m_command_tag;
    copy.m_affected_rows = m_affected_rows;
    return copy;
}

void PostgresResultSet::materialize_owned_fields()
{
    if (m_shared_fields == nullptr) {
        return;
    }
    m_fields.clear();
    m_fields.reserve(m_shared_fields->size());
    for (const auto& f : *m_shared_fields) {
        m_fields.push_back(f.clone());
    }
    m_shared_fields.reset();
}

void PostgresResultSet::add_field(PostgresField field)
{
    materialize_owned_fields();
    m_fields.push_back(std::move(field));
}

void PostgresResultSet::set_shared_fields(
    std::shared_ptr<const std::vector<PostgresField>> shared_fields) noexcept
{
    m_fields.clear();
    m_shared_fields = std::move(shared_fields);
}

void PostgresResultSet::clear_for_next_result() noexcept
{
    m_shared_fields.reset();
    m_fields.clear();
    m_rows.clear();
    m_arena.reset();
    m_command_tag.clear();
    m_affected_rows = 0;
}

void PostgresResultSet::reserve_fields(size_t count)
{
    m_shared_fields.reset();
    try {
        if (count <= m_fields.max_size()) {
            m_fields.reserve(count);
        }
    } catch (...) {
        // Capacity reservation is an optimization hint; ignore allocation failures here.
    }
}

const PostgresField& PostgresResultSet::field(size_t index) const noexcept
{
    return fields()[index];
}

void PostgresResultSet::add_row(PostgresRow row)
{
    m_rows.push_back(std::move(row));
}

galay::utils::ResultArena& PostgresResultSet::ensure_arena()
{
    if (m_arena == nullptr) {
        m_arena = std::make_unique<galay::utils::ResultArena>();
    }
    return *m_arena;
}

void PostgresResultSet::commit_arena_row(uint32_t cell_offset, uint32_t col_count)
{
    m_rows.push_back(PostgresRow(m_arena.get(), cell_offset, col_count));
}

void PostgresResultSet::reserve_rows(size_t count)
{
    try {
        if (count > m_rows.max_size()) {
            return;
        }
        m_rows.reserve(count);
        const size_t ncols = field_count();
        if (ncols > 0) {
            auto& arena = ensure_arena();
            const size_t max_cells = std::min<size_t>(
                arena.cells.max_size(),
                static_cast<size_t>(std::numeric_limits<uint32_t>::max()));
            if (count <= max_cells / ncols) {
                arena.reserve_cells(count * ncols);
            }
        }
    } catch (...) {
        // Capacity reservation is an optimization hint; ignore allocation failures here.
    }
}

const PostgresRow& PostgresResultSet::row(size_t index) const noexcept
{
    return m_rows[index];
}

int PostgresResultSet::find_field(std::string_view name) const noexcept
{
    const auto& cur_fields = fields();
    for (size_t index = 0; index < cur_fields.size(); ++index) {
        if (cur_fields[index].name() == name) {
            return static_cast<int>(index);
        }
    }
    return -1;
}

} // namespace galay::postgres
