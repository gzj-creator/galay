/**
 * @file etcd_types.h
 * @brief etcd 操作类型、Pipeline 结构和 Watch 事件类型定义
 * @author galay-etcd
 * @version 1.0.0
 *
 * @details 定义 etcd 客户端使用的核心类型，包括：
 *          - Pipeline 操作类型(PipelineOpType)与操作描述(PipelineOp)
 *          - Pipeline 单条操作结果(PipelineItemResult)
 *          - Watch 事件类型(EtcdWatchEventType)、事件(EtcdWatchEvent)和响应(EtcdWatchResponse)
 *          - 各类操作的返回值类型别名(EtcdBoolResult、EtcdGetResult 等)
 */

#ifndef GALAY_ETCD_TYPES_H
#define GALAY_ETCD_TYPES_H

#include "etcd_error.h"
#include "etcd_value.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace galay::etcd
{

/**
 * @brief Pipeline 操作类型枚举
 * @details 描述 Pipeline 事务中单个操作的类型
 */
enum class PipelineOpType
{
    Put,    ///< 写入键值对
    Get,    ///< 读取键值对
    Delete, ///< 删除键值对
};

/**
 * @brief Pipeline 操作描述
 * @details 描述 Pipeline 事务中的一个原子操作，
 *          包括操作类型、目标键值、是否前缀匹配以及可选的租约 ID。
 */
struct PipelineOp
{
    PipelineOp() = default;
    PipelineOp(PipelineOp&&) noexcept = default;
    PipelineOp& operator=(PipelineOp&&) noexcept = default;

    /**
     * @brief 显式复制 Pipeline 操作描述
     * @return 当前操作的独立副本
     */
    [[nodiscard]] PipelineOp clone() const
    {
        return PipelineOp(*this);
    }

    std::string key;                             ///< 目标键
    std::string value;                           ///< 写入的值（仅 Put 操作使用）
    std::optional<int64_t> limit = std::nullopt; ///< 返回数量限制（Get 操作使用）
    std::optional<int64_t> lease_id = std::nullopt; ///< 租约 ID（Put 操作使用）
    PipelineOpType type = PipelineOpType::Put;  ///< 操作类型
    bool prefix = false;                         ///< 是否为前缀匹配（Get/Delete 操作使用）

    /**
     * @brief 创建一个 Put 操作
     * @param key 键名
     * @param value 值
     * @param lease_id 可选的租约 ID
     * @return Put 类型的 PipelineOp
     */
    static PipelineOp put(std::string key,
                          std::string value,
                          std::optional<int64_t> lease_id = std::nullopt)
    {
        PipelineOp op;
        op.type = PipelineOpType::Put;
        op.key = std::move(key);
        op.value = std::move(value);
        op.lease_id = lease_id;
        return op;
    }

    /**
     * @brief 创建一个 Get 操作
     * @param key 键名
     * @param prefix 是否为前缀查询
     * @param limit 返回数量限制
     * @return Get 类型的 PipelineOp
     */
    static PipelineOp get(std::string key,
                          bool prefix = false,
                          std::optional<int64_t> limit = std::nullopt)
    {
        PipelineOp op;
        op.type = PipelineOpType::Get;
        op.key = std::move(key);
        op.prefix = prefix;
        op.limit = limit;
        return op;
    }

    /**
     * @brief 创建一个 Delete 操作
     * @param key 键名
     * @param prefix 是否为前缀删除
     * @return Delete 类型的 PipelineOp
     */
    static PipelineOp del(std::string key, bool prefix = false)
    {
        PipelineOp op;
        op.type = PipelineOpType::Delete;
        op.key = std::move(key);
        op.prefix = prefix;
        return op;
    }

private:
    PipelineOp(const PipelineOp&) = default;
    PipelineOp& operator=(const PipelineOp&) = default;
};

/**
 * @brief Pipeline 单条操作的结果
 * @details 描述 Pipeline 事务中一个操作的执行结果，
 *          根据操作类型(Put/Get/Delete)包含不同的结果数据。
 */
struct PipelineItemResult
{
    std::vector<EtcdKeyValue> kvs;             ///< 查询到的键值对列表（Get 操作）
    int64_t deleted_count = 0;                 ///< 删除的键数量（Delete 操作）
    PipelineOpType type = PipelineOpType::Put; ///< 对应的操作类型
    bool ok = false;                           ///< 操作是否成功
};

/**
 * @brief Watch 事件类型枚举
 * @details 描述 Watch 回调中事件的变更类型
 */
enum class EtcdWatchEventType
{
    Put,    ///< 键被写入或更新
    Delete, ///< 键被删除
    Unknown,///< 未知事件类型
};

/**
 * @brief 单条 watch 事件
 * @note `prev_kv` 只有服务端返回时才有值。
 */
struct EtcdWatchEvent
{
    EtcdKeyValue kv;                                       ///< 事件对应的键值对
    std::optional<EtcdKeyValue> prev_kv = std::nullopt;    ///< 变更前的键值对（可选）
    EtcdWatchEventType type = EtcdWatchEventType::Unknown; ///< 事件类型
};

/**
 * @brief 一次 watch 回调批次的结果
 * @note etcd 可能先返回 `created=true` 且 `events` 为空的创建确认，再返回实际事件批次。
 */
struct EtcdWatchResponse
{
    std::vector<EtcdWatchEvent> events;     ///< 事件列表
    std::string cancel_reason;              ///< 取消或流式错误原因
    std::optional<EtcdError> error = std::nullopt; ///< 流式错误详情（如中段 error envelope）
    int64_t watch_id = 0;                   ///< Watch ID
    int64_t header_revision = 0;            ///< 响应头携带的集群修订版本号
    int64_t compact_revision = 0;           ///< 压缩修订版本号
    bool created = false;                   ///< 是否为创建确认
    bool canceled = false;                  ///< 是否已被取消
};

/**
 * @brief Watch 创建与断点续订选项
 */
struct EtcdWatchOptions
{
    bool prefix = false;                                         ///< 是否按前缀监听（自动计算 range_end）
    std::optional<int64_t> start_revision = std::nullopt;        ///< 起始修订版本号（>0 生效）
    bool prev_kv = false;                                        ///< 是否请求返回变更前的 prev_kv
    bool progress_notify = false;                                ///< 是否启用进度通知
    bool auto_reconnect = false;                                 ///< 断连后是否按已收到的最新 revision+1 自动重连
    std::chrono::milliseconds reconnect_backoff{200};            ///< 自动重连退避间隔
};

/**
 * @brief etcd 客户端统计快照
 * @details 当前单端点 client 先暴露稳定的零值快照结构，
 *          后续生产 wrapper 会在相同公开类型上补充真实计数。
 */
struct EtcdClientStats
{
    uint64_t requests = 0;                   ///< 总请求数
    uint64_t request_failures = 0;           ///< 请求失败数
    uint64_t retries = 0;                    ///< 重试次数
    uint64_t endpoint_switches = 0;          ///< 端点切换次数
    uint64_t auth_refreshes = 0;             ///< 鉴权刷新次数
    uint64_t watch_reconnects = 0;           ///< watch 重连次数
    uint64_t watch_compactions = 0;          ///< watch compaction 次数
    uint64_t lease_keepalive_successes = 0;  ///< lease keepalive 成功次数
    uint64_t lease_keepalive_failures = 0;   ///< lease keepalive 失败次数
};

/**
 * @brief etcd 端点健康状态
 */
enum class EtcdEndpointHealthState
{
    Unknown,   ///< 尚未有请求结果
    Healthy,   ///< 最近一次请求成功
    Unhealthy, ///< 最近一次网络级失败，当前被抑制
};

/**
 * @brief 单个 etcd 端点的健康快照
 */
struct EtcdEndpointHealthSnapshot
{
    std::string endpoint;                                                ///< 端点地址
    std::optional<EtcdError> last_error = std::nullopt;                  ///< 最近一次错误
    std::optional<std::chrono::system_clock::time_point> last_failure_time = std::nullopt; ///< 最近失败时间
    std::optional<std::chrono::system_clock::time_point> last_success_time = std::nullopt; ///< 最近成功时间
    std::optional<std::chrono::system_clock::time_point> last_probe_time = std::nullopt; ///< 最近主动探测时间
    size_t consecutive_failures = 0;                                     ///< 连续失败次数
    EtcdEndpointHealthState state = EtcdEndpointHealthState::Unknown;    ///< 当前健康状态
};

using EtcdVoidResult = std::expected<void, EtcdError>;                              ///< 无返回值操作结果
using EtcdBoolResult = std::expected<bool, EtcdError>;                              ///< 布尔操作结果
using EtcdGetResult = std::expected<std::vector<EtcdKeyValue>, EtcdError>;          ///< Get 操作结果
using EtcdDeleteResult = std::expected<int64_t, EtcdError>;                         ///< Delete 操作结果（返回删除数量）
using EtcdLeaseGrantResult = std::expected<int64_t, EtcdError>;                     ///< 租约操作结果（返回租约 ID）
using EtcdPipelineResult = std::expected<std::vector<PipelineItemResult>, EtcdError>; ///< Pipeline 操作结果

} // namespace galay::etcd

#endif // GALAY_ETCD_TYPES_H
