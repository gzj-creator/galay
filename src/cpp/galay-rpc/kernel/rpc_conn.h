/**
 * @file rpc_conn.h
 * @brief RPC连接封装
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 封装TCP连接，使用RingBuffer配合readv/writev提供高效的RPC消息读写。
 */

#ifndef GALAY_RPC_CONN_H
#define GALAY_RPC_CONN_H

#include "rpc_await.h"
#include "../protoc/rpc_message.h"
#include "../common/rpc_log.h"
#include "../protoc/rpc_error.h"
#include "../../galay-kernel/async/async_tcp.h"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-kernel/core/task.h"
#include "../../galay-utils/buffer/ring_buffer.hpp"
#include "../../galay-utils/buffer/ring_buffer_scanner.hpp"
#include <algorithm>
#include <array>
#include <concepts>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace galay::rpc
{

using namespace galay::kernel;
using namespace galay::async;
using ::galay::utils::RingBufferBackendStrategy;
using ::galay::utils::RingBuffer;


// 前向声明
template<typename SocketType, RingBufferBackendStrategy Strategy> class RpcConnImpl;
template<typename SocketType, RingBufferBackendStrategy Strategy> class RpcReaderImpl;
template<typename SocketType> class RpcWriterImpl;

/// @brief RPC连接默认环形缓冲区大小（64KB）
inline constexpr size_t kDefaultRpcRingBufferSize = 64 * 1024;

namespace detail {

/// @brief 计算iovec数组中可读取的总字节数
/// @param iovecs 分散缓冲区数组
/// @return 所有 iovec 的可读字节数之和
inline size_t iovecs_readable_bytes(std::span<const iovec> iovecs) {
    size_t total = 0;
    for (const auto& iov : iovecs) {
        total += iov.iov_len;
    }
    return total;
}

/**
 * @brief 从iovec数组中拷贝指定偏移和长度的数据到输出缓冲区
 * @param iovecs iovec数组
 * @param src_offset 源偏移量
 * @param out 输出缓冲区
 * @param bytes 要拷贝的字节数
 * @return 是否成功拷贝了请求的字节数
 */
inline bool copy_from_iovecs(std::span<const iovec> iovecs,
                           size_t src_offset,
                           char* out,
                           size_t bytes) {
    size_t copied = 0;
    size_t offset = src_offset;

    for (const auto& iov : iovecs) {
        if (copied >= bytes) {
            break;
        }

        if (offset >= iov.iov_len) {
            offset -= iov.iov_len;
            continue;
        }

        const auto* base = static_cast<const char*>(iov.iov_base);
        const size_t available = iov.iov_len - offset;
        const size_t to_copy = std::min(available, bytes - copied);
        std::memcpy(out + copied, base + offset, to_copy);
        copied += to_copy;
        offset = 0;
    }

    return copied == bytes;
}

/**
 * @brief 从iovec数组中构建payload视图（零拷贝）
 * @param iovecs iovec数组
 * @param src_offset 源偏移量
 * @param bytes 要提取的字节数
 * @param view 输出的payload视图
 * @return 是否成功构建（最多支持两段视图）
 */
inline bool payload_view_from_iovecs(std::span<const iovec> iovecs,
                                  size_t src_offset,
                                  size_t bytes,
                                  RpcPayloadView& view) {
    view = RpcPayloadView{};
    if (bytes == 0) {
        return true;
    }

    size_t remaining = bytes;
    size_t offset = src_offset;

    for (const auto& iov : iovecs) {
        if (remaining == 0) {
            break;
        }

        if (offset >= iov.iov_len) {
            offset -= iov.iov_len;
            continue;
        }

        const auto* base = static_cast<const char*>(iov.iov_base);
        const size_t available = iov.iov_len - offset;
        const size_t take = std::min(available, remaining);
        const char* segment_ptr = base + offset;

        if (view.segment1_len == 0) {
            view.segment1 = segment_ptr;
            view.segment1_len = take;
        } else if (view.segment2_len == 0) {
            view.segment2 = segment_ptr;
            view.segment2_len = take;
        } else {
            return false;
        }

        remaining -= take;
        offset = 0;
    }

    return remaining == 0;
}

/**
 * @brief 尝试从iovec数组中解析RPC请求消息
 * @param iovecs iovec数组
 * @param total_readable 可读取的总字节数
 * @param max_message_size 最大消息体大小
 * @param request 输出的请求对象
 * @return 解析消耗的字节数（0表示数据不足），或错误
 */
inline std::expected<size_t, RpcError> try_parse_request_message(std::span<const iovec> iovecs,
                                                              size_t total_readable,
                                                              size_t max_message_size,
                                                              RpcRequest& request) {
    if (total_readable < RPC_HEADER_SIZE) {
        return 0;
    }

    const bool contiguous_header = !iovecs.empty() && iovecs[0].iov_len >= RPC_HEADER_SIZE;
    char header_buf[RPC_HEADER_SIZE];
    const char* header_ptr = nullptr;
    if (contiguous_header) {
        header_ptr = static_cast<const char*>(iovecs[0].iov_base);
    } else {
        if (!copy_from_iovecs(iovecs, 0, header_buf, RPC_HEADER_SIZE)) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "Failed to read request header"));
        }
        header_ptr = header_buf;
    }

    RpcHeader header;
    if (!header.deserialize(header_ptr)) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "Invalid message header"));
    }

    if (header.m_type != static_cast<uint8_t>(RpcMessageType::REQUEST)) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "Not a request message"));
    }
    if ((header.m_reserved & static_cast<uint8_t>(~RPC_RESERVED_KNOWN_MASK)) != 0) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "Unsupported request reserved bits"));
    }

    const size_t msg_len = RPC_HEADER_SIZE + header.m_body_length;
    if (msg_len > max_message_size + RPC_HEADER_SIZE) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "Message too large"));
    }

    if (total_readable < msg_len) {
        return 0;
    }

    request.request_id(header.m_request_id);
    request.call_mode(rpc_decode_call_mode(header.m_flags));
    request.end_of_stream(rpc_is_end_stream(header.m_flags));
    const bool has_metadata = (header.m_reserved & RPC_RESERVED_METADATA) != 0;

    // 连续段零拷贝快速路径：直接从 RingBuffer 内存反序列化，避免每次分配临时 body vector。
    if (!iovecs.empty() && iovecs[0].iov_len >= msg_len) {
        const auto* base = static_cast<const char*>(iovecs[0].iov_base);
        if (!request.deserialize_body(base + RPC_HEADER_SIZE, header.m_body_length, has_metadata)) {
            return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid request body"));
        }
        return msg_len;
    }

    // 跨回绕段：小消息走栈缓冲，仅超大回绕消息回退堆缓冲。
    if (header.m_body_length <= 1024) {
        char stack_body[1024];
        if (header.m_body_length > 0 &&
            !copy_from_iovecs(iovecs, RPC_HEADER_SIZE, stack_body, header.m_body_length)) {
            return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid request body"));
        }
        if (!request.deserialize_body(stack_body, header.m_body_length, has_metadata)) {
            return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid request body"));
        }
        return msg_len;
    }

    std::vector<char> body(header.m_body_length);
    if (!copy_from_iovecs(iovecs, RPC_HEADER_SIZE, body.data(), body.size())) {
        return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid request body"));
    }
    if (!request.deserialize_body(body.data(), body.size(), has_metadata)) {
        return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid request body"));
    }
    return msg_len;
}

/**
 * @brief 尝试从iovec数组中解析RPC响应消息
 * @param iovecs iovec数组
 * @param total_readable 可读取的总字节数
 * @param max_message_size 最大消息体大小
 * @param response 输出的响应对象
 * @return 解析消耗的字节数（0表示数据不足），或错误
 */
inline std::expected<size_t, RpcError> try_parse_response_message(std::span<const iovec> iovecs,
                                                               size_t total_readable,
                                                               size_t max_message_size,
                                                               RpcResponse& response) {
    if (total_readable < RPC_HEADER_SIZE) {
        return 0;
    }

    char header_buf[RPC_HEADER_SIZE];
    const char* header_ptr = nullptr;
    if (!iovecs.empty() && iovecs[0].iov_len >= RPC_HEADER_SIZE) {
        header_ptr = static_cast<const char*>(iovecs[0].iov_base);
    } else {
        if (!copy_from_iovecs(iovecs, 0, header_buf, RPC_HEADER_SIZE)) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Failed to read response header"));
        }
        header_ptr = header_buf;
    }

    RpcHeader header;
    if (!header.deserialize(header_ptr)) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Invalid message header"));
    }

    if (header.m_type != static_cast<uint8_t>(RpcMessageType::RESPONSE)) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Not a response message"));
    }

    const size_t msg_len = RPC_HEADER_SIZE + header.m_body_length;
    if (msg_len > max_message_size + RPC_HEADER_SIZE) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Message too large"));
    }

    if (total_readable < msg_len) {
        return 0;
    }

    if (header.m_body_length < sizeof(uint16_t)) {
        return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Response body too short"));
    }

    size_t cursor = RPC_HEADER_SIZE;
    uint16_t error_code_net = 0;
    if (!copy_from_iovecs(iovecs, cursor, reinterpret_cast<char*>(&error_code_net), sizeof(error_code_net))) {
        return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid response error code"));
    }
    cursor += sizeof(error_code_net);

    const size_t payload_len = msg_len - cursor;
    RpcPayloadView payload_view;
    if (!payload_view_from_iovecs(iovecs, cursor, payload_len, payload_view)) {
        return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid response payload view"));
    }

    response.request_id(header.m_request_id);
    response.call_mode(rpc_decode_call_mode(header.m_flags));
    response.end_of_stream(rpc_is_end_stream(header.m_flags));
    response.error_code(static_cast<RpcErrorCode>(rpc_ntohs(error_code_net)));
    // 借用RingBuffer中的响应payload内存，按需再materialize。
    response.payload_view(payload_view);
    return msg_len;
}

template<typename Visitor>
concept RpcRequestViewVisitor =
    std::invocable<Visitor&, const RpcRequestView&> &&
    (std::is_void_v<std::invoke_result_t<Visitor&, const RpcRequestView&>> ||
     std::convertible_to<std::invoke_result_t<Visitor&, const RpcRequestView&>, bool>);

template<typename Visitor>
concept RpcResponseViewVisitor =
    std::invocable<Visitor&, const RpcResponseView&> &&
    (std::is_void_v<std::invoke_result_t<Visitor&, const RpcResponseView&>> ||
     std::convertible_to<std::invoke_result_t<Visitor&, const RpcResponseView&>, bool>);

inline std::expected<size_t, RpcError> try_parse_request_view_contiguous(
    const char* data,
    size_t len,
    size_t max_message_size,
    RpcRequestView& out_view,
    std::vector<RpcMetadataEntryView>& meta_scratch)
{
    if (len < RPC_HEADER_SIZE) {
        return 0;
    }

    RpcHeader header;
    if (!header.deserialize(data)) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "Invalid message header"));
    }
    if (header.m_type != static_cast<uint8_t>(RpcMessageType::REQUEST)) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "Not a request message"));
    }
    if ((header.m_reserved & static_cast<uint8_t>(~RPC_RESERVED_KNOWN_MASK)) != 0) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "Unsupported request reserved bits"));
    }

    const size_t msg_len = RPC_HEADER_SIZE + static_cast<size_t>(header.m_body_length);
    if (static_cast<size_t>(header.m_body_length) > max_message_size) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest, "Message too large"));
    }
    if (len < msg_len) {
        return 0;
    }

    const char* body = data + RPC_HEADER_SIZE;
    const size_t body_len = header.m_body_length;
    if (body_len < 4) {
        return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid request body"));
    }

    size_t offset = 0;
    meta_scratch.clear();
    if ((header.m_reserved & RPC_RESERVED_METADATA) != 0) {
        uint16_t marker = 0;
        std::memcpy(&marker, body, sizeof(marker));
        marker = rpc_ntohs(marker);
        if (marker != kRpcRequestMetadataMarker) {
            return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid request metadata marker"));
        }
        offset += sizeof(uint16_t);
        uint16_t metadata_count = 0;
        std::memcpy(&metadata_count, body + offset, sizeof(metadata_count));
        metadata_count = rpc_ntohs(metadata_count);
        offset += sizeof(uint16_t);
        if (metadata_count > kRpcMetadataMaxEntries) {
            return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Too many metadata entries"));
        }
        meta_scratch.reserve(metadata_count);
        size_t meta_wire_bytes = sizeof(uint16_t) + sizeof(uint16_t);
        for (uint16_t i = 0; i < metadata_count; ++i) {
            if (offset + 4 > body_len) {
                return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Truncated request metadata"));
            }
            uint16_t key_len = 0;
            uint16_t val_len = 0;
            std::memcpy(&key_len, body + offset, 2);
            std::memcpy(&val_len, body + offset + 2, 2);
            key_len = rpc_ntohs(key_len);
            val_len = rpc_ntohs(val_len);
            offset += 4;
            if (offset + key_len + val_len > body_len) {
                return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Truncated request metadata value"));
            }
            const std::string_view key(body + offset, key_len);
            offset += key_len;
            const std::string_view val(body + offset, val_len);
            offset += val_len;
            if (!RpcMetadata::validate_key(key).has_value()) {
                return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid metadata key"));
            }
            bool updated = false;
            for (auto& existing : meta_scratch) {
                if (existing.key == key) {
                    meta_wire_bytes -= (4 + existing.key.size() + existing.value.size());
                    existing.value = val;
                    updated = true;
                    break;
                }
            }
            meta_wire_bytes += (4 + key.size() + val.size());
            if (meta_wire_bytes > kRpcMetadataMaxWireSize) {
                return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Metadata wire size exceeded"));
            }
            if (!updated) {
                meta_scratch.push_back(RpcMetadataEntryView{key, val});
            }
        }
    }

    if (offset + 2 > body_len) {
        return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid request service length"));
    }
    uint16_t service_len = 0;
    std::memcpy(&service_len, body + offset, 2);
    service_len = rpc_ntohs(service_len);
    offset += 2;
    if (offset + service_len + 2 > body_len) {
        return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid request service/method"));
    }
    const std::string_view service_sv(body + offset, service_len);
    offset += service_len;

    uint16_t method_len = 0;
    std::memcpy(&method_len, body + offset, 2);
    method_len = rpc_ntohs(method_len);
    offset += 2;
    if (offset + method_len > body_len) {
        return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Invalid request method"));
    }
    const std::string_view method_sv(body + offset, method_len);
    offset += method_len;

    out_view.request_id = header.m_request_id;
    out_view.call_mode = rpc_decode_call_mode(header.m_flags);
    out_view.end_of_stream = rpc_is_end_stream(header.m_flags);
    out_view.service_name = service_sv;
    out_view.method_name = method_sv;
    out_view.payload = (offset < body_len)
        ? std::string_view(body + offset, body_len - offset)
        : std::string_view{};
    out_view.metadata = std::span<const RpcMetadataEntryView>(meta_scratch.data(), meta_scratch.size());
    return msg_len;
}

inline std::expected<size_t, RpcError> try_parse_response_view_contiguous(
    const char* data,
    size_t len,
    size_t max_message_size,
    RpcResponseView& out_view)
{
    if (len < RPC_HEADER_SIZE) {
        return 0;
    }

    RpcHeader header;
    if (!header.deserialize(data)) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Invalid message header"));
    }
    if (header.m_type != static_cast<uint8_t>(RpcMessageType::RESPONSE)) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Not a response message"));
    }
    if (static_cast<size_t>(header.m_body_length) > max_message_size) {
        return std::unexpected(RpcError(RpcErrorCode::kInvalidResponse, "Message too large"));
    }

    const size_t msg_len = RPC_HEADER_SIZE + static_cast<size_t>(header.m_body_length);
    if (len < msg_len) {
        return 0;
    }
    if (header.m_body_length < sizeof(uint16_t)) {
        return std::unexpected(RpcError(RpcErrorCode::kDeserializationError, "Response body too short"));
    }

    uint16_t error_code_net = 0;
    std::memcpy(&error_code_net, data + RPC_HEADER_SIZE, sizeof(error_code_net));
    const size_t payload_len = header.m_body_length - sizeof(uint16_t);

    out_view.request_id = header.m_request_id;
    out_view.call_mode = rpc_decode_call_mode(header.m_flags);
    out_view.end_of_stream = rpc_is_end_stream(header.m_flags);
    out_view.error_code = static_cast<RpcErrorCode>(rpc_ntohs(error_code_net));
    out_view.payload = payload_len > 0
        ? std::string_view(data + RPC_HEADER_SIZE + sizeof(uint16_t), payload_len)
        : std::string_view{};
    return msg_len;
}

}  // namespace detail

/**
 * @brief RPC读取器配置
 */
struct RpcReaderSetting {
    size_t max_message_size = RPC_MAX_BODY_SIZE;  ///< 最大消息大小
};

/**
 * @brief RPC写入器配置
 */
struct RpcWriterSetting {
    uint64_t write_timeout_ms = 5000;  ///< 单次发送超时（毫秒，0表示不启用超时）
};

/**
 * @brief RPC请求读取等待体（使用readv）
 */
namespace detail {

using RpcAwaitableResult = std::expected<bool, RpcError>;

/**
 * @brief RPC请求读取状态
 *
 * @details 从RingBuffer中逐步读取并解析完整的RPC请求消息。
 */
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RpcRequestReadState : public RpcRingBufferReadStateBase<RpcAwaitableResult, Strategy>
{
public:
    using Base = RpcRingBufferReadStateBase<RpcAwaitableResult, Strategy>;

    RpcRequestReadState(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                        const RpcReaderSetting& setting,
                        RpcRequest& request)
        : Base(ring_buffer)
        , m_setting(&setting)
        , m_request(&request)
    {
    }

    /// @brief 从RingBuffer中尝试解析请求消息
    /// @return 解析完成或已记录错误时返回 true；需要更多数据时返回 false，实际成功或错误由 take_result() 获取
    bool parse_from_ring_buffer()
    {
        auto& rb = this->ring_buffer();
        if (m_reading_oversized) {
            if (this->direct_read_remaining() > 0) {
                return false;
            }
            m_reading_oversized = false;
            const bool has_metadata = (m_oversized_header.m_reserved & RPC_RESERVED_METADATA) != 0;
            m_request->request_id(m_oversized_header.m_request_id);
            m_request->call_mode(rpc_decode_call_mode(m_oversized_header.m_flags));
            m_request->end_of_stream(rpc_is_end_stream(m_oversized_header.m_flags));
            if (!m_request->deserialize_body(
                    m_oversized_body.data(), m_oversized_body.size(), has_metadata)) {
                this->set_read_error(RpcError(RpcErrorCode::kDeserializationError, "Invalid request body"));
                return true;
            }
            m_oversized_body.clear();
            return true;
        }

        if (rb.readable() == 0) {
            return false;
        }

        std::array<struct iovec, 2> read_iovecs{};
        const size_t read_iovecs_count = rb.get_read_iovecs(read_iovecs);
        if (read_iovecs_count == 0) {
            return false;
        }

        const std::span<const iovec> read_span(read_iovecs.data(), read_iovecs_count);
        const size_t readable = iovecs_readable_bytes(read_span);
        auto parse_result = try_parse_request_message(read_span,
                                                   readable,
                                                   m_setting->max_message_size,
                                                   *m_request);
        if (!parse_result.has_value()) {
            this->set_read_error(parse_result.error());
            return true;
        }

        if (parse_result.value() > 0) {
            rb.consume(parse_result.value());
            return true;
        }

        if (readable >= RPC_HEADER_SIZE) {
            char header_buf[RPC_HEADER_SIZE];
            copy_from_iovecs(read_span, 0, header_buf, RPC_HEADER_SIZE);
            if (m_oversized_header.deserialize(header_buf)) {
                const size_t msg_len = RPC_HEADER_SIZE + static_cast<size_t>(m_oversized_header.m_body_length);
                if (msg_len > rb.capacity() &&
                    static_cast<size_t>(m_oversized_header.m_body_length) <= m_setting->max_message_size) {
                    rb.consume(RPC_HEADER_SIZE);
                    const size_t body_len = m_oversized_header.m_body_length;
                    const size_t buffered = std::min(rb.readable(), body_len);
                    prepare_progressive_oversized_buffer(m_oversized_body, body_len, buffered);
                    if (buffered > 0) {
                        const size_t rem_iov_cnt = rb.get_read_iovecs(read_iovecs);
                        copy_from_iovecs(std::span<const iovec>(read_iovecs.data(), rem_iov_cnt),
                                         0, m_oversized_body.data(), buffered);
                        rb.consume(buffered);
                    }
                    m_reading_oversized = true;
                    this->begin_progressive_direct_read(m_oversized_body, body_len, buffered);
                    if (buffered == body_len) {
                        return parse_from_ring_buffer();
                    }
                }
            }
        }
        return false;
    }

private:
    const RpcReaderSetting* m_setting = nullptr;  ///< 读取配置
    RpcRequest* m_request = nullptr;              ///< 输出请求对象
    RpcHeader m_oversized_header{};               ///< 超大帧暂存消息头
    std::vector<char> m_oversized_body;           ///< 超大帧暂存消息体
    bool m_reading_oversized = false;             ///< 是否处于超大帧直读阶段
};

/**
 * @brief RPC响应读取状态
 *
 * @details 从RingBuffer中逐步读取并解析完整的RPC响应消息。
 */
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RpcResponseReadState : public RpcRingBufferReadStateBase<RpcAwaitableResult, Strategy>
{
public:
    using Base = RpcRingBufferReadStateBase<RpcAwaitableResult, Strategy>;

    RpcResponseReadState(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                         const RpcReaderSetting& setting,
                         RpcResponse& response)
        : Base(ring_buffer)
        , m_setting(&setting)
        , m_response(&response)
    {
    }

    /// @brief 从RingBuffer中尝试解析响应消息
    /// @return 解析完成或已记录错误时返回 true；需要更多数据时返回 false，实际成功或错误由 take_result() 获取
    bool parse_from_ring_buffer()
    {
        auto& rb = this->ring_buffer();
        if (m_reading_oversized) {
            if (this->direct_read_remaining() > 0) {
                return false;
            }
            m_reading_oversized = false;
            m_response->request_id(m_oversized_header.m_request_id);
            m_response->call_mode(rpc_decode_call_mode(m_oversized_header.m_flags));
            m_response->end_of_stream(rpc_is_end_stream(m_oversized_header.m_flags));
            if (!m_response->deserialize_body(m_oversized_body.data(), m_oversized_body.size())) {
                this->set_read_error(RpcError(RpcErrorCode::kDeserializationError, "Invalid response body"));
                return true;
            }
            m_oversized_body.clear();
            return true;
        }

        if (rb.readable() == 0) {
            return false;
        }

        std::array<struct iovec, 2> read_iovecs{};
        const size_t read_iovecs_count = rb.get_read_iovecs(read_iovecs);
        if (read_iovecs_count == 0) {
            return false;
        }

        const std::span<const iovec> read_span(read_iovecs.data(), read_iovecs_count);
        const size_t readable = iovecs_readable_bytes(read_span);
        auto parse_result = try_parse_response_message(read_span,
                                                    readable,
                                                    m_setting->max_message_size,
                                                    *m_response);
        if (!parse_result.has_value()) {
            this->set_read_error(parse_result.error());
            return true;
        }

        if (parse_result.value() > 0) {
            // 在 RingBuffer consume 释放借用区间前实体化响应负载，防止悬空视图。
            m_response->materialize_payload();
            rb.consume(parse_result.value());
            return true;
        }

        if (readable >= RPC_HEADER_SIZE) {
            char header_buf[RPC_HEADER_SIZE];
            copy_from_iovecs(read_span, 0, header_buf, RPC_HEADER_SIZE);
            if (m_oversized_header.deserialize(header_buf)) {
                const size_t msg_len = RPC_HEADER_SIZE + static_cast<size_t>(m_oversized_header.m_body_length);
                if (msg_len > rb.capacity() &&
                    static_cast<size_t>(m_oversized_header.m_body_length) <= m_setting->max_message_size) {
                    if (m_oversized_header.m_body_length < sizeof(uint16_t)) {
                        this->set_read_error(RpcError(RpcErrorCode::kDeserializationError, "Response body too short"));
                        return true;
                    }
                    rb.consume(RPC_HEADER_SIZE);
                    const size_t body_len = m_oversized_header.m_body_length;
                    const size_t buffered = std::min(rb.readable(), body_len);
                    prepare_progressive_oversized_buffer(m_oversized_body, body_len, buffered);
                    if (buffered > 0) {
                        const size_t rem_iov_cnt = rb.get_read_iovecs(read_iovecs);
                        copy_from_iovecs(std::span<const iovec>(read_iovecs.data(), rem_iov_cnt),
                                         0, m_oversized_body.data(), buffered);
                        rb.consume(buffered);
                    }
                    m_reading_oversized = true;
                    this->begin_progressive_direct_read(m_oversized_body, body_len, buffered);
                    if (buffered == body_len) {
                        return parse_from_ring_buffer();
                    }
                }
            }
        }
        return false;
    }

private:
    const RpcReaderSetting* m_setting = nullptr;  ///< 读取配置
    RpcResponse* m_response = nullptr;            ///< 输出响应对象
    RpcHeader m_oversized_header{};               ///< 超大帧暂存消息头
    std::vector<char> m_oversized_body;           ///< 超大帧暂存消息体
    bool m_reading_oversized = false;             ///< 是否处于超大帧直读阶段
};

/**
 * @brief RPC消息头读取状态
 *
 * @details 仅从RingBuffer中读取并解析RPC消息头（16字节）。
 */
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RpcHeaderReadState : public RpcRingBufferReadStateBase<RpcAwaitableResult, Strategy>
{
public:
    using Base = RpcRingBufferReadStateBase<RpcAwaitableResult, Strategy>;

    RpcHeaderReadState(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer, RpcHeader& header)
        : Base(ring_buffer)
        , m_header(&header)
    {
    }

    /// @brief 从RingBuffer中尝试解析消息头
    /// @return 解析完成或已记录错误时返回 true；需要更多数据时返回 false，实际成功或错误由 take_result() 获取
    bool parse_from_ring_buffer()
    {
        std::array<struct iovec, 2> read_iovecs{};
        const size_t read_iovecs_count = this->ring_buffer().get_read_iovecs(read_iovecs);
        const std::span<const iovec> read_span(read_iovecs.data(), read_iovecs_count);
        if (iovecs_readable_bytes(read_span) < RPC_HEADER_SIZE) {
            return false;
        }

        char header_buf[RPC_HEADER_SIZE];
        copy_from_iovecs(read_span, 0, header_buf, RPC_HEADER_SIZE);

        if (!m_header->deserialize(header_buf)) {
            this->set_read_error(RpcError(RpcErrorCode::kInvalidRequest, "Invalid header"));
            return true;
        }

        this->ring_buffer().consume(RPC_HEADER_SIZE);
        return true;
    }

private:
    RpcHeader* m_header = nullptr;  ///< 输出消息头
};

/**
 * @brief RPC消息体读取状态
 *
 * @details 从RingBuffer中读取指定长度的消息体数据。
 */
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RpcBodyReadState : public RpcRingBufferReadStateBase<RpcAwaitableResult, Strategy>
{
public:
    using Base = RpcRingBufferReadStateBase<RpcAwaitableResult, Strategy>;

    /**
     * @brief 构造消息体读取状态
     * @param ring_buffer 环形缓冲区
     * @param body 输出缓冲区
     * @param body_len 要读取的体长度
     */
    RpcBodyReadState(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer, char* body, size_t body_len)
        : Base(ring_buffer)
        , m_body(body)
        , m_body_len(body_len)
    {
    }

    /// @brief 从RingBuffer中尝试读取指定长度的消息体
    /// @return 所需消息或数据读取完成时返回 true，否则返回 false
    bool parse_from_ring_buffer()
    {
        if (m_direct_started) {
            return this->direct_read_remaining() == 0;
        }
        auto& rb = this->ring_buffer();
        if (m_offset < m_body_len && rb.readable() > 0) {
            std::array<struct iovec, 2> read_iovecs{};
            const size_t read_iovecs_count = rb.get_read_iovecs(read_iovecs);
            const std::span<const iovec> read_span(read_iovecs.data(), read_iovecs_count);
            const size_t available = iovecs_readable_bytes(read_span);
            const size_t take = std::min(available, m_body_len - m_offset);
            if (take > 0) {
                copy_from_iovecs(read_span, 0, m_body + m_offset, take);
                rb.consume(take);
                m_offset += take;
            }
        }
        if (m_offset >= m_body_len) {
            return true;
        }
        // RingBuffer 已排空：剩余消息体直接读入调用方缓冲区，支持超过 RingBuffer 容量的帧。
        m_direct_started = true;
        this->set_direct_read_target(m_body + m_offset, m_body_len - m_offset);
        return false;
    }

private:
    char* m_body = nullptr;      ///< 输出缓冲区
    size_t m_body_len = 0;       ///< 体长度
    size_t m_offset = 0;         ///< 已拷贝字节数
    bool m_direct_started = false; ///< 是否已切换为直读模式
};

/**
 * @brief RPC请求写入状态
 *
 * @details 将RpcRequest序列化为iovec数组（头部+服务名+方法名+payload），
 *          用于通过writev发送。
 */
class RpcRequestWriteState : public RpcWriteStateBase<RpcAwaitableResult>
{
public:
    /**
     * @brief 构造请求写入状态
     * @param request 要发送的请求对象
     */
    explicit RpcRequestWriteState(const RpcRequest& request)
        : m_request(&request)
    {
        prepare_header_and_metadata();
    }

private:
    RpcRequestWriteState(const RpcRequestWriteState&) = delete;
    RpcRequestWriteState& operator=(const RpcRequestWriteState&) = delete;
public:
    RpcRequestWriteState(RpcRequestWriteState&& other) noexcept
        : RpcWriteStateBase<RpcAwaitableResult>(std::move(other))
        , m_request(other.m_request)
        , m_header(other.m_header)
        , m_metadata(std::move(other.m_metadata))
        , m_service_len(other.m_service_len)
        , m_method_len(other.m_method_len)
        , m_iovecs_bound(false)
    {
        this->clear_iovecs();
        other.m_iovecs_bound = false;
    }

    RpcRequestWriteState& operator=(RpcRequestWriteState&& other) noexcept
    {
        if (this != &other) {
            RpcWriteStateBase<RpcAwaitableResult>::operator=(std::move(other));
            m_request = other.m_request;
            m_header = other.m_header;
            m_metadata = std::move(other.m_metadata);
            m_service_len = other.m_service_len;
            m_method_len = other.m_method_len;
            this->clear_iovecs();
            m_iovecs_bound = false;
            other.m_iovecs_bound = false;
        }
        return *this;
    }

    bool prepare_write_iovecs()
    {
        if (has_write_error()) {
            return false;
        }
        if (!m_iovecs_bound) {
            m_iovecs_bound = true;
            bind_iovecs();
        }
        return true;
    }

private:
    void prepare_header_and_metadata()
    {
        auto validation = m_request->validate_for_write();
        if (!validation.has_value()) {
            set_write_error(validation.error());
            return;
        }

        const size_t body_size = m_request->serialized_body_size();

        RpcHeader header;
        header.m_type = static_cast<uint8_t>(RpcMessageType::REQUEST);
        header.m_flags = rpc_encode_flags(m_request->call_mode(), m_request->end_of_stream());
        if (!m_request->metadata().empty()) {
            header.m_reserved = RPC_RESERVED_METADATA;
        }
        header.m_request_id = m_request->request_id();
        header.m_body_length = static_cast<uint32_t>(body_size);
        header.serialize(m_header.data());

        m_service_len = rpc_htons(static_cast<uint16_t>(m_request->service_name().size()));
        m_method_len = rpc_htons(static_cast<uint16_t>(m_request->method_name().size()));
        rebuild_metadata_buffer();
    }

    void bind_iovecs()
    {
        RpcPayloadView payload_view = m_request->payload_view();
        clear_iovecs();
        push_iovec(m_header.data(), RPC_HEADER_SIZE);
        if (!m_metadata.empty()) {
            push_iovec(m_metadata.data(), m_metadata.size());
        }
        push_iovec(&m_service_len, sizeof(m_service_len));

        if (!m_request->service_name().empty()) {
            push_iovec(const_cast<char*>(m_request->service_name().data()),
                       m_request->service_name().size());
        }

        push_iovec(&m_method_len, sizeof(m_method_len));
        if (!m_request->method_name().empty()) {
            push_iovec(const_cast<char*>(m_request->method_name().data()),
                       m_request->method_name().size());
        }

        if (payload_view.segment1_len > 0) {
            push_iovec(const_cast<char*>(payload_view.segment1), payload_view.segment1_len);
        }

        if (payload_view.segment2_len > 0) {
            push_iovec(const_cast<char*>(payload_view.segment2), payload_view.segment2_len);
        }
    }

    void rebuild_metadata_buffer()
    {
        m_metadata.clear();
        if (m_request->metadata().empty()) {
            return;
        }

        size_t metadata_size = sizeof(uint16_t) + sizeof(uint16_t);
        for (const auto& [key, value] : m_request->metadata()) {
            metadata_size += sizeof(uint16_t) + sizeof(uint16_t) + key.size() + value.size();
        }
        m_metadata.resize(metadata_size);

        size_t offset = 0;
        uint16_t marker = rpc_htons(kRpcRequestMetadataMarker);
        uint16_t count = rpc_htons(static_cast<uint16_t>(m_request->metadata().size()));
        std::memcpy(m_metadata.data() + offset, &marker, sizeof(marker));
        offset += sizeof(marker);
        std::memcpy(m_metadata.data() + offset, &count, sizeof(count));
        offset += sizeof(count);
        for (const auto& [key, value] : m_request->metadata()) {
            uint16_t key_len = rpc_htons(static_cast<uint16_t>(key.size()));
            uint16_t value_len = rpc_htons(static_cast<uint16_t>(value.size()));
            std::memcpy(m_metadata.data() + offset, &key_len, sizeof(key_len));
            offset += sizeof(key_len);
            std::memcpy(m_metadata.data() + offset, &value_len, sizeof(value_len));
            offset += sizeof(value_len);
            std::memcpy(m_metadata.data() + offset, key.data(), key.size());
            offset += key.size();
            std::memcpy(m_metadata.data() + offset, value.data(), value.size());
            offset += value.size();
        }
    }

    const RpcRequest* m_request = nullptr;           ///< 请求对象指针
    std::array<char, RPC_HEADER_SIZE> m_header{};    ///< 序列化后的头部缓冲区
    std::vector<char> m_metadata;                     ///< 序列化后的metadata缓冲区
    uint16_t m_service_len = 0;                       ///< 网络字节序的服务名长度
    uint16_t m_method_len = 0;                        ///< 网络字节序的方法名长度
    bool m_iovecs_bound = false;
};

/**
 * @brief RPC响应写入状态
 *
 * @details 将RpcResponse序列化为iovec数组（头部+错误码+payload），
 *          用于通过writev发送。
 */
class RpcResponseWriteState : public RpcWriteStateBase<RpcAwaitableResult>
{
public:
    /**
     * @brief 构造响应写入状态
     * @param response 要发送的响应对象
     */
    explicit RpcResponseWriteState(const RpcResponse& response)
        : m_response(&response)
    {
        prepare_header();
    }

private:
    RpcResponseWriteState(const RpcResponseWriteState&) = delete;
    RpcResponseWriteState& operator=(const RpcResponseWriteState&) = delete;
public:
    RpcResponseWriteState(RpcResponseWriteState&& other) noexcept
        : RpcWriteStateBase<RpcAwaitableResult>(std::move(other))
        , m_response(other.m_response)
        , m_header(other.m_header)
        , m_error_code(other.m_error_code)
        , m_iovecs_bound(false)
    {
        this->clear_iovecs();
        other.m_iovecs_bound = false;
    }

    RpcResponseWriteState& operator=(RpcResponseWriteState&& other) noexcept
    {
        if (this != &other) {
            RpcWriteStateBase<RpcAwaitableResult>::operator=(std::move(other));
            m_response = other.m_response;
            m_header = other.m_header;
            m_error_code = other.m_error_code;
            this->clear_iovecs();
            m_iovecs_bound = false;
            other.m_iovecs_bound = false;
        }
        return *this;
    }

    bool prepare_write_iovecs()
    {
        if (has_write_error()) {
            return false;
        }
        if (!m_iovecs_bound) {
            m_iovecs_bound = true;
            bind_iovecs();
        }
        return true;
    }

private:
    void prepare_header()
    {
        auto validation = m_response->validate_for_write();
        if (!validation.has_value()) {
            set_write_error(validation.error());
            return;
        }

        RpcPayloadView payload_view = m_response->payload_view();
        const size_t body_size = sizeof(uint16_t) + payload_view.size();

        RpcHeader header;
        header.m_type = static_cast<uint8_t>(RpcMessageType::RESPONSE);
        header.m_flags = rpc_encode_flags(m_response->call_mode(), m_response->end_of_stream());
        header.m_request_id = m_response->request_id();
        header.m_body_length = static_cast<uint32_t>(body_size);
        header.serialize(m_header.data());

        m_error_code = rpc_htons(static_cast<uint16_t>(m_response->error_code()));
    }

    void bind_iovecs()
    {
        RpcPayloadView payload_view = m_response->payload_view();
        clear_iovecs();
        push_iovec(m_header.data(), RPC_HEADER_SIZE);
        push_iovec(&m_error_code, sizeof(m_error_code));

        if (payload_view.segment1_len > 0) {
            push_iovec(const_cast<char*>(payload_view.segment1), payload_view.segment1_len);
        }

        if (payload_view.segment2_len > 0) {
            push_iovec(const_cast<char*>(payload_view.segment2), payload_view.segment2_len);
        }
    }

    const RpcResponse* m_response = nullptr;          ///< 响应对象指针
    std::array<char, RPC_HEADER_SIZE> m_header{};     ///< 序列化后的头部缓冲区
    uint16_t m_error_code = 0;                         ///< 网络字节序的错误码
    bool m_iovecs_bound = false;
};

template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RpcBatchMessagesReadBase
    : public RpcRingBufferReadStateBase<std::expected<size_t, RpcError>, Strategy>
{
public:
    using ResultType = std::expected<size_t, RpcError>;
    using Base = RpcRingBufferReadStateBase<ResultType, Strategy>;

    RpcBatchMessagesReadBase(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                             const RpcReaderSetting& setting)
        : Base(ring_buffer)
        , m_setting(&setting) {}

    ResultType take_result() {
        if (auto base_res = Base::take_result(); !base_res.has_value()) {
            return std::unexpected(std::move(base_res.error()));
        }
        return m_delivered;
    }

protected:
    template <typename SelfT>
    bool try_begin_oversized_frame(SelfT& self) {
        auto& rb = this->ring_buffer();
        std::array<struct iovec, 2> iov{};
        const size_t iov_count = rb.get_read_iovecs(iov);
        const std::span<const struct iovec> rem_span(iov.data(), iov_count);
        const size_t rem_readable = iovecs_readable_bytes(rem_span);
        if (rem_readable >= RPC_HEADER_SIZE) {
            char header_buf[RPC_HEADER_SIZE];
            copy_from_iovecs(rem_span, 0, header_buf, RPC_HEADER_SIZE);
            RpcHeader hdr;
            if (hdr.deserialize(header_buf)) {
                const size_t msg_len = RPC_HEADER_SIZE + static_cast<size_t>(hdr.m_body_length);
                if (msg_len > rb.capacity() &&
                    static_cast<size_t>(hdr.m_body_length) <= m_setting->max_message_size) {
                    const size_t buffered = std::min(rem_readable, msg_len);
                    prepare_progressive_oversized_buffer(m_oversized_frame, msg_len, buffered);
                    copy_from_iovecs(rem_span, 0, m_oversized_frame.data(), buffered);
                    rb.consume(buffered);
                    m_reading_oversized = true;
                    this->begin_progressive_direct_read(m_oversized_frame, msg_len, buffered);
                    if (buffered == msg_len) {
                        return self.parse_from_ring_buffer();
                    }
                }
            }
        }
        return false;
    }

    const RpcReaderSetting* m_setting = nullptr;
    std::string m_linear_scratch;
    std::vector<char> m_oversized_frame;
    size_t m_delivered = 0;
    bool m_reading_oversized = false;
};

template<typename Visitor, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RpcRequestsReadState : public RpcBatchMessagesReadBase<Strategy>
{
    using Base = RpcBatchMessagesReadBase<Strategy>;
public:
    using typename Base::ResultType;

    RpcRequestsReadState(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                         const RpcReaderSetting& setting,
                         Visitor&& visitor)
        : Base(ring_buffer, setting)
        , m_visitor(std::forward<Visitor>(visitor)) {}

    bool parse_from_ring_buffer() {
        auto& rb = this->ring_buffer();
        if (this->m_reading_oversized) {
            if (this->direct_read_remaining() > 0) {
                return false;
            }
            this->m_reading_oversized = false;
            RpcRequestView view{};
            auto parsed = try_parse_request_view_contiguous(
                this->m_oversized_frame.data(),
                this->m_oversized_frame.size(),
                this->m_setting->max_message_size,
                view,
                m_meta_scratch);
            if (!parsed.has_value() || *parsed != this->m_oversized_frame.size()) {
                this->set_read_error(parsed.has_value()
                    ? RpcError(RpcErrorCode::kDeserializationError, "Incomplete oversized request")
                    : parsed.error());
                return true;
            }
            this->m_delivered = 1;
            (void)galay::utils::invoke_batch_visitor(m_visitor, view);
            this->m_oversized_frame.clear();
            return true;
        }

        auto scan = galay::utils::scan_ring_buffer_frames<RpcError>(
            rb,
            this->m_linear_scratch,
            [this](const char* data, size_t len) -> galay::utils::RingScanStep<RpcError> {
                if (len < RPC_HEADER_SIZE) {
                    return galay::utils::RingScanStep<RpcError>::need_more(RPC_HEADER_SIZE);
                }
                RpcRequestView view{};
                auto parsed = try_parse_request_view_contiguous(
                    data,
                    len,
                    this->m_setting->max_message_size,
                    view,
                    m_meta_scratch);
                if (!parsed.has_value()) {
                    return galay::utils::RingScanStep<RpcError>::fail(std::move(parsed.error()));
                }
                if (*parsed == 0) {
                    RpcHeader hdr;
                    const size_t needed = hdr.deserialize(data)
                        ? (RPC_HEADER_SIZE + static_cast<size_t>(hdr.m_body_length))
                        : 0;
                    return galay::utils::RingScanStep<RpcError>::need_more(needed);
                }
                return galay::utils::RingScanStep<RpcError>::advance(
                    *parsed, galay::utils::invoke_batch_visitor(m_visitor, view));
            });

        if (scan.error.has_value()) {
            this->set_read_error(std::move(*scan.error));
            return true;
        }
        if (scan.delivered > 0) {
            this->m_delivered = scan.delivered;
            return true;
        }
        return this->try_begin_oversized_frame(*this);
    }

private:
    std::decay_t<Visitor> m_visitor;
    std::vector<RpcMetadataEntryView> m_meta_scratch;
};

template<typename Visitor, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RpcResponsesReadState : public RpcBatchMessagesReadBase<Strategy>
{
    using Base = RpcBatchMessagesReadBase<Strategy>;
public:
    using typename Base::ResultType;

    RpcResponsesReadState(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                          const RpcReaderSetting& setting,
                          Visitor&& visitor)
        : Base(ring_buffer, setting)
        , m_visitor(std::forward<Visitor>(visitor)) {}

    bool parse_from_ring_buffer() {
        auto& rb = this->ring_buffer();
        if (this->m_reading_oversized) {
            if (this->direct_read_remaining() > 0) {
                return false;
            }
            this->m_reading_oversized = false;
            RpcResponseView view{};
            auto parsed = try_parse_response_view_contiguous(
                this->m_oversized_frame.data(),
                this->m_oversized_frame.size(),
                this->m_setting->max_message_size,
                view);
            if (!parsed.has_value() || *parsed != this->m_oversized_frame.size()) {
                this->set_read_error(parsed.has_value()
                    ? RpcError(RpcErrorCode::kDeserializationError, "Incomplete oversized response")
                    : parsed.error());
                return true;
            }
            this->m_delivered = 1;
            (void)galay::utils::invoke_batch_visitor(m_visitor, view);
            this->m_oversized_frame.clear();
            return true;
        }

        auto scan = galay::utils::scan_ring_buffer_frames<RpcError>(
            rb,
            this->m_linear_scratch,
            [this](const char* data, size_t len) -> galay::utils::RingScanStep<RpcError> {
                if (len < RPC_HEADER_SIZE) {
                    return galay::utils::RingScanStep<RpcError>::need_more(RPC_HEADER_SIZE);
                }
                RpcResponseView view{};
                auto parsed = try_parse_response_view_contiguous(
                    data,
                    len,
                    this->m_setting->max_message_size,
                    view);
                if (!parsed.has_value()) {
                    return galay::utils::RingScanStep<RpcError>::fail(std::move(parsed.error()));
                }
                if (*parsed == 0) {
                    RpcHeader hdr;
                    const size_t needed = hdr.deserialize(data)
                        ? (RPC_HEADER_SIZE + static_cast<size_t>(hdr.m_body_length))
                        : 0;
                    return galay::utils::RingScanStep<RpcError>::need_more(needed);
                }
                return galay::utils::RingScanStep<RpcError>::advance(
                    *parsed, galay::utils::invoke_batch_visitor(m_visitor, view));
            });

        if (scan.error.has_value()) {
            this->set_read_error(std::move(*scan.error));
            return true;
        }
        if (scan.delivered > 0) {
            this->m_delivered = scan.delivered;
            return true;
        }
        return this->try_begin_oversized_frame(*this);
    }

private:
    std::decay_t<Visitor> m_visitor;
};

class RpcBatchRequestsWriteState : public RpcWriteStateBase<RpcAwaitableResult>
{
public:
    explicit RpcBatchRequestsWriteState(std::span<const RpcRequest> requests) {
        build_batch(requests);
    }

private:
    RpcBatchRequestsWriteState(const RpcBatchRequestsWriteState&) = delete;
    RpcBatchRequestsWriteState& operator=(const RpcBatchRequestsWriteState&) = delete;
public:
    RpcBatchRequestsWriteState(RpcBatchRequestsWriteState&&) noexcept = default;
    RpcBatchRequestsWriteState& operator=(RpcBatchRequestsWriteState&&) noexcept = default;

private:
    void build_batch(std::span<const RpcRequest> requests) {
        if (requests.empty()) {
            return;
        }
        size_t buffer_bytes = 0;
        size_t zero_copy_segments = 0;
        for (const auto& req : requests) {
            auto valid = req.validate_for_write();
            if (!valid.has_value()) {
                set_write_error(valid.error());
                return;
            }
            const size_t payload_sz = req.payload_size();
            const size_t prefix_sz = RPC_HEADER_SIZE + req.serialized_body_size() - payload_sz;
            buffer_bytes += prefix_sz;
            if (payload_sz > kRpcBatchZeroCopyPayloadThreshold) {
                const auto pv = req.payload_view();
                zero_copy_segments += (pv.segment1_len > 0 ? 1 : 0) + (pv.segment2_len > 0 ? 1 : 0);
            } else {
                buffer_bytes += payload_sz;
            }
        }

        m_buffer.resize(buffer_bytes);
        reserve_iovecs(1 + zero_copy_segments * 2);
        size_t write_pos = 0;
        size_t run_start = 0;

        for (const auto& req : requests) {
            const auto pv = req.payload_view();
            const size_t body_sz = req.serialized_body_size();

            RpcHeader header;
            header.m_type = static_cast<uint8_t>(RpcMessageType::REQUEST);
            header.m_flags = rpc_encode_flags(req.call_mode(), req.end_of_stream());
            if (!req.metadata().empty()) {
                header.m_reserved = RPC_RESERVED_METADATA;
            }
            header.m_request_id = req.request_id();
            header.m_body_length = static_cast<uint32_t>(body_sz);
            header.serialize(m_buffer.data() + write_pos);
            write_pos += RPC_HEADER_SIZE;

            if (!req.metadata().empty()) {
                uint16_t marker = rpc_htons(kRpcRequestMetadataMarker);
                uint16_t count = rpc_htons(static_cast<uint16_t>(req.metadata().size()));
                std::memcpy(m_buffer.data() + write_pos, &marker, 2);
                std::memcpy(m_buffer.data() + write_pos + 2, &count, 2);
                write_pos += 4;
                for (const auto& [k, v] : req.metadata()) {
                    uint16_t kl = rpc_htons(static_cast<uint16_t>(k.size()));
                    uint16_t vl = rpc_htons(static_cast<uint16_t>(v.size()));
                    std::memcpy(m_buffer.data() + write_pos, &kl, 2);
                    std::memcpy(m_buffer.data() + write_pos + 2, &vl, 2);
                    write_pos += 4;
                    if (!k.empty()) {
                        std::memcpy(m_buffer.data() + write_pos, k.data(), k.size());
                        write_pos += k.size();
                    }
                    if (!v.empty()) {
                        std::memcpy(m_buffer.data() + write_pos, v.data(), v.size());
                        write_pos += v.size();
                    }
                }
            }

            const uint16_t svc_len = rpc_htons(static_cast<uint16_t>(req.service_name().size()));
            std::memcpy(m_buffer.data() + write_pos, &svc_len, 2);
            write_pos += 2;
            if (!req.service_name().empty()) {
                std::memcpy(m_buffer.data() + write_pos, req.service_name().data(), req.service_name().size());
                write_pos += req.service_name().size();
            }

            const uint16_t mth_len = rpc_htons(static_cast<uint16_t>(req.method_name().size()));
            std::memcpy(m_buffer.data() + write_pos, &mth_len, 2);
            write_pos += 2;
            if (!req.method_name().empty()) {
                std::memcpy(m_buffer.data() + write_pos, req.method_name().data(), req.method_name().size());
                write_pos += req.method_name().size();
            }

            const size_t payload_sz = pv.size();
            if (payload_sz > kRpcBatchZeroCopyPayloadThreshold) {
                if (write_pos > run_start) {
                    push_iovec(m_buffer.data() + run_start, write_pos - run_start);
                }
                if (pv.segment1_len > 0) {
                    push_iovec(const_cast<char*>(pv.segment1), pv.segment1_len);
                }
                if (pv.segment2_len > 0) {
                    push_iovec(const_cast<char*>(pv.segment2), pv.segment2_len);
                }
                run_start = write_pos;
            } else {
                if (pv.segment1_len > 0) {
                    std::memcpy(m_buffer.data() + write_pos, pv.segment1, pv.segment1_len);
                    write_pos += pv.segment1_len;
                }
                if (pv.segment2_len > 0) {
                    std::memcpy(m_buffer.data() + write_pos, pv.segment2, pv.segment2_len);
                    write_pos += pv.segment2_len;
                }
            }
        }
        if (write_pos > run_start) {
            push_iovec(m_buffer.data() + run_start, write_pos - run_start);
        }
    }

    std::vector<char> m_buffer;
};

class RpcBatchResponsesWriteState : public RpcWriteStateBase<RpcAwaitableResult>
{
public:
    explicit RpcBatchResponsesWriteState(std::span<const RpcResponse> responses) {
        build_batch(responses);
    }

private:
    RpcBatchResponsesWriteState(const RpcBatchResponsesWriteState&) = delete;
    RpcBatchResponsesWriteState& operator=(const RpcBatchResponsesWriteState&) = delete;
public:
    RpcBatchResponsesWriteState(RpcBatchResponsesWriteState&&) noexcept = default;
    RpcBatchResponsesWriteState& operator=(RpcBatchResponsesWriteState&&) noexcept = default;

private:
    void build_batch(std::span<const RpcResponse> responses) {
        if (responses.empty()) {
            return;
        }
        size_t buffer_bytes = 0;
        size_t zero_copy_segments = 0;
        for (const auto& resp : responses) {
            auto valid = resp.validate_for_write();
            if (!valid.has_value()) {
                set_write_error(valid.error());
                return;
            }
            const size_t payload_sz = resp.payload_size();
            buffer_bytes += RPC_HEADER_SIZE + sizeof(uint16_t);
            if (payload_sz > kRpcBatchZeroCopyPayloadThreshold) {
                const auto pv = resp.payload_view();
                zero_copy_segments += (pv.segment1_len > 0 ? 1 : 0) + (pv.segment2_len > 0 ? 1 : 0);
            } else {
                buffer_bytes += payload_sz;
            }
        }

        m_buffer.resize(buffer_bytes);
        reserve_iovecs(1 + zero_copy_segments * 2);
        size_t write_pos = 0;
        size_t run_start = 0;

        for (const auto& resp : responses) {
            const auto pv = resp.payload_view();
            const size_t payload_sz = pv.size();
            RpcHeader header;
            header.m_type = static_cast<uint8_t>(RpcMessageType::RESPONSE);
            header.m_flags = rpc_encode_flags(resp.call_mode(), resp.end_of_stream());
            header.m_request_id = resp.request_id();
            header.m_body_length = static_cast<uint32_t>(sizeof(uint16_t) + payload_sz);
            header.serialize(m_buffer.data() + write_pos);
            write_pos += RPC_HEADER_SIZE;

            const uint16_t err_net = rpc_htons(static_cast<uint16_t>(resp.error_code()));
            std::memcpy(m_buffer.data() + write_pos, &err_net, 2);
            write_pos += 2;

            if (payload_sz > kRpcBatchZeroCopyPayloadThreshold) {
                if (write_pos > run_start) {
                    push_iovec(m_buffer.data() + run_start, write_pos - run_start);
                }
                if (pv.segment1_len > 0) {
                    push_iovec(const_cast<char*>(pv.segment1), pv.segment1_len);
                }
                if (pv.segment2_len > 0) {
                    push_iovec(const_cast<char*>(pv.segment2), pv.segment2_len);
                }
                run_start = write_pos;
            } else {
                if (pv.segment1_len > 0) {
                    std::memcpy(m_buffer.data() + write_pos, pv.segment1, pv.segment1_len);
                    write_pos += pv.segment1_len;
                }
                if (pv.segment2_len > 0) {
                    std::memcpy(m_buffer.data() + write_pos, pv.segment2, pv.segment2_len);
                    write_pos += pv.segment2_len;
                }
            }
        }
        if (write_pos > run_start) {
            push_iovec(m_buffer.data() + run_start, write_pos - run_start);
        }
    }

    std::vector<char> m_buffer;
};

}  // namespace detail

/**
 * @brief RPC请求接收等待体（使用readv）
 *
 * @details 支持超时控制的RPC请求接收协程等待体。
 * @tparam SocketType Socket类型
 */
template<typename SocketType, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class GetRpcRequestAwaitable
    : public ForwardingAwaitable<GetRpcRequestAwaitable<SocketType, Strategy>>
    , public TimeoutSupport<GetRpcRequestAwaitable<SocketType, Strategy>>
{
public:
    friend class ForwardingAwaitable<GetRpcRequestAwaitable<SocketType, Strategy>>;
    using Result = detail::RpcAwaitableResult;
    using ReadState = detail::RpcRequestReadState<Strategy>;

    /**
     * @brief 构造请求接收等待体
     * @param ring_buffer 环形缓冲区
     * @param setting 读取配置
     * @param request 输出请求对象
     * @param socket Socket引用
     */
    GetRpcRequestAwaitable(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                           const RpcReaderSetting& setting,
                           RpcRequest& request,
                           SocketType& socket)
        : m_inner(
            AwaitableBuilder<Result>::from_state_machine(
                socket.controller(),
                detail::RpcRingBufferReadMachine<ReadState>(ring_buffer, setting, request))
                .build())
    {}

    GetRpcRequestAwaitable(GetRpcRequestAwaitable&&) noexcept = default;
    GetRpcRequestAwaitable& operator=(GetRpcRequestAwaitable&&) noexcept = default;
    GetRpcRequestAwaitable(const GetRpcRequestAwaitable&) = delete;
    GetRpcRequestAwaitable& operator=(const GetRpcRequestAwaitable&) = delete;

private:
    using InnerAwaitable =
        StateMachineAwaitable<detail::RpcRingBufferReadMachine<ReadState>>;

    InnerAwaitable m_inner;  ///< 内部状态机等待体
};

/**
 * @brief RPC响应读取等待体（使用readv）
 *
 * @details 支持超时控制的RPC响应接收协程等待体。
 * @tparam SocketType Socket类型
 */
template<typename SocketType, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class GetRpcResponseAwaitable
    : public ForwardingAwaitable<GetRpcResponseAwaitable<SocketType, Strategy>>
    , public TimeoutSupport<GetRpcResponseAwaitable<SocketType, Strategy>>
{
public:
    friend class ForwardingAwaitable<GetRpcResponseAwaitable<SocketType, Strategy>>;
    using Result = detail::RpcAwaitableResult;
    using ReadState = detail::RpcResponseReadState<Strategy>;

    /**
     * @brief 构造响应接收等待体
     * @param ring_buffer 环形缓冲区
     * @param setting 读取配置
     * @param response 输出响应对象
     * @param socket Socket引用
     */
    GetRpcResponseAwaitable(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                            const RpcReaderSetting& setting,
                            RpcResponse& response,
                            SocketType& socket)
        : m_inner(
            AwaitableBuilder<Result>::from_state_machine(
                socket.controller(),
                detail::RpcRingBufferReadMachine<ReadState>(ring_buffer, setting, response))
                .build())
    {}

    GetRpcResponseAwaitable(GetRpcResponseAwaitable&&) noexcept = default;
    GetRpcResponseAwaitable& operator=(GetRpcResponseAwaitable&&) noexcept = default;
    GetRpcResponseAwaitable(const GetRpcResponseAwaitable&) = delete;
    GetRpcResponseAwaitable& operator=(const GetRpcResponseAwaitable&) = delete;

private:
    using InnerAwaitable =
        StateMachineAwaitable<detail::RpcRingBufferReadMachine<ReadState>>;

    InnerAwaitable m_inner;  ///< 内部状态机等待体
};

/**
 * @brief RPC发送请求等待体（使用writev）
 *
 * @details 支持超时控制的RPC请求发送协程等待体。
 * @tparam SocketType Socket类型
 */
template<typename SocketType>
class SendRpcRequestAwaitable
    : public ForwardingAwaitable<SendRpcRequestAwaitable<SocketType>>
    , public TimeoutSupport<SendRpcRequestAwaitable<SocketType>>
{
public:
    friend class ForwardingAwaitable<SendRpcRequestAwaitable<SocketType>>;
    using Result = detail::RpcAwaitableResult;

    /**
     * @brief 构造请求发送等待体
     * @param request 要发送的请求
     * @param socket Socket引用
     */
    SendRpcRequestAwaitable(const RpcRequest& request, SocketType& socket)
        : m_inner(
            AwaitableBuilder<Result>::from_state_machine(
                socket.controller(),
                detail::RpcWritevMachine<detail::RpcRequestWriteState>(request))
                .build())
    {}

    SendRpcRequestAwaitable(SendRpcRequestAwaitable&&) noexcept = default;
    SendRpcRequestAwaitable& operator=(SendRpcRequestAwaitable&&) noexcept = default;
    SendRpcRequestAwaitable(const SendRpcRequestAwaitable&) = delete;
    SendRpcRequestAwaitable& operator=(const SendRpcRequestAwaitable&) = delete;

private:
    using InnerAwaitable =
        StateMachineAwaitable<detail::RpcWritevMachine<detail::RpcRequestWriteState>>;

    InnerAwaitable m_inner;  ///< 内部状态机等待体
};

/**
 * @brief RPC发送响应等待体（使用writev）
 *
 * @details 支持超时控制的RPC响应发送协程等待体。
 * @tparam SocketType Socket类型
 */
template<typename SocketType>
class SendRpcResponseAwaitable
    : public ForwardingAwaitable<SendRpcResponseAwaitable<SocketType>>
    , public TimeoutSupport<SendRpcResponseAwaitable<SocketType>>
{
public:
    friend class ForwardingAwaitable<SendRpcResponseAwaitable<SocketType>>;
    using Result = detail::RpcAwaitableResult;

    /**
     * @brief 构造响应发送等待体
     * @param response 要发送的响应
     * @param socket Socket引用
     */
    SendRpcResponseAwaitable(const RpcResponse& response, SocketType& socket)
        : m_inner(
            AwaitableBuilder<Result>::from_state_machine(
                socket.controller(),
                detail::RpcWritevMachine<detail::RpcResponseWriteState>(response))
                .build())
    {}

    SendRpcResponseAwaitable(SendRpcResponseAwaitable&&) noexcept = default;
    SendRpcResponseAwaitable& operator=(SendRpcResponseAwaitable&&) noexcept = default;
    SendRpcResponseAwaitable(const SendRpcResponseAwaitable&) = delete;
    SendRpcResponseAwaitable& operator=(const SendRpcResponseAwaitable&) = delete;

private:
    using InnerAwaitable =
        StateMachineAwaitable<detail::RpcWritevMachine<detail::RpcResponseWriteState>>;

    InnerAwaitable m_inner;  ///< 内部状态机等待体
};

/**
 * @brief 发送原始数据等待体（用于流式传输）
 *
 * @details 将原始字节向量通过writev发送，支持超时控制。
 * @tparam SocketType Socket类型
 */
template<typename SocketType>
class SendRawDataAwaitable
    : public ForwardingAwaitable<SendRawDataAwaitable<SocketType>>
    , public TimeoutSupport<SendRawDataAwaitable<SocketType>>
{
public:
    friend class ForwardingAwaitable<SendRawDataAwaitable<SocketType>>;
    using Result = detail::RpcAwaitableResult;

    /**
     * @brief 构造原始数据发送等待体
     * @param data 要发送的数据（移动语义）
     * @param socket Socket引用
     */
    SendRawDataAwaitable(std::vector<char>&& data, SocketType& socket)
        : m_inner(
            AwaitableBuilder<Result>::from_state_machine(
                socket.controller(),
                detail::RpcWritevMachine<detail::RpcVectorWriteState>(std::move(data)))
                .build())
    {}

    SendRawDataAwaitable(SendRawDataAwaitable&&) noexcept = default;
    SendRawDataAwaitable& operator=(SendRawDataAwaitable&&) noexcept = default;
    SendRawDataAwaitable(const SendRawDataAwaitable&) = delete;
    SendRawDataAwaitable& operator=(const SendRawDataAwaitable&) = delete;

private:
    using InnerAwaitable =
        StateMachineAwaitable<detail::RpcWritevMachine<detail::RpcVectorWriteState>>;

    InnerAwaitable m_inner;  ///< 内部状态机等待体
};

/**
 * @brief 读取消息头等待体（用于流式传输）
 *
 * @details 仅读取RPC消息头的协程等待体，支持超时控制。
 * @tparam SocketType Socket类型
 */
template<typename SocketType, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class GetRpcHeaderAwaitable
    : public ForwardingAwaitable<GetRpcHeaderAwaitable<SocketType, Strategy>>
    , public TimeoutSupport<GetRpcHeaderAwaitable<SocketType, Strategy>>
{
public:
    friend class ForwardingAwaitable<GetRpcHeaderAwaitable<SocketType, Strategy>>;
    using Result = detail::RpcAwaitableResult;
    using ReadState = detail::RpcHeaderReadState<Strategy>;

    /**
     * @brief 构造消息头读取等待体
     * @param ring_buffer 环形缓冲区
     * @param header 输出消息头
     * @param socket Socket引用
     */
    GetRpcHeaderAwaitable(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer, RpcHeader& header, SocketType& socket)
        : m_inner(
            AwaitableBuilder<Result>::from_state_machine(
                socket.controller(),
                detail::RpcRingBufferReadMachine<ReadState>(ring_buffer, header))
                .build())
    {}

    GetRpcHeaderAwaitable(GetRpcHeaderAwaitable&&) noexcept = default;
    GetRpcHeaderAwaitable& operator=(GetRpcHeaderAwaitable&&) noexcept = default;
    GetRpcHeaderAwaitable(const GetRpcHeaderAwaitable&) = delete;
    GetRpcHeaderAwaitable& operator=(const GetRpcHeaderAwaitable&) = delete;

private:
    using InnerAwaitable =
        StateMachineAwaitable<detail::RpcRingBufferReadMachine<ReadState>>;

    InnerAwaitable m_inner;  ///< 内部状态机等待体
};

/**
 * @brief 读取消息体等待体（用于流式传输）
 *
 * @details 读取指定长度消息体的协程等待体，支持超时控制。
 * @tparam SocketType Socket类型
 */
template<typename SocketType, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class GetRpcBodyAwaitable
    : public ForwardingAwaitable<GetRpcBodyAwaitable<SocketType, Strategy>>
    , public TimeoutSupport<GetRpcBodyAwaitable<SocketType, Strategy>>
{
public:
    friend class ForwardingAwaitable<GetRpcBodyAwaitable<SocketType, Strategy>>;
    using Result = detail::RpcAwaitableResult;
    using ReadState = detail::RpcBodyReadState<Strategy>;

    /**
     * @brief 构造消息体读取等待体
     * @param ring_buffer 环形缓冲区
     * @param body 输出缓冲区
     * @param body_len 要读取的体长度
     * @param socket Socket引用
     */
    GetRpcBodyAwaitable(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer, char* body, size_t body_len, SocketType& socket)
        : m_inner(
            AwaitableBuilder<Result>::from_state_machine(
                socket.controller(),
                detail::RpcRingBufferReadMachine<ReadState>(ring_buffer, body, body_len))
                .build())
    {}

    GetRpcBodyAwaitable(GetRpcBodyAwaitable&&) noexcept = default;
    GetRpcBodyAwaitable& operator=(GetRpcBodyAwaitable&&) noexcept = default;
    GetRpcBodyAwaitable(const GetRpcBodyAwaitable&) = delete;
    GetRpcBodyAwaitable& operator=(const GetRpcBodyAwaitable&) = delete;

private:
    using InnerAwaitable =
        StateMachineAwaitable<detail::RpcRingBufferReadMachine<ReadState>>;

    InnerAwaitable m_inner;  ///< 内部状态机等待体
};

/**
 * @brief 通用环形缓冲状态机读取等待体（零堆分配值内联）
 */
template<typename ReadStateT>
class RpcRingReadStateAwaitable
    : public ForwardingAwaitable<RpcRingReadStateAwaitable<ReadStateT>>
    , public TimeoutSupport<RpcRingReadStateAwaitable<ReadStateT>>
{
public:
    friend class ForwardingAwaitable<RpcRingReadStateAwaitable<ReadStateT>>;
    using Result = typename ReadStateT::ResultType;

    template<typename... Args>
    explicit RpcRingReadStateAwaitable(IOController* controller, Args&&... args)
        : m_inner(
            AwaitableBuilder<Result>::from_state_machine(
                controller,
                detail::RpcRingBufferReadMachine<ReadStateT>(std::forward<Args>(args)...))
                .build()) {}

    RpcRingReadStateAwaitable(RpcRingReadStateAwaitable&&) noexcept = default;
    RpcRingReadStateAwaitable& operator=(RpcRingReadStateAwaitable&&) noexcept = default;
    RpcRingReadStateAwaitable(const RpcRingReadStateAwaitable&) = delete;
    RpcRingReadStateAwaitable& operator=(const RpcRingReadStateAwaitable&) = delete;

private:
    using InnerAwaitable = StateMachineAwaitable<detail::RpcRingBufferReadMachine<ReadStateT>>;
    InnerAwaitable m_inner;
};

template<typename SocketType,
         typename Visitor,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using GetRpcRequestsAwaitable =
    RpcRingReadStateAwaitable<detail::RpcRequestsReadState<Visitor, Strategy>>;

template<typename SocketType,
         typename Visitor,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using GetRpcResponsesAwaitable =
    RpcRingReadStateAwaitable<detail::RpcResponsesReadState<Visitor, Strategy>>;

/**
 * @brief 零堆分配底层完整写等待体适配器（直接包裹 Socket::write_all / writev_all）
 */
template<typename InnerAwaitableT>
class SendRpcExactWriteAwaitable
    : public ForwardingAwaitable<SendRpcExactWriteAwaitable<InnerAwaitableT>>
    , public TimeoutSupport<SendRpcExactWriteAwaitable<InnerAwaitableT>>
{
    using Base = ForwardingAwaitable<SendRpcExactWriteAwaitable<InnerAwaitableT>>;
public:
    friend class ForwardingAwaitable<SendRpcExactWriteAwaitable<InnerAwaitableT>>;
    static constexpr bool kSupportsPostSuspendTimeoutBind =
        requires { requires InnerAwaitableT::kSupportsPostSuspendTimeoutBind; };

    explicit SendRpcExactWriteAwaitable(InnerAwaitableT&& inner) noexcept(
        std::is_nothrow_move_constructible_v<InnerAwaitableT>)
        : m_inner(std::move(inner)) {}

    SendRpcExactWriteAwaitable(SendRpcExactWriteAwaitable&&) noexcept = default;
    SendRpcExactWriteAwaitable& operator=(SendRpcExactWriteAwaitable&&) noexcept = default;
    SendRpcExactWriteAwaitable(const SendRpcExactWriteAwaitable&) = delete;
    SendRpcExactWriteAwaitable& operator=(const SendRpcExactWriteAwaitable&) = delete;

    void mark_timeout() noexcept {
        m_timed_out = true;
        if constexpr (requires(InnerAwaitableT& inner) { inner.mark_timeout(); }) {
            m_inner.mark_timeout();
        }
    }

    detail::RpcAwaitableResult await_resume() {
        if (m_timed_out) {
            (void)m_inner.await_resume();
            return std::unexpected(
                RpcError::from(IOError(kTimeout, 0), RpcErrorCode::kInternalError));
        }
        auto res = m_inner.await_resume();
        if (!res.has_value()) {
            if constexpr (std::is_same_v<std::remove_cvref_t<decltype(res.error())>, IOError>) {
                return std::unexpected(
                    RpcError::from(res.error(), RpcErrorCode::kInternalError));
            } else {
                return std::unexpected(
                    RpcError(RpcErrorCode::kInternalError, res.error().message()));
            }
        }
        return true;
    }

    using Base::bind_timeout_timer;
    using Base::bind_inline_timeout_timer;
    using Base::cancel_bound_timeout_timer;

private:
    InnerAwaitableT m_inner;
    bool m_timed_out = false;
};

template<typename SocketType, typename WriteStateT>
class SendRpcWriteStateAwaitable
    : public ForwardingAwaitable<SendRpcWriteStateAwaitable<SocketType, WriteStateT>>
    , public TimeoutSupport<SendRpcWriteStateAwaitable<SocketType, WriteStateT>>
{
public:
    friend class ForwardingAwaitable<SendRpcWriteStateAwaitable<SocketType, WriteStateT>>;
    using Result = detail::RpcAwaitableResult;

    template<typename... Args>
    explicit SendRpcWriteStateAwaitable(SocketType& socket, Args&&... args)
        : m_inner(
            AwaitableBuilder<Result>::from_state_machine(
                socket.controller(),
                detail::RpcWritevMachine<WriteStateT>(std::forward<Args>(args)...))
                .build()) {}

    SendRpcWriteStateAwaitable(SendRpcWriteStateAwaitable&&) noexcept = default;
    SendRpcWriteStateAwaitable& operator=(SendRpcWriteStateAwaitable&&) noexcept = default;
    SendRpcWriteStateAwaitable(const SendRpcWriteStateAwaitable&) = delete;
    SendRpcWriteStateAwaitable& operator=(const SendRpcWriteStateAwaitable&) = delete;

private:
    using InnerAwaitable = StateMachineAwaitable<detail::RpcWritevMachine<WriteStateT>>;
    InnerAwaitable m_inner;
};

/**
 * @brief RPC读取器模板类
 *
 * @details 提供从连接中读取RPC请求、响应、消息头和消息体的接口。
 * @tparam SocketType Socket类型
 */
template<typename SocketType, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RpcReaderImpl
{
public:
    using GetHeaderAwaitable = GetRpcHeaderAwaitable<SocketType, Strategy>;  ///< 消息头读取等待体类型
    using GetBodyAwaitable = GetRpcBodyAwaitable<SocketType, Strategy>;      ///< 消息体读取等待体类型

    /**
     * @brief 构造读取器
     * @param ring_buffer 环形缓冲区
     * @param setting 读取配置
     * @param socket Socket引用
     */
    RpcReaderImpl(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer, const RpcReaderSetting& setting, SocketType& socket)
        : m_ring_buffer(ring_buffer)
        , m_setting(setting)
        , m_socket(socket)
    {
    }

private:
    RpcReaderImpl(const RpcReaderImpl&) = delete;
    RpcReaderImpl& operator=(const RpcReaderImpl&) = delete;
public:

    RpcReaderImpl(RpcReaderImpl&& other) noexcept
        : m_ring_buffer(other.m_ring_buffer)
        , m_setting(other.m_setting)
        , m_socket(other.m_socket)
    {
    }

    RpcReaderImpl& operator=(RpcReaderImpl&&) = delete;

    /**
     * @brief 获取RPC请求
     * @param request 输出请求对象
     * @return 等待体，co_await返回后表示请求已完整解析
     */
    GetRpcRequestAwaitable<SocketType, Strategy> get_request(RpcRequest& request) {
        return GetRpcRequestAwaitable<SocketType, Strategy>(m_ring_buffer, m_setting, request, m_socket);
    }

    /**
     * @brief 获取RPC响应
     * @param response 输出响应对象
     * @return 等待体
     */
    GetRpcResponseAwaitable<SocketType, Strategy> get_response(RpcResponse& response) {
        return GetRpcResponseAwaitable<SocketType, Strategy>(m_ring_buffer, m_setting, response, m_socket);
    }

    /**
     * @brief 批量零拷贝接收当前缓冲内所有完整 RPC 请求
     */
    template<typename Visitor>
        requires detail::RpcRequestViewVisitor<std::decay_t<Visitor>>
    GetRpcRequestsAwaitable<SocketType, std::decay_t<Visitor>, Strategy> get_requests(Visitor&& visitor) {
        return GetRpcRequestsAwaitable<SocketType, std::decay_t<Visitor>, Strategy>(
            m_socket.controller(), m_ring_buffer, m_setting, std::forward<Visitor>(visitor));
    }

    /**
     * @brief 批量零拷贝接收当前缓冲内所有完整 RPC 响应
     */
    template<typename Visitor>
        requires detail::RpcResponseViewVisitor<std::decay_t<Visitor>>
    GetRpcResponsesAwaitable<SocketType, std::decay_t<Visitor>, Strategy> get_responses(Visitor&& visitor) {
        return GetRpcResponsesAwaitable<SocketType, std::decay_t<Visitor>, Strategy>(
            m_socket.controller(), m_ring_buffer, m_setting, std::forward<Visitor>(visitor));
    }

    /**
     * @brief 获取消息头（用于流式传输）
     * @param header 头部对象
     * @return GetHeaderAwaitable 等待体，通过 co_await 执行并取得操作结果
     */
    GetHeaderAwaitable get_header(RpcHeader& header) {
        return GetHeaderAwaitable(m_ring_buffer, header, m_socket);
    }

    /**
     * @brief 获取消息体（用于流式传输）
     * @param body 消息体
     * @param body_len 消息体字节数
     * @return GetBodyAwaitable 等待体，通过 co_await 执行并取得操作结果
     */
    GetBodyAwaitable get_body(char* body, size_t body_len) {
        return GetBodyAwaitable(m_ring_buffer, body, body_len, m_socket);
    }

private:
    RingBuffer<Strategy, std::dynamic_extent>& m_ring_buffer;    ///< 环形缓冲区引用
    const RpcReaderSetting& m_setting;      ///< 读取配置引用
    SocketType& m_socket;                   ///< Socket引用
};

/**
 * @brief RPC写入器模板类
 *
 * @details 提供向连接中发送RPC请求、响应和原始数据的接口。
 * @tparam SocketType Socket类型
 */
template<typename SocketType>
class RpcWriterImpl
{
public:
    using SendRawAwaitable = SendRawDataAwaitable<SocketType>;  ///< 原始数据发送等待体类型

    /**
     * @brief 构造写入器
     * @param setting 写入配置
     * @param socket Socket引用
     */
    RpcWriterImpl(const RpcWriterSetting& setting, SocketType& socket)
        : m_setting(setting)
        , m_socket(socket)
    {
    }

private:
    RpcWriterImpl(const RpcWriterImpl&) = delete;
    RpcWriterImpl& operator=(const RpcWriterImpl&) = delete;
public:

    RpcWriterImpl(RpcWriterImpl&& other) noexcept
        : m_setting(other.m_setting)
        , m_socket(other.m_socket)
    {
    }

    RpcWriterImpl& operator=(RpcWriterImpl&&) = delete;

    /**
     * @brief 发送RPC请求
     * @param request 请求对象
     * @return 等待体
     */
    SendRpcRequestAwaitable<SocketType> send_request(const RpcRequest& request) {
        return SendRpcRequestAwaitable<SocketType>(request, m_socket);
    }

    /**
     * @brief 批量发送 RPC 请求（单次 writev 聚合/零拷贝写出）
     * @note 调用方需保证 requests span 及关联借用 payload 在 co_await 完成前保持有效
     */
    auto send_requests(std::span<const RpcRequest> requests) {
        return SendRpcWriteStateAwaitable<SocketType, detail::RpcBatchRequestsWriteState>(
            m_socket, requests);
    }

    /**
     * @brief 发送RPC响应
     * @param response 响应对象
     * @return 等待体
     */
    SendRpcResponseAwaitable<SocketType> send_response(const RpcResponse& response) {
        return SendRpcResponseAwaitable<SocketType>(response, m_socket);
    }

    /**
     * @brief 批量发送 RPC 响应（单次 writev 聚合/零拷贝写出）
     * @note 调用方需保证 responses span 及关联借用 payload 在 co_await 完成前保持有效
     */
    auto send_responses(std::span<const RpcResponse> responses) {
        return SendRpcWriteStateAwaitable<SocketType, detail::RpcBatchResponsesWriteState>(
            m_socket, responses);
    }

    /**
     * @brief 发送原始数据（拷贝持有）
     */
    SendRawAwaitable send_raw(const char* data, size_t len) {
        std::vector<char> buf(data, data + len);
        return SendRawAwaitable(std::move(buf), m_socket);
    }

    SendRawAwaitable send_raw(const std::string& data) {
        return send_raw(data.data(), data.size());
    }

    /**
     * @brief 发送原始数据（移动持有，0 拷贝）
     */
    SendRawAwaitable send_raw(std::vector<char>&& data) {
        return SendRawAwaitable(std::move(data), m_socket);
    }

    auto send_raw(std::string&& data) {
        return SendRpcWriteStateAwaitable<SocketType, detail::RpcStringWriteState>(
            m_socket, std::move(data));
    }

    /**
     * @brief 零拷贝、零堆分配借用发送单段原始字节视图
     * @note 调用方需保证视图底层存储在 co_await 完成前有效
     */
    template<std::same_as<std::string_view> View>
    auto send_raw(View data) {
        auto inner = m_socket.write_all(data);
        return SendRpcExactWriteAwaitable<decltype(inner)>(std::move(inner));
    }

    /**
     * @brief 批量零拷贝、零堆分配借用发送多段原始字节视图
     * @note 调用方需保证 buffers 及各段底层存储在 co_await 完成前有效
     */
    auto send_raw(std::span<const std::string_view> buffers) {
        auto inner = m_socket.write_all(buffers);
        return SendRpcExactWriteAwaitable<decltype(inner)>(std::move(inner));
    }

private:
    const RpcWriterSetting& m_setting;  ///< 写入配置引用
    SocketType& m_socket;               ///< Socket引用
};

/// @brief RPC读取器类型别名（AsyncTcpSocket）
using RpcReader = RpcReaderImpl<AsyncTcpSocket>;
/// @brief RPC写入器类型别名（AsyncTcpSocket）
using RpcWriter = RpcWriterImpl<AsyncTcpSocket>;

/**
 * @brief RPC连接模板类
 *
 * @details 封装TCP连接，使用RingBuffer配合readv/writev提供高效IO。
 */
template<typename SocketType, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RpcConnImpl
{
public:
    static constexpr size_t kDefaultRingBufferSize = kDefaultRpcRingBufferSize;

    /**
     * @brief 从已有socket构造（服务端使用）
     * @param handle 句柄
     * @param reader_setting 读取器配置
     * @param writer_setting 写入器配置
     * @param ring_buffer_size 环形缓冲区字节数
     */
    explicit RpcConnImpl(GHandle handle, const RpcReaderSetting& reader_setting = {},
                         const RpcWriterSetting& writer_setting = {},
                         size_t ring_buffer_size = kDefaultRingBufferSize)
        : m_socket(handle)
        , m_ring_buffer(normalize_ring_buffer_size(ring_buffer_size))
        , m_reader_setting(reader_setting)
        , m_writer_setting(writer_setting)
    {
        if (auto non_block = m_socket.option().handle_non_block(); !non_block) {
            RPC_LOG_ERROR("[conn] [non-block-failed]", "fd={} msg={}",
                          handle.fd, non_block.error().message());
        }
    }

    /**
     * @brief 创建新连接（客户端使用）
     * @param type IP 地址类型
     * @param reader_setting 读取器配置
     * @param writer_setting 写入器配置
     * @param ring_buffer_size 环形缓冲区字节数
     */
    explicit RpcConnImpl(IPType type = IPType::IPV4,
                         const RpcReaderSetting& reader_setting = {},
                         const RpcWriterSetting& writer_setting = {},
                         size_t ring_buffer_size = kDefaultRingBufferSize)
        : m_socket(type)
        , m_ring_buffer(normalize_ring_buffer_size(ring_buffer_size))
        , m_reader_setting(reader_setting)
        , m_writer_setting(writer_setting)
    {
        if (auto non_block = m_socket.option().handle_non_block(); !non_block) {
            RPC_LOG_ERROR("[conn] [non-block-failed]", "msg={}", non_block.error().message());
        }
    }

    ~RpcConnImpl() = default;

    // 禁止拷贝
    RpcConnImpl(const RpcConnImpl&) = delete;
    RpcConnImpl& operator=(const RpcConnImpl&) = delete;

    // 允许移动
    RpcConnImpl(RpcConnImpl&&) = default;
    RpcConnImpl& operator=(RpcConnImpl&&) = default;

    /**
     * @brief 连接到服务器
     * @param host 目标主机地址
     * @return ConnectAwaitable 等待体，通过 co_await 执行并取得操作结果
     */
    ConnectAwaitable connect(const Host& host) {
        return m_socket.connect(host);
    }

    /**
     * @brief 获取读取器
     * @return 绑定当前连接的读取器
     */
    RpcReaderImpl<SocketType, Strategy> get_reader() {
        return RpcReaderImpl<SocketType, Strategy>(m_ring_buffer, m_reader_setting, m_socket);
    }

    /**
     * @brief 获取写入器
     * @return 绑定当前连接的写入器
     */
    RpcWriterImpl<SocketType> get_writer() {
        return RpcWriterImpl<SocketType>(m_writer_setting, m_socket);
    }

    /**
     * @brief 获取底层socket
     * @return SocketType& 引用
     */
    SocketType& socket() { return m_socket; }

    /**
     * @brief 获取RingBuffer
     * @return RingBuffer<Strategy, std::dynamic_extent>& 引用
     */
    RingBuffer<Strategy, std::dynamic_extent>& ring_buffer() { return m_ring_buffer; }

    /**
     * @brief 关闭连接
     * @return CloseAwaitable 等待体，通过 co_await 执行并取得操作结果
     */
    CloseAwaitable close() {
        return m_socket.close();
    }

private:
    /// @brief 归一化环形缓冲区大小，0替换为默认值
    /// @param ring_buffer_size 环形缓冲区字节数
    /// @return 对应的大小或数量
    static size_t normalize_ring_buffer_size(size_t ring_buffer_size) {
        return ring_buffer_size == 0 ? kDefaultRingBufferSize : ring_buffer_size;
    }

    SocketType m_socket;                        ///< 底层Socket
    RingBuffer<Strategy, std::dynamic_extent> m_ring_buffer;         ///< 环形缓冲区
    RpcReaderSetting m_reader_setting;          ///< 读取配置
    RpcWriterSetting m_writer_setting;          ///< 写入配置
};

/// @brief RPC连接类型别名（AsyncTcpSocket）
using RpcConn = RpcConnImpl<AsyncTcpSocket>;

} // namespace galay::rpc

#endif // GALAY_RPC_CONN_H
