/**
 * @file mysql_client.h
 * @brief 同步MySQL客户端
 * @author galay-mysql
 * @version 1.0.0
 *
 * @details 基于readv/writev和环形缓冲区的同步MySQL客户端实现，
 *          提供连接、查询、预处理语句、事务、批量操作等功能。
 */

#ifndef GALAY_MYSQL_SYNC_CLIENT_H
#define GALAY_MYSQL_SYNC_CLIENT_H

#include "../base/mysql_config.h"
#include "../base/mysql_error.h"
#include "../base/mysql_value.h"
#include "../protoc/builder.h"
#include "../protoc/mysql_auth.h"
#include "../protoc/mysql_protocol.h"

#include "../../galay-utils/buffer/ring_buffer.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/uio.h>
#include <utility>
#include <vector>

namespace galay::mysql
{

using MysqlResult = std::expected<MysqlResultSet, MysqlError>;                             ///< 查询结果类型
using MysqlVoidResult = std::expected<void, MysqlError>;                                   ///< 无返回值操作结果类型
using MysqlBatchResult = std::expected<std::vector<MysqlResultSet>, MysqlError>;            ///< 批量操作结果类型

/**
 * @brief 同步MySQL客户端（readv/writev + ring buffer）
 * @details 提供同步阻塞方式的MySQL客户端操作，适用于非异步场景。
 *          内部使用环形缓冲区和分散/聚集IO优化网络读写性能。
 */
class MysqlClient
{
public:
    MysqlClient();    ///< 构造同步MySQL客户端
    ~MysqlClient();   ///< 析构并关闭连接

    MysqlClient(const MysqlClient&) = delete;              ///< 禁止拷贝构造
    /**
     * @brief 禁止拷贝赋值
     * @return 该操作已禁用，不可调用
     */
    MysqlClient& operator=(const MysqlClient&) = delete;
    /**
     * @brief 移动构造
     * @param other 源对象
     */
    MysqlClient(MysqlClient&& other) noexcept;
    /**
     * @brief 移动赋值
     * @param other 源对象
     * @return 当前对象引用
     */
    MysqlClient& operator=(MysqlClient&& other) noexcept;

    // ======================== 连接 ========================

    /**
     * @brief 连接到MySQL服务器
     * @param config MySQL连接配置
     * @return 成功或错误
     */
    MysqlVoidResult connect(const MysqlConfig& config);

    /**
     * @brief 连接到MySQL服务器（参数形式）
     * @param host 服务器地址
     * @param port 服务器端口
     * @param user 用户名
     * @param password 密码
     * @param database 默认数据库
     * @return 成功或错误
     */
    MysqlVoidResult connect(const std::string& host, uint16_t port,
                            const std::string& user, const std::string& password,
                            const std::string& database = "");

    // ======================== 查询 ========================

    /**
     * @brief 执行SQL查询
     * @param sql SQL语句
     * @return 查询结果集或错误
     */
    MysqlResult query(const std::string& sql);

    /**
     * @brief 批量执行编码后的命令
     * @param commands 编码后的命令视图数组
     * @return 批量结果集或错误
     */
    MysqlBatchResult batch(std::span<const protocol::MysqlCommandView> commands);

    /**
     * @brief Pipeline执行多条SQL语句
     * @param sqls SQL语句数组
     * @return 批量结果集或错误
     */
    MysqlBatchResult pipeline(std::span<const std::string_view> sqls);

    // ======================== 预处理语句 ========================

    /**
     * @brief 预处理语句结果
     */
    struct PrepareResult {
        uint32_t statement_id;  ///< 语句ID
        uint16_t num_columns;   ///< 列数
        uint16_t num_params;    ///< 参数数量
    };

    /**
     * @brief 准备预处理语句
     * @param sql 预处理SQL语句
     * @return 预处理结果或错误
     */
    std::expected<PrepareResult, MysqlError> prepare(const std::string& sql);

    /**
     * @brief 执行预处理语句
     * @param stmt_id 语句ID（由prepare返回）
     * @param params 参数值列表
     * @param param_types 参数类型列表
     * @return 查询结果集或错误
     */
    MysqlResult stmt_execute(uint32_t stmt_id,
                            const std::vector<std::optional<std::string>>& params,
                            const std::vector<uint8_t>& param_types = {});

    /**
     * @brief 关闭预处理语句
     * @param stmt_id 语句ID
     * @return 成功或错误
     */
    MysqlVoidResult stmt_close(uint32_t stmt_id);

    // ======================== 事务 ========================

    /**
     * @brief 开启事务
     * @return MysqlVoidResult 操作结果
     */
    MysqlVoidResult begin_transaction();
    /**
     * @brief 提交事务
     * @return MysqlVoidResult 操作结果
     */
    MysqlVoidResult commit();
    /**
     * @brief 回滚事务
     * @return MysqlVoidResult 操作结果
     */
    MysqlVoidResult rollback();

    // ======================== 工具 ========================

    /**
     * @brief 发送协议级心跳检测（COM_PING）
     * @return MysqlVoidResult 操作结果
     */
    MysqlVoidResult ping();
    /**
     * @brief 重置连接会话状态（COM_RESET_CONNECTION）
     * @return MysqlVoidResult 操作结果
     */
    MysqlVoidResult reset_connection();
    /**
     * @brief 切换数据库
     * @param database 数据库名称
     * @return MysqlVoidResult 操作结果
     */
    MysqlVoidResult use_database(const std::string& database);

    // ======================== 连接管理 ========================

    /**
     * @brief 关闭连接
     * @return 无返回值
     */
    void close();
    /**
     * @brief 检查是否已连接
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_connected() const { return m_connected; }

private:
    using Packet = std::pair<uint8_t, std::string>; ///< 包类型：序列号 + payload

    static constexpr size_t kRecvBufferCapacity = 256 * 1024; ///< 接收缓冲区容量（256KB）

    /**
     * @brief 创建TCP连接
     * @param host 目标主机地址
     * @param port 端口号
     * @param timeout_ms 超时时间，单位为毫秒
     * @param tcp_no_delay 是否启用 TCP_NODELAY
     * @return MysqlVoidResult 操作结果
     */
    MysqlVoidResult connect_socket(const std::string& host, uint16_t port,
                                  uint32_t timeout_ms,
                                  bool tcp_no_delay = true);
    /**
     * @brief 关闭套接字
     * @return 无返回值
     */
    void close_socket() noexcept;

    /**
     * @brief 发送全部数据
     * @param data 输入数据
     * @return MysqlVoidResult 操作结果
     */
    MysqlVoidResult send_all(std::string_view data);
    /**
     * @brief 通过iovec发送全部数据
     * @param iovecs 分散缓冲区数组
     * @return MysqlVoidResult 操作结果
     */
    MysqlVoidResult send_allv(std::span<const struct iovec> iovecs);

    /**
     * @brief 从套接字读取数据到环形缓冲区
     * @return MysqlVoidResult 操作结果
     */
    MysqlVoidResult recv_into_ring_buffer();
    /**
     * @brief 尝试从环形缓冲区提取包
     * @return 成功时返回 std::optional<Packet>，失败时返回 MysqlError 错误
     */
    std::expected<std::optional<Packet>, MysqlError> try_extract_packet();
    /**
     * @brief 接收一个完整的MySQL包
     * @return 成功时返回 Packet，失败时返回 MysqlError 错误
     */
    std::expected<Packet, MysqlError> recv_packet();

    /**
     * @brief 接收完整结果集
     * @return MysqlResult 操作结果
     */
    MysqlResult receive_result_set(bool binary_protocol = false);
    /**
     * @brief 执行简单SQL语句
     * @param sql SQL 语句
     * @return MysqlVoidResult 操作结果
     */
    MysqlVoidResult run_simple_statement(const std::string& sql);

    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> m_recv_ring_buffer; ///< 接收环形缓冲区
    std::string m_parse_scratch;                 ///< 解析临时缓冲区

    uint32_t m_server_capabilities = 0;          ///< 服务器能力标志
    int m_socket_fd;                             ///< 套接字文件描述符
    protocol::MysqlParser m_parser;              ///< 协议解析器
    protocol::MysqlEncoder m_encoder;            ///< 协议编码器
    bool m_connected;                            ///< 是否已连接
};

} // namespace galay::mysql

#endif // GALAY_MYSQL_SYNC_CLIENT_H
