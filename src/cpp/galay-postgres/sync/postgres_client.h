#ifndef GALAY_POSTGRES_SYNC_CLIENT_H
#define GALAY_POSTGRES_SYNC_CLIENT_H

#include "../base/postgres_config.h"
#include "../base/postgres_error.h"
#include "../base/postgres_value.h"
#include "../protoc/builder.h"
#include "../protoc/postgres_auth.h"
#include "../protoc/postgres_protocol.h"
#include "../../galay-utils/buffer/ring_buffer.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/uio.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace galay::postgres
{

using PostgresResult = std::expected<PostgresResultSet, PostgresError>;
using PostgresVoidResult = std::expected<void, PostgresError>;
using PostgresBatchResult = std::expected<std::vector<PostgresResultSet>, PostgresError>;

class PostgresClient
{
public:
    struct PrepareResult
    {
        PrepareResult() = default;
        PrepareResult(PrepareResult&&) noexcept = default;
        PrepareResult& operator=(PrepareResult&&) noexcept = default;
        [[nodiscard]] PrepareResult clone() const;

        std::string statement_name;
        std::vector<uint32_t> parameter_types;
        std::vector<PostgresField> fields;

    private:
        PrepareResult(const PrepareResult&) = delete;
        PrepareResult& operator=(const PrepareResult&) = delete;
    };

    PostgresClient();
    ~PostgresClient();
    PostgresClient(PostgresClient&& other) noexcept;
    PostgresClient& operator=(PostgresClient&& other) noexcept;
    PostgresClient(const PostgresClient&) = delete;
    PostgresClient& operator=(const PostgresClient&) = delete;

    PostgresVoidResult connect(const PostgresConfig& config);
    PostgresVoidResult connect(const std::string& host,
                               uint16_t port,
                               const std::string& user,
                               const std::string& password,
                               const std::string& database = {});

    PostgresResult query(std::string_view sql);
    PostgresBatchResult batch(std::span<const protocol::PostgresCommandView> commands);
    PostgresBatchResult pipeline(std::span<const std::string_view> sqls);

    std::expected<PrepareResult, PostgresError> prepare(
        std::string_view name,
        std::string_view sql,
        std::span<const uint32_t> parameter_types = {});
    PostgresResult execute(std::string_view name,
                           const std::vector<std::optional<std::string>>& params);
    PostgresVoidResult close_prepared(std::string_view name);

    PostgresVoidResult begin_transaction();
    PostgresVoidResult commit();
    PostgresVoidResult rollback();
    PostgresVoidResult ping();

    void set_max_packet_size(size_t max_packet_size) noexcept
    {
        m_max_packet_size = max_packet_size > 0
            ? max_packet_size
            : protocol::kDefaultMaxPacketSize;
    }
    [[nodiscard]] size_t max_packet_size() const noexcept { return m_max_packet_size; }

    void close() noexcept;
    [[nodiscard]] bool is_connected() const noexcept { return m_connected; }
    [[nodiscard]] char transaction_status() const noexcept { return m_transaction_status; }
    [[nodiscard]] const std::unordered_map<std::string, std::string>& server_parameters() const noexcept
    {
        return m_server_parameters;
    }
    [[nodiscard]] const std::optional<protocol::BackendKeyDataInfo>& backend_key_data() const noexcept
    {
        return m_backend_key_data;
    }

private:
    static constexpr size_t kRecvBufferCapacity = 256 * 1024;

    PostgresVoidResult connect_socket(const PostgresConfig& config);
    void close_socket() noexcept;
    PostgresVoidResult send_all(std::string_view data);
    PostgresVoidResult send_allv(std::span<const struct iovec> iovecs);
    PostgresVoidResult recv_into_ring_buffer();
    std::expected<std::optional<protocol::MessageView>, PostgresError> peek_message();
    void consume_extracted_message(const protocol::MessageView& message) noexcept;
    std::expected<protocol::MessageView, PostgresError> recv_message();
    PostgresVoidResult consume_async_message(const protocol::MessageView& message);
    PostgresResult receive_result_until_ready();
    PostgresVoidResult run_simple_statement(std::string_view sql);

    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector,
                             std::dynamic_extent> m_recv_ring_buffer;
    std::unordered_map<std::string, std::string> m_server_parameters;
    std::string m_parse_scratch;
    std::string m_large_frame_buf;
    size_t m_large_frame_expected = 0;
    size_t m_max_packet_size = protocol::kDefaultMaxPacketSize;
    std::optional<protocol::BackendKeyDataInfo> m_backend_key_data;
    protocol::PostgresParser m_parser;
    protocol::PostgresEncoder m_encoder;
    int m_socket_fd = -1;
    char m_transaction_status = 'I';
    bool m_connected = false;
};

} // namespace galay::postgres

#endif // GALAY_POSTGRES_SYNC_CLIENT_H
