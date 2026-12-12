/**
 * @file rpc_stream.h
 * @brief RPC双向流支持
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 提供双向流式RPC调用支持，参考 galay-http WebSocket 的设计模式。
 *
 * 使用方式（单次co_await等待完整发送/接收）：
 * @code
 * // 客户端双向流
 * Task<void> bi_stream_example(RpcStream& stream) {
 *     auto& writer = stream.get_writer();
 *     auto& reader = stream.get_reader();
 *
 *     // 发送消息（内部会自动续发直到完成）
 *     auto send_result = co_await writer.send_data("Hello");
 *     if (!send_result) {
 *         co_return;
 *     }
 *
 *     // 接收消息（内部会自动续读直到完整消息）
 *     StreamMessage msg;
 *     auto recv_result = co_await reader.get_message(msg);
 *     if (!recv_result) {
 *         co_return;
 *     }
 *     std::cout << "Received: " << msg.payload_str() << "\n";
 *
 *     // 结束流
 *     auto end_result = co_await writer.send_end();
 *     if (!end_result) {
 *         co_return;
 *     }
 * }
 * @endcode
 */

#ifndef GALAY_RPC_STREAM_H
#define GALAY_RPC_STREAM_H

#include "rpc_conn.h"
#include "../../galay-utils/buffer/ring_buffer_scanner.hpp"
#include "../protoc/rpc_message.h"
#include "../protoc/rpc_base.h"
#include "../protoc/rpc_error.h"
#include <array>
#include <concepts>
#include <cstring>
#include <expected>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace galay::rpc
{

using namespace galay::kernel;
using ::galay::utils::RingBufferBackendStrategy;
using ::galay::utils::RingBuffer;

/**
 * @brief 流帧边界配置
 */
struct RpcStreamLimits {
    size_t max_frame_bytes = RPC_MAX_BODY_SIZE;  ///< 单个STREAM_DATA/INIT帧body上限
};

/**
 * @brief RPC 流消息零拷贝视图（仅在同步回调生命周期内有效）
 */
struct StreamMessageView {
    uint32_t stream_id = 0;
    RpcMessageType message_type = RpcMessageType::STREAM_DATA;
    bool is_end = false;
    std::string_view payload;

    bool try_parse_init_route(std::string_view& out_service,
                              std::string_view& out_method) const noexcept {
        if (payload.size() < 4) {
            return false;
        }
        uint16_t svc_len = 0;
        std::memcpy(&svc_len, payload.data(), 2);
        svc_len = rpc_ntohs(svc_len);
        if (2 + static_cast<size_t>(svc_len) + 2 > payload.size()) {
            return false;
        }
        uint16_t mth_len = 0;
        std::memcpy(&mth_len, payload.data() + 2 + svc_len, 2);
        mth_len = rpc_ntohs(mth_len);
        if (2 + static_cast<size_t>(svc_len) + 2 + static_cast<size_t>(mth_len) > payload.size()) {
            return false;
        }
        out_service = payload.substr(2, svc_len);
        out_method = payload.substr(4 + svc_len, mth_len);
        return true;
    }
};

/**
 * @brief 流消息
 *
 * @details 流式RPC中的消息单元，包含流ID、payload和消息类型。
 *          支持自有缓冲和零拷贝借用两种payload模式。
 */
class StreamMessage {
public:
    StreamMessage() = default;

private:
    StreamMessage(const StreamMessage&) = delete;
    StreamMessage& operator=(const StreamMessage&) = delete;
public:

    StreamMessage(StreamMessage&& other) noexcept
    {
        move_from(std::move(other));
    }

    StreamMessage& operator=(StreamMessage&& other) noexcept
    {
        if (this != &other) {
            move_from(std::move(other));
        }
        return *this;
    }

    /**
     * @brief 构造流消息
     * @param stream_id 流ID
     * @param data payload数据
     * @param len payload长度
     */
    StreamMessage(uint32_t stream_id, const char* data, size_t len)
        : m_stream_id(stream_id)
        , m_is_end(false)
    {
        if (data != nullptr && len > 0) {
            payload(data, len);
        }
    }

    /**
     * @brief 显式深拷贝流消息
     * @return 持有独立payload缓冲的新消息
     *
     * @note 借用payload会被复制为自有缓冲，避免clone结果继续依赖外部内存。
     */
    StreamMessage clone() const {
        StreamMessage copy;
        copy.m_stream_id = m_stream_id;
        copy.m_is_end = m_is_end;
        copy.m_msg_type = m_msg_type;
        copy.copy_payload_from_view(payload_view());
        return copy;
    }

    /// @brief 获取流ID
    /// @return 当前流的标识符
    uint32_t stream_id() const { return m_stream_id; }
    /// @brief 设置流ID
    /// @param id 标识符
    /// @return 无返回值
    void stream_id(uint32_t id) { m_stream_id = id; }

    const std::vector<char>& payload() const {
        materialize_payload_if_needed();
        return m_payload;
    }
    size_t payload_size() const {
        return m_payload_owned ? m_payload.size() : m_payload_view.size();
    }
    /**
     * @brief 获取当前 payload 视图
     * @return 若消息持有自有缓冲则返回单段视图；若消息借用外部内存则返回对应借用视图
     *
     * @note 借用视图的生命周期由外部内存决定；若需要长期持有，请调用 `payload()` /
     *       `payload_str()` 触发实体化副本。
     */
    RpcPayloadView payload_view() const {
        if (m_payload_owned) {
            return RpcPayloadView{
                m_payload.data(),
                m_payload.size(),
                nullptr,
                0
            };
        }
        return m_payload_view;
    }
    std::string payload_str() const {
        materialize_payload_if_needed();
        return std::string(m_payload.begin(), m_payload.end());
    }
    bool payload_equals(std::string_view expected) const {
        const auto view = payload_view();
        if (view.size() != expected.size()) {
            return false;
        }
        if (view.segment1_len > 0 &&
            std::memcmp(view.segment1, expected.data(), view.segment1_len) != 0) {
            return false;
        }
        if (view.segment2_len > 0 &&
            std::memcmp(view.segment2,
                        expected.data() + view.segment1_len,
                        view.segment2_len) != 0) {
            return false;
        }
        return true;
    }

    void payload(const char* data, size_t len) {
        m_payload.assign(data, data + len);
        m_payload_owned = true;
        m_payload_view = RpcPayloadView{
            m_payload.data(),
            m_payload.size(),
            nullptr,
            0
        };
    }
    /// @brief 设置payload（字符串拷贝模式）
    /// @param data 输入数据引用
    /// @return 无返回值
    void payload(const std::string& data) {
        m_payload.assign(data.begin(), data.end());
        m_payload_owned = true;
        m_payload_view = RpcPayloadView{
            m_payload.data(),
            m_payload.size(),
            nullptr,
            0
        };
    }
    /// @brief 设置payload（移动模式）
    void payload(std::vector<char>&& data) {
        m_payload = std::move(data);
        m_payload_owned = true;
        m_payload_view = RpcPayloadView{
            m_payload.data(),
            m_payload.size(),
            nullptr,
            0
        };
    }
    /// @brief 从 iovec 数组中直接拷入自有 payload 缓冲（复用已有容量）
    bool assign_payload_from_iovecs(std::span<const struct iovec> iovecs,
                                    size_t src_offset,
                                    size_t bytes) {
        m_payload.resize(bytes);
        if (bytes > 0 && !detail::copy_from_iovecs(iovecs, src_offset, m_payload.data(), bytes)) {
            m_payload.clear();
            m_payload_view = RpcPayloadView{};
            m_payload_owned = true;
            return false;
        }
        m_payload_owned = true;
        m_payload_view = RpcPayloadView{
            m_payload.data(),
            m_payload.size(),
            nullptr,
            0
        };
        return true;
    }
    /**
     * @brief 设置借用型 payload 视图
     * @param view 外部 payload 视图
     *
     * @return 无返回值
     * @note 调用方必须保证 `view` 指向的内存在消息被消费完成前保持有效；
     *       如需脱离外部缓冲长期持有，请改用 `payload(...)`。
     */
    void payload_view(const RpcPayloadView& view) {
        m_payload.clear();
        m_payload_view = view;
        m_payload_owned = false;
    }

    /// @brief 判断是否为流结束帧
    /// @return 满足所检查条件时返回 true，否则返回 false
    bool is_end() const { return m_is_end; }
    /// @brief 设置流结束标志
    /// @param end 结束位置
    /// @return 无返回值
    void set_end(bool end = true) { m_is_end = end; }

    /// @brief 获取消息类型
    /// @return 当前消息的协议类型
    RpcMessageType message_type() const { return m_msg_type; }
    /// @brief 设置消息类型
    /// @param type 类型
    /// @return 无返回值
    void message_type(RpcMessageType type) { m_msg_type = type; }

    /**
     * @brief 序列化流消息
     * @param type 类型
     * @return 序列化后的消息字节
     */
    std::vector<char> serialize(RpcMessageType type) const {
        const RpcPayloadView payload_view = this->payload_view();
        size_t body_size = payload_view.size();
        std::vector<char> buffer(RPC_HEADER_SIZE + body_size);

        RpcHeader header;
        header.m_type = static_cast<uint8_t>(type);
        header.m_request_id = m_stream_id;
        header.m_body_length = static_cast<uint32_t>(body_size);
        header.serialize(buffer.data());

        size_t offset = RPC_HEADER_SIZE;
        if (payload_view.segment1_len > 0) {
            std::memcpy(buffer.data() + offset, payload_view.segment1, payload_view.segment1_len);
            offset += payload_view.segment1_len;
        }
        if (payload_view.segment2_len > 0) {
            std::memcpy(buffer.data() + offset, payload_view.segment2, payload_view.segment2_len);
        }

        return buffer;
    }

    /**
     * @brief 反序列化流消息体
     * @param body 消息体
     * @param length 缓冲区字节数
     * @return 消息体解析成功时返回 true，否则返回 false
     */
    bool deserialize_body(const char* body, size_t length) {
        if (length > 0) {
            payload(body, length);
        } else {
            m_payload.clear();
            m_payload_view = RpcPayloadView{};
            m_payload_owned = true;
        }
        return true;
    }

    /**
     * @brief 校验流帧大小限制
     * @param limits 流帧限制
     * @return 成功或RESOURCE_EXHAUSTED
     */
    std::expected<void, RpcError> validate(const RpcStreamLimits& limits) const {
        if (payload_size() > limits.max_frame_bytes) {
            return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                            "RPC stream frame limit exceeded"));
        }
        return {};
    }

private:
    void move_from(StreamMessage&& other) noexcept {
        m_stream_id = other.m_stream_id;
        m_payload = std::move(other.m_payload);
        m_payload_view = other.m_payload_view;
        m_payload_owned = other.m_payload_owned;
        m_is_end = other.m_is_end;
        m_msg_type = other.m_msg_type;
        update_owned_payload_view();
        other.reset_moved_payload();
    }

    void update_owned_payload_view() const {
        if (!m_payload_owned) {
            return;
        }
        m_payload_view = RpcPayloadView{
            m_payload.data(),
            m_payload.size(),
            nullptr,
            0
        };
    }

    void reset_moved_payload() noexcept {
        m_payload.clear();
        m_payload_view = RpcPayloadView{};
        m_payload_owned = true;
    }

    void copy_payload_from_view(const RpcPayloadView& view) {
        const size_t total = view.size();
        m_payload.resize(total);
        size_t offset = 0;
        if (view.segment1_len > 0) {
            std::memcpy(m_payload.data(), view.segment1, view.segment1_len);
            offset += view.segment1_len;
        }
        if (view.segment2_len > 0) {
            std::memcpy(m_payload.data() + offset, view.segment2, view.segment2_len);
        }
        m_payload_owned = true;
        update_owned_payload_view();
    }

    void materialize_payload_if_needed() const {
        if (m_payload_owned) {
            return;
        }

        const size_t total = m_payload_view.size();
        m_payload.resize(total);
        size_t offset = 0;
        if (m_payload_view.segment1_len > 0) {
            std::memcpy(m_payload.data(), m_payload_view.segment1, m_payload_view.segment1_len);
            offset += m_payload_view.segment1_len;
        }
        if (m_payload_view.segment2_len > 0) {
            std::memcpy(m_payload.data() + offset, m_payload_view.segment2, m_payload_view.segment2_len);
        }

        m_payload_view = RpcPayloadView{
            m_payload.data(),
            m_payload.size(),
            nullptr,
            0
        };
        m_payload_owned = true;
    }

private:
    uint32_t m_stream_id = 0;                       ///< 流ID
    mutable std::vector<char> m_payload;            ///< payload缓冲区
    mutable RpcPayloadView m_payload_view{};        ///< payload零拷贝视图
    mutable bool m_payload_owned = true;            ///< 是否拥有payload数据
    bool m_is_end = false;                          ///< 流结束标志
    RpcMessageType m_msg_type = RpcMessageType::STREAM_DATA;  ///< 消息类型
};

/**
 * @brief 流初始化请求
 *
 * @details 流会话建立时的初始化帧，携带服务名和方法名用于路由。
 */
class StreamInitRequest {
public:
    StreamInitRequest() = default;

    /**
     * @brief 构造流初始化请求
     * @param stream_id 流ID
     * @param service 服务名
     * @param method 方法名
     */
    StreamInitRequest(uint32_t stream_id, std::string_view service, std::string_view method)
        : m_stream_id(stream_id)
        , m_service_name(service)
        , m_method_name(method) {}

    /// @brief 获取流ID
    /// @return 当前流的标识符
    uint32_t stream_id() const { return m_stream_id; }
    /// @brief 设置流ID
    /// @param id 标识符
    /// @return 无返回值
    void stream_id(uint32_t id) { m_stream_id = id; }
    /// @brief 获取服务名
    /// @return const std::string& 只读引用
    const std::string& service_name() const { return m_service_name; }
    /// @brief 设置服务名
    /// @param name 名称
    /// @return 无返回值
    void service_name(std::string_view name) { m_service_name = name; }
    /// @brief 获取方法名
    /// @return const std::string& 只读引用
    const std::string& method_name() const { return m_method_name; }
    /// @brief 设置方法名
    /// @param name 名称
    /// @return 无返回值
    void method_name(std::string_view name) { m_method_name = name; }

    std::vector<char> serialize() const {
        size_t body_size = 2 + m_service_name.size() + 2 + m_method_name.size();
        std::vector<char> buffer(RPC_HEADER_SIZE + body_size);

        RpcHeader header;
        header.m_type = static_cast<uint8_t>(RpcMessageType::STREAM_INIT);
        header.m_request_id = m_stream_id;
        header.m_body_length = static_cast<uint32_t>(body_size);
        header.serialize(buffer.data());

        char* body = buffer.data() + RPC_HEADER_SIZE;
        size_t offset = 0;

        uint16_t service_len = rpc_htons(static_cast<uint16_t>(m_service_name.size()));
        std::memcpy(body + offset, &service_len, 2);
        offset += 2;
        std::memcpy(body + offset, m_service_name.data(), m_service_name.size());
        offset += m_service_name.size();

        uint16_t method_len = rpc_htons(static_cast<uint16_t>(m_method_name.size()));
        std::memcpy(body + offset, &method_len, 2);
        offset += 2;
        std::memcpy(body + offset, m_method_name.data(), m_method_name.size());

        return buffer;
    }

    bool deserialize_body(const char* body, size_t length) {
        if (length < 4) return false;

        size_t offset = 0;

        uint16_t service_len;
        std::memcpy(&service_len, body + offset, 2);
        service_len = rpc_ntohs(service_len);
        offset += 2;

        if (offset + service_len > length) return false;
        m_service_name.assign(body + offset, service_len);
        offset += service_len;

        if (offset + 2 > length) return false;
        uint16_t method_len;
        std::memcpy(&method_len, body + offset, 2);
        method_len = rpc_ntohs(method_len);
        offset += 2;

        if (offset + method_len > length) return false;
        m_method_name.assign(body + offset, method_len);

        return true;
    }

private:
    uint32_t m_stream_id = 0;      ///< 流ID
    std::string m_service_name;    ///< 服务名
    std::string m_method_name;     ///< 方法名
};

// 前向声明
template<typename SocketType, RingBufferBackendStrategy Strategy> class StreamReaderImpl;
template<typename SocketType> class StreamWriterImpl;

namespace detail {

/**
 * @brief 流消息读取状态
 *
 * @details 从RingBuffer中逐步读取流消息（头部+体）。
 *          内部维护ReadHeader/ReadBody两阶段状态。
 */
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class StreamMessageReadState : public RpcRingBufferReadStateBase<RpcAwaitableResult, Strategy>
{
public:
    using Base = RpcRingBufferReadStateBase<RpcAwaitableResult, Strategy>;

    StreamMessageReadState(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                           StreamMessage& message,
                           RpcStreamLimits limits = {})
        : Base(ring_buffer)
        , m_message(&message)
        , m_limits(limits)
    {
    }

    bool parse_from_ring_buffer()
    {
        auto& rb = this->ring_buffer();
        if (m_state == State::ReadOversizedBody) {
            if (this->direct_read_remaining() > 0) {
                return false;
            }
            m_message->payload(std::move(m_oversized_body));
            m_state = State::ReadHeader;
            return true;
        }

        std::array<struct iovec, 2> read_iovecs_storage{};
        size_t read_iovecs_count = rb.get_read_iovecs(read_iovecs_storage);
        std::span<const struct iovec> read_iovecs(read_iovecs_storage.data(), read_iovecs_count);
        size_t total_readable = iovecs_readable_bytes(read_iovecs);

        if (m_state == State::DiscardInvalidControlBody) {
            if (total_readable > 0 && m_body_length > 0) {
                const size_t drop = std::min(total_readable, m_body_length);
                rb.consume(drop);
                m_body_length -= drop;
            }
            if (m_body_length > 0) {
                return false;
            }
            m_state = State::ReadHeader;
            this->set_read_error(RpcError(RpcErrorCode::kInvalidRequest,
                                        "RPC stream control frame must not carry a body"));
            return true;
        }

        if (m_state == State::ReadHeader) {
            if (total_readable < RPC_HEADER_SIZE) {
                return false;
            }

            char header_buf[RPC_HEADER_SIZE];
            copy_from_iovecs(read_iovecs, 0, header_buf, RPC_HEADER_SIZE);

            if (!m_header.deserialize(header_buf)) {
                this->set_read_error(RpcError(RpcErrorCode::kInvalidRequest, "Invalid header"));
                return true;
            }

            m_body_length = m_header.m_body_length;
            m_message->stream_id(m_header.m_request_id);

            auto msg_type = static_cast<RpcMessageType>(m_header.m_type);
            m_message->message_type(msg_type);
            const bool is_end_frame =
                (msg_type == RpcMessageType::STREAM_END || msg_type == RpcMessageType::STREAM_CANCEL);
            m_message->set_end(is_end_frame);

            if (is_end_frame) {
                if (m_body_length > m_limits.max_frame_bytes) {
                    this->set_read_error(RpcError(RpcErrorCode::kResourceExhausted,
                                                "RPC stream frame limit exceeded"));
                    m_state = State::ReadHeader;
                    return true;
                }
                if (m_body_length != 0) {
                    m_message->payload_view(RpcPayloadView{});
                    rb.consume(RPC_HEADER_SIZE);
                    const size_t avail_after = total_readable - RPC_HEADER_SIZE;
                    if (avail_after < m_body_length) {
                        if (avail_after > 0) {
                            rb.consume(avail_after);
                            m_body_length -= avail_after;
                        }
                        m_state = State::DiscardInvalidControlBody;
                        return false;
                    }
                    rb.consume(m_body_length);
                    m_state = State::ReadHeader;
                    this->set_read_error(RpcError(RpcErrorCode::kInvalidRequest,
                                                "RPC stream control frame must not carry a body"));
                    return true;
                }
                rb.consume(RPC_HEADER_SIZE);
                m_message->payload(nullptr, 0);
                m_state = State::ReadHeader;
                return true;
            }

            if (m_body_length == 0) {
                rb.consume(RPC_HEADER_SIZE);
                m_message->payload(nullptr, 0);
                m_state = State::ReadHeader;
                return true;
            }

            if (m_body_length > m_limits.max_frame_bytes) {
                this->set_read_error(RpcError(RpcErrorCode::kResourceExhausted,
                                            "RPC stream frame limit exceeded"));
                m_state = State::ReadHeader;
                return true;
            }

            rb.consume(RPC_HEADER_SIZE);
            if (m_body_length > rb.capacity()) {
                const size_t buffered = std::min(rb.readable(), m_body_length);
                prepare_progressive_oversized_buffer(m_oversized_body, m_body_length, buffered);
                if (buffered > 0) {
                    read_iovecs_count = rb.get_read_iovecs(read_iovecs_storage);
                    read_iovecs = std::span<const struct iovec>(read_iovecs_storage.data(), read_iovecs_count);
                    copy_from_iovecs(read_iovecs, 0, m_oversized_body.data(), buffered);
                    rb.consume(buffered);
                }
                m_state = State::ReadOversizedBody;
                this->begin_progressive_direct_read(m_oversized_body, m_body_length, buffered);
                if (buffered == m_body_length) {
                    m_message->payload(std::move(m_oversized_body));
                    m_state = State::ReadHeader;
                    return true;
                }
                return false;
            }
            m_state = State::ReadBody;
        }

        if (m_state == State::ReadBody) {
            read_iovecs_count = rb.get_read_iovecs(read_iovecs_storage);
            read_iovecs = std::span<const struct iovec>(read_iovecs_storage.data(), read_iovecs_count);
            if (iovecs_readable_bytes(read_iovecs) < m_body_length) {
                return false;
            }

            if (!m_message->assign_payload_from_iovecs(read_iovecs, 0, m_body_length)) {
                this->set_read_error(RpcError(RpcErrorCode::kDeserializationError, "Invalid stream payload view"));
                return true;
            }

            rb.consume(m_body_length);
            m_state = State::ReadHeader;
            return true;
        }

        return false;
    }

private:
    enum class State {
        ReadHeader,                ///< 读取头部阶段
        ReadBody,                  ///< 读取消息体阶段
        ReadOversizedBody,         ///< 超大帧消息体直读阶段
        DiscardInvalidControlBody  ///< 丢弃非法控制帧body
    };

    StreamMessage* m_message = nullptr;   ///< 输出消息对象
    State m_state = State::ReadHeader;    ///< 当前读取阶段
    RpcHeader m_header;                    ///< 临时头部
    size_t m_body_length = 0;             ///< 待读取的体长度
    std::vector<char> m_oversized_body;   ///< 超大帧暂存消息体
    RpcStreamLimits m_limits;             ///< 流帧边界配置
};

/**
 * @brief 流帧写入状态
 *
 * @details 将流帧（控制帧、数据帧、初始化帧）序列化为iovec数组，
 *          用于通过writev发送。支持多种构造方式以适应不同的帧类型。
 */
class StreamFrameWriteState : public RpcWriteStateBase<RpcAwaitableResult>
{
public:
    /**
     * @brief 构造控制帧写入状态（无body，如STREAM_END/STREAM_CANCEL）
     * @param stream_id 流ID
     * @param type 消息类型
     */
    StreamFrameWriteState(uint32_t stream_id, RpcMessageType type)
        : m_kind(Kind::kControl)
    {
        RpcHeader header;
        header.m_type = static_cast<uint8_t>(type);
        header.m_request_id = stream_id;
        header.m_body_length = 0;
        header.serialize(m_header.data());
    }

private:
    StreamFrameWriteState(const StreamFrameWriteState&) = delete;
    StreamFrameWriteState& operator=(const StreamFrameWriteState&) = delete;
public:
    StreamFrameWriteState(StreamFrameWriteState&& other) noexcept
        : RpcWriteStateBase<RpcAwaitableResult>(std::move(other))
        , m_header(other.m_header)
        , m_owned_payload(std::move(other.m_owned_payload))
        , m_owned_string(std::move(other.m_owned_string))
        , m_borrowed_view(other.m_borrowed_view)
        , m_service(std::move(other.m_service))
        , m_method(std::move(other.m_method))
        , m_service_len(other.m_service_len)
        , m_method_len(other.m_method_len)
        , m_kind(other.m_kind)
        , m_iovecs_bound(false)
    {
        this->clear_iovecs();
        other.m_iovecs_bound = false;
    }

    StreamFrameWriteState& operator=(StreamFrameWriteState&& other) noexcept
    {
        if (this != &other) {
            RpcWriteStateBase<RpcAwaitableResult>::operator=(std::move(other));
            m_header = other.m_header;
            m_owned_payload = std::move(other.m_owned_payload);
            m_owned_string = std::move(other.m_owned_string);
            m_borrowed_view = other.m_borrowed_view;
            m_service = std::move(other.m_service);
            m_method = std::move(other.m_method);
            m_service_len = other.m_service_len;
            m_method_len = other.m_method_len;
            m_kind = other.m_kind;
            this->clear_iovecs();
            m_iovecs_bound = false;
            other.m_iovecs_bound = false;
        }
        return *this;
    }

    /**
     * @brief 构造数据帧写入状态（拷贝模式）
     * @param stream_id 流ID
     * @param data 数据指针
     * @param len 数据长度
     */
    StreamFrameWriteState(uint32_t stream_id, const char* data, size_t len)
        : m_kind(Kind::kOwnedVector)
    {
        if (len > RPC_MAX_BODY_SIZE) {
            set_write_error(RpcError(RpcErrorCode::kInvalidRequest,
                                   "RPC stream data body too large"));
            return;
        }
        if (len > 0) {
            m_owned_payload.assign(data, data + len);
        }
        init_data_header(stream_id, len);
    }

    /**
     * @brief 构造数据帧写入状态（移动持有 vector，0 拷贝）
     */
    StreamFrameWriteState(uint32_t stream_id, std::vector<char>&& owned_data)
        : m_owned_payload(std::move(owned_data))
        , m_kind(Kind::kOwnedVector)
    {
        if (m_owned_payload.size() > RPC_MAX_BODY_SIZE) {
            set_write_error(RpcError(RpcErrorCode::kInvalidRequest,
                                   "RPC stream data body too large"));
            return;
        }
        init_data_header(stream_id, m_owned_payload.size());
    }

    /**
     * @brief 构造数据帧写入状态（移动持有 string，0 拷贝）
     */
    StreamFrameWriteState(uint32_t stream_id, std::string&& owned_str)
        : m_owned_string(std::move(owned_str))
        , m_kind(Kind::kOwnedString)
    {
        if (m_owned_string.size() > RPC_MAX_BODY_SIZE) {
            set_write_error(RpcError(RpcErrorCode::kInvalidRequest,
                                   "RPC stream data body too large"));
            return;
        }
        init_data_header(stream_id, m_owned_string.size());
    }

    /**
     * @brief 构造数据帧写入状态（零拷贝模式）
     * @param stream_id 流ID
     * @param payload_view payload视图
     */
    StreamFrameWriteState(uint32_t stream_id, const RpcPayloadView& payload_view)
        : m_borrowed_view(payload_view)
        , m_kind(Kind::kBorrowedView)
    {
        if (payload_view.size() > RPC_MAX_BODY_SIZE) {
            set_write_error(RpcError(RpcErrorCode::kInvalidRequest,
                                   "RPC stream data body too large"));
            return;
        }
        init_data_header(stream_id, payload_view.size());
    }

    /**
     * @brief 构造流初始化帧写入状态
     * @param stream_id 流ID
     * @param service 服务名
     * @param method 方法名
     */
    StreamFrameWriteState(uint32_t stream_id,
                          std::string_view service,
                          std::string_view method)
        : m_service(service)
        , m_method(method)
        , m_kind(Kind::kInit)
    {
        if (m_service.size() > std::numeric_limits<uint16_t>::max()) {
            set_write_error(RpcError(RpcErrorCode::kInvalidRequest,
                                   "RPC stream service name too large"));
            return;
        }
        if (m_method.size() > std::numeric_limits<uint16_t>::max()) {
            set_write_error(RpcError(RpcErrorCode::kInvalidRequest,
                                   "RPC stream method name too large"));
            return;
        }
        const size_t body_size = 2 + m_service.size() + 2 + m_method.size();
        if (body_size > RPC_MAX_BODY_SIZE) {
            set_write_error(RpcError(RpcErrorCode::kInvalidRequest,
                                   "RPC stream init body too large"));
            return;
        }

        RpcHeader header;
        header.m_type = static_cast<uint8_t>(RpcMessageType::STREAM_INIT);
        header.m_request_id = stream_id;
        header.m_body_length = static_cast<uint32_t>(body_size);
        header.serialize(m_header.data());

        m_service_len = rpc_htons(static_cast<uint16_t>(m_service.size()));
        m_method_len = rpc_htons(static_cast<uint16_t>(m_method.size()));
    }

    bool prepare_write_iovecs()
    {
        if (has_write_error()) {
            return false;
        }
        if (!m_iovecs_bound) {
            m_iovecs_bound = true;
            clear_iovecs();
            push_iovec(m_header.data(), RPC_HEADER_SIZE);
            switch (m_kind) {
            case Kind::kControl:
                break;
            case Kind::kOwnedVector:
                if (!m_owned_payload.empty()) {
                    push_iovec(m_owned_payload.data(), m_owned_payload.size());
                }
                break;
            case Kind::kOwnedString:
                if (!m_owned_string.empty()) {
                    push_iovec(m_owned_string.data(), m_owned_string.size());
                }
                break;
            case Kind::kBorrowedView:
                if (m_borrowed_view.segment1_len > 0) {
                    push_iovec(const_cast<char*>(m_borrowed_view.segment1), m_borrowed_view.segment1_len);
                }
                if (m_borrowed_view.segment2_len > 0) {
                    push_iovec(const_cast<char*>(m_borrowed_view.segment2), m_borrowed_view.segment2_len);
                }
                break;
            case Kind::kInit:
                push_iovec(&m_service_len, sizeof(m_service_len));
                if (!m_service.empty()) {
                    push_iovec(m_service.data(), m_service.size());
                }
                push_iovec(&m_method_len, sizeof(m_method_len));
                if (!m_method.empty()) {
                    push_iovec(m_method.data(), m_method.size());
                }
                break;
            }
        }
        return true;
    }

private:
    enum class Kind : uint8_t {
        kControl,
        kOwnedVector,
        kOwnedString,
        kBorrowedView,
        kInit,
    };

    void init_data_header(uint32_t stream_id, size_t body_len) noexcept
    {
        RpcHeader header;
        header.m_type = static_cast<uint8_t>(RpcMessageType::STREAM_DATA);
        header.m_request_id = stream_id;
        header.m_body_length = static_cast<uint32_t>(body_len);
        header.serialize(m_header.data());
    }

    std::array<char, RPC_HEADER_SIZE> m_header{};    ///< 序列化后的头部缓冲区
    std::vector<char> m_owned_payload;                ///< 持有的payload数据
    std::string m_owned_string;                       ///< 持有的string payload数据
    RpcPayloadView m_borrowed_view{};                 ///< 借用的payload视图
    std::string m_service;                            ///< 服务名（用于STREAM_INIT）
    std::string m_method;                             ///< 方法名（用于STREAM_INIT）
    uint16_t m_service_len = 0;                       ///< 网络字节序的服务名长度
    uint16_t m_method_len = 0;                        ///< 网络字节序的方法名长度
    Kind m_kind = Kind::kControl;
    bool m_iovecs_bound = false;
};

template<typename Visitor>
concept StreamMessageViewVisitor =
    std::invocable<Visitor&, const StreamMessageView&> &&
    (std::is_void_v<std::invoke_result_t<Visitor&, const StreamMessageView&>> ||
     std::convertible_to<std::invoke_result_t<Visitor&, const StreamMessageView&>, bool>);

template<typename Visitor, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class StreamMessagesReadState
    : public RpcRingBufferReadStateBase<std::expected<size_t, RpcError>, Strategy>
{
public:
    using ResultType = std::expected<size_t, RpcError>;
    using Base = RpcRingBufferReadStateBase<ResultType, Strategy>;

    StreamMessagesReadState(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                            Visitor&& visitor,
                            RpcStreamLimits limits = {})
        : Base(ring_buffer)
        , m_visitor(std::forward<Visitor>(visitor))
        , m_limits(limits) {}

    ResultType take_result() {
        if (auto base_res = Base::take_result(); !base_res.has_value()) {
            return std::unexpected(std::move(base_res.error()));
        }
        return m_delivered;
    }

    bool parse_from_ring_buffer() {
        auto& rb = this->ring_buffer();
        if (m_state == State::ReadOversizedBody) {
            if (this->direct_read_remaining() > 0) {
                return false;
            }
            m_state = State::Normal;
            StreamMessageView view{
                m_oversized_header.m_request_id,
                static_cast<RpcMessageType>(m_oversized_header.m_type),
                false,
                std::string_view(m_oversized_body.data(), m_oversized_body.size()),
            };
            m_delivered = 1;
            (void)invoke_visitor(view);
            m_oversized_body.clear();
            return true;
        }

        if (m_state == State::DiscardInvalidControlBody) {
            std::array<struct iovec, 2> iov{};
            const size_t cnt = rb.get_read_iovecs(iov);
            const size_t readable = iovecs_readable_bytes(std::span<const struct iovec>(iov.data(), cnt));
            if (readable > 0 && m_discard_remaining > 0) {
                const size_t drop = std::min(readable, m_discard_remaining);
                rb.consume(drop);
                m_discard_remaining -= drop;
            }
            if (m_discard_remaining > 0) {
                return false;
            }
            m_state = State::Normal;
            this->set_read_error(RpcError(RpcErrorCode::kInvalidRequest,
                                          "RPC stream control frame must not carry a body"));
            return true;
        }

        bool saw_invalid_control_body = false;
        size_t invalid_control_body_len = 0;

        auto scan = galay::utils::scan_ring_buffer_frames<RpcError>(
            rb,
            m_linear_scratch,
            [this, &saw_invalid_control_body, &invalid_control_body_len](const char* data, size_t len)
                -> galay::utils::RingScanStep<RpcError> {
                if (len < RPC_HEADER_SIZE) {
                    return galay::utils::RingScanStep<RpcError>::need_more(RPC_HEADER_SIZE);
                }
                RpcHeader hdr;
                if (!hdr.deserialize(data)) {
                    return galay::utils::RingScanStep<RpcError>::fail(
                        RpcError(RpcErrorCode::kInvalidRequest, "Invalid header"));
                }
                const auto msg_type = static_cast<RpcMessageType>(hdr.m_type);
                const bool is_end_frame =
                    (msg_type == RpcMessageType::STREAM_END || msg_type == RpcMessageType::STREAM_CANCEL);
                const size_t body_len = hdr.m_body_length;

                if (body_len > m_limits.max_frame_bytes) {
                    return galay::utils::RingScanStep<RpcError>::fail(
                        RpcError(RpcErrorCode::kResourceExhausted,
                                 "RPC stream frame limit exceeded"));
                }
                if (is_end_frame && body_len != 0) {
                    saw_invalid_control_body = true;
                    invalid_control_body_len = body_len;
                    return galay::utils::RingScanStep<RpcError>::fail(
                        RpcError(RpcErrorCode::kInvalidRequest,
                                 "RPC stream control frame must not carry a body"));
                }
                const size_t msg_len = RPC_HEADER_SIZE + body_len;
                if (len < msg_len) {
                    return galay::utils::RingScanStep<RpcError>::need_more(msg_len);
                }

                StreamMessageView view{
                    hdr.m_request_id,
                    msg_type,
                    is_end_frame,
                    body_len > 0 ? std::string_view(data + RPC_HEADER_SIZE, body_len)
                                 : std::string_view{},
                };
                const bool keep_going = invoke_visitor(view) && !is_end_frame;
                return galay::utils::RingScanStep<RpcError>::advance(msg_len, keep_going);
            });

        if (scan.error.has_value()) {
            if (saw_invalid_control_body) {
                rb.consume(RPC_HEADER_SIZE);
                const size_t drop = std::min(rb.readable(), invalid_control_body_len);
                if (drop > 0) {
                    rb.consume(drop);
                }
                if (drop < invalid_control_body_len) {
                    m_discard_remaining = invalid_control_body_len - drop;
                    m_state = State::DiscardInvalidControlBody;
                    return false;
                }
            }
            this->set_read_error(std::move(*scan.error));
            return true;
        }
        if (scan.delivered > 0) {
            m_delivered = scan.delivered;
            return true;
        }

        std::array<struct iovec, 2> iov{};
        const size_t iov_count = rb.get_read_iovecs(iov);
        const std::span<const struct iovec> rem_span(iov.data(), iov_count);
        const size_t rem_readable = iovecs_readable_bytes(rem_span);
        if (rem_readable >= RPC_HEADER_SIZE) {
            char header_buf[RPC_HEADER_SIZE];
            copy_from_iovecs(rem_span, 0, header_buf, RPC_HEADER_SIZE);
            if (m_oversized_header.deserialize(header_buf)) {
                const auto msg_type = static_cast<RpcMessageType>(m_oversized_header.m_type);
                const bool is_end_frame =
                    (msg_type == RpcMessageType::STREAM_END || msg_type == RpcMessageType::STREAM_CANCEL);
                const size_t body_len = m_oversized_header.m_body_length;
                if (!is_end_frame &&
                    body_len <= m_limits.max_frame_bytes &&
                    (RPC_HEADER_SIZE + body_len) > rb.capacity()) {
                    rb.consume(RPC_HEADER_SIZE);
                    const size_t buffered = std::min(rb.readable(), body_len);
                    prepare_progressive_oversized_buffer(m_oversized_body, body_len, buffered);
                    if (buffered > 0) {
                        const size_t rcnt = rb.get_read_iovecs(iov);
                        copy_from_iovecs(std::span<const struct iovec>(iov.data(), rcnt),
                                         0, m_oversized_body.data(), buffered);
                        rb.consume(buffered);
                    }
                    m_state = State::ReadOversizedBody;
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
    enum class State {
        Normal,
        ReadOversizedBody,
        DiscardInvalidControlBody,
    };

    bool invoke_visitor(const StreamMessageView& view) {
        return galay::utils::invoke_batch_visitor(m_visitor, view);
    }

    std::decay_t<Visitor> m_visitor;
    RpcStreamLimits m_limits;
    State m_state = State::Normal;
    RpcHeader m_oversized_header{};
    std::vector<char> m_oversized_body;
    std::string m_linear_scratch;
    size_t m_discard_remaining = 0;
    size_t m_delivered = 0;
};

class StreamBatchWriteState : public RpcWriteStateBase<RpcAwaitableResult>
{
public:
    StreamBatchWriteState(uint32_t stream_id, std::span<const std::string_view> payloads) {
        build_from_string_views(stream_id, payloads);
    }

    StreamBatchWriteState(uint32_t stream_id, std::span<const RpcPayloadView> payloads) {
        build_from_payload_views(stream_id, payloads);
    }

private:
    StreamBatchWriteState(const StreamBatchWriteState&) = delete;
    StreamBatchWriteState& operator=(const StreamBatchWriteState&) = delete;
public:
    StreamBatchWriteState(StreamBatchWriteState&&) noexcept = default;
    StreamBatchWriteState& operator=(StreamBatchWriteState&&) noexcept = default;

private:
    void build_from_string_views(uint32_t stream_id, std::span<const std::string_view> payloads) {
        if (payloads.empty()) {
            return;
        }
        size_t buffer_bytes = 0;
        size_t zero_copy_count = 0;
        for (const auto sv : payloads) {
            if (sv.size() > RPC_MAX_BODY_SIZE) {
                set_write_error(RpcError(RpcErrorCode::kInvalidRequest, "RPC stream data body too large"));
                return;
            }
            buffer_bytes += RPC_HEADER_SIZE;
            if (sv.size() > kRpcBatchZeroCopyPayloadThreshold) {
                ++zero_copy_count;
            } else {
                buffer_bytes += sv.size();
            }
        }

        m_buffer.resize(buffer_bytes);
        reserve_iovecs(1 + zero_copy_count * 2);
        size_t write_pos = 0;
        size_t run_start = 0;
        for (const auto sv : payloads) {
            RpcHeader header;
            header.m_type = static_cast<uint8_t>(RpcMessageType::STREAM_DATA);
            header.m_request_id = stream_id;
            header.m_body_length = static_cast<uint32_t>(sv.size());
            header.serialize(m_buffer.data() + write_pos);
            write_pos += RPC_HEADER_SIZE;

            if (sv.size() > kRpcBatchZeroCopyPayloadThreshold) {
                if (write_pos > run_start) {
                    push_iovec(m_buffer.data() + run_start, write_pos - run_start);
                }
                push_iovec(const_cast<char*>(sv.data()), sv.size());
                run_start = write_pos;
            } else if (!sv.empty()) {
                std::memcpy(m_buffer.data() + write_pos, sv.data(), sv.size());
                write_pos += sv.size();
            }
        }
        if (write_pos > run_start) {
            push_iovec(m_buffer.data() + run_start, write_pos - run_start);
        }
    }

    void build_from_payload_views(uint32_t stream_id, std::span<const RpcPayloadView> payloads) {
        if (payloads.empty()) {
            return;
        }
        size_t buffer_bytes = 0;
        size_t zero_copy_segments = 0;
        for (const auto& pv : payloads) {
            const size_t sz = pv.size();
            if (sz > RPC_MAX_BODY_SIZE) {
                set_write_error(RpcError(RpcErrorCode::kInvalidRequest, "RPC stream data body too large"));
                return;
            }
            buffer_bytes += RPC_HEADER_SIZE;
            if (sz > kRpcBatchZeroCopyPayloadThreshold) {
                zero_copy_segments += (pv.segment1_len > 0 ? 1 : 0) + (pv.segment2_len > 0 ? 1 : 0);
            } else {
                buffer_bytes += sz;
            }
        }

        m_buffer.resize(buffer_bytes);
        reserve_iovecs(1 + zero_copy_segments * 2);
        size_t write_pos = 0;
        size_t run_start = 0;
        for (const auto& pv : payloads) {
            const size_t sz = pv.size();
            RpcHeader header;
            header.m_type = static_cast<uint8_t>(RpcMessageType::STREAM_DATA);
            header.m_request_id = stream_id;
            header.m_body_length = static_cast<uint32_t>(sz);
            header.serialize(m_buffer.data() + write_pos);
            write_pos += RPC_HEADER_SIZE;

            if (sz > kRpcBatchZeroCopyPayloadThreshold) {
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
 * @brief 流数据发送等待体
 */
template<typename SocketType>
class SendStreamDataAwaitable
    : public ForwardingAwaitable<SendStreamDataAwaitable<SocketType>>
    , public TimeoutSupport<SendStreamDataAwaitable<SocketType>>
{
public:
    friend class ForwardingAwaitable<SendStreamDataAwaitable<SocketType>>;
    using Result = detail::RpcAwaitableResult;

    template<typename... Args>
    explicit SendStreamDataAwaitable(SocketType& socket, Args&&... args)
        : m_inner(
            AwaitableBuilder<Result>::from_state_machine(
                socket.controller(),
                detail::RpcWritevMachine<detail::StreamFrameWriteState>(std::forward<Args>(args)...))
                .build())
    {}

    SendStreamDataAwaitable(SendStreamDataAwaitable&&) noexcept = default;
    SendStreamDataAwaitable& operator=(SendStreamDataAwaitable&&) noexcept = default;
    SendStreamDataAwaitable(const SendStreamDataAwaitable&) = delete;
    SendStreamDataAwaitable& operator=(const SendStreamDataAwaitable&) = delete;

private:
    using InnerAwaitable =
        StateMachineAwaitable<detail::RpcWritevMachine<detail::StreamFrameWriteState>>;

    InnerAwaitable m_inner;
};

/**
 * @brief 流消息接收等待体
 */
template<typename SocketType, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class GetStreamMessageAwaitable
    : public ForwardingAwaitable<GetStreamMessageAwaitable<SocketType, Strategy>>
    , public TimeoutSupport<GetStreamMessageAwaitable<SocketType, Strategy>>
{
public:
    friend class ForwardingAwaitable<GetStreamMessageAwaitable<SocketType, Strategy>>;
    using Result = detail::RpcAwaitableResult;
    using ReadState = detail::StreamMessageReadState<Strategy>;

    GetStreamMessageAwaitable(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                              SocketType& socket,
                              StreamMessage& msg,
                              RpcStreamLimits limits = {})
        : m_inner(
            AwaitableBuilder<Result>::from_state_machine(
                socket.controller(),
                detail::RpcRingBufferReadMachine<ReadState>(ring_buffer, msg, limits))
                .build())
    {}

    GetStreamMessageAwaitable(GetStreamMessageAwaitable&&) noexcept = default;
    GetStreamMessageAwaitable& operator=(GetStreamMessageAwaitable&&) noexcept = default;
    GetStreamMessageAwaitable(const GetStreamMessageAwaitable&) = delete;
    GetStreamMessageAwaitable& operator=(const GetStreamMessageAwaitable&) = delete;

private:
    using InnerAwaitable =
        StateMachineAwaitable<detail::RpcRingBufferReadMachine<ReadState>>;

    InnerAwaitable m_inner;
};

template<typename SocketType,
         typename Visitor,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using GetStreamMessagesAwaitable =
    RpcRingReadStateAwaitable<detail::StreamMessagesReadState<Visitor, Strategy>>;

template<typename SocketType>
using SendStreamBatchAwaitable =
    SendRpcWriteStateAwaitable<SocketType, detail::StreamBatchWriteState>;

/**
 * @brief 流读取器
 */
template<typename SocketType, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class StreamReaderImpl {
public:
    StreamReaderImpl(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer, SocketType& socket, RpcStreamLimits limits = {})
        : m_ring_buffer(&ring_buffer)
        , m_socket(&socket)
        , m_limits(limits)
    {}

private:
    StreamReaderImpl(const StreamReaderImpl&) = delete;
    StreamReaderImpl& operator=(const StreamReaderImpl&) = delete;
public:

    StreamReaderImpl(StreamReaderImpl&& other) noexcept
        : m_ring_buffer(other.m_ring_buffer)
        , m_socket(other.m_socket)
        , m_limits(other.m_limits)
    {
        other.m_ring_buffer = nullptr;
        other.m_socket = nullptr;
    }

    StreamReaderImpl& operator=(StreamReaderImpl&&) = delete;

    /**
     * @brief 获取流消息
     * @param msg 输出消息
     * @return 等待体，co_await返回后表示一条完整流消息
     */
    GetStreamMessageAwaitable<SocketType, Strategy> get_message(StreamMessage& msg) {
        return GetStreamMessageAwaitable<SocketType, Strategy>(*m_ring_buffer, *m_socket, msg, m_limits);
    }

    /**
     * @brief 批量零拷贝接收当前缓冲内所有完整流消息
     */
    template<typename Visitor>
        requires detail::StreamMessageViewVisitor<std::decay_t<Visitor>>
    GetStreamMessagesAwaitable<SocketType, std::decay_t<Visitor>, Strategy> get_messages(Visitor&& visitor) {
        return GetStreamMessagesAwaitable<SocketType, std::decay_t<Visitor>, Strategy>(
            m_socket->controller(), *m_ring_buffer, std::forward<Visitor>(visitor), m_limits);
    }

private:
    RingBuffer<Strategy, std::dynamic_extent>* m_ring_buffer = nullptr;  ///< 环形缓冲区指针
    SocketType* m_socket = nullptr;       ///< Socket指针
    RpcStreamLimits m_limits;             ///< 流帧边界配置
};

/**
 * @brief 流写入器
 *
 * @details 提供流式RPC数据发送功能，支持数据帧、初始化帧、结束帧和取消帧。
 * @tparam SocketType Socket类型
 */
template<typename SocketType>
class StreamWriterImpl {
public:
    /**
     * @brief 构造流写入器
     * @param socket Socket引用
     * @param stream_id 流ID
     */
    StreamWriterImpl(SocketType& socket, uint32_t stream_id)
        : m_socket(&socket)
        , m_stream_id(stream_id)
    {}

private:
    StreamWriterImpl(const StreamWriterImpl&) = delete;
    StreamWriterImpl& operator=(const StreamWriterImpl&) = delete;
public:

    StreamWriterImpl(StreamWriterImpl&& other) noexcept
        : m_socket(other.m_socket)
        , m_stream_id(other.m_stream_id)
    {
        other.m_socket = nullptr;
    }

    StreamWriterImpl& operator=(StreamWriterImpl&&) = delete;

    /**
     * @brief 更新当前写入器绑定的 stream_id
     * @param stream_id 后续发送帧要使用的逻辑流 ID
     * @return 无返回值
     */
    void stream_id(uint32_t stream_id) { m_stream_id = stream_id; }

    /**
     * @brief 发送流数据
     * @param data 输入数据
     * @param len 数据字节数
     * @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
     */
    SendStreamDataAwaitable<SocketType> send_data(const char* data, size_t len) {
        return SendStreamDataAwaitable<SocketType>(*m_socket, m_stream_id, data, len);
    }

    SendStreamDataAwaitable<SocketType> send_data(const std::string& data) {
        return send_data(data.data(), data.size());
    }

    SendStreamDataAwaitable<SocketType> send_data(std::string&& data) {
        return SendStreamDataAwaitable<SocketType>(*m_socket, m_stream_id, std::move(data));
    }

    SendStreamDataAwaitable<SocketType> send_data(std::vector<char>&& data) {
        return SendStreamDataAwaitable<SocketType>(*m_socket, m_stream_id, std::move(data));
    }

    /**
     * @brief 零拷贝借用发送单段连续视图
     * @note 调用方需保证视图指向内存在本次 co_await 完成前保持有效
     */
    template<std::same_as<std::string_view> View>
    SendStreamDataAwaitable<SocketType> send_data(View data) {
        return send_data(RpcPayloadView{data.data(), data.size(), nullptr, 0});
    }

    /**
     * @brief 发送借用型 payload 视图
     * @param payload_view 调用方拥有的 payload 视图
     *
     * @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
     * @note 调用方需保证 payload 所指向内存在本次 `co_await` 完成前保持有效。
     */
    SendStreamDataAwaitable<SocketType> send_data(const RpcPayloadView& payload_view) {
        return SendStreamDataAwaitable<SocketType>(*m_socket, m_stream_id, payload_view);
    }

    /**
     * @brief 批量发送流数据视图（小帧聚合 + 大帧零拷贝 writev）
     * @note 调用方需保证 payloads 及各段底层存储在 co_await 完成前保持有效
     */
    SendStreamBatchAwaitable<SocketType> send_data(std::span<const std::string_view> payloads) {
        return SendStreamBatchAwaitable<SocketType>(*m_socket, m_stream_id, payloads);
    }

    SendStreamBatchAwaitable<SocketType> send_data(std::span<const RpcPayloadView> payloads) {
        return SendStreamBatchAwaitable<SocketType>(*m_socket, m_stream_id, payloads);
    }

    /**
     * @brief 发送流初始化请求
     * @param service 服务名称
     * @param method 方法名称
     * @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
     */
    SendStreamDataAwaitable<SocketType> send_init(const std::string& service, const std::string& method) {
        return SendStreamDataAwaitable<SocketType>(*m_socket, m_stream_id, service, method);
    }

    /**
     * @brief 发送流初始化确认
     * @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
     */
    SendStreamDataAwaitable<SocketType> send_init_ack() {
        return SendStreamDataAwaitable<SocketType>(*m_socket, m_stream_id, RpcMessageType::STREAM_INIT_ACK);
    }

    /**
     * @brief 发送流结束
     * @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
     */
    SendStreamDataAwaitable<SocketType> send_end() {
        return SendStreamDataAwaitable<SocketType>(*m_socket, m_stream_id, RpcMessageType::STREAM_END);
    }

    /**
     * @brief 发送流取消
     * @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
     */
    SendStreamDataAwaitable<SocketType> send_cancel() {
        return SendStreamDataAwaitable<SocketType>(*m_socket, m_stream_id, RpcMessageType::STREAM_CANCEL);
    }

private:
    SocketType* m_socket = nullptr;  ///< Socket指针
    uint32_t m_stream_id;            ///< 流ID
};

/**
 * @brief RPC流会话
 *
 * @details 封装一个完整的流式RPC会话，包含独立的读取器和写入器，
 *          以及流ID和路由信息。每条连接同一时刻只处理一个活跃流会话。
 * @tparam SocketType Socket类型
 */
template<typename SocketType, RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RpcStreamImpl {
public:
    /**
     * @brief 构造流会话
     * @param socket Socket引用
     * @param ring_buffer 环形缓冲区引用
     * @param stream_id 流ID
     * @param service_name 服务名
     * @param method_name 方法名
     */
    RpcStreamImpl(SocketType& socket,
                  RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                  uint32_t stream_id,
                  std::string service_name = {},
                  std::string method_name = {},
                  std::shared_ptr<void> owner_lifetime = nullptr,
                  RpcStreamLimits limits = {})
        : m_owner_lifetime(std::move(owner_lifetime))
        , m_socket(&socket)
        , m_ring_buffer(&ring_buffer)
        , m_stream_id(stream_id)
        , m_service_name(std::move(service_name))
        , m_method_name(std::move(method_name))
        , m_reader(ring_buffer, socket, limits)
        , m_writer(socket, stream_id)
    {}

    RpcStreamImpl(SocketType& socket,
                  RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                  uint32_t stream_id,
                  RpcStreamLimits limits)
        : RpcStreamImpl(socket, ring_buffer, stream_id, {}, {}, nullptr, limits)
    {}

private:
    RpcStreamImpl(const RpcStreamImpl&) = delete;
    RpcStreamImpl& operator=(const RpcStreamImpl&) = delete;
public:

    RpcStreamImpl(RpcStreamImpl&& other) noexcept
        : m_owner_lifetime(std::move(other.m_owner_lifetime))
        , m_socket(other.m_socket)
        , m_ring_buffer(other.m_ring_buffer)
        , m_stream_id(other.m_stream_id)
        , m_service_name(std::move(other.m_service_name))
        , m_method_name(std::move(other.m_method_name))
        , m_reader(std::move(other.m_reader))
        , m_writer(std::move(other.m_writer))
    {
        other.m_socket = nullptr;
        other.m_ring_buffer = nullptr;
    }

    RpcStreamImpl& operator=(RpcStreamImpl&&) = delete;

    /// @brief 获取流ID
    /// @return 当前流的标识符
    uint32_t stream_id() const { return m_stream_id; }
    /**
     * @brief 更新逻辑流 ID，并同步到底层写入器
     * @param stream_id 新的逻辑流 ID
     * @return 无返回值
     */
    void stream_id(uint32_t stream_id) {
        m_stream_id = stream_id;
        m_writer.stream_id(stream_id);
    }
    /// @brief 获取服务名
    /// @return const std::string& 只读引用
    const std::string& service_name() const { return m_service_name; }
    /// @brief 获取方法名
    /// @return const std::string& 只读引用
    const std::string& method_name() const { return m_method_name; }

    /**
     * @brief 设置路由信息
     * @param service_name 服务名
     * @param method_name 方法名
     * @return 无返回值
     */
    void set_route(std::string service_name, std::string method_name) {
        m_service_name = std::move(service_name);
        m_method_name = std::move(method_name);
    }

    /// @brief 获取流读取器
    /// @return StreamReaderImpl<SocketType, Strategy>& 引用
    StreamReaderImpl<SocketType, Strategy>& get_reader() { return m_reader; }
    /// @brief 获取流写入器
    /// @return StreamWriterImpl<SocketType>& 引用
    StreamWriterImpl<SocketType>& get_writer() { return m_writer; }

    /// @brief 读取流消息
    /// @param msg 消息文本
    /// @return GetStreamMessageAwaitable<SocketType, Strategy> 等待体，通过 co_await 执行并取得操作结果
    GetStreamMessageAwaitable<SocketType, Strategy> read(StreamMessage& msg) {
        return m_reader.get_message(msg);
    }

    template<typename Visitor>
    auto get_messages(Visitor&& visitor) {
        return m_reader.get_messages(std::forward<Visitor>(visitor));
    }

    /// @brief 发送流初始化（使用已有路由信息）
    /// @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
    SendStreamDataAwaitable<SocketType> send_init() {
        return m_writer.send_init(m_service_name, m_method_name);
    }

    /// @brief 发送流初始化（更新路由信息）
    /// @param service 服务名称
    /// @param method 方法名称
    /// @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
    SendStreamDataAwaitable<SocketType> send_init(const std::string& service, const std::string& method) {
        m_service_name = service;
        m_method_name = method;
        return m_writer.send_init(service, method);
    }

    SendStreamDataAwaitable<SocketType> send_init_ack() { return m_writer.send_init_ack(); }
    /// @brief 发送流数据（指针+长度）
    /// @param data 输入数据
    /// @param len 数据字节数
    /// @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
    SendStreamDataAwaitable<SocketType> send_data(const char* data, size_t len) { return m_writer.send_data(data, len); }
    /// @brief 发送流数据（字符串）
    /// @param data 输入数据引用
    /// @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
    SendStreamDataAwaitable<SocketType> send_data(const std::string& data) { return m_writer.send_data(data); }
    SendStreamDataAwaitable<SocketType> send_data(std::string&& data) { return m_writer.send_data(std::move(data)); }
    SendStreamDataAwaitable<SocketType> send_data(std::vector<char>&& data) { return m_writer.send_data(std::move(data)); }
    template<std::same_as<std::string_view> View>
    SendStreamDataAwaitable<SocketType> send_data(View data) { return m_writer.send_data(data); }
    /**
     * @brief 发送借用型 payload 视图
     * @param payload_view 调用方拥有的 payload 视图
     *
     * @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
     * @note 调用方需保证 payload 所指向内存在本次 `co_await` 完成前保持有效。
     */
    SendStreamDataAwaitable<SocketType> send_data(const RpcPayloadView& payload_view) { return m_writer.send_data(payload_view); }
    SendStreamBatchAwaitable<SocketType> send_data(std::span<const std::string_view> payloads) { return m_writer.send_data(payloads); }
    SendStreamBatchAwaitable<SocketType> send_data(std::span<const RpcPayloadView> payloads) { return m_writer.send_data(payloads); }
    /// @brief 发送流结束帧
    /// @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
    SendStreamDataAwaitable<SocketType> send_end() { return m_writer.send_end(); }
    /// @brief 发送流取消帧
    /// @return SendStreamDataAwaitable<SocketType> 等待体，通过 co_await 执行并取得操作结果
    SendStreamDataAwaitable<SocketType> send_cancel() { return m_writer.send_cancel(); }

    /// @brief 绑定底层连接/通道生命周期，防止客户端重连或关闭导致活跃流悬空
    void set_owner_lifetime(std::shared_ptr<void> owner_lifetime) noexcept {
        m_owner_lifetime = std::move(owner_lifetime);
    }

    /// @brief 获取底层Socket
    /// @return SocketType& 引用
    SocketType& socket() { return *m_socket; }
    /// @brief 获取环形缓冲区
    /// @return RingBuffer<Strategy, std::dynamic_extent>& 引用
    RingBuffer<Strategy, std::dynamic_extent>& ring_buffer() { return *m_ring_buffer; }

private:
    std::shared_ptr<void> m_owner_lifetime;                  ///< 持有的底层通道生命周期守卫
    SocketType* m_socket = nullptr;                          ///< Socket指针
    RingBuffer<Strategy, std::dynamic_extent>* m_ring_buffer = nullptr;           ///< 环形缓冲区指针
    uint32_t m_stream_id;                                    ///< 流ID
    std::string m_service_name;                              ///< 服务名
    std::string m_method_name;                               ///< 方法名
    StreamReaderImpl<SocketType, Strategy> m_reader;         ///< 流读取器
    StreamWriterImpl<SocketType> m_writer;                   ///< 流写入器
};

/// @brief 流读取器类型别名（AsyncTcpSocket）
using StreamReader = StreamReaderImpl<AsyncTcpSocket>;
/// @brief 流写入器类型别名（AsyncTcpSocket）
using StreamWriter = StreamWriterImpl<AsyncTcpSocket>;
/// @brief RPC流会话类型别名（AsyncTcpSocket）
using RpcStream = RpcStreamImpl<AsyncTcpSocket>;

} // namespace galay::rpc

#endif // GALAY_RPC_STREAM_H
