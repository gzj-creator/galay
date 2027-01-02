#include "builder.h"
#include "../details/wire_frame_utils.h"

#include <utility>

namespace galay::postgres::protocol
{

PostgresEncodedBatch::PostgresEncodedBatch(std::string encoded_data,
                                           size_t ready_count,
                                           bool invalidates_cache) noexcept
    : encoded(std::move(encoded_data))
    , expected_ready(ready_count)
    , invalidates_prepared_cache(invalidates_cache)
{
}

PostgresEncodedBatch::PostgresEncodedBatch(PostgresEncodedBatch&& other) noexcept
    : encoded(std::move(other.encoded))
    , expected_ready(std::exchange(other.expected_ready, 0))
    , invalidates_prepared_cache(std::exchange(other.invalidates_prepared_cache, false))
{
    other.encoded.clear();
}

PostgresEncodedBatch& PostgresEncodedBatch::operator=(PostgresEncodedBatch&& other) noexcept
{
    if (this != &other) {
        encoded = std::move(other.encoded);
        expected_ready = std::exchange(other.expected_ready, 0);
        invalidates_prepared_cache = std::exchange(other.invalidates_prepared_cache, false);
        other.encoded.clear();
    }
    return *this;
}

PostgresEncodedBatch PostgresEncodedBatch::clone() const
{
    PostgresEncodedBatch copy;
    copy.encoded = encoded;
    copy.expected_ready = expected_ready;
    copy.invalidates_prepared_cache = invalidates_prepared_cache;
    return copy;
}

PostgresCommandBuilder::PostgresCommandBuilder(PostgresCommandBuilder&& other) noexcept
    : m_encoded(std::move(other.m_encoded))
    , m_commands(std::move(other.m_commands))
    , m_command_views()
    , m_expected_ready(other.m_expected_ready)
    , m_invalidates_prepared_cache(other.m_invalidates_prepared_cache)
    , m_views_dirty(true)
{
    other.clear();
}

PostgresCommandBuilder& PostgresCommandBuilder::operator=(PostgresCommandBuilder&& other) noexcept
{
    if (this == &other) {
        return *this;
    }

    m_encoded = std::move(other.m_encoded);
    m_commands = std::move(other.m_commands);
    m_command_views.clear();
    m_expected_ready = other.m_expected_ready;
    m_invalidates_prepared_cache = other.m_invalidates_prepared_cache;
    m_views_dirty = true;
    other.clear();
    return *this;
}

PostgresCommandBuilder PostgresCommandBuilder::clone() const
{
    PostgresCommandBuilder copy;
    copy.m_encoded = m_encoded;
    copy.m_commands = m_commands;
    copy.m_expected_ready = m_expected_ready;
    copy.m_invalidates_prepared_cache = m_invalidates_prepared_cache;
    copy.m_views_dirty = true;
    return copy;
}

void PostgresCommandBuilder::clear() noexcept
{
    m_encoded.clear();
    m_commands.clear();
    m_command_views.clear();
    m_expected_ready = 0;
    m_invalidates_prepared_cache = false;
    m_views_dirty = true;
}

void PostgresCommandBuilder::reserve(size_t command_count, size_t encoded_bytes)
{
    m_encoded.reserve(encoded_bytes);
    m_commands.reserve(command_count);
    m_command_views.reserve(command_count);
    m_views_dirty = true;
}

PostgresCommandBuilder& PostgresCommandBuilder::append_query(std::string_view sql)
{
    const size_t offset = m_encoded.size();
    if (!PostgresEncoder{}.encode_query_into(m_encoded, sql)) {
        m_encoded.resize(offset);
        append_invalid(PostgresCommandKind::Query);
        return *this;
    }
    if (galay::postgres::details::wire::sql_may_invalidate_prepared_statements(sql)) {
        m_invalidates_prepared_cache = true;
    }
    return commit_appended_slice(offset, PostgresCommandKind::Query);
}

PostgresCommandBuilder& PostgresCommandBuilder::append_parse(
    std::string_view statement_name,
    std::string_view sql,
    std::span<const uint32_t> parameter_type_oids)
{
    const size_t offset = m_encoded.size();
    if (!PostgresEncoder{}.encode_parse_into(m_encoded, statement_name, sql, parameter_type_oids)) {
        m_encoded.resize(offset);
        append_invalid(PostgresCommandKind::Parse);
        return *this;
    }
    m_invalidates_prepared_cache = true;
    return commit_appended_slice(offset, PostgresCommandKind::Parse);
}

PostgresCommandBuilder& PostgresCommandBuilder::append_bind(
    std::string_view portal_name,
    std::string_view statement_name,
    std::span<const std::optional<std::string_view>> parameters)
{
    const size_t offset = m_encoded.size();
    if (!PostgresEncoder{}.encode_bind_into(m_encoded, portal_name, statement_name, parameters)) {
        m_encoded.resize(offset);
        append_invalid(PostgresCommandKind::Bind);
        return *this;
    }
    return commit_appended_slice(offset, PostgresCommandKind::Bind);
}

PostgresCommandBuilder& PostgresCommandBuilder::append_bind(
    std::string_view portal_name,
    std::string_view statement_name,
    std::span<const std::optional<std::string>> parameters)
{
    const size_t offset = m_encoded.size();
    if (!PostgresEncoder{}.encode_bind_into(m_encoded, portal_name, statement_name, parameters)) {
        m_encoded.resize(offset);
        append_invalid(PostgresCommandKind::Bind);
        return *this;
    }
    return commit_appended_slice(offset, PostgresCommandKind::Bind);
}

PostgresCommandBuilder&
PostgresCommandBuilder::append_describe_statement(std::string_view statement_name)
{
    const size_t offset = m_encoded.size();
    if (!PostgresEncoder{}.encode_describe_statement_into(m_encoded, statement_name)) {
        m_encoded.resize(offset);
        append_invalid(PostgresCommandKind::Describe);
        return *this;
    }
    return commit_appended_slice(offset, PostgresCommandKind::Describe);
}

PostgresCommandBuilder&
PostgresCommandBuilder::append_describe_portal(std::string_view portal_name)
{
    const size_t offset = m_encoded.size();
    if (!PostgresEncoder{}.encode_describe_portal_into(m_encoded, portal_name)) {
        m_encoded.resize(offset);
        append_invalid(PostgresCommandKind::Describe);
        return *this;
    }
    return commit_appended_slice(offset, PostgresCommandKind::Describe);
}

PostgresCommandBuilder& PostgresCommandBuilder::append_execute(std::string_view portal_name,
                                                              uint32_t max_rows)
{
    const size_t offset = m_encoded.size();
    if (!PostgresEncoder{}.encode_execute_into(m_encoded, portal_name, max_rows)) {
        m_encoded.resize(offset);
        append_invalid(PostgresCommandKind::Execute);
        return *this;
    }
    return commit_appended_slice(offset, PostgresCommandKind::Execute);
}

PostgresCommandBuilder& PostgresCommandBuilder::append_sync()
{
    const size_t offset = m_encoded.size();
    if (!PostgresEncoder{}.encode_sync_into(m_encoded)) {
        m_encoded.resize(offset);
        append_invalid(PostgresCommandKind::Sync);
        return *this;
    }
    return commit_appended_slice(offset, PostgresCommandKind::Sync);
}

PostgresCommandBuilder&
PostgresCommandBuilder::append_close_statement(std::string_view statement_name)
{
    const size_t offset = m_encoded.size();
    if (!PostgresEncoder{}.encode_close_statement_into(m_encoded, statement_name)) {
        m_encoded.resize(offset);
        append_invalid(PostgresCommandKind::Close);
        return *this;
    }
    m_invalidates_prepared_cache = true;
    return commit_appended_slice(offset, PostgresCommandKind::Close);
}

PostgresCommandBuilder& PostgresCommandBuilder::append_close_portal(std::string_view portal_name)
{
    const size_t offset = m_encoded.size();
    if (!PostgresEncoder{}.encode_close_portal_into(m_encoded, portal_name)) {
        m_encoded.resize(offset);
        append_invalid(PostgresCommandKind::Close);
        return *this;
    }
    return commit_appended_slice(offset, PostgresCommandKind::Close);
}

std::span<const PostgresCommandView> PostgresCommandBuilder::commands() const
{
    rebuild_views_if_needed();
    return std::span<const PostgresCommandView>(m_command_views);
}

size_t PostgresCommandBuilder::size() const noexcept
{
    return m_commands.size();
}

bool PostgresCommandBuilder::empty() const noexcept
{
    return m_commands.empty();
}

const std::string& PostgresCommandBuilder::encoded() const noexcept
{
    return m_encoded;
}

PostgresEncodedBatch PostgresCommandBuilder::build() const
{
    if (has_invalid_command()) {
        return {};
    }
    return PostgresEncodedBatch(m_encoded, m_expected_ready, m_invalidates_prepared_cache);
}

PostgresEncodedBatch PostgresCommandBuilder::release()
{
    if (has_invalid_command()) {
        clear();
        return {};
    }

    PostgresEncodedBatch batch(
        std::move(m_encoded), m_expected_ready, m_invalidates_prepared_cache);
    clear();
    return batch;
}

PostgresCommandBuilder& PostgresCommandBuilder::commit_appended_slice(
    size_t offset,
    PostgresCommandKind kind)
{
    const size_t length = m_encoded.size() - offset;
    if (length == 0) {
        append_invalid(kind);
        return *this;
    }
    m_commands.push_back(CommandMeta{
        .encoded = Slice{offset, length},
        .kind = kind,
    });
    if (detail::produces_ready_for_query(kind)) {
        ++m_expected_ready;
    }
    m_views_dirty = true;
    return *this;
}

void PostgresCommandBuilder::append_invalid(PostgresCommandKind kind)
{
    m_commands.push_back(CommandMeta{
        .encoded = Slice{m_encoded.size(), 0},
        .kind = kind,
    });
    m_views_dirty = true;
}

bool PostgresCommandBuilder::has_invalid_command() const noexcept
{
    detail::BatchBoundary boundary;
    for (const auto& command : m_commands) {
        if (command.encoded.length == 0 || !boundary.accept(command.kind)) {
            return true;
        }
    }
    return boundary.needs_sync;
}

void PostgresCommandBuilder::rebuild_views_if_needed() const
{
    if (!m_views_dirty) {
        return;
    }

    m_command_views.resize(m_commands.size());
    for (size_t i = 0; i < m_commands.size(); ++i) {
        const auto& command = m_commands[i];
        std::string_view encoded;
        if (command.encoded.length != 0) {
            encoded = std::string_view(m_encoded.data() + command.encoded.offset,
                                       command.encoded.length);
        }
        m_command_views[i] = PostgresCommandView{
            .encoded = encoded,
            .kind = command.kind,
        };
    }
    m_views_dirty = false;
}

} // namespace galay::postgres::protocol
