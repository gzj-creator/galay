#ifndef GALAY_POSTGRES_ASYNC_CLIENT_H
#define GALAY_POSTGRES_ASYNC_CLIENT_H

#include "../base/postgres_config.h"
#include "../base/postgres_error.h"
#include "../base/postgres_value.h"
#include "../protoc/builder.h"
#include "../protoc/postgres_auth.h"
#include "../protoc/postgres_protocol.h"
#include "../../galay-kernel/async/async_dns.h"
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
#include <memory>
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

namespace detail
{
template<RingBufferBackendStrategy Strategy>
std::expected<std::optional<protocol::MessageView>, PostgresError>
peek_message(AsyncPostgresClient<Strategy>& client, std::string& scratch);

template<RingBufferBackendStrategy Strategy>
void consume_message(AsyncPostgresClient<Strategy>& client,
                     const protocol::MessageView& message) noexcept;
} // namespace detail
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
    AsyncPostgresClientBuilder& max_packet_size(size_t size) noexcept;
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
    ~AsyncPostgresClient();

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
    [[nodiscard]] bool has_in_flight_io() noexcept;
    [[nodiscard]] bool is_closed() const noexcept;
    [[nodiscard]] bool is_tls_active() const noexcept;
    [[nodiscard]] bool is_tls_peer_closed() const noexcept;
    [[nodiscard]] bool has_pending_large_frame() const noexcept
    {
        return m_large_frame_expected != 0 || !m_large_frame_buf.empty();
    }
    [[nodiscard]] size_t effective_max_packet_size() const noexcept
    {
        if (m_active_max_packet_size > 0) {
            return m_active_max_packet_size;
        }
        return m_config.max_packet_size > 0
            ? m_config.max_packet_size
            : protocol::kDefaultMaxPacketSize;
    }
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
    [[nodiscard]] galay::kernel::IOScheduler* scheduler() const noexcept { return m_scheduler; }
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
            m_large_frame_buf.clear();
            m_large_frame_expected = 0;
            deactivate_tls_without_free();
        }
    }

    struct TlsState;
    [[nodiscard]] std::expected<void, PostgresError> init_tls(const PostgresConfig& config);
    void clear_tls() noexcept;
    void deactivate_tls_without_free() noexcept;
    [[nodiscard]] TlsState* tls_state() noexcept { return m_tls.get(); }
    [[nodiscard]] const TlsState* tls_state() const noexcept { return m_tls.get(); }

    void cache_prepared_fields(std::string_view name, std::span<const PostgresField> fields);
    void erase_prepared_fields(std::string_view name) noexcept;
    void clear_prepared_fields() noexcept;
    [[nodiscard]] const std::vector<PostgresField>* find_prepared_fields(std::string_view name) const noexcept;
    [[nodiscard]] std::shared_ptr<const std::vector<PostgresField>>
    find_prepared_fields_shared(std::string_view name) const noexcept;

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

    void ensure_socket_for_ip_type(galay::kernel::IPType ip_type, bool force_recreate);

    friend class details::PostgresConnectAwaitable<Strategy>;
    friend class details::PostgresQueryAwaitable<Strategy>;
    friend class details::PostgresPrepareAwaitable<Strategy>;
    friend class details::PostgresExecuteAwaitable<Strategy>;
    friend class details::PostgresPipelineAwaitable<Strategy>;

    template<RingBufferBackendStrategy S>
    friend std::expected<std::optional<protocol::MessageView>, PostgresError>
    details::detail::peek_message(AsyncPostgresClient<S>& client, std::string& scratch);

    template<RingBufferBackendStrategy S>
    friend void details::detail::consume_message(AsyncPostgresClient<S>& client,
                                                 const protocol::MessageView& message) noexcept;

    galay::async::AsyncTcpSocket m_socket;
    RingBuffer<Strategy, std::dynamic_extent> m_ring_buffer;
    std::string m_parse_scratch;
    std::string m_large_frame_buf;
    size_t m_large_frame_expected = 0;
    size_t m_active_max_packet_size = protocol::kDefaultMaxPacketSize;
    std::vector<std::optional<std::string_view>> m_row_view_scratch;
    std::unordered_map<std::string, std::string> m_server_parameters;
    std::unordered_map<std::string,
                       std::shared_ptr<const std::vector<PostgresField>>,
                       TransparentStringHash,
                       std::equal_to<>> m_prepared_fields;
    AsyncPostgresConfig m_config;
    std::optional<protocol::BackendKeyDataInfo> m_backend_key_data;
    galay::kernel::IOScheduler* m_scheduler = nullptr;
    protocol::PostgresParser m_parser;
    protocol::PostgresEncoder m_encoder;
    std::unique_ptr<TlsState> m_tls;
    galay::kernel::IPType m_socket_ip_type = galay::kernel::IPType::IPV4;
    char m_transaction_status = 'I';
    bool m_socket_used = false;
    bool m_is_closed = true;
};

} // namespace galay::postgres

#include "../details/awaitable.h"

namespace galay::postgres
{

/**
 * @brief 异步 PostgreSQL 事务守卫（跟踪活跃事务状态并支持幂等回滚）
 */
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class PostgresTransactionGuard
{
public:
    explicit PostgresTransactionGuard(AsyncPostgresClient<Strategy>& client) noexcept
        : m_client(&client)
    {
    }

    PostgresTransactionGuard(const PostgresTransactionGuard&) = delete;
    PostgresTransactionGuard& operator=(const PostgresTransactionGuard&) = delete;

    PostgresTransactionGuard(PostgresTransactionGuard&& other) noexcept
        : m_client(std::exchange(other.m_client, nullptr))
        , m_active(std::exchange(other.m_active, false))
    {
    }

    PostgresTransactionGuard& operator=(PostgresTransactionGuard&& other) noexcept
    {
        if (this != &other) {
            if (m_active && m_client != nullptr) {
                m_client->set_closed(true);
            }
            m_client = std::exchange(other.m_client, nullptr);
            m_active = std::exchange(other.m_active, false);
        }
        return *this;
    }

    ~PostgresTransactionGuard()
    {
        if (m_active && m_client != nullptr) {
            m_client->set_closed(true);
        }
    }

    [[nodiscard]] bool is_active() const noexcept { return m_active; }

    galay::kernel::Task<std::expected<void, PostgresError>> begin()
    {
        if (m_client == nullptr) {
            co_return std::unexpected(PostgresError(PostgresErrorType::kTransaction, "transaction client is null"));
        }
        if (m_active) {
            co_return std::unexpected(PostgresError(PostgresErrorType::kTransaction, "transaction already active"));
        }
        auto res = co_await m_client->begin_transaction();
        if (!res) {
            co_return std::unexpected(std::move(res.error()));
        }
        if (!res->has_value()) {
            co_return std::unexpected(PostgresError(PostgresErrorType::kTransaction, "BEGIN did not complete"));
        }
        m_active = true;
        co_return std::expected<void, PostgresError>{};
    }

    galay::kernel::Task<std::expected<void, PostgresError>> commit()
    {
        if (m_client == nullptr || !m_active) {
            co_return std::unexpected(PostgresError(PostgresErrorType::kTransaction, "transaction is not active"));
        }
        auto res = co_await m_client->commit();
        if (!res) {
            m_active = !m_client->is_closed() && (m_client->transaction_status() != 'I');
            co_return std::unexpected(std::move(res.error()));
        }
        if (!res->has_value()) {
            m_active = !m_client->is_closed() && (m_client->transaction_status() != 'I');
            co_return std::unexpected(PostgresError(PostgresErrorType::kTransaction, "COMMIT did not complete"));
        }
        m_active = false;
        co_return std::expected<void, PostgresError>{};
    }

    galay::kernel::Task<std::expected<void, PostgresError>> rollback()
    {
        if (m_client == nullptr || !m_active) {
            co_return std::expected<void, PostgresError>{};
        }
        auto res = co_await m_client->rollback();
        if (!res) {
            m_active = false;
            m_client->set_closed(true);
            co_return std::unexpected(std::move(res.error()));
        }
        if (!res->has_value()) {
            m_active = false;
            m_client->set_closed(true);
            co_return std::unexpected(PostgresError(PostgresErrorType::kTransaction, "ROLLBACK did not complete"));
        }
        m_active = false;
        co_return std::expected<void, PostgresError>{};
    }

private:
    AsyncPostgresClient<Strategy>* m_client = nullptr;
    bool m_active = false;
};

namespace detail
{
template<typename TaskT>
struct PostgresTxTaskResult;
template<typename T>
struct PostgresTxTaskResult<galay::kernel::Task<T>>
{
    using type = T;
};
} // namespace detail

/**
 * @brief 异步作用域事务组合器：自动执行 BEGIN，回调成功自动 COMMIT，失败自动 ROLLBACK 并保留原始错误
 * @tparam Strategy RingBuffer 策略
 * @tparam Fn 接收 `AsyncPostgresClient<Strategy>&` 并返回 `Task<std::expected<T, PostgresError>>` 的回调
 */
template<RingBufferBackendStrategy Strategy, typename Fn>
auto with_transaction(AsyncPostgresClient<Strategy>& client, Fn fn)
    -> galay::kernel::Task<typename detail::PostgresTxTaskResult<
        std::remove_cvref_t<std::invoke_result_t<Fn&, AsyncPostgresClient<Strategy>&>>>::type>
{
    using ResultT = typename detail::PostgresTxTaskResult<
        std::remove_cvref_t<std::invoke_result_t<Fn&, AsyncPostgresClient<Strategy>&>>>::type;

    PostgresTransactionGuard<Strategy> guard(client);
    auto began = co_await guard.begin();
    if (!began) {
        co_return std::unexpected(
            PostgresError(PostgresErrorType::kTransaction, "BEGIN task failed"));
    }
    if (!began->has_value()) {
        co_return std::unexpected(std::move(began->error()));
    }

    auto body_res = co_await fn(client);
    if (!body_res) {
        auto rb = co_await guard.rollback();
        if (!rb || !rb->has_value()) {
            client.set_closed(true);
        }
        co_return std::unexpected(
            PostgresError(PostgresErrorType::kTransaction, "transaction callback task failed"));
    }
    if (!body_res->has_value()) {
        auto err = std::move(body_res->error());
        auto rb = co_await guard.rollback();
        if (!rb || !rb->has_value()) {
            client.set_closed(true);
        }
        co_return std::unexpected(std::move(err));
    }

    auto committed = co_await guard.commit();
    if (!committed) {
        if (guard.is_active()) {
            auto rb = co_await guard.rollback();
            if (!rb || !rb->has_value()) {
                client.set_closed(true);
            }
        }
        co_return std::unexpected(
            PostgresError(PostgresErrorType::kTransaction, "COMMIT task failed"));
    }
    if (!committed->has_value()) {
        auto err = std::move(committed->error());
        if (guard.is_active()) {
            auto rb = co_await guard.rollback();
            if (!rb || !rb->has_value()) {
                client.set_closed(true);
            }
        }
        co_return std::unexpected(std::move(err));
    }

    if constexpr (std::is_void_v<typename ResultT::value_type>) {
        co_return ResultT{};
    } else {
        co_return std::move(body_res->value());
    }
}

} // namespace galay::postgres

#endif // GALAY_POSTGRES_ASYNC_CLIENT_H
