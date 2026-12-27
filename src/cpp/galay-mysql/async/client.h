/**
 * @file client.h
 * @brief 异步MySQL客户端及协程等待体
 * @author galay-mysql
 * @version 1.0.0
 *
 * @details 定义了异步MySQL客户端(AsyncMysqlClient)及其构建器(AsyncMysqlClientBuilder)，
 *          以及基于C++20协程的各种等待体：连接(MysqlConnectAwaitable)、查询(MysqlQueryAwaitable)、
 *          预处理语句准备(MysqlPrepareAwaitable)、预处理语句执行(MysqlStmtExecuteAwaitable)、
 *          流水线(MysqlPipelineAwaitable)。
 *          所有异步接口返回自定义Awaitable值对象，可直接通过co_await使用。
 */

#ifndef GALAY_MYSQL_ASYNC_CLIENT_H
#define GALAY_MYSQL_ASYNC_CLIENT_H

#include "../../galay-kernel/async/async_dns.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/async/cross_scheduler_close_awaitable.hpp"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/io_scheduler.hpp"
#include "../../galay-kernel/core/task.h"
#include "../../galay-kernel/core/timeout.hpp"
#include "../../galay-kernel/common/host.hpp"
#include "../../galay-kernel/common/error.h"
#include "../../galay-utils/buffer/ring_buffer.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <coroutine>
#include <expected>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/uio.h>
#include <utility>
#include <vector>
#include "../base/mysql_error.h"
#include "../base/mysql_log.h"
#include "../base/mysql_value.h"
#include "../base/mysql_config.h"
#include "../protoc/mysql_protocol.h"
#include "../protoc/mysql_auth.h"
#include "../protoc/builder.h"

namespace galay::mysql
{

using galay::async::AsyncTcpSocket;
using galay::kernel::IOScheduler;
using galay::kernel::Host;
using galay::kernel::IOError;
using galay::kernel::IPType;
using galay::kernel::Task;
using galay::utils::RingBuffer;
using MysqlRingBuffer = RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>;

using MysqlResult = std::expected<MysqlResultSet, MysqlError>;
using MysqlVoidResult = std::expected<void, MysqlError>;

class AsyncMysqlClient;

namespace details
{
class MysqlConnectAwaitable;
class MysqlQueryAwaitable;
class MysqlPrepareAwaitable;
class MysqlStmtExecuteAwaitable;
class MysqlPipelineAwaitable;
} // namespace details

using MysqlConnectAwaitable = details::MysqlConnectAwaitable;
using MysqlQueryAwaitable = details::MysqlQueryAwaitable;
using MysqlPrepareAwaitable = details::MysqlPrepareAwaitable;
using MysqlStmtExecuteAwaitable = details::MysqlStmtExecuteAwaitable;
using MysqlPipelineAwaitable = details::MysqlPipelineAwaitable;

/**
 * @brief 异步MySQL客户端构建器
 */
class AsyncMysqlClientBuilder
{
public:
    AsyncMysqlClientBuilder& scheduler(IOScheduler* scheduler)
    {
        m_scheduler = scheduler;
        return *this;
    }

    AsyncMysqlClientBuilder& config(AsyncMysqlConfig config)
    {
        m_config = std::move(config);
        return *this;
    }

    AsyncMysqlClientBuilder& send_timeout(std::chrono::milliseconds timeout)
    {
        m_config.send_timeout = timeout;
        return *this;
    }

    AsyncMysqlClientBuilder& recv_timeout(std::chrono::milliseconds timeout)
    {
        m_config.recv_timeout = timeout;
        return *this;
    }

    AsyncMysqlClientBuilder& buffer_size(size_t size)
    {
        m_config.buffer_size = size;
        return *this;
    }

    AsyncMysqlClientBuilder& max_packet_size(size_t size)
    {
        m_config.max_packet_size = size;
        return *this;
    }

    AsyncMysqlClientBuilder& result_row_reserve_hint(size_t hint)
    {
        m_config.result_row_reserve_hint = hint;
        return *this;
    }

    AsyncMysqlClientBuilder& tcp_no_delay(bool enabled)
    {
        m_config.tcp_no_delay = enabled;
        return *this;
    }

    AsyncMysqlClient build() const;

    AsyncMysqlConfig build_config() const
    {
        return m_config;
    }

private:
    IOScheduler* m_scheduler = nullptr;
    AsyncMysqlConfig m_config = AsyncMysqlConfig::no_timeout();
};

// ======================== AsyncMysqlClient ========================

class AsyncMysqlClient
{
public:
    using RingBufferType = MysqlRingBuffer;
    using ConnectAwaitable = details::MysqlConnectAwaitable;
    using QueryAwaitable = details::MysqlQueryAwaitable;
    using PrepareAwaitable = details::MysqlPrepareAwaitable;
    using StmtExecuteAwaitable = details::MysqlStmtExecuteAwaitable;
    using PipelineAwaitable = details::MysqlPipelineAwaitable;
    using RowViewCallback = std::function<void(std::span<const std::optional<std::string_view>>)>;

    AsyncMysqlClient(IOScheduler* scheduler,
                     AsyncMysqlConfig config = AsyncMysqlConfig::no_timeout());

    AsyncMysqlClient(AsyncMysqlClient&& other) noexcept;
    AsyncMysqlClient& operator=(AsyncMysqlClient&& other) noexcept;

    AsyncMysqlClient(const AsyncMysqlClient&) = delete;
    AsyncMysqlClient& operator=(const AsyncMysqlClient&) = delete;

    ~AsyncMysqlClient();

    // ======================== 连接 ========================

    MysqlConnectAwaitable connect(MysqlConfig config);

    MysqlConnectAwaitable connect(std::string_view host, uint16_t port,
                                            std::string_view user, std::string_view password,
                                            std::string_view database = "");

    // ======================== 查询 ========================

    MysqlQueryAwaitable query(std::string_view sql);
    MysqlQueryAwaitable query_view(std::string_view sql, RowViewCallback on_row);

    MysqlPipelineAwaitable batch(std::span<const protocol::MysqlCommandView> commands);
    MysqlPipelineAwaitable pipeline(std::span<const std::string_view> sqls);

    // ======================== 预处理语句 ========================

    MysqlPrepareAwaitable prepare(std::string_view sql);

    MysqlStmtExecuteAwaitable stmt_execute(uint32_t stmt_id,
                                                     std::span<const std::optional<std::string>> params,
                                                     std::span<const uint8_t> param_types = {});

    MysqlStmtExecuteAwaitable stmt_execute(uint32_t stmt_id,
                                                     std::span<const std::optional<std::string_view>> params,
                                                     std::span<const uint8_t> param_types = {});

    MysqlQueryAwaitable stmt_close(uint32_t stmt_id);

    // ======================== 事务 ========================

    MysqlQueryAwaitable begin_transaction();
    MysqlQueryAwaitable commit();
    MysqlQueryAwaitable rollback();

    // ======================== 工具命令 ========================

    MysqlQueryAwaitable ping();
    MysqlQueryAwaitable reset_connection();
    MysqlQueryAwaitable use_database(std::string_view database);

    // ======================== 连接管理 ========================

    using CloseAwaitable = galay::kernel::detail::CrossSchedulerCloseAwaitable<AsyncMysqlClient>;

    CloseAwaitable close() noexcept
    {
        return CloseAwaitable(this);
    }

    [[nodiscard]] bool has_in_flight_io() noexcept;
    [[nodiscard]] bool is_closed() const noexcept;
    [[nodiscard]] bool is_tls_active() const noexcept;
    [[nodiscard]] bool is_tls_peer_closed() const noexcept;

    /**
     * @brief 设置连接关闭状态（不销毁可能被底层在途 READV SQE 引用的 m_tls 缓冲）
     */
    void set_closed(bool closed) noexcept
    {
        m_is_closed.store(closed, std::memory_order_release);
        if (closed) {
            m_in_transaction = false;
            m_status_flags = protocol::SERVER_STATUS_AUTOCOMMIT;
            reset_inbound_frame_state();
            deactivate_tls_without_free();
        }
    }

    [[nodiscard]] bool in_transaction() const noexcept { return m_in_transaction; }
    void set_in_transaction(bool in_tx) noexcept
    {
        m_in_transaction = in_tx;
        if (in_tx) {
            m_status_flags |= protocol::SERVER_STATUS_IN_TRANS;
        } else {
            m_status_flags = static_cast<uint16_t>(
                m_status_flags & ~static_cast<uint16_t>(protocol::SERVER_STATUS_IN_TRANS));
        }
    }

    [[nodiscard]] uint16_t status_flags() const noexcept { return m_status_flags; }
    [[nodiscard]] bool has_more_results() const noexcept
    {
        return (m_status_flags & protocol::SERVER_MORE_RESULTS_EXISTS) != 0;
    }
    [[nodiscard]] bool is_autocommit() const noexcept
    {
        return (m_status_flags & protocol::SERVER_STATUS_AUTOCOMMIT) != 0;
    }

    void update_status_flags(uint16_t status_flags) noexcept
    {
        m_status_flags = status_flags;
        m_in_transaction = (status_flags & protocol::SERVER_STATUS_IN_TRANS) != 0;
    }

    struct TlsState;
    [[nodiscard]] std::expected<void, MysqlError> init_tls(const MysqlConfig& config);
    void clear_tls() noexcept;
    void deactivate_tls_without_free() noexcept;
    [[nodiscard]] TlsState* tls_state() noexcept { return m_tls.get(); }
    [[nodiscard]] const TlsState* tls_state() const noexcept { return m_tls.get(); }

    // ======================== 内部访问 ========================

    AsyncTcpSocket& socket() { return m_socket; }
    MysqlRingBuffer& ring_buffer() { return m_ring_buffer; }
    const MysqlRingBuffer& ring_buffer() const { return m_ring_buffer; }
    protocol::MysqlParser& parser() { return m_parser; }
    protocol::MysqlEncoder& encoder() { return m_encoder; }
    std::string& parse_scratch() noexcept { return m_parse_scratch; }
    std::vector<std::optional<std::string_view>>& row_view_scratch() noexcept { return m_row_view_scratch; }
    const AsyncMysqlConfig& async_config() const { return m_config; }
    uint32_t server_capabilities() const { return m_server_capabilities; }
    void set_server_capabilities(uint32_t caps) { m_server_capabilities = caps; }

    [[nodiscard]] size_t effective_max_packet_size() const noexcept
    {
        return m_effective_max_packet_size;
    }
    void set_effective_max_packet_size(size_t max_pkt) noexcept
    {
        m_effective_max_packet_size = max_pkt;
        m_encoder.set_max_packet_size(max_pkt);
    }

    [[nodiscard]] bool has_pending_large_frame() const noexcept
    {
        return m_in_large_frame || m_large_frame_ready || !m_large_frame_buf.empty();
    }

    void reset_inbound_frame_state() noexcept
    {
        m_large_frame_buf.clear();
        if (m_large_frame_buf.capacity() > (1ULL << 20)) {
            m_large_frame_buf.shrink_to_fit();
        }
        m_phys_remaining = 0;
        m_large_seq_id = 0;
        m_need_continuation_pkt = false;
        m_in_large_frame = false;
        m_large_frame_ready = false;
    }

    void consume_extracted_packet(size_t ring_consumed) noexcept
    {
        if (m_large_frame_ready) {
            reset_inbound_frame_state();
            return;
        }
        if (ring_consumed > 0) {
            m_ring_buffer.consume(ring_consumed);
        }
    }

    [[nodiscard]] IOScheduler* scheduler() const noexcept { return m_scheduler; }
    void ensure_socket_for_ip_type(IPType ip_type, bool force_recreate);

private:
    friend class galay::kernel::detail::CrossSchedulerCloseAwaitable<AsyncMysqlClient>;

    struct DetachedClosePayload
    {
        AsyncTcpSocket socket;
        std::unique_ptr<TlsState> tls;
        bool socket_used = false;
        bool was_closed = false;

        DetachedClosePayload(AsyncTcpSocket sock,
                             std::unique_ptr<TlsState> tls_state,
                             bool used,
                             bool closed) noexcept;
        DetachedClosePayload(DetachedClosePayload&&) noexcept;
        DetachedClosePayload& operator=(DetachedClosePayload&&) noexcept;
        DetachedClosePayload(const DetachedClosePayload&) = delete;
        DetachedClosePayload& operator=(const DetachedClosePayload&) = delete;
        ~DetachedClosePayload() noexcept;
    };

    [[nodiscard]] IOScheduler* resolve_owner_scheduler() noexcept;
    std::expected<void, IOError> close_on_owner(IOScheduler* owner) noexcept;
    DetachedClosePayload detach_close_payload() noexcept;
    void restore_close_payload(DetachedClosePayload&& payload) noexcept;
    static std::expected<void, IOError>
    close_detached_on_owner(DetachedClosePayload& payload, IOScheduler* owner) noexcept;

public:

    struct InboundLargeFrameAccess
    {
        static std::string& buf(AsyncMysqlClient& c) noexcept { return c.m_large_frame_buf; }
        static size_t& phys_remaining(AsyncMysqlClient& c) noexcept { return c.m_phys_remaining; }
        static uint8_t& seq_id(AsyncMysqlClient& c) noexcept { return c.m_large_seq_id; }
        static bool& need_continuation(AsyncMysqlClient& c) noexcept { return c.m_need_continuation_pkt; }
        static bool& in_large_frame(AsyncMysqlClient& c) noexcept { return c.m_in_large_frame; }
        static bool& ready(AsyncMysqlClient& c) noexcept { return c.m_large_frame_ready; }
    };

private:
    friend class details::MysqlConnectAwaitable;
    friend class details::MysqlQueryAwaitable;
    friend class details::MysqlPrepareAwaitable;
    friend class details::MysqlStmtExecuteAwaitable;
    friend class details::MysqlPipelineAwaitable;

    AsyncTcpSocket m_socket;
    IOScheduler* m_scheduler;
    AsyncMysqlConfig m_config;
    MysqlRingBuffer m_ring_buffer;
    std::string m_parse_scratch;
    std::string m_large_frame_buf;
    std::vector<std::optional<std::string_view>> m_row_view_scratch;
    size_t m_effective_max_packet_size = protocol::MYSQL_DEFAULT_MAX_PACKET_SIZE;
    size_t m_phys_remaining = 0;
    uint32_t m_server_capabilities = 0;
    uint16_t m_status_flags = protocol::SERVER_STATUS_AUTOCOMMIT;
    protocol::MysqlParser m_parser;
    protocol::MysqlEncoder m_encoder;
    std::unique_ptr<TlsState> m_tls;
    IPType m_socket_ip_type = IPType::IPV4;
    uint8_t m_large_seq_id = 0;
    bool m_need_continuation_pkt = false;
    bool m_in_large_frame = false;
    bool m_large_frame_ready = false;
    bool m_socket_used = false;
    bool m_in_transaction = false;
    std::atomic<bool> m_is_closed{false};
};

inline galay::mysql::AsyncMysqlClient galay::mysql::AsyncMysqlClientBuilder::build() const
{
    return AsyncMysqlClient(m_scheduler, m_config);
}

} // namespace galay::mysql

#include "../details/awaitable.h"

namespace galay::mysql
{

/**
 * @brief 异步 MySQL 事务守卫（跟踪活跃事务状态并支持幂等回滚）
 */
class MysqlTransactionGuard
{
public:
    explicit MysqlTransactionGuard(AsyncMysqlClient& client) noexcept
        : m_client(&client)
    {
    }

    MysqlTransactionGuard(const MysqlTransactionGuard&) = delete;
    MysqlTransactionGuard& operator=(const MysqlTransactionGuard&) = delete;

    MysqlTransactionGuard(MysqlTransactionGuard&& other) noexcept
        : m_client(std::exchange(other.m_client, nullptr))
        , m_active(std::exchange(other.m_active, false))
    {
    }

    MysqlTransactionGuard& operator=(MysqlTransactionGuard&& other) noexcept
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

    ~MysqlTransactionGuard()
    {
        if (m_active && m_client != nullptr) {
            m_client->set_closed(true);
        }
    }

    [[nodiscard]] bool is_active() const noexcept { return m_active; }

    galay::kernel::Task<std::expected<void, MysqlError>> begin()
    {
        if (m_client == nullptr) {
            co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "transaction client is null"));
        }
        if (m_active) {
            co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "transaction already active"));
        }
        auto res = co_await m_client->begin_transaction();
        if (!res) {
            co_return std::unexpected(std::move(res.error()));
        }
        if (!res->has_value()) {
            co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "BEGIN did not complete"));
        }
        m_active = true;
        co_return std::expected<void, MysqlError>{};
    }

    galay::kernel::Task<std::expected<void, MysqlError>> commit()
    {
        if (m_client == nullptr || !m_active) {
            co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "transaction is not active"));
        }
        auto res = co_await m_client->commit();
        if (!res) {
            m_active = m_client->in_transaction();
            co_return std::unexpected(std::move(res.error()));
        }
        if (!res->has_value()) {
            m_active = m_client->in_transaction();
            if (!m_active) {
                m_client->set_closed(true);
            }
            co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "COMMIT did not complete"));
        }
        m_active = m_client->in_transaction();
        co_return std::expected<void, MysqlError>{};
    }

    galay::kernel::Task<std::expected<void, MysqlError>> rollback()
    {
        if (m_client == nullptr || !m_active) {
            co_return std::expected<void, MysqlError>{};
        }
        auto res = co_await m_client->rollback();
        if (!res) {
            m_client->set_closed(true);
            m_active = false;
            co_return std::unexpected(std::move(res.error()));
        }
        if (!res->has_value()) {
            m_client->set_closed(true);
            m_active = false;
            co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "ROLLBACK did not complete"));
        }
        m_active = m_client->in_transaction();
        co_return std::expected<void, MysqlError>{};
    }

private:
    AsyncMysqlClient* m_client = nullptr;
    bool m_active = false;
};

namespace detail
{
template<typename TaskT>
struct MysqlTxTaskResult;
template<typename T>
struct MysqlTxTaskResult<galay::kernel::Task<T>>
{
    using type = T;
};
} // namespace detail

/**
 * @brief 异步作用域事务组合器（取消安全：中途销毁协程自动通过守卫关闭脏连接）
 */
template<typename Fn>
auto with_transaction(AsyncMysqlClient& client, Fn fn)
    -> galay::kernel::Task<typename detail::MysqlTxTaskResult<
        std::remove_cvref_t<std::invoke_result_t<Fn&, AsyncMysqlClient&>>>::type>
{
    using ResultT = typename detail::MysqlTxTaskResult<
        std::remove_cvref_t<std::invoke_result_t<Fn&, AsyncMysqlClient&>>>::type;

    MysqlTransactionGuard guard(client);
    auto began = co_await guard.begin();
    if (!began) {
        co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "BEGIN task failed"));
    }
    if (!began->has_value()) {
        co_return std::unexpected(std::move(began->error()));
    }

    auto body_res = co_await fn(client);
    if (!body_res) {
        auto rb = co_await guard.rollback();
        if (!rb) {
            // rollback 已将连接标记为 closed，保留外层任务失败错误
        }
        co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "transaction callback task failed"));
    }
    if (!body_res->has_value()) {
        auto err = std::move(body_res->error());
        auto rb = co_await guard.rollback();
        if (!rb) {
            // rollback 已将连接标记为 closed，保留业务原始错误
        }
        co_return std::unexpected(std::move(err));
    }

    auto committed = co_await guard.commit();
    if (!committed) {
        co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "COMMIT task failed"));
    }
    if (!committed->has_value()) {
        co_return std::unexpected(std::move(committed->error()));
    }

    if constexpr (std::is_void_v<typename ResultT::value_type>) {
        co_return ResultT{};
    } else {
        co_return std::move(body_res->value());
    }
}

} // namespace galay::mysql

#endif // GALAY_MYSQL_ASYNC_CLIENT_H
