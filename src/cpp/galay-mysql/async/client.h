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

#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/io_scheduler.hpp"
#include "../../galay-kernel/core/task.h"
#include "../../galay-kernel/core/timeout.hpp"
#include "../../galay-kernel/common/host.hpp"
#include "../../galay-kernel/common/error.h"
#include "../../galay-utils/buffer/ring_buffer.hpp"
#include <memory>
#include <string>
#include <string_view>
#include <span>
#include <array>
#include <expected>
#include <optional>
#include <vector>
#include <coroutine>
#include <utility>
#include <sys/uio.h>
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
using galay::utils::RingBufferBackendStrategy;
using galay::utils::RingBuffer;


// 类型别名
using MysqlResult = std::expected<MysqlResultSet, MysqlError>;     ///< 查询结果类型
using MysqlVoidResult = std::expected<void, MysqlError>;           ///< 无返回值操作结果类型

// 前向声明
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class AsyncMysqlClient;

namespace details
{
template<RingBufferBackendStrategy Strategy> class MysqlConnectAwaitable;
template<RingBufferBackendStrategy Strategy> class MysqlQueryAwaitable;
template<RingBufferBackendStrategy Strategy> class MysqlPrepareAwaitable;
template<RingBufferBackendStrategy Strategy> class MysqlStmtExecuteAwaitable;
template<RingBufferBackendStrategy Strategy> class MysqlPipelineAwaitable;
} // namespace details

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using MysqlConnectAwaitable = details::MysqlConnectAwaitable<Strategy>;
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using MysqlQueryAwaitable = details::MysqlQueryAwaitable<Strategy>;
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using MysqlPrepareAwaitable = details::MysqlPrepareAwaitable<Strategy>;
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using MysqlStmtExecuteAwaitable = details::MysqlStmtExecuteAwaitable<Strategy>;
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using MysqlPipelineAwaitable = details::MysqlPipelineAwaitable<Strategy>;

/**
 * @brief 异步MySQL客户端构建器
 * @details 使用链式调用方式配置并构建AsyncMysqlClient实例。
 */
class AsyncMysqlClientBuilder
{
public:
    /**
     * @brief 设置IO调度器
     * @param scheduler IO调度器指针
     * @return 构建器引用，支持链式调用
     */
    AsyncMysqlClientBuilder& scheduler(IOScheduler* scheduler)
    {
        m_scheduler = scheduler;
        return *this;
    }

    /**
     * @brief 设置异步配置
     * @param config 异步配置对象
     * @return 构建器引用，支持链式调用
     */
    AsyncMysqlClientBuilder& config(AsyncMysqlConfig config)
    {
        m_config = std::move(config);
        return *this;
    }

    /**
     * @brief 设置发送超时
     * @param timeout 超时时长（毫秒）
     * @return 构建器引用，支持链式调用
     */
    AsyncMysqlClientBuilder& send_timeout(std::chrono::milliseconds timeout)
    {
        m_config.send_timeout = timeout;
        return *this;
    }

    /**
     * @brief 设置接收超时
     * @param timeout 超时时长（毫秒）
     * @return 构建器引用，支持链式调用
     */
    AsyncMysqlClientBuilder& recv_timeout(std::chrono::milliseconds timeout)
    {
        m_config.recv_timeout = timeout;
        return *this;
    }

    /**
     * @brief 设置缓冲区大小
     * @param size 缓冲区大小（字节）
     * @return 构建器引用，支持链式调用
     */
    AsyncMysqlClientBuilder& buffer_size(size_t size)
    {
        m_config.buffer_size = size;
        return *this;
    }

    /**
     * @brief 设置结果集行预分配提示
     * @param hint 预分配行数提示
     * @return 构建器引用，支持链式调用
     */
    AsyncMysqlClientBuilder& result_row_reserve_hint(size_t hint)
    {
        m_config.result_row_reserve_hint = hint;
        return *this;
    }

    /**
     * @brief 设置快捷连接接口是否启用 TCP_NODELAY
     * @param enabled true 表示连接 socket 启用 TCP_NODELAY；false 表示保留系统默认
     * @return 构建器引用，支持链式调用
     * @note 显式传入 MysqlConfig 的 connect(MysqlConfig) 以 MysqlConfig::tcp_no_delay 为准。
     */
    AsyncMysqlClientBuilder& tcp_no_delay(bool enabled)
    {
        m_config.tcp_no_delay = enabled;
        return *this;
    }

    /**
     * @brief 构建AsyncMysqlClient实例
     * @return 配置完成的AsyncMysqlClient对象
     */
    AsyncMysqlClient<> build() const;

    /**
     * @brief 仅构建配置对象
     * @return 当前的AsyncMysqlConfig配置
     */
    AsyncMysqlConfig build_config() const
    {
        return m_config;
    }

private:
    IOScheduler* m_scheduler = nullptr;                                 ///< IO调度器指针
    AsyncMysqlConfig m_config = AsyncMysqlConfig::no_timeout();          ///< 异步配置
};

// ======================== AsyncMysqlClient ========================

/**
 * @brief 异步MySQL客户端
 * @details 所有异步接口返回自定义Awaitable值对象（而非Task<void>）
 *
 * @code
 * Task<void> test_mysql(IOScheduler* scheduler) {
 *     AsyncMysqlClient client(scheduler);
 *     auto config = MysqlConfig::create("127.0.0.1", 3306, "root", "password", "test_db");
 *     auto connect_result = co_await client.connect(config);
 *     if (!connect_result) { co_return; }
 *
 *     auto result = co_await client.query("SELECT * FROM users");
 *     // 处理结果...
 *
 *     co_await client.close();
 * }
 * @endcode
 */
template<RingBufferBackendStrategy Strategy>
class AsyncMysqlClient
{
public:
    using ConnectAwaitable = details::MysqlConnectAwaitable<Strategy>;
    using QueryAwaitable = details::MysqlQueryAwaitable<Strategy>;
    using PrepareAwaitable = details::MysqlPrepareAwaitable<Strategy>;
    using StmtExecuteAwaitable = details::MysqlStmtExecuteAwaitable<Strategy>;
    using PipelineAwaitable = details::MysqlPipelineAwaitable<Strategy>;

    /**
     * @brief 构造异步MySQL客户端
     * @param scheduler IO调度器指针
     * @param config 异步配置（超时、缓冲区大小等）
     */
    AsyncMysqlClient(IOScheduler* scheduler,
                     AsyncMysqlConfig config = AsyncMysqlConfig::no_timeout());

    /**
     * @brief 移动构造
     * @param other 源对象
     */
    AsyncMysqlClient(AsyncMysqlClient&& other) noexcept;
    /**
     * @brief 移动赋值
     * @param other 源对象
     * @return 当前对象引用
     */
    AsyncMysqlClient& operator=(AsyncMysqlClient&& other) noexcept;

    AsyncMysqlClient(const AsyncMysqlClient&) = delete;              ///< 禁止拷贝构造
    /**
     * @brief 禁止拷贝赋值
     * @return 该操作已禁用，不可调用
     */
    AsyncMysqlClient& operator=(const AsyncMysqlClient&) = delete;

    ~AsyncMysqlClient();

    // ======================== 连接 ========================

    /**
     * @brief 异步连接到MySQL服务器
     * @param config MySQL连接配置
     * @return 连接等待体
     */
    MysqlConnectAwaitable<Strategy> connect(MysqlConfig config);

    /**
     * @brief 异步连接到MySQL服务器（参数形式）
     * @param host 服务器地址
     * @param port 服务器端口
     * @param user 用户名
     * @param password 密码
     * @param database 默认数据库
     * @return 连接等待体
     */
    MysqlConnectAwaitable<Strategy> connect(std::string_view host, uint16_t port,
                                            std::string_view user, std::string_view password,
                                            std::string_view database = "");

    // ======================== 查询 ========================

    /**
     * @brief 异步执行SQL查询
     * @param sql SQL语句
     * @return 查询等待体
     */
    MysqlQueryAwaitable<Strategy> query(std::string_view sql);
    using RowViewCallback = std::function<void(std::span<const std::optional<std::string_view>>)>;
    /**
     * @brief 零拷贝行视图查询（逐行回调 std::string_view 切片，避免每列 std::string 堆分配）
     */
    MysqlQueryAwaitable<Strategy> query_view(std::string_view sql, RowViewCallback on_row);

    /**
     * @brief 异步批量执行编码后的命令
     * @param commands 编码后的命令视图数组
     * @return Pipeline等待体
     */
    MysqlPipelineAwaitable<Strategy> batch(std::span<const protocol::MysqlCommandView> commands);

    /**
     * @brief 异步Pipeline执行多条SQL语句
     * @param sqls SQL语句数组
     * @return Pipeline等待体
     */
    MysqlPipelineAwaitable<Strategy> pipeline(std::span<const std::string_view> sqls);

    // ======================== 预处理语句 ========================

    /**
     * @brief 异步准备预处理语句
     * @param sql 预处理SQL语句
     * @return 准备等待体
     */
    MysqlPrepareAwaitable<Strategy> prepare(std::string_view sql);

    /**
     * @brief 异步执行预处理语句（string参数版本）
     * @param stmt_id 语句ID（由prepare返回）
     * @param params 参数值列表
     * @param param_types 参数类型列表
     * @return 执行等待体
     */
    MysqlStmtExecuteAwaitable<Strategy> stmt_execute(uint32_t stmt_id,
                                                    std::span<const std::optional<std::string>> params,
                                                    std::span<const uint8_t> param_types = {});

    /**
     * @brief 异步执行预处理语句（string_view参数版本）
     * @param stmt_id 语句ID（由prepare返回）
     * @param params 参数值列表
     * @param param_types 参数类型列表
     * @return 执行等待体
     */
    MysqlStmtExecuteAwaitable<Strategy> stmt_execute(uint32_t stmt_id,
                                                    std::span<const std::optional<std::string_view>> params,
                                                    std::span<const uint8_t> param_types = {});

    /**
     * @brief 异步关闭预处理语句（发送 COM_STMT_CLOSE，协议无响应包）
     * @param stmt_id 语句ID（由prepare返回）
     * @return 发送完成等待体
     */
    MysqlQueryAwaitable<Strategy> stmt_close(uint32_t stmt_id);

    // ======================== 事务 ========================

    /**
     * @brief 异步开启事务
     * @return MysqlQueryAwaitable<Strategy> 等待体，通过 co_await 执行并取得操作结果
     */
    MysqlQueryAwaitable<Strategy> begin_transaction();
    /**
     * @brief 异步提交事务
     * @return MysqlQueryAwaitable<Strategy> 等待体，通过 co_await 执行并取得操作结果
     */
    MysqlQueryAwaitable<Strategy> commit();
    /**
     * @brief 异步回滚事务
     * @return MysqlQueryAwaitable<Strategy> 等待体，通过 co_await 执行并取得操作结果
     */
    MysqlQueryAwaitable<Strategy> rollback();

    // ======================== 工具命令 ========================

    /**
     * @brief 异步发送协议级心跳检测（COM_PING）
     * @return MysqlQueryAwaitable<Strategy> 等待体，通过 co_await 执行并取得操作结果
     */
    MysqlQueryAwaitable<Strategy> ping();
    /**
     * @brief 异步重置连接会话状态（COM_RESET_CONNECTION）
     * @return MysqlQueryAwaitable<Strategy> 等待体，通过 co_await 执行并取得操作结果
     */
    MysqlQueryAwaitable<Strategy> reset_connection();
    /**
     * @brief 异步切换数据库
     * @param database 数据库名称
     * @return MysqlQueryAwaitable<Strategy> 等待体，通过 co_await 执行并取得操作结果
     */
    MysqlQueryAwaitable<Strategy> use_database(std::string_view database);

    // ======================== 连接管理 ========================

    /**
     * @brief 关闭连接
     * @return 异步操作等待体，通过 co_await 取得结果
     */
    auto close()
    {
        m_is_closed = true;
        m_in_transaction = false;
        m_socket_used = false;
        clear_tls();
        return m_socket.close();
    }
    /**
     * @brief 检查底层控制器是否仍有未完成的并发 IO 操作
     */
    [[nodiscard]] bool has_in_flight_io() noexcept;
    /**
     * @brief 检查连接是否已关闭
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    [[nodiscard]] bool is_closed() const noexcept;
    /**
     * @brief 检查当前连接是否已完成 TLS 升级
     */
    [[nodiscard]] bool is_tls_active() const noexcept;
    /**
     * @brief 检查对端是否已发送 TLS close_notify
     */
    [[nodiscard]] bool is_tls_peer_closed() const noexcept;
    /**
     * @brief 设置连接关闭状态
     */
    void set_closed(bool closed) noexcept
    {
        m_is_closed = closed;
        if (closed) {
            m_in_transaction = false;
            clear_tls();
        }
    }
    /**
     * @brief 检查连接当前是否处于未提交事务中
     */
    [[nodiscard]] bool in_transaction() const noexcept { return m_in_transaction; }
    /**
     * @brief 设置事务状态标志
     */
    void set_in_transaction(bool in_tx) noexcept { m_in_transaction = in_tx; }
    /**
     * @brief 根据服务端返回状态位同步事务标志
     */
    void update_status_flags(uint16_t status_flags) noexcept
    {
        m_in_transaction = (status_flags & protocol::SERVER_STATUS_IN_TRANS) != 0;
    }

    struct TlsState;
    [[nodiscard]] std::expected<void, MysqlError> init_tls(const MysqlConfig& config);
    void clear_tls() noexcept;
    [[nodiscard]] TlsState* tls_state() noexcept { return m_tls.get(); }
    [[nodiscard]] const TlsState* tls_state() const noexcept { return m_tls.get(); }

    // ======================== 内部访问 ========================

    /**
     * @brief 获取TCP套接字引用
     * @return AsyncTcpSocket& 引用
     */
    AsyncTcpSocket& socket() { return m_socket; }
    /**
     * @brief 获取接收环形缓冲区
     * @return RingBuffer<Strategy, std::dynamic_extent>& 引用
     */
    RingBuffer<Strategy, std::dynamic_extent>& ring_buffer() { return m_ring_buffer; }
    /**
     * @brief 获取接收环形缓冲区
     * @return const RingBuffer<Strategy, std::dynamic_extent>& 引用
     */
    const RingBuffer<Strategy, std::dynamic_extent>& ring_buffer() const { return m_ring_buffer; }
    /**
     * @brief 获取协议解析器引用
     * @return protocol::MysqlParser& 引用
     */
    protocol::MysqlParser& parser() { return m_parser; }
    /**
     * @brief 获取协议编码器引用
     * @return protocol::MysqlEncoder& 引用
     */
    protocol::MysqlEncoder& encoder() { return m_encoder; }
    /**
     * @brief 获取可复用的解析临时缓冲区
     * @return std::string& 引用
     */
    std::string& parse_scratch() noexcept { return m_parse_scratch; }
    /**
     * @brief 获取异步配置
     * @return const AsyncMysqlConfig& 引用
     */
    const AsyncMysqlConfig& async_config() const { return m_config; }
    /**
     * @brief 获取服务器能力标志
     * @return uint32_t 操作结果
     */
    uint32_t server_capabilities() const { return m_server_capabilities; }
    /**
     * @brief 设置服务器能力标志
     * @param caps 协议能力位
     * @return 无返回值
     */
    void set_server_capabilities(uint32_t caps) { m_server_capabilities = caps; }
private:
    friend class details::MysqlConnectAwaitable<Strategy>;
    friend class details::MysqlQueryAwaitable<Strategy>;
    friend class details::MysqlPrepareAwaitable<Strategy>;
    friend class details::MysqlStmtExecuteAwaitable<Strategy>;
    friend class details::MysqlPipelineAwaitable<Strategy>;

    AsyncTcpSocket m_socket;                             ///< TCP套接字
    IOScheduler* m_scheduler;                       ///< IO调度器指针
    AsyncMysqlConfig m_config;                      ///< 异步配置
    RingBuffer<Strategy, std::dynamic_extent> m_ring_buffer;             ///< 接收环形缓冲区
    std::string m_parse_scratch;                    ///< 可复用的跨边界拼接缓冲
    uint32_t m_server_capabilities = 0;             ///< 服务器能力标志
    protocol::MysqlParser m_parser;                 ///< 协议解析器
    protocol::MysqlEncoder m_encoder;               ///< 协议编码器
    std::unique_ptr<TlsState> m_tls;                ///< 可选 TLS 传输状态
    bool m_socket_used = false;                     ///< 当前底层套接字是否已发起过连接
    bool m_in_transaction = false;                  ///< 当前连接是否处于活跃事务中
    bool m_is_closed = false;                       ///< 是否已关闭

};

/**
 * @brief AsyncMysqlClientBuilder::build的inline实现
 * @return 构建的AsyncMysqlClient对象
 */
inline galay::mysql::AsyncMysqlClient<> galay::mysql::AsyncMysqlClientBuilder::build() const
{
    return AsyncMysqlClient<>(m_scheduler, m_config);
}

} // namespace galay::mysql

#include "../details/awaitable.h"

namespace galay::mysql
{

/**
 * @brief 异步 MySQL 事务守卫（跟踪活跃事务状态并支持幂等回滚）
 */
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class MysqlTransactionGuard
{
public:
    explicit MysqlTransactionGuard(AsyncMysqlClient<Strategy>& client) noexcept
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
        m_active = false;
        auto res = co_await m_client->commit();
        if (!res) {
            co_return std::unexpected(std::move(res.error()));
        }
        if (!res->has_value()) {
            co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "COMMIT did not complete"));
        }
        co_return std::expected<void, MysqlError>{};
    }

    galay::kernel::Task<std::expected<void, MysqlError>> rollback()
    {
        if (m_client == nullptr || !m_active) {
            co_return std::expected<void, MysqlError>{};
        }
        m_active = false;
        auto res = co_await m_client->rollback();
        if (!res) {
            co_return std::unexpected(std::move(res.error()));
        }
        if (!res->has_value()) {
            co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "ROLLBACK did not complete"));
        }
        co_return std::expected<void, MysqlError>{};
    }

private:
    AsyncMysqlClient<Strategy>* m_client = nullptr;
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
 * @brief 异步作用域事务组合器：自动执行 BEGIN，回调成功自动 COMMIT，失败自动 ROLLBACK 并保留原始错误
 * @tparam Strategy RingBuffer 策略
 * @tparam Fn 接收 `AsyncMysqlClient<Strategy>&` 并返回 `Task<std::expected<T, MysqlError>>` 的回调
 */
template<RingBufferBackendStrategy Strategy, typename Fn>
auto with_transaction(AsyncMysqlClient<Strategy>& client, Fn fn)
    -> galay::kernel::Task<typename detail::MysqlTxTaskResult<
        std::remove_cvref_t<std::invoke_result_t<Fn&, AsyncMysqlClient<Strategy>&>>>::type>
{
    using ResultT = typename detail::MysqlTxTaskResult<
        std::remove_cvref_t<std::invoke_result_t<Fn&, AsyncMysqlClient<Strategy>&>>>::type;

    auto began = co_await client.begin_transaction();
    if (!began) {
        co_return std::unexpected(std::move(began.error()));
    }
    if (!began->has_value()) {
        co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "BEGIN did not complete"));
    }

    auto body_res = co_await fn(client);
    if (!body_res) {
        auto rb = co_await client.rollback();
        if (!rb || !rb->has_value()) {
            client.set_closed(true);
        }
        co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "transaction callback task failed"));
    }
    if (!body_res->has_value()) {
        auto err = std::move(body_res->error());
        auto rb = co_await client.rollback();
        if (!rb || !rb->has_value()) {
            client.set_closed(true);
        }
        co_return std::unexpected(std::move(err));
    }

    auto committed = co_await client.commit();
    if (!committed) {
        co_return std::unexpected(std::move(committed.error()));
    }
    if (!committed->has_value()) {
        co_return std::unexpected(MysqlError(MysqlErrorType::kTransaction, "COMMIT did not complete"));
    }

    if constexpr (std::is_void_v<typename ResultT::value_type>) {
        co_return ResultT{};
    } else {
        co_return std::move(body_res->value());
    }
}

} // namespace galay::mysql

#endif // GALAY_MYSQL_ASYNC_CLIENT_H
