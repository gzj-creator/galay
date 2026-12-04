#ifndef GALAY_POSTGRES_ASYNC_CLIENT_H
#define GALAY_POSTGRES_ASYNC_CLIENT_H

#include "../base/postgres_config.h"
#include "../base/postgres_error.h"
#include "../base/postgres_value.h"
#include "../protoc/builder.h"
#include "../protoc/postgres_auth.h"
#include "../protoc/postgres_protocol.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/common/host.hpp"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/io_scheduler.hpp"
#include "../../galay-kernel/core/task.h"
#include "../../galay-kernel/core/timeout.hpp"
#include "../../galay-utils/buffer/ring_buffer.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace galay::postgres
{

using PostgresResult = std::expected<PostgresResultSet, PostgresError>;
using PostgresVoidResult = std::expected<void, PostgresError>;
using PostgresBatchResult = std::expected<std::vector<PostgresResultSet>, PostgresError>;

using galay::utils::RingBuffer;
using galay::utils::RingBufferBackendStrategy;

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class AsyncPostgresClient;

namespace details
{
template<RingBufferBackendStrategy Strategy> class PostgresConnectAwaitable;
template<RingBufferBackendStrategy Strategy> class PostgresQueryAwaitable;
template<RingBufferBackendStrategy Strategy> class PostgresPrepareAwaitable;
template<RingBufferBackendStrategy Strategy> class PostgresExecuteAwaitable;
template<RingBufferBackendStrategy Strategy> class PostgresPipelineAwaitable;
} // namespace details

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using PostgresConnectAwaitable = details::PostgresConnectAwaitable<Strategy>;
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using PostgresQueryAwaitable = details::PostgresQueryAwaitable<Strategy>;
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using PostgresPrepareAwaitable = details::PostgresPrepareAwaitable<Strategy>;
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using PostgresExecuteAwaitable = details::PostgresExecuteAwaitable<Strategy>;
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using PostgresPipelineAwaitable = details::PostgresPipelineAwaitable<Strategy>;

class AsyncPostgresClientBuilder
{
public:
    AsyncPostgresClientBuilder& scheduler(galay::kernel::IOScheduler* scheduler) noexcept;
    AsyncPostgresClientBuilder& config(AsyncPostgresConfig config) noexcept;
    AsyncPostgresClientBuilder& send_timeout(std::chrono::milliseconds timeout) noexcept;
    AsyncPostgresClientBuilder& recv_timeout(std::chrono::milliseconds timeout) noexcept;
    AsyncPostgresClientBuilder& buffer_size(size_t size) noexcept;
    AsyncPostgresClientBuilder& result_row_reserve_hint(size_t hint) noexcept;
    AsyncPostgresClientBuilder& tcp_no_delay(bool enabled) noexcept;

    [[nodiscard]] AsyncPostgresClient<> build() const;
    [[nodiscard]] AsyncPostgresConfig build_config() const { return m_config; }

private:
    galay::kernel::IOScheduler* m_scheduler = nullptr;
    AsyncPostgresConfig m_config = AsyncPostgresConfig::no_timeout();
};

/**
 * @brief PostgreSQL wire-protocol v3 asynchronous client.
 * @note The client is move-only and permits one in-flight operation at a time.
 *       Awaitables own encoded input until their I/O completes.
 */
template<RingBufferBackendStrategy Strategy>
class AsyncPostgresClient
{
public:
    using ConnectAwaitable = details::PostgresConnectAwaitable<Strategy>;
    using QueryAwaitable = details::PostgresQueryAwaitable<Strategy>;
    using PrepareAwaitable = details::PostgresPrepareAwaitable<Strategy>;
    using ExecuteAwaitable = details::PostgresExecuteAwaitable<Strategy>;
    using PipelineAwaitable = details::PostgresPipelineAwaitable<Strategy>;

    explicit AsyncPostgresClient(
        galay::kernel::IOScheduler* scheduler,
        AsyncPostgresConfig config = AsyncPostgresConfig::no_timeout());
    AsyncPostgresClient(AsyncPostgresClient&& other) noexcept;
    AsyncPostgresClient& operator=(AsyncPostgresClient&& other) noexcept;
    AsyncPostgresClient(const AsyncPostgresClient&) = delete;
    AsyncPostgresClient& operator=(const AsyncPostgresClient&) = delete;
    ~AsyncPostgresClient() = default;

    ConnectAwaitable connect(PostgresConfig config);
    ConnectAwaitable connect(std::string_view host,
                             uint16_t port,
                             std::string_view user,
                             std::string_view password,
                             std::string_view database = {});

    QueryAwaitable query(std::string_view sql);
    using RowViewCallback = std::function<void(std::span<const std::optional<std::string_view>>)>;
    QueryAwaitable query_view(std::string_view sql, RowViewCallback on_row);
    PipelineAwaitable batch(std::span<const protocol::PostgresCommandView> commands);
    PipelineAwaitable pipeline(std::span<const std::string_view> sqls);

    PrepareAwaitable prepare(std::string_view name,
                             std::string_view sql,
                             std::span<const uint32_t> parameter_types = {});
    ExecuteAwaitable execute(std::string_view name,
                             std::span<const std::optional<std::string>> params);
    ExecuteAwaitable execute(std::string_view name,
                             std::span<const std::optional<std::string_view>> params);
    ExecuteAwaitable execute_view(std::string_view name,
                                  std::span<const std::optional<std::string>> params,
                                  RowViewCallback on_row);
    ExecuteAwaitable execute_view(std::string_view name,
                                  std::span<const std::optional<std::string_view>> params,
                                  RowViewCallback on_row);
    PipelineAwaitable close_prepared(std::string_view name);

    QueryAwaitable begin_transaction();
    QueryAwaitable commit();
    QueryAwaitable rollback();
    QueryAwaitable ping();

    galay::kernel::Task<PostgresVoidResult> close();
    [[nodiscard]] bool is_closed() const noexcept { return m_is_closed; }
    [[nodiscard]] char transaction_status() const noexcept { return m_transaction_status; }
    [[nodiscard]] const std::unordered_map<std::string, std::string>& server_parameters() const noexcept
    {
        return m_server_parameters;
    }
    [[nodiscard]] const std::optional<protocol::BackendKeyDataInfo>& backend_key_data() const noexcept
    {
        return m_backend_key_data;
    }

    galay::async::AsyncTcpSocket& socket() noexcept { return m_socket; }
    RingBuffer<Strategy, std::dynamic_extent>& ring_buffer() noexcept { return m_ring_buffer; }
    const RingBuffer<Strategy, std::dynamic_extent>& ring_buffer() const noexcept { return m_ring_buffer; }
    protocol::PostgresParser& parser() noexcept { return m_parser; }
    protocol::PostgresEncoder& encoder() noexcept { return m_encoder; }
    std::string& parse_scratch() noexcept { return m_parse_scratch; }
    std::vector<std::optional<std::string_view>>& row_view_scratch() noexcept { return m_row_view_scratch; }
    const AsyncPostgresConfig& async_config() const noexcept { return m_config; }

    void set_transaction_status(char status) noexcept { m_transaction_status = status; }
    void set_server_parameter(std::string name, std::string value);
    void set_backend_key_data(protocol::BackendKeyDataInfo data) noexcept;
    void set_closed(bool closed) noexcept
    {
        m_is_closed = closed;
        if (closed) {
            m_prepared_fields.clear();
        }
    }

    void cache_prepared_fields(std::string_view name, std::span<const PostgresField> fields);
    void erase_prepared_fields(std::string_view name) noexcept;
    [[nodiscard]] const std::vector<PostgresField>* find_prepared_fields(std::string_view name) const noexcept;

private:
    struct TransparentStringHash
    {
        using is_transparent = void;
        size_t operator()(std::string_view value) const noexcept
        {
            return std::hash<std::string_view>{}(value);
        }
        size_t operator()(const std::string& value) const noexcept
        {
            return std::hash<std::string_view>{}(value);
        }
    };

    friend class details::PostgresConnectAwaitable<Strategy>;
    friend class details::PostgresQueryAwaitable<Strategy>;
    friend class details::PostgresPrepareAwaitable<Strategy>;
    friend class details::PostgresExecuteAwaitable<Strategy>;
    friend class details::PostgresPipelineAwaitable<Strategy>;

    galay::async::AsyncTcpSocket m_socket;
    RingBuffer<Strategy, std::dynamic_extent> m_ring_buffer;
    std::string m_parse_scratch;
    std::vector<std::optional<std::string_view>> m_row_view_scratch;
    std::unordered_map<std::string, std::string> m_server_parameters;
    std::unordered_map<std::string, std::vector<PostgresField>, TransparentStringHash, std::equal_to<>> m_prepared_fields;
    AsyncPostgresConfig m_config;
    std::optional<protocol::BackendKeyDataInfo> m_backend_key_data;
    galay::kernel::IOScheduler* m_scheduler = nullptr;
    protocol::PostgresParser m_parser;
    protocol::PostgresEncoder m_encoder;
    char m_transaction_status = 'I';
    bool m_is_closed = true;
};

} // namespace galay::postgres

#include "../details/awaitable.h"

#endif // GALAY_POSTGRES_ASYNC_CLIENT_H
