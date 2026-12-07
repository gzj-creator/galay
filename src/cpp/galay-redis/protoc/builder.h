/**
 * @file builder.h
 * @brief Redis 命令构建器（直接单缓冲编码，零双份拷贝）
 * @author galay-redis
 * @version 1.0.0
 */

#ifndef GALAY_REDIS_BUILDER_H
#define GALAY_REDIS_BUILDER_H

#include "redis_protocol.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace galay::redis
{
    /**
     * @brief Redis 命令视图结构
     */
    struct RedisCommandView
    {
        std::string_view command;                  ///< 命令名
        std::span<const std::string_view> args;    ///< 参数列表
        std::string_view encoded;                  ///< 预编码的 RESP 命令字节
    };

    /**
     * @brief Redis 已编码命令结构
     */
    struct RedisEncodedCommand
    {
        RedisEncodedCommand() = default;
        RedisEncodedCommand(std::string encoded_data, size_t replies = 1)
            : encoded(std::move(encoded_data))
            , expected_replies(replies)
        {
        }

    private:
        RedisEncodedCommand(const RedisEncodedCommand&) = delete;
        RedisEncodedCommand& operator=(const RedisEncodedCommand&) = delete;

    public:
        RedisEncodedCommand(RedisEncodedCommand&&) noexcept = default;
        RedisEncodedCommand& operator=(RedisEncodedCommand&&) noexcept = default;

        [[nodiscard]] RedisEncodedCommand clone() const
        {
            return RedisEncodedCommand(encoded, expected_replies);
        }

        std::string encoded;         ///< 已编码的 RESP 命令字符串
        size_t expected_replies = 1; ///< 期望的回复数量
    };

    /**
     * @brief Redis 命令构建器
     * @details 直接将命令与参数 RESP 编码进单一 m_encoded 缓冲区，
     *          切片偏移直接指向 m_encoded 内部有效载荷，彻底消除 m_storage 二次拷贝。
     */
    class RedisCommandBuilder
    {
    public:
        RedisCommandBuilder() = default;

    private:
        RedisCommandBuilder(const RedisCommandBuilder&) = delete;
        RedisCommandBuilder& operator=(const RedisCommandBuilder&) = delete;

    public:
        RedisCommandBuilder(RedisCommandBuilder&& other) noexcept;
        RedisCommandBuilder& operator=(RedisCommandBuilder&& other) noexcept;

        [[nodiscard]] RedisCommandBuilder clone() const;
        void clear() noexcept;
        void reserve(size_t command_count, size_t arg_count, size_t storage_bytes);

        RedisCommandBuilder& append(std::string_view cmd);
        RedisCommandBuilder& append(std::string_view cmd,
                                    std::span<const std::string_view> args);
        RedisCommandBuilder& append(std::string_view cmd,
                                    std::initializer_list<std::string_view> args);

        template <size_t N>
        RedisCommandBuilder& append(std::string_view cmd,
                                    const std::array<std::string_view, N>& args);

        [[nodiscard]] std::span<const RedisCommandView> commands() const;
        [[nodiscard]] size_t size() const noexcept;
        [[nodiscard]] const std::string& encoded() const noexcept;
        [[nodiscard]] bool empty() const noexcept;

        [[nodiscard]] RedisEncodedCommand build() const;
        [[nodiscard]] RedisEncodedCommand release();

        [[nodiscard]] RedisEncodedCommand command(std::string_view cmd,
                                                  size_t expected_replies = 1) const;
        [[nodiscard]] RedisEncodedCommand command(std::string_view cmd,
                                                  std::span<const std::string_view> args,
                                                  size_t expected_replies = 1) const;
        [[nodiscard]] RedisEncodedCommand command(std::string_view cmd,
                                                  std::initializer_list<std::string_view> args,
                                                  size_t expected_replies = 1) const;
        template <size_t N>
        [[nodiscard]] RedisEncodedCommand command(
            std::string_view cmd,
            const std::array<std::string_view, N>& args,
            size_t expected_replies = 1) const;
        [[nodiscard]] RedisEncodedCommand command(std::string_view cmd,
                                                  const std::vector<std::string>& args,
                                                  size_t expected_replies = 1) const;

        // ======================== 连接命令 ========================
        [[nodiscard]] RedisEncodedCommand auth(const std::string& password) const;
        [[nodiscard]] RedisEncodedCommand auth(const std::string& username,
                                               const std::string& password) const;
        [[nodiscard]] RedisEncodedCommand select(int32_t db_index) const;
        [[nodiscard]] RedisEncodedCommand ping() const;
        [[nodiscard]] RedisEncodedCommand echo(const std::string& message) const;

        // ======================== 发布订阅 ========================
        [[nodiscard]] RedisEncodedCommand publish(const std::string& channel,
                                                  const std::string& message) const;
        [[nodiscard]] RedisEncodedCommand subscribe(const std::string& channel) const;
        [[nodiscard]] RedisEncodedCommand subscribe(const std::vector<std::string>& channels) const;
        [[nodiscard]] RedisEncodedCommand unsubscribe() const;
        [[nodiscard]] RedisEncodedCommand unsubscribe(const std::string& channel) const;
        [[nodiscard]] RedisEncodedCommand unsubscribe(const std::vector<std::string>& channels) const;
        [[nodiscard]] RedisEncodedCommand psubscribe(const std::string& pattern) const;
        [[nodiscard]] RedisEncodedCommand psubscribe(const std::vector<std::string>& patterns) const;
        [[nodiscard]] RedisEncodedCommand punsubscribe() const;
        [[nodiscard]] RedisEncodedCommand punsubscribe(const std::string& pattern) const;
        [[nodiscard]] RedisEncodedCommand punsubscribe(const std::vector<std::string>& patterns) const;

        // ======================== 集群/主从命令 ========================
        [[nodiscard]] RedisEncodedCommand role() const;
        [[nodiscard]] RedisEncodedCommand replicaof(const std::string& host, int32_t port) const;
        [[nodiscard]] RedisEncodedCommand readonly() const;
        [[nodiscard]] RedisEncodedCommand readwrite() const;
        [[nodiscard]] RedisEncodedCommand cluster_info() const;
        [[nodiscard]] RedisEncodedCommand cluster_nodes() const;
        [[nodiscard]] RedisEncodedCommand cluster_slots() const;

        // ======================== String 操作 ========================
        [[nodiscard]] RedisEncodedCommand get(const std::string& key) const;
        [[nodiscard]] RedisEncodedCommand set(const std::string& key,
                                              const std::string& value) const;
        [[nodiscard]] RedisEncodedCommand setex(const std::string& key,
                                                int64_t seconds,
                                                const std::string& value) const;
        [[nodiscard]] RedisEncodedCommand del(const std::string& key) const;
        [[nodiscard]] RedisEncodedCommand exists(const std::string& key) const;
        [[nodiscard]] RedisEncodedCommand incr(const std::string& key) const;
        [[nodiscard]] RedisEncodedCommand decr(const std::string& key) const;

        // ======================== Hash 操作 ========================
        [[nodiscard]] RedisEncodedCommand hget(const std::string& key,
                                               const std::string& field) const;
        [[nodiscard]] RedisEncodedCommand hset(const std::string& key,
                                               const std::string& field,
                                               const std::string& value) const;
        [[nodiscard]] RedisEncodedCommand hdel(const std::string& key,
                                               const std::string& field) const;
        [[nodiscard]] RedisEncodedCommand hget_all(const std::string& key) const;

        // ======================== List 操作 ========================
        [[nodiscard]] RedisEncodedCommand lpush(const std::string& key,
                                                const std::string& value) const;
        [[nodiscard]] RedisEncodedCommand rpush(const std::string& key,
                                                const std::string& value) const;
        [[nodiscard]] RedisEncodedCommand lpop(const std::string& key) const;
        [[nodiscard]] RedisEncodedCommand rpop(const std::string& key) const;
        [[nodiscard]] RedisEncodedCommand llen(const std::string& key) const;
        [[nodiscard]] RedisEncodedCommand lrange(const std::string& key,
                                                 int64_t start,
                                                 int64_t stop) const;

        // ======================== Set 操作 ========================
        [[nodiscard]] RedisEncodedCommand sadd(const std::string& key,
                                               const std::string& member) const;
        [[nodiscard]] RedisEncodedCommand srem(const std::string& key,
                                               const std::string& member) const;
        [[nodiscard]] RedisEncodedCommand smembers(const std::string& key) const;
        [[nodiscard]] RedisEncodedCommand scard(const std::string& key) const;

        // ======================== Sorted Set 操作 ========================
        [[nodiscard]] RedisEncodedCommand zadd(const std::string& key,
                                               double score,
                                               const std::string& member) const;
        [[nodiscard]] RedisEncodedCommand zrem(const std::string& key,
                                               const std::string& member) const;
        [[nodiscard]] RedisEncodedCommand zrange(const std::string& key,
                                                 int64_t start,
                                                 int64_t stop) const;
        [[nodiscard]] RedisEncodedCommand zscore(const std::string& key,
                                                 const std::string& member) const;

    private:
        struct Slice
        {
            size_t offset = 0; ///< 在 m_encoded 中的偏移
            size_t length = 0; ///< 字节长度
        };

        struct CommandMeta
        {
            Slice command;
            size_t arg_offset = 0;
            size_t arg_count = 0;
            Slice encoded;
        };

        static size_t normalize_expected_replies(size_t expected_replies) noexcept;
        Slice append_bulk_and_slice(std::string_view value);
        [[nodiscard]] std::string_view to_encoded_view(Slice slice) const noexcept;
        void rebuild_views_if_needed() const;

        std::string m_encoded;
        std::vector<Slice> m_arg_slices;
        std::vector<CommandMeta> m_commands;
        mutable std::vector<std::string_view> m_arg_views;
        mutable std::vector<RedisCommandView> m_command_views;
        mutable bool m_views_dirty = true;
        protocol::RespEncoder m_encoder;
    };

    template <size_t N>
    RedisCommandBuilder& RedisCommandBuilder::append(
        std::string_view cmd,
        const std::array<std::string_view, N>& args)
    {
        return append(cmd, std::span<const std::string_view>(args));
    }

    template <size_t N>
    RedisEncodedCommand RedisCommandBuilder::command(
        std::string_view cmd,
        const std::array<std::string_view, N>& args,
        size_t expected_replies) const
    {
        return command(cmd, std::span<const std::string_view>(args), expected_replies);
    }
} // namespace galay::redis

#endif // GALAY_REDIS_BUILDER_H
