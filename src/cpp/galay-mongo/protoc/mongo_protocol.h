/**
 * @file mongo_protocol.h
 * @brief MongoDB OP_MSG 协议编解码及命令构造
 * @author galay-mongo
 * @version 1.0.0
 *
 * @details 实现 MongoDB Wire Protocol 中 OP_MSG 消息格式的编解码，包括：
 * - MongoMessageHeader：16 字节消息头结构
 * - MongoMessage：解码后的完整消息（含 Section Kind 0 及 Section Kind 1 Document Sequence 合并）
 * - MongoProtocol：OP_MSG 编解码（含 CRC32C 校验与必选标志位检查）与命令构造工具类
 *
 * @note 当前仅支持 OP_MSG（opcode 2013），不支持旧版 OP_QUERY/OP_REPLY
 */

#ifndef GALAY_MONGO_PROTOCOL_H
#define GALAY_MONGO_PROTOCOL_H

#include "bson.h"
#include "../base/mongo_error.h"
#include "../base/mongo_value.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace galay::mongo::protocol
{

inline constexpr int32_t kMongoOpReply = 1;          ///< OP_REPLY（旧版响应，已弃用）
inline constexpr int32_t kMongoOpCompressed = 2012;  ///< OP_COMPRESSED 压缩消息
inline constexpr int32_t kMongoOpMsg = 2013;         ///< OP_MSG 标准消息格式

inline constexpr int32_t kOpMsgFlagChecksumPresent = 0x0001; ///< OP_MSG bit 0: 尾部携带 4 字节 CRC32C
inline constexpr int32_t kOpMsgFlagMoreToCome = 0x0002;      ///< OP_MSG bit 1: 发送方仍有后续帧，无需立即回包
inline constexpr uint32_t kOpMsgRequiredUnknownFlagsMask = 0xFFFCU; ///< bits 2..15 为未知必选标志位

/**
 * @brief MongoDB 消息头（16 字节）
 */
struct MongoMessageHeader
{
    int32_t message_length = 0;  ///< 消息总长度（含头部）
    int32_t request_id = 0;      ///< 请求 ID
    int32_t response_to = 0;     ///< 对应的请求 ID（响应时使用）
    int32_t op_code = 0;         ///< 操作码
};

/**
 * @brief 解码后的 MongoDB 消息
 */
struct MongoMessage
{
    MongoMessage() = default;
    MongoMessage(MongoMessage&&) noexcept = default;
    MongoMessage& operator=(MongoMessage&&) noexcept = default;

    [[nodiscard]] MongoMessage clone() const;

    [[nodiscard]] bool checksum_present() const noexcept
    {
        return (static_cast<uint32_t>(flags) & static_cast<uint32_t>(kOpMsgFlagChecksumPresent)) != 0;
    }

    [[nodiscard]] bool more_to_come() const noexcept
    {
        return (static_cast<uint32_t>(flags) & static_cast<uint32_t>(kOpMsgFlagMoreToCome)) != 0;
    }

    MongoMessageHeader header;   ///< 消息头
    MongoDocument body;          ///< 消息体（Section Kind 0 与 Section Kind 1 合并结果）
    int32_t flags = 0;           ///< OP_MSG 标志位

private:
    MongoMessage(const MongoMessage&) = delete;
    MongoMessage& operator=(const MongoMessage&) = delete;
};

/**
 * @brief MongoDB OP_MSG 协议编解码及命令构造工具
 */
class MongoProtocol
{
public:
    static std::expected<std::string, std::string> encode_op_msg(int32_t request_id,
                                                               const MongoDocument& body,
                                                               int32_t flags = 0);

    static std::expected<void, std::string> append_op_msg(std::string& out,
                                                        int32_t request_id,
                                                        const MongoDocument& body,
                                                        int32_t flags = 0);

    static std::expected<void, std::string> append_op_msg_with_database(std::string& out,
                                                                    int32_t request_id,
                                                                    const MongoDocument& body,
                                                                    std::string_view database,
                                                                    int32_t flags = 0);

    static std::expected<MongoMessage, MongoError> decode_message(const char* data, size_t len);

    static std::expected<MongoMessage, MongoError> extract_message(const char* data,
                                                                  size_t len,
                                                                  size_t& consumed);

    static MongoDocument make_command(std::string db,
                                     std::string command_name,
                                     MongoValue command_value,
                                     MongoDocument arguments = {});
};

} // namespace galay::mongo::protocol

#endif // GALAY_MONGO_PROTOCOL_H
