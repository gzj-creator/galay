#include "mysql_value.h"
#include <charconv>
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

MysqlRow::MysqlRow(std::vector<std::optional<std::string>> values)
    : m_values(std::move(values))
{
}

MysqlRow MysqlRow::clone() const
{
    MysqlRow copy;
    copy.m_values = m_values;
    return copy;
}

const std::optional<std::string>& MysqlRow::operator[](size_t index) const
{
    return m_values[index];
}

const std::optional<std::string>* MysqlRow::try_at(size_t index) const noexcept
{
    if (index >= m_values.size()) {
        return nullptr;
    }
    return &m_values[index];
}

bool MysqlRow::is_null(size_t index) const
{
    if (index >= m_values.size()) return true;
    return !m_values[index].has_value();
}

std::string MysqlRow::get_string(size_t index, const std::string& default_val) const
{
    if (index >= m_values.size() || !m_values[index].has_value()) {
        return default_val;
    }
    return m_values[index].value();
}

int64_t MysqlRow::get_int64(size_t index, int64_t default_val) const
{
    if (index >= m_values.size() || !m_values[index].has_value()) {
        return default_val;
    }
    const std::string_view sv = trim_leading_ws(m_values[index].value());
    int64_t value = default_val;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    return (ec == std::errc{} && ptr != sv.data()) ? value : default_val;
}

uint64_t MysqlRow::get_uint64(size_t index, uint64_t default_val) const
{
    if (index >= m_values.size() || !m_values[index].has_value()) {
        return default_val;
    }
    const std::string_view sv = trim_leading_ws(m_values[index].value());
    uint64_t value = default_val;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    return (ec == std::errc{} && ptr != sv.data()) ? value : default_val;
}

double MysqlRow::get_double(size_t index, double default_val) const
{
    if (index >= m_values.size() || !m_values[index].has_value()) {
        return default_val;
    }
    const std::string_view sv = trim_leading_ws(m_values[index].value());
    double value = default_val;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    return (ec == std::errc{} && ptr != sv.data()) ? value : default_val;
}

// ======================== MysqlResultSet ========================

MysqlResultSet MysqlResultSet::clone() const
{
    MysqlResultSet copy;
    copy.m_fields.reserve(m_fields.size());
    for (const auto& field : m_fields) {
        copy.m_fields.push_back(field.clone());
    }
    copy.m_rows.reserve(m_rows.size());
    for (const auto& row : m_rows) {
        copy.m_rows.push_back(row.clone());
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

const MysqlRow& MysqlResultSet::row(size_t index) const noexcept
{
    return m_rows[index];
}

const MysqlRow* MysqlResultSet::try_row(size_t index) const noexcept
{
    return index < m_rows.size() ? &m_rows[index] : nullptr;
}

int MysqlResultSet::find_field(const std::string& name) const
{
    for (size_t i = 0; i < m_fields.size(); ++i) {
        if (m_fields[i].name() == name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

} // namespace galay::mysql
