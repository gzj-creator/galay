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

#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/common/error.h"
#include "../../galay-kernel/common/host.hpp"
#include "../../galay-kernel/core/io_scheduler.hpp"
#include "../../galay-kernel/core/task.h"
#include "../../galay-utils/buffer/ring_buffer.hpp"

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

    ~AsyncMongoClient() = default;                                   ///< 析构函数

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
     * @brief 异步关闭连接
     * @return 关闭操作的 awaitable 对象
     */
    auto close()
    {
        m_is_closed = true;
        m_ring_buffer.clear();
        m_decode_scratch.clear();
        return m_socket.close();
    }

    /**
     * @brief 判断连接是否已关闭
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_closed() const { return m_is_closed; }

    /**
     * @brief 获取底层 TCP socket 的可变引用
     * @return AsyncTcpSocket& 引用
     */
    AsyncTcpSocket& socket() { return m_socket; }
    /**
     * @brief 获取接收环形缓冲区
     * @return galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& 引用
     */
    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& ring_buffer() { return m_ring_buffer; }
    /**
     * @brief 获取接收环形缓冲区
     * @return const galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& 引用
     */
    const galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& ring_buffer() const { return m_ring_buffer; }

    /**
     * @brief 分配下一个请求 ID（线程不安全）
     * @return 递增的请求 ID
     */
    int32_t next_request_id();
private:
    friend struct AsyncMongoClientInternals;

    /**
     * @brief 预留一批连续的请求 ID
     * @param count 需要预留的数量
     * @return 起始请求 ID
     */
    int32_t reserve_request_id_block(size_t count);

    AsyncMongoConfig m_config = AsyncMongoConfig::no_timeout();       ///< 异步客户端配置
    AsyncTcpSocket m_socket;                                              ///< 底层 TCP socket
    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> m_ring_buffer;                        ///< 接收环形缓冲区
    std::string m_decode_scratch;                                    ///< 解码用的临时缓冲区
    std::string m_ping_template_db;                                  ///< ping 命令模板数据库名
    std::string m_ping_encoded_template;                             ///< 预编码的 ping 命令模板
    size_t m_pipeline_reserve_per_command = 96;                      ///< pipeline 每条命令预留编码字节数
    int32_t m_next_request_id = 1;                                   ///< 下一个可分配的请求 ID
    galay::kernel::IPType m_socket_ip_type = galay::kernel::IPType::IPV4; ///< 当前 socket 地址族
    bool m_socket_used = false;                                      ///< 当前 socket 是否已使用过
    bool m_is_closed = true;                                         ///< 连接是否已关闭
};

inline AsyncMongoClient AsyncMongoClientBuilder::build() const
{
    return AsyncMongoClient(m_scheduler, m_config);
}

} // namespace galay::mongo

#endif // GALAY_MONGO_ASYNC_CLIENT_H
