#include "builder.h"

#include <algorithm>
#include <limits>

namespace galay::mysql::protocol
{

MysqlEncodedBatch::MysqlEncodedBatch(std::string encoded_data, size_t response_count) noexcept
    : encoded(std::move(encoded_data))
    , expected_responses(response_count)
{
}

MysqlEncodedBatch MysqlEncodedBatch::clone() const
{
    MysqlEncodedBatch copy;
    copy.encoded = encoded;
    copy.expected_responses = expected_responses;
    return copy;
}

MysqlCommandBuilder::MysqlCommandBuilder(MysqlCommandBuilder&& other) noexcept
    : m_encoded(std::move(other.m_encoded))
    , m_commands(std::move(other.m_commands))
    , m_command_views()
    , m_views_dirty(true)
    , m_max_packet_size(other.m_max_packet_size)
{
    other.clear();
}

MysqlCommandBuilder& MysqlCommandBuilder::operator=(MysqlCommandBuilder&& other) noexcept
{
    if (this == &other) {
        return *this;
    }

    m_encoded = std::move(other.m_encoded);
    m_commands = std::move(other.m_commands);
    m_command_views.clear();
    m_views_dirty = true;
    m_max_packet_size = other.m_max_packet_size;
    other.clear();
    return *this;
}

MysqlCommandBuilder MysqlCommandBuilder::clone() const
{
    MysqlCommandBuilder copy;
    copy.m_encoded = m_encoded;
    copy.m_commands = m_commands;
    copy.m_command_views.clear();
    copy.m_views_dirty = true;
    copy.m_max_packet_size = m_max_packet_size;
    return copy;
}

void MysqlCommandBuilder::clear() noexcept
{
    m_encoded.clear();
    m_commands.clear();
    m_command_views.clear();
    m_views_dirty = true;
}

void MysqlCommandBuilder::reserve(size_t command_count, size_t encoded_bytes)
{
    m_encoded.reserve(encoded_bytes);
    m_commands.reserve(command_count);
    m_command_views.reserve(command_count);
}

MysqlCommandBuilder& MysqlCommandBuilder::append_query(std::string_view sql, uint8_t sequence_id)
{
    return append_simple(CommandType::COM_QUERY, sql, sequence_id, MysqlCommandKind::Query);
}

MysqlCommandBuilder& MysqlCommandBuilder::append_stmt_prepare(std::string_view sql, uint8_t sequence_id)
{
    return append_simple(CommandType::COM_STMT_PREPARE, sql, sequence_id, MysqlCommandKind::StmtPrepare);
}

MysqlCommandBuilder& MysqlCommandBuilder::append_init_db(std::string_view database, uint8_t sequence_id)
{
    return append_simple(CommandType::COM_INIT_DB, database, sequence_id, MysqlCommandKind::InitDb);
}

MysqlCommandBuilder& MysqlCommandBuilder::append_ping(uint8_t sequence_id)
{
    return append_simple(CommandType::COM_PING, {}, sequence_id, MysqlCommandKind::Ping);
}

MysqlCommandBuilder& MysqlCommandBuilder::append_quit(uint8_t sequence_id)
{
    return append_simple(CommandType::COM_QUIT, {}, sequence_id, MysqlCommandKind::Quit);
}

MysqlCommandBuilder& MysqlCommandBuilder::append_reset_connection(uint8_t sequence_id)
{
    return append_simple(CommandType::COM_RESET_CONNECTION,
                        {},
                        sequence_id,
                        MysqlCommandKind::ResetConnection);
}

MysqlCommandBuilder& MysqlCommandBuilder::append_simple(CommandType cmd,
                                                       std::string_view payload,
                                                       uint8_t sequence_id,
                                                       MysqlCommandKind kind)
{
    if (m_max_packet_size < 1U || payload.size() > m_max_packet_size - 1U) {
        append_invalid(kind, sequence_id);
        return *this;
    }
    const size_t est = estimate_simple_packet_bytes(payload.size());
    if (est == 0 || m_encoded.size() > std::numeric_limits<size_t>::max() - est) {
        append_invalid(kind, sequence_id);
        return *this;
    }
    const size_t needed = m_encoded.size() + est;
    if (needed > m_encoded.capacity()) {
        const size_t doubled = m_encoded.capacity() > (std::numeric_limits<size_t>::max() / 2)
            ? std::numeric_limits<size_t>::max()
            : m_encoded.capacity() * 2;
        m_encoded.reserve(std::max({needed, doubled, size_t{64}}));
    }
    return append_fast(cmd, payload, sequence_id, kind);
}

MysqlCommandBuilder& MysqlCommandBuilder::append_fast(CommandType cmd,
                                                     std::string_view payload,
                                                     uint8_t sequence_id,
                                                     MysqlCommandKind kind)
{
    append_simple_fast(cmd, payload, sequence_id, kind);
    return *this;
}

std::span<const MysqlCommandView> MysqlCommandBuilder::commands() const
{
    rebuild_views_if_needed();
    return std::span<const MysqlCommandView>(m_command_views);
}

size_t MysqlCommandBuilder::size() const noexcept
{
    return m_commands.size();
}

bool MysqlCommandBuilder::empty() const noexcept
{
    return m_commands.empty();
}

const std::string& MysqlCommandBuilder::encoded() const noexcept
{
    return m_encoded;
}

MysqlEncodedBatch MysqlCommandBuilder::build() const
{
    if (has_invalid_command()) {
        return MysqlEncodedBatch{};
    }
    return MysqlEncodedBatch(m_encoded, m_commands.size());
}

MysqlEncodedBatch MysqlCommandBuilder::release()
{
    if (has_invalid_command()) {
        m_encoded.clear();
        m_commands.clear();
        m_command_views.clear();
        m_views_dirty = true;
        return MysqlEncodedBatch{};
    }

    MysqlEncodedBatch out(std::move(m_encoded), m_commands.size());
    m_encoded.clear();
    m_commands.clear();
    m_command_views.clear();
    m_views_dirty = true;
    return out;
}

void MysqlCommandBuilder::append_packet_header_fast(std::string& out, uint32_t payload_len, uint8_t sequence_id)
{
    out.push_back(static_cast<char>(payload_len & 0xFF));
    out.push_back(static_cast<char>((payload_len >> 8) & 0xFF));
    out.push_back(static_cast<char>((payload_len >> 16) & 0xFF));
    out.push_back(static_cast<char>(sequence_id));
}

size_t MysqlCommandBuilder::estimate_simple_packet_bytes(size_t payload_size) noexcept
{
    if (payload_size == std::numeric_limits<size_t>::max()) {
        return 0;
    }
    const size_t total_len = 1U + payload_size;
    const size_t full_chunks = total_len / MYSQL_MAX_PACKET_SIZE;
    const size_t total_headers = (full_chunks + 1U) * MYSQL_PACKET_HEADER_SIZE;
    if (total_len > std::numeric_limits<size_t>::max() - total_headers) {
        return 0;
    }
    return total_headers + total_len;
}

void MysqlCommandBuilder::append_invalid(MysqlCommandKind kind, uint8_t sequence_id)
{
    m_commands.push_back(CommandMeta{
        .encoded = Slice{m_encoded.size(), 0},
        .kind = kind,
        .sequence_id = sequence_id
    });
    m_views_dirty = true;
}

bool MysqlCommandBuilder::has_invalid_command() const noexcept
{
    for (const auto& command : m_commands) {
        if (command.encoded.length == 0 ||
            command.kind == MysqlCommandKind::StmtPrepare ||
            command.kind == MysqlCommandKind::Quit) {
            return true;
        }
    }
    return false;
}

void MysqlCommandBuilder::append_simple_fast(CommandType cmd,
                                             std::string_view payload,
                                             uint8_t sequence_id,
                                             MysqlCommandKind kind)
{
    if (m_max_packet_size < 1U || payload.size() > m_max_packet_size - 1U) {
        append_invalid(kind, sequence_id);
        return;
    }
    const size_t total_len = 1U + payload.size();
    const size_t begin = m_encoded.size();

    if (total_len < MYSQL_MAX_PACKET_SIZE) {
        append_packet_header_fast(m_encoded, static_cast<uint32_t>(total_len), sequence_id);
        m_encoded.push_back(static_cast<char>(cmd));
        if (!payload.empty()) {
            m_encoded.append(payload.data(), payload.size());
        }
    } else {
        const size_t full_chunks = total_len / MYSQL_MAX_PACKET_SIZE;
        const size_t rem = total_len % MYSQL_MAX_PACKET_SIZE;
        uint8_t seq = sequence_id;

        append_packet_header_fast(m_encoded, MYSQL_MAX_PACKET_SIZE, seq++);
        m_encoded.push_back(static_cast<char>(cmd));
        const size_t first_chunk = MYSQL_MAX_PACKET_SIZE - 1U;
        m_encoded.append(payload.data(), first_chunk);
        size_t offset = first_chunk;

        for (size_t c = 1; c < full_chunks; ++c) {
            append_packet_header_fast(m_encoded, MYSQL_MAX_PACKET_SIZE, seq++);
            m_encoded.append(payload.data() + offset, MYSQL_MAX_PACKET_SIZE);
            offset += MYSQL_MAX_PACKET_SIZE;
        }

        append_packet_header_fast(m_encoded, static_cast<uint32_t>(rem), seq);
        if (rem > 0) {
            m_encoded.append(payload.data() + offset, rem);
        }
    }

    const size_t end = m_encoded.size();
    m_commands.push_back(CommandMeta{
        .encoded = Slice{begin, end - begin},
        .kind = kind,
        .sequence_id = sequence_id
    });
    m_views_dirty = true;
}

void MysqlCommandBuilder::rebuild_views_if_needed() const
{
    if (!m_views_dirty) {
        return;
    }

    m_command_views.resize(m_commands.size());
    for (size_t i = 0; i < m_commands.size(); ++i) {
        const auto& meta = m_commands[i];
        std::string_view encoded_view{};
        if (meta.encoded.length > 0) {
            encoded_view = std::string_view(
                m_encoded.data() + meta.encoded.offset,
                meta.encoded.length);
        }
        m_command_views[i] = MysqlCommandView{
            .encoded = encoded_view,
            .kind = meta.kind,
            .sequence_id = meta.sequence_id
        };
    }
    m_views_dirty = false;
}

} // namespace galay::mysql::protocol
