/**
 * @file client.h
 * @brief MongoDB 异步客户端，基于协程的非阻塞命令执行
 * @author galay-mongo
 * @version 1.0.0
 *
 * @details 提供基于 C++20 协程的异步 MongoDB 客户端，包括：
 * - AsyncMongoClientBuilder：建造者模式构造异步客户端
 * - AsyncMongoClient：支持单命令和 pipeline 批量命令的异步执行
 * - MongoPipelineResponse：pipeline 批量命令的单条响应封装
 *
 * @note 所有异步操作需在协程中通过 co_await 调用
 */

#ifndef GALAY_MONGO_ASYNC_CLIENT_H
#define GALAY_MONGO_ASYNC_CLIENT_H

#include "../../galay-kernel/async/async_mutex.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/async/async_waiter.h"
#include "../../galay-kernel/common/error.h"
#include "../../galay-kernel/common/host.hpp"
#include "../../galay-kernel/core/io_scheduler.hpp"
#include "../../galay-kernel/core/task.h"
#include "../../galay-utils/buffer/ring_buffer.hpp"

#include <algorithm>
#include <coroutine>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../base/mongo_config.h"
#include "../base/mongo_error.h"
#include "../base/mongo_log.h"
#include "../base/mongo_value.h"
#include "../protoc/mongo_protocol.h"

namespace galay::mongo
{

using galay::async::AsyncTcpSocket;
using galay::kernel::IOError;
using galay::kernel::IOScheduler;
using galay::kernel::Task;

class AsyncMongoClient;
struct AsyncMongoClientInternals;

namespace detail
{

using MongoCloseWaiter = galay::kernel::AsyncWaiter<std::expected<void, IOError>>;
using MongoRingBuffer =
    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>;

struct MongoAsyncSession
{
    MongoAsyncSession(IOScheduler* sched, AsyncMongoConfig cfg)
        : scheduler(sched)
        , config(std::move(cfg))
        , ring_buffer(config.buffer_size > 0 ? config.buffer_size : MongoRingBuffer::kDefaultCapacity)
        , pipeline_reserve_per_command(std::max<size_t>(32, config.pipeline_reserve_per_command))
    {
    }

    IOScheduler* scheduler = nullptr;
    galay::kernel::AsyncMutex op_mutex;
    AsyncMongoConfig config = AsyncMongoConfig::no_timeout();
    AsyncTcpSocket m_socket;
    MongoRingBuffer ring_buffer;
    std::string decode_scratch;
    std::string ping_template_db;
    std::string ping_encoded_template;
    std::vector<std::shared_ptr<MongoCloseWaiter>> pending_close_waiters;
    size_t pipeline_reserve_per_command = 96;
    int32_t next_request_id = 1;
    int32_t last_server_request_id = 0;
    galay::kernel::IPType socket_ip_type = galay::kernel::IPType::IPV4;
    bool is_closed = true;
    bool close_requested = false;
    bool op_active = false;
    bool socket_used = false;
};

void retire_mongo_socket_safely(IOScheduler* scheduler, AsyncTcpSocket&& socket) noexcept;

void retire_mongo_socket_and_notify_waiters(
    IOScheduler* scheduler,
    AsyncTcpSocket&& socket,
    std::vector<std::shared_ptr<MongoCloseWaiter>>&& waiters) noexcept;

} // namespace detail

/**
 * @brief 绑定所属 IO 调度器的异步关闭可等待对象
 */
class MongoCloseAwaitable
{
public:
    MongoCloseAwaitable(IOScheduler* scheduler, AsyncTcpSocket&& socket) noexcept
        : m_scheduler(scheduler)
        , m_socket(std::move(socket))
    {
    }

    explicit MongoCloseAwaitable(std::shared_ptr<detail::MongoCloseWaiter> deferred_waiter) noexcept
        : m_deferred_waiter(std::move(deferred_waiter))
        , m_initiated(true)
        , m_deferred_wait(m_deferred_waiter != nullptr)
    {
        if (!m_deferred_wait) {
            m_result = std::unexpected(IOError(galay::kernel::kClosed, 0));
        }
    }

    MongoCloseAwaitable(const MongoCloseAwaitable&) = delete;
    MongoCloseAwaitable& operator=(const MongoCloseAwaitable&) = delete;

    MongoCloseAwaitable(MongoCloseAwaitable&& other) noexcept
        : m_scheduler(std::exchange(other.m_scheduler, nullptr))
        , m_socket(std::move(other.m_socket))
        , m_local_close(std::move(other.m_local_close))
        , m_deferred_waiter(std::move(other.m_deferred_waiter))
        , m_waiter_awaitable(std::move(other.m_waiter_awaitable))
        , m_result(std::move(other.m_result))
        , m_initiated(std::exchange(other.m_initiated, true))
        , m_deferred_wait(std::exchange(other.m_deferred_wait, false))
    {
    }

    MongoCloseAwaitable& operator=(MongoCloseAwaitable&& other) noexcept
    {
        if (this != &other) {
            if (!m_initiated) {
                detail::retire_mongo_socket_safely(m_scheduler, std::move(m_socket));
            }
            m_scheduler = std::exchange(other.m_scheduler, nullptr);
            m_socket = std::move(other.m_socket);
            m_local_close = std::move(other.m_local_close);
            m_deferred_waiter = std::move(other.m_deferred_waiter);
            m_waiter_awaitable = std::move(other.m_waiter_awaitable);
            m_result = std::move(other.m_result);
            m_initiated = std::exchange(other.m_initiated, true);
            m_deferred_wait = std::exchange(other.m_deferred_wait, false);
        }
        return *this;
    }

    ~MongoCloseAwaitable() noexcept
    {
        if (!m_initiated) {
            detail::retire_mongo_socket_safely(m_scheduler, std::move(m_socket));
        }
    }

    bool await_ready() noexcept
    {
        if (m_deferred_wait) {
            if (m_deferred_waiter == nullptr) {
                m_result = std::unexpected(IOError(galay::kernel::kClosed, 0));
                return true;
            }
            m_waiter_awaitable.emplace(m_deferred_waiter->wait());
            return m_waiter_awaitable->await_ready();
        }
        if (m_socket.get_controller() == nullptr || m_socket.handle() == GHandle::invalid()) {
            m_initiated = true;
            m_result = std::unexpected(IOError(galay::kernel::kClosed, 0));
            return true;
        }
        return false;
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) noexcept
    {
        m_initiated = true;
        if (m_deferred_wait) {
            return m_waiter_awaitable.has_value()
                ? m_waiter_awaitable->await_suspend(handle)
                : false;
        }
        m_local_close.emplace(m_socket.close());
        if (!m_local_close->await_suspend(handle)) {
            m_result = m_local_close->await_resume();
            m_local_close.reset();
            return false;
        }
        return true;
    }

    std::expected<void, IOError> await_resume() noexcept
    {
        if (m_deferred_wait && m_waiter_awaitable.has_value()) {
            auto waited = m_waiter_awaitable->await_resume();
            m_waiter_awaitable.reset();
            if (!waited.has_value()) {
                return std::unexpected(waited.error());
            }
            return std::move(*waited);
        }
        if (m_local_close.has_value()) {
            auto res = m_local_close->await_resume();
            m_local_close.reset();
            return res;
        }
        return std::move(m_result);
    }

private:
    IOScheduler* m_scheduler = nullptr;
    AsyncTcpSocket m_socket;
    std::optional<galay::kernel::CloseAwaitable> m_local_close;
    std::shared_ptr<detail::MongoCloseWaiter> m_deferred_waiter;
    std::optional<galay::kernel::AsyncWaiterAwaitable<std::expected<void, IOError>>> m_waiter_awaitable;
    std::expected<void, IOError> m_result{};
    bool m_initiated = false;
    bool m_deferred_wait = false;
};

/**
 * @brief 异步 MongoDB 客户端的建造者
 * @details 使用链式调用配置 I/O 调度器、超时、缓冲区等参数，最终通过 build() 构造 AsyncMongoClient
 */
class AsyncMongoClientBuilder
{
public:
    /**
     * @brief 设置 I/O 调度器
     * @param scheduler 调度器指针
     * @return 当前建造者的引用
     */
    AsyncMongoClientBuilder& scheduler(IOScheduler* scheduler)
    {
        m_scheduler = scheduler;
        return *this;
    }

    /**
     * @brief 设置完整的异步客户端配置
     * @param config 异步客户端配置
     * @return 当前建造者的引用
     */
    AsyncMongoClientBuilder& config(AsyncMongoConfig config)
    {
        m_config = std::move(config);
        return *this;
    }

    /**
     * @brief 设置发送超时
     * @param timeout 发送超时时间
     * @return 当前建造者的引用
     */
    AsyncMongoClientBuilder& send_timeout(std::chrono::milliseconds timeout)
    {
        m_config.send_timeout = timeout;
        return *this;
    }

    /**
     * @brief 设置接收超时
     * @param timeout 接收超时时间
     * @return 当前建造者的引用
     */
    AsyncMongoClientBuilder& recv_timeout(std::chrono::milliseconds timeout)
    {
        m_config.recv_timeout = timeout;
        return *this;
    }

    /**
     * @brief 设置接收环形缓冲区大小
     * @param size 缓冲区大小（字节）
     * @return 当前建造者的引用
     */
    AsyncMongoClientBuilder& buffer_size(size_t size)
    {
        m_config.buffer_size = size;
        return *this;
    }

    /**
     * @brief 设置 pipeline 模式下每条命令的预留编码字节数
     * @param reserve 每条命令预留字节数
     * @return 当前建造者的引用
     */
    AsyncMongoClientBuilder& pipeline_reserve_per_command(size_t reserve)
    {
        m_config.pipeline_reserve_per_command = reserve;
        return *this;
    }

    /**
     * @brief 构造 AsyncMongoClient 实例
     * @return 配置完成的异步客户端
     */
    AsyncMongoClient build() const;

    /**
     * @brief 仅构造配置对象，不创建客户端
     * @return 当前配置的副本
     */
    AsyncMongoConfig build_config() const
    {
        return m_config;
    }

private:
    IOScheduler* m_scheduler = nullptr;                                ///< I/O 调度器指针
    AsyncMongoConfig m_config = AsyncMongoConfig::no_timeout();         ///< 异步客户端配置
};

/**
 * @brief pipeline 批量命令中单条命令的响应
 * @details 包含对应的请求 ID、响应文档或错误信息
 */
struct MongoPipelineResponse
{
    MongoPipelineResponse() = default;
    MongoPipelineResponse(MongoPipelineResponse&&) noexcept = default;             ///< 移动构造，转移响应或错误状态
    /**
     * @brief 移动赋值，转移响应或错误状态
     * @return 当前对象引用
     */
    MongoPipelineResponse& operator=(MongoPipelineResponse&&) noexcept = default;

    std::optional<MongoReply> reply;                 ///< 响应文档（成功时有效）
    std::optional<MongoError> error;                 ///< 错误信息（失败时有效）
    int32_t request_id = 0;                          ///< 对应的请求 ID

    /**
     * @brief 判断该条命令是否成功
     * @return 操作成功时返回 true，否则返回 false
     */
    bool ok() const { return reply.has_value(); }

    /**
     * @brief 显式深拷贝 pipeline 单条响应
     * @return reply 递归 clone、error 保持值复制后的新响应
     */
    [[nodiscard]] MongoPipelineResponse clone() const
    {
        MongoPipelineResponse copy;
        copy.request_id = request_id;
        if (reply.has_value()) {
            copy.reply.emplace(reply->clone());
        }
        if (error.has_value()) {
            copy.error.emplace(*error);
        }
        return copy;
    }

private:
    MongoPipelineResponse(const MongoPipelineResponse&) = delete;
    MongoPipelineResponse& operator=(const MongoPipelineResponse&) = delete;
};

using MongoConnectAwaitable = Task<std::expected<bool, MongoError>>;                                    ///< 连接操作的协程返回类型
using MongoCommandAwaitable = Task<std::expected<MongoReply, MongoError>>;                              ///< 单命令操作的协程返回类型
using MongoVoidCommandAwaitable = Task<std::expected<void, MongoError>>;                                ///< 无返回值命令操作的协程返回类型
using MongoPipelineAwaitable = Task<std::expected<std::vector<MongoPipelineResponse>, MongoError>>;    ///< pipeline 批量命令的协程返回类型

/**
 * @brief 异步 find 查询选项
 */
struct MongoFindOptions
{
    MongoDocument projection;               ///< 字段投影文档（空表示返回全部字段）
    MongoDocument sort;                     ///< 排序文档（空表示默认顺序）
    std::optional<int64_t> limit;           ///< 最大返回文档数
    std::optional<int64_t> skip;            ///< 跳过文档数
    std::optional<int32_t> batch_size;      ///< 单批次返回文档数
};

/**
 * @brief 异步 MongoDB 客户端
 * @details 基于 C++20 协程和 galay-kernel I/O 调度器的非阻塞 MongoDB 客户端。
 * 支持：
 * - 异步连接（含 SCRAM-SHA-256 认证）
 * - 单命令执行
 * - pipeline 批量命令执行
 *
 * @note 不可拷贝，仅支持移动语义
 * @note 所有异步操作需在协程中通过 co_await 调用
 */
class AsyncMongoClient
{
public:
    /**
     * @brief 构造异步 MongoDB 客户端
     * @param scheduler I/O 调度器指针
     * @param config 异步客户端配置
     */
    AsyncMongoClient(IOScheduler* scheduler,
                     AsyncMongoConfig config = AsyncMongoConfig::no_timeout());

    /**
     * @brief 移动构造函数
     * @param other 源对象
     */
    AsyncMongoClient(AsyncMongoClient&& other) noexcept;
    /**
     * @brief 移动赋值运算符
     * @param other 源对象
     * @return 当前对象引用
     */
    AsyncMongoClient& operator=(AsyncMongoClient&& other) noexcept;

    AsyncMongoClient(const AsyncMongoClient&) = delete;              ///< 禁用拷贝构造
    /**
     * @brief 禁用拷贝赋值
     * @return 该操作已禁用，不可调用
     */
    AsyncMongoClient& operator=(const AsyncMongoClient&) = delete;

    ~AsyncMongoClient() noexcept;                                    ///< 析构函数（跨线程安全投递关闭）

    /**
     * @brief 使用完整配置连接到 MongoDB（含认证）
     * @param config MongoDB 连接配置；当前多 seed/replica set 拓扑会显式返回不支持错误
     * @return 连接成功返回 true，失败返回 MongoError；不静默忽略尚未支持的拓扑配置
     */
    MongoConnectAwaitable connect(MongoConfig config);

    /**
     * @brief 使用地址和端口快速连接（无认证）
     * @param host 服务器地址
     * @param port 服务器端口
     * @param database 默认数据库
     * @return 连接成功返回 true，失败返回 MongoError
     */
    MongoConnectAwaitable connect(std::string_view host,
                                  uint16_t port,
                                  std::string_view database = "admin");

    /**
     * @brief 执行任意 MongoDB 命令
     * @param database 目标数据库
     * @param command 命令文档
     * @return 响应文档或错误
     */
    MongoCommandAwaitable command(std::string database, MongoDocument command);

    /**
     * @brief 发送带 moreToCome 标志的单向异步命令（无服务端响应）
     * @param database 目标数据库
     * @param command 命令文档
     * @return 成功返回 void，失败返回 MongoError
     */
    MongoVoidCommandAwaitable send_more_to_come(std::string database, MongoDocument command);

    /**
     * @brief 读取服务端流式后续响应（用于处理前序响应带 moreToCome 的场景）
     * @param check_ok 是否校验响应 ok 字段
     * @return 响应文档或错误
     */
    MongoCommandAwaitable recv_reply(bool check_ok = true);

    /**
     * @brief 发送 ping 命令检测连接是否存活
     * @param database 目标数据库，默认 "admin"
     * @return 响应文档或错误
     */
    MongoCommandAwaitable ping(std::string database = "admin");

    /**
     * @brief 异步查询单条文档（limit=1）
     * @param database 目标数据库
     * @param collection 集合名
     * @param filter 查询过滤条件
     * @param projection 可选字段投影
     * @return 响应文档或错误
     */
    MongoCommandAwaitable find_one(std::string database,
                                   std::string collection,
                                   MongoDocument filter = {},
                                   MongoDocument projection = {});

    /**
     * @brief 异步查询多条文档
     * @param database 目标数据库
     * @param collection 集合名
     * @param filter 查询过滤条件
     * @param options 投影、排序、分页与批大小选项
     * @return 响应文档或错误
     */
    MongoCommandAwaitable find(std::string database,
                               std::string collection,
                               MongoDocument filter = {},
                               MongoFindOptions options = {});

    /**
     * @brief 异步插入单条文档
     * @param database 目标数据库
     * @param collection 集合名
     * @param document 待插入文档
     * @return 响应文档或错误
     */
    MongoCommandAwaitable insert_one(std::string database,
                                     std::string collection,
                                     MongoDocument document);

    /**
     * @brief 异步批量插入多条文档
     * @param database 目标数据库
     * @param collection 集合名
     * @param documents 待插入文档集合（不能为空）
     * @param ordered 是否按顺序执行，默认 true
     * @return 响应文档或错误
     */
    MongoCommandAwaitable insert_many(std::string database,
                                      std::string collection,
                                      std::vector<MongoDocument> documents,
                                      bool ordered = true);

    /**
     * @brief 异步更新单条文档
     * @param database 目标数据库
     * @param collection 集合名
     * @param filter 匹配条件
     * @param update 更新操作符文档（如 $set）
     * @param upsert 未命中时是否插入，默认 false
     * @return 响应文档或错误
     */
    MongoCommandAwaitable update_one(std::string database,
                                     std::string collection,
                                     MongoDocument filter,
                                     MongoDocument update,
                                     bool upsert = false);

    /**
     * @brief 异步更新多条文档
     * @param database 目标数据库
     * @param collection 集合名
     * @param filter 匹配条件
     * @param update 更新操作符文档（如 $set）
     * @param upsert 未命中时是否插入，默认 false
     * @return 响应文档或错误
     */
    MongoCommandAwaitable update_many(std::string database,
                                      std::string collection,
                                      MongoDocument filter,
                                      MongoDocument update,
                                      bool upsert = false);

    /**
     * @brief 异步删除单条文档
     * @param database 目标数据库
     * @param collection 集合名
     * @param filter 匹配条件
     * @return 响应文档或错误
     */
    MongoCommandAwaitable delete_one(std::string database,
                                     std::string collection,
                                     MongoDocument filter);

    /**
     * @brief 异步删除多条匹配文档
     * @param database 目标数据库
     * @param collection 集合名
     * @param filter 匹配条件
     * @return 响应文档或错误
     */
    MongoCommandAwaitable delete_many(std::string database,
                                      std::string collection,
                                      MongoDocument filter);

    /**
     * @brief 异步从服务端游标拉取下一批文档（getMore）
     * @param database 目标数据库
     * @param collection 集合名
     * @param cursor_id 服务端返回的非零游标 ID
     * @param batch_size 可选单批次最大文档数
     * @return 响应文档或错误
     */
    MongoCommandAwaitable get_more(std::string database,
                                   std::string collection,
                                   int64_t cursor_id,
                                   std::optional<int32_t> batch_size = std::nullopt);

    /**
     * @brief 异步关闭服务端游标（killCursors）
     * @param database 目标数据库
     * @param collection 集合名
     * @param cursor_ids 待关闭的游标 ID 列表（不能为空）
     * @return 响应文档或错误
     */
    MongoCommandAwaitable kill_cursors(std::string database,
                                       std::string collection,
                                       std::vector<int64_t> cursor_ids);

    /**
     * @brief 批量执行多条命令（pipeline 模式）
     * @param database 目标数据库
     * @param commands 命令文档数组
     * @return 所有命令的响应列表或错误
     */
    MongoPipelineAwaitable pipeline(std::string database,
                                    std::span<const MongoDocument> commands);

    /**
     * @brief 在所属 IO 调度器上异步关闭连接
     * @return 关闭操作的 awaitable 对象
     */
    MongoCloseAwaitable close() noexcept;

    /**
     * @brief 在所属 IO 调度器非协程上下文安全退役底层连接
     */
    void close_detached() noexcept;

    /**
     * @brief 获取绑定的 IO 调度器指针
     * @return IOScheduler* 指针
     */
    [[nodiscard]] IOScheduler* scheduler() const noexcept
    {
        return m_session != nullptr ? m_session->scheduler : m_scheduler;
    }

    /**
     * @brief 判断连接是否已关闭
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_closed() const noexcept
    {
        return m_session == nullptr || m_session->is_closed;
    }

    /**
     * @brief 获取底层 TCP socket 的可变引用
     * @return AsyncTcpSocket& 引用
     */
    AsyncTcpSocket& socket();
    /**
     * @brief 获取接收环形缓冲区
     * @return detail::MongoRingBuffer& 引用
     */
    detail::MongoRingBuffer& ring_buffer();
    /**
     * @brief 获取接收环形缓冲区
     * @return const detail::MongoRingBuffer& 引用
     */
    const detail::MongoRingBuffer& ring_buffer() const;

    /**
     * @brief 分配下一个请求 ID（单调度器使用）
     * @return 递增的请求 ID
     */
    int32_t next_request_id();

private:
    friend struct AsyncMongoClientInternals;

    std::shared_ptr<detail::MongoAsyncSession>& ensure_session() const;
    int32_t reserve_request_id_block(size_t count);

    IOScheduler* m_scheduler = nullptr;                                ///< 绑定的 I/O 调度器
    AsyncMongoConfig m_config = AsyncMongoConfig::no_timeout();         ///< 异步客户端配置
    mutable std::shared_ptr<detail::MongoAsyncSession> m_session;      ///< 单调度器连接会话状态
};

inline AsyncMongoClient AsyncMongoClientBuilder::build() const
{
    return AsyncMongoClient(m_scheduler, m_config);
}

} // namespace galay::mongo

#endif // GALAY_MONGO_ASYNC_CLIENT_H
