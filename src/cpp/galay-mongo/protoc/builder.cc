#include "builder.h"
#include "../base/wire_codec.h"

#include <algorithm>
#include <limits>
#include <new>

namespace galay::mongo::protocol
{

MongoCommandBuilder MongoCommandBuilder::clone() const
{
    MongoCommandBuilder copy;
    copy.reserve(m_commands.size());
    for (const auto& command : m_commands) {
        copy.append(command.clone());
    }
    return copy;
}

void MongoCommandBuilder::clear() noexcept
{
    m_commands.clear();
}

void MongoCommandBuilder::reserve(size_t command_count)
{
    m_commands.reserve(command_count);
}

MongoCommandBuilder& MongoCommandBuilder::append(MongoDocument command)
{
    m_commands.push_back(std::move(command));
    return *this;
}

MongoCommandBuilder& MongoCommandBuilder::append(std::string_view command_name,
                                                 MongoValue command_value,
                                                 MongoDocument arguments)
{
    MongoDocument command;
    command.append(std::string(command_name), std::move(command_value));
    auto& fields = arguments.fields();
    command.fields().reserve(1 + fields.size());
    for (auto& field : fields) {
        command.append(std::move(field.first), std::move(field.second));
    }
    return append(std::move(command));
}

MongoCommandBuilder& MongoCommandBuilder::append_ping()
{
    return append("ping", int32_t(1));
}

std::span<const MongoDocument> MongoCommandBuilder::commands() const noexcept
{
    return std::span<const MongoDocument>(m_commands.data(), m_commands.size());
}

size_t MongoCommandBuilder::size() const noexcept
{
    return m_commands.size();
}

bool MongoCommandBuilder::empty() const noexcept
{
    return m_commands.empty();
}

std::expected<std::string, std::string>
MongoCommandBuilder::encode_pipeline(std::string_view database,
                                    int32_t first_request_id,
                                    size_t reserve_per_command) const
{
    return encode_pipeline(database, first_request_id, commands(), reserve_per_command);
}

std::expected<std::string, std::string>
MongoCommandBuilder::encode_pipeline(std::string_view database,
                                    int32_t first_request_id,
                                    std::span<const MongoDocument> commands,
                                    size_t reserve_per_command)
{
    try {
        if (commands.empty()) {
            return std::string{};
        }
        if (commands.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
            return std::unexpected("Pipeline batch size exceeds maximum int32 count");
        }

        const size_t reserve_hint =
            detail::compute_pipeline_reserve_hint(commands.size(), reserve_per_command);
        std::string encoded;
        encoded.reserve(reserve_hint);

        if (first_request_id <= 0) {
            first_request_id = 1;
        }

        for (size_t i = 0; i < commands.size(); ++i) {
            const int32_t request_id = detail::request_id_at_offset(first_request_id, i);
            const MongoDocument& command = commands[i];
            auto appended =
                MongoProtocol::append_op_msg_with_database(encoded, request_id, command, database);
            if (!appended) {
                return std::unexpected(appended.error());
            }
        }

        return encoded;
    } catch (const std::bad_alloc&) {
        return std::unexpected(detail::make_oom_error_string());
    } catch (const std::exception& e) {
        return std::unexpected(detail::make_exception_error_string(e));
    } catch (...) {
        return std::unexpected(detail::make_unknown_error_string());
    }
}

} // namespace galay::mongo::protocol
