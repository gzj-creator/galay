/**
 * @file http2_stream.h
 * @brief HTTP/2 流管理，封装请求/响应、帧收发和流状态
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 HTTP/2 流的完整抽象，包括 Http2Request、Http2Response、
 *          Http2Stream 和 Http2StreamPool。管理流级别的帧收发、
 *          DATA 帧分片和流状态转换。
 */

#ifndef GALAY_HTTP2_STREAM_H
#define GALAY_HTTP2_STREAM_H

#include "../protoc/http2_base.h"
#include "../protoc/http2_frame.h"
#include "../protoc/http2_hpack.h"
#include "../protoc/http2_error.h"
#include "../../galay-kernel/async/async_waiter.h"
#include "../../galay-kernel/core/task_ref.h"
#include "../../galay-kernel/concurrency/mpsc/unbounded_channel.h"
#include "../../galay-kernel/concurrency/spsc/unbounded_channel.h"
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>
#include <string>
#include <string_view>
#include <vector>
#include <algorithm>
#include <charconv>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <array>
#include <atomic>
#include <bitset>
#include <iterator>
#include <thread>
#include <type_traits>
#include <functional>
#include <utility>
#include <sys/uio.h>

namespace galay::utils
{
enum class RingBufferBackendStrategy;
}

namespace galay::http2
{

template<typename SocketType, ::galay::utils::RingBufferBackendStrategy Strategy>
class Http2StreamManagerImpl;

template<typename SocketType, ::galay::utils::RingBufferBackendStrategy Strategy>
class Http2ConnImpl;

class Http2ActiveStreamBatch;
class Http2Stream;
class Http2StreamPool;

struct Http2OutgoingFrame {
    class Waiter {
    public:
        using Result = std::expected<void, galay::kernel::IOError>;

        class Awaitable : public galay::kernel::TimeoutSupport<Awaitable> {
        public:
            explicit Awaitable(galay::kernel::AsyncWaiter<Result>* waiter) noexcept
                : m_inner(waiter) {}

            bool await_ready() const noexcept { return m_inner.await_ready(); }

            template<typename Handle>
            bool await_suspend(Handle handle) noexcept { return m_inner.await_suspend(handle); }

            Result await_resume() noexcept {
                auto result = m_inner.await_resume();
                return result ? std::move(*result) : std::unexpected(result.error());
            }

            void bind_timeout_timer(const galay::kernel::TimeoutTimer::ptr& timer) noexcept {
                m_inner.bind_timeout_timer(timer);
            }

            void mark_timeout() noexcept { m_inner.mark_timeout(); }

        private:
            galay::kernel::AsyncWaiterAwaitable<Result> m_inner;
        };

        Awaitable wait() noexcept { return Awaitable(&m_waiter); }
        bool is_ready() const noexcept { return m_waiter.is_ready(); }

        void notify(Result result = {}) {
            // The first completion wins when cleanup reaches an already finished send.
            [[maybe_unused]] const bool completed = m_waiter.notify(std::move(result));
        }

        void fail(galay::kernel::IOErrorCode code = galay::kernel::kClosed) {
            notify(std::unexpected(galay::kernel::IOError(code, 0)));
        }

    private:
        galay::kernel::AsyncWaiter<Result> m_waiter;
    };
    using WaiterPtr = std::shared_ptr<Waiter>;

    Http2Frame::uptr frame;
    std::string serialized;
    std::array<char, 17> inline_bytes{};
    uint8_t inline_size = 0;
    std::array<char, kHttp2FrameHeaderLength> header_bytes{};
    std::string owned_payload;
    std::shared_ptr<const std::string> shared_payload;
    size_t shared_payload_offset = 0;
    size_t shared_payload_length = static_cast<size_t>(-1);
    bool segmented_packet = false;
    WaiterPtr waiter;

    Http2OutgoingFrame() = default;
    Http2OutgoingFrame(Http2OutgoingFrame&&) noexcept = default;
    Http2OutgoingFrame& operator=(Http2OutgoingFrame&&) noexcept = default;

    Http2OutgoingFrame(Http2Frame::uptr f, WaiterPtr w = nullptr)
        : frame(std::move(f))
        , waiter(std::move(w))
    {
    }

    Http2OutgoingFrame(std::string bytes, WaiterPtr w = nullptr)
        : serialized(std::move(bytes))
        , waiter(std::move(w))
    {
    }

    static Http2OutgoingFrame inline_raw(const void* data, size_t len, WaiterPtr w = nullptr) {
        Http2OutgoingFrame out;
        if (data != nullptr && len > 0 && len <= out.inline_bytes.size()) {
            std::memcpy(out.inline_bytes.data(), data, len);
            out.inline_size = static_cast<uint8_t>(len);
        }
        out.waiter = std::move(w);
        return out;
    }

    static Http2OutgoingFrame settings_ack(WaiterPtr w = nullptr) {
        Http2OutgoingFrame out;
        out.inline_bytes[0] = 0;
        out.inline_bytes[1] = 0;
        out.inline_bytes[2] = 0;
        out.inline_bytes[3] = static_cast<char>(Http2FrameType::Settings);
        out.inline_bytes[4] = static_cast<char>(Http2FrameFlags::kAck);
        out.inline_bytes[5] = 0;
        out.inline_bytes[6] = 0;
        out.inline_bytes[7] = 0;
        out.inline_bytes[8] = 0;
        out.inline_size = 9;
        out.waiter = std::move(w);
        return out;
    }

    static Http2OutgoingFrame rst_stream(uint32_t stream_id,
                                         Http2ErrorCode error,
                                         WaiterPtr w = nullptr) {
        Http2OutgoingFrame out;
        const uint32_t sid = stream_id & 0x7FFFFFFFu;
        const uint32_t code = static_cast<uint32_t>(error);
        out.inline_bytes[0] = 0;
        out.inline_bytes[1] = 0;
        out.inline_bytes[2] = 4;
        out.inline_bytes[3] = static_cast<char>(Http2FrameType::RstStream);
        out.inline_bytes[4] = 0;
        out.inline_bytes[5] = static_cast<char>((sid >> 24) & 0xFFu);
        out.inline_bytes[6] = static_cast<char>((sid >> 16) & 0xFFu);
        out.inline_bytes[7] = static_cast<char>((sid >> 8) & 0xFFu);
        out.inline_bytes[8] = static_cast<char>(sid & 0xFFu);
        out.inline_bytes[9] = static_cast<char>((code >> 24) & 0xFFu);
        out.inline_bytes[10] = static_cast<char>((code >> 16) & 0xFFu);
        out.inline_bytes[11] = static_cast<char>((code >> 8) & 0xFFu);
        out.inline_bytes[12] = static_cast<char>(code & 0xFFu);
        out.inline_size = 13;
        out.waiter = std::move(w);
        return out;
    }

    static Http2OutgoingFrame window_update(uint32_t stream_id,
                                            uint32_t increment,
                                            WaiterPtr w = nullptr) {
        Http2OutgoingFrame out;
        const uint32_t sid = stream_id & 0x7FFFFFFFu;
        const uint32_t inc = increment & 0x7FFFFFFFu;
        out.inline_bytes[0] = 0;
        out.inline_bytes[1] = 0;
        out.inline_bytes[2] = 4;
        out.inline_bytes[3] = static_cast<char>(Http2FrameType::WindowUpdate);
        out.inline_bytes[4] = 0;
        out.inline_bytes[5] = static_cast<char>((sid >> 24) & 0xFFu);
        out.inline_bytes[6] = static_cast<char>((sid >> 16) & 0xFFu);
        out.inline_bytes[7] = static_cast<char>((sid >> 8) & 0xFFu);
        out.inline_bytes[8] = static_cast<char>(sid & 0xFFu);
        out.inline_bytes[9] = static_cast<char>((inc >> 24) & 0xFFu);
        out.inline_bytes[10] = static_cast<char>((inc >> 16) & 0xFFu);
        out.inline_bytes[11] = static_cast<char>((inc >> 8) & 0xFFu);
        out.inline_bytes[12] = static_cast<char>(inc & 0xFFu);
        out.inline_size = 13;
        out.waiter = std::move(w);
        return out;
    }

    static Http2OutgoingFrame ping(const uint8_t opaque[8],
                                   bool ack,
                                   WaiterPtr w = nullptr) {
        Http2OutgoingFrame out;
        out.inline_bytes[0] = 0;
        out.inline_bytes[1] = 0;
        out.inline_bytes[2] = 8;
        out.inline_bytes[3] = static_cast<char>(Http2FrameType::Ping);
        out.inline_bytes[4] = ack ? static_cast<char>(Http2FrameFlags::kAck) : 0;
        out.inline_bytes[5] = 0;
        out.inline_bytes[6] = 0;
        out.inline_bytes[7] = 0;
        out.inline_bytes[8] = 0;
        if (opaque != nullptr) {
            std::memcpy(out.inline_bytes.data() + 9, opaque, 8);
        }
        out.inline_size = 17;
        out.waiter = std::move(w);
        return out;
    }

    static Http2OutgoingFrame segmented(std::array<char, kHttp2FrameHeaderLength> header,
                                        std::string payload,
                                        WaiterPtr w = nullptr) {
        Http2OutgoingFrame frame;
        frame.header_bytes = std::move(header);
        frame.owned_payload = std::move(payload);
        frame.segmented_packet = true;
        frame.waiter = std::move(w);
        return frame;
    }

    static Http2OutgoingFrame segmented_shared(std::array<char, kHttp2FrameHeaderLength> header,
                                              std::shared_ptr<const std::string> payload,
                                              WaiterPtr w = nullptr) {
        Http2OutgoingFrame frame;
        frame.header_bytes = std::move(header);
        frame.shared_payload = std::move(payload);
        frame.segmented_packet = true;
        frame.waiter = std::move(w);
        return frame;
    }

    static Http2OutgoingFrame segmented_shared(std::array<char, kHttp2FrameHeaderLength> header,
                                              std::shared_ptr<const std::string> payload,
                                              size_t offset,
                                              size_t length,
                                              WaiterPtr w = nullptr) {
        Http2OutgoingFrame frame = segmented_shared(std::move(header), std::move(payload), std::move(w));
        frame.shared_payload_offset = offset;
        frame.shared_payload_length = length;
        return frame;
    }

    bool is_segmented() const {
        return segmented_packet;
    }

    bool is_empty() const {
        return inline_size == 0 && !segmented_packet && !frame && serialized.empty();
    }

    size_t serialized_size() const {
        if (inline_size > 0) {
            return inline_size;
        }
        if (segmented_packet) {
            return header_bytes.size() + payload_size();
        }
        if (!serialized.empty()) {
            return serialized.size();
        }
        if (frame) {
            return kHttp2FrameHeaderLength + frame->header().length;
        }
        return 0;
    }

    void append_to(std::string& bytes) const {
        if (inline_size > 0) {
            bytes.append(inline_bytes.data(), inline_size);
            return;
        }
        if (segmented_packet) {
            bytes.append(header_bytes.data(), header_bytes.size());
            if (const char* payload = payload_data(); payload != nullptr) {
                bytes.append(payload, payload_size());
            }
            return;
        }
        if (!serialized.empty()) {
            bytes.append(serialized);
            return;
        }
        if (frame) {
            bytes.append(frame->serialize());
        }
    }

    std::string flatten() const {
        std::string bytes;
        bytes.reserve(serialized_size());
        append_to(bytes);
        return bytes;
    }

    size_t export_iovecs(std::array<struct iovec, 2>& iovecs) const {
        if (inline_size > 0) {
            iovecs[0] = {
                .iov_base = const_cast<char*>(inline_bytes.data()),
                .iov_len = inline_size,
            };
            return 1;
        }
        if (segmented_packet) {
            iovecs[0] = {
                .iov_base = const_cast<char*>(header_bytes.data()),
                .iov_len = header_bytes.size(),
            };
            if (const char* payload = payload_data(); payload != nullptr && payload_size() > 0) {
                iovecs[1] = {
                    .iov_base = const_cast<char*>(payload),
                    .iov_len = payload_size(),
                };
                return 2;
            }
            return 1;
        }

        if (!serialized.empty()) {
            iovecs[0] = {
                .iov_base = const_cast<char*>(serialized.data()),
                .iov_len = serialized.size(),
            };
            return 1;
        }

        return 0;
    }

private:
    const char* payload_data() const {
        if (shared_payload) {
            if (shared_payload_offset >= shared_payload->size()) {
                return nullptr;
            }
            return shared_payload->data() + shared_payload_offset;
        }
        if (!owned_payload.empty()) {
            return owned_payload.data();
        }
        return nullptr;
    }

    size_t payload_size() const {
        if (shared_payload) {
            if (shared_payload_offset >= shared_payload->size()) {
                return 0;
            }
            const auto available = shared_payload->size() - shared_payload_offset;
            return std::min(available, shared_payload_length);
        }
        return owned_payload.size();
    }

    Http2OutgoingFrame(const Http2OutgoingFrame&) = delete;
    Http2OutgoingFrame& operator=(const Http2OutgoingFrame&) = delete;
};

/**
 * @brief HTTP/2 分块请求体
 */
struct Http2ChunkedBody
{
    Http2ChunkedBody() = default;
    Http2ChunkedBody(Http2ChunkedBody&&) noexcept = default;
    Http2ChunkedBody& operator=(Http2ChunkedBody&&) noexcept = default;

    bool empty() const { return m_total_bytes == 0; }
    size_t size() const { return m_total_bytes; }
    size_t chunk_count() const { return m_chunk_count; }

    void clear() {
        m_single_chunk.clear();
        m_chunks.clear();
        m_total_bytes = 0;
        m_chunk_count = 0;
        m_single_view_cache.clear();
    }

    void shrink_for_pool(size_t max_retained_bytes) {
        clear();
        if (m_single_chunk.capacity() > max_retained_bytes) {
            std::string{}.swap(m_single_chunk);
        }
        if (m_chunks.capacity() > 8) {
            std::vector<std::string>{}.swap(m_chunks);
        }
        if (m_single_view_cache.capacity() > 1) {
            std::vector<std::string>{}.swap(m_single_view_cache);
        }
    }

    void set(std::string data) {
        clear();
        append(std::move(data));
    }

    void append(const std::string& data) {
        if (data.empty()) {
            return;
        }
        m_total_bytes += data.size();
        if (m_chunk_count == 0) {
            m_single_chunk = data;
            m_chunk_count = 1;
            m_single_view_cache.clear();
            return;
        }

        ensure_chunk_vector();
        m_chunks.push_back(data);
        ++m_chunk_count;
        m_single_view_cache.clear();
    }

    void append(std::string_view data) {
        if (data.empty()) {
            return;
        }
        m_total_bytes += data.size();
        if (m_chunk_count == 0) {
            m_single_chunk.assign(data.data(), data.size());
            m_chunk_count = 1;
            m_single_view_cache.clear();
            return;
        }

        ensure_chunk_vector();
        m_chunks.emplace_back(data);
        ++m_chunk_count;
        m_single_view_cache.clear();
    }

    void append(std::string&& data) {
        if (data.empty()) {
            return;
        }
        m_total_bytes += data.size();
        if (m_chunk_count == 0) {
            m_single_chunk = std::move(data);
            m_chunk_count = 1;
            m_single_view_cache.clear();
            return;
        }

        ensure_chunk_vector();
        m_chunks.push_back(std::move(data));
        ++m_chunk_count;
        m_single_view_cache.clear();
    }

    const std::vector<std::string>& view() const {
        if (m_chunk_count == 0 || !m_chunks.empty()) {
            return m_chunks;
        }

        m_single_view_cache.clear();
        m_single_view_cache.push_back(m_single_chunk);
        return m_single_view_cache;
    }

    std::vector<std::string> take_chunks() {
        if (m_chunk_count == 0) {
            return {};
        }

        m_single_view_cache.clear();
        m_total_bytes = 0;
        m_chunk_count = 0;

        if (!m_chunks.empty()) {
            m_single_chunk.clear();
            return std::exchange(m_chunks, {});
        }

        std::vector<std::string> out;
        out.reserve(1);
        out.push_back(std::move(m_single_chunk));
        m_single_chunk.clear();
        return out;
    }

    std::string coalesce() const {
        if (m_chunk_count == 0) {
            return {};
        }

        if (m_chunks.empty()) {
            return m_single_chunk;
        }

        std::string out;
        out.reserve(m_total_bytes);
        for (const auto& chunk : m_chunks) {
            out.append(chunk);
        }
        return out;
    }

    std::string take_coalesced() {
        if (m_chunk_count == 0) {
            return {};
        }

        if (m_chunks.empty()) {
            m_total_bytes = 0;
            m_chunk_count = 0;
            m_single_view_cache.clear();
            return std::exchange(m_single_chunk, {});
        }

        auto out = coalesce();
        clear();
        return out;
    }

    std::string take_single_chunk() {
        if (m_chunk_count == 1 && m_chunks.empty()) {
            m_total_bytes = 0;
            m_chunk_count = 0;
            m_single_view_cache.clear();
            return std::exchange(m_single_chunk, {});
        }
        return take_coalesced();
    }

    explicit operator std::string() const {
        return coalesce();
    }

    /**
     * @brief 显式深拷贝分块 body 内容，缓存不作为语义状态复制。
     * @return 独立持有相同 body 数据的新对象。
     */
    Http2ChunkedBody clone() const {
        Http2ChunkedBody copy;
        copy.m_single_chunk = m_single_chunk;
        copy.m_chunks = m_chunks;
        copy.m_total_bytes = m_total_bytes;
        copy.m_chunk_count = m_chunk_count;
        return copy;
    }

private:
    Http2ChunkedBody(const Http2ChunkedBody&) = delete;
    Http2ChunkedBody& operator=(const Http2ChunkedBody&) = delete;

    void ensure_chunk_vector() {
        if (m_chunk_count == 1 && m_chunks.empty()) {
            m_chunks.reserve(2);
            m_chunks.push_back(std::move(m_single_chunk));
        }
    }

    std::string m_single_chunk;
    std::vector<std::string> m_chunks;
    size_t m_total_bytes = 0;
    size_t m_chunk_count = 0;
    mutable std::vector<std::string> m_single_view_cache;
};

namespace detail {

enum class Http2RequestCommonHeaderIndex : uint8_t {
    ContentLength = 0,
    ContentType,
    AcceptEncoding,
    UserAgent,
    Count
};

inline bool equals_lower_ascii(std::string_view lhs, std::string_view rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (size_t i = 0; i < lhs.size(); ++i) {
        unsigned char ch = static_cast<unsigned char>(lhs[i]);
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<unsigned char>(ch - 'A' + 'a');
        }
        if (ch != static_cast<unsigned char>(rhs[i])) {
            return false;
        }
    }
    return true;
}

inline std::optional<Http2RequestCommonHeaderIndex>
match_http2_request_common_header(std::string_view name) {
    if (equals_lower_ascii(name, "content-length")) {
        return Http2RequestCommonHeaderIndex::ContentLength;
    }
    if (equals_lower_ascii(name, "content-type")) {
        return Http2RequestCommonHeaderIndex::ContentType;
    }
    if (equals_lower_ascii(name, "accept-encoding")) {
        return Http2RequestCommonHeaderIndex::AcceptEncoding;
    }
    if (equals_lower_ascii(name, "user-agent")) {
        return Http2RequestCommonHeaderIndex::UserAgent;
    }
    return std::nullopt;
}

} // namespace detail

/**
 * @brief HTTP/2 静态响应配置。
 * @details 该结构描述 exact path 命中的预配置响应。body 由配置对象持有；
 *          static fast path 会复用预编码 header block，避免热路径重复 HPACK 编码。
 */
struct H2StaticResponse
{
    int status = 200;                                      ///< HTTP status code，默认 200。
    std::string content_type = "application/octet-stream"; ///< Content-Type，默认二进制。
    std::string body;                                      ///< 静态响应 body，允许为空。
    bool allow_head = true;                                ///< 是否允许 HEAD 复用该静态响应。
};

/**
 * @brief HTTP/2 exact path 静态路由配置。
 * @details path 按原始 `:path` 精确匹配；encoded_headers 由 builder/runtime config
 *          预先填充，运行时只读复用。
 */
struct H2StaticRoute
{
    std::string path;                                      ///< 精确匹配的 request `:path`。
    H2StaticResponse response;                             ///< 命中后发送的静态响应。
    std::shared_ptr<const std::string> encoded_headers;     ///< 预编码 HPACK 响应头块。
    std::shared_ptr<const std::string> shared_body;         ///< 预持有响应体，供 DATA frame 快路径复用。
};

inline std::shared_ptr<const std::string> encode_h2_static_response_headers(
    const H2StaticResponse& response) {
    HpackEncoder encoder;
    auto block = encoder.encode_stateless({
        {":status", std::to_string(response.status)},
        {"content-type", response.content_type},
        {"content-length", std::to_string(response.body.size())},
    });
    return std::make_shared<const std::string>(std::move(block));
}

inline void prepare_h2_static_route(H2StaticRoute& route) {
    if (!route.encoded_headers) {
        route.encoded_headers = encode_h2_static_response_headers(route.response);
    }
    if (!route.response.body.empty() && !route.shared_body) {
        route.shared_body = std::make_shared<const std::string>(route.response.body);
    }
}

inline H2StaticRoute make_h2_static_route(std::string path, H2StaticResponse response) {
    H2StaticRoute route{
        .path = std::move(path),
        .response = std::move(response),
    };
    prepare_h2_static_route(route);
    return route;
}

/**
 * @brief HTTP/2 请求结构
 */
struct Http2Request
{
    Http2Request() = default;
    Http2Request(Http2Request&&) noexcept = default;
    Http2Request& operator=(Http2Request&&) noexcept = default;

    std::string method;
    std::string scheme;
    std::string authority;
    std::string path;
    std::vector<Http2HeaderField> headers;
    Http2ChunkedBody body;
    
    // 获取伪头部
    std::string_view get_header_view(std::string_view name) const noexcept {
        if (const auto* common = get_common_header_ptr(name); common != nullptr) {
            return *common;
        }
        for (const auto& h : headers) {
            if (h.name == name) return h.value;
        }
        return {};
    }

    std::string get_header(const std::string& name) const {
        return std::string(get_header_view(name));
    }

    void set_common_header(detail::Http2RequestCommonHeaderIndex idx, std::string value) {
        const size_t index = static_cast<size_t>(idx);
        m_common_headers[index] = std::move(value);
        m_common_header_present.set(index);
    }

    void set_body(std::string data) { body.set(std::move(data)); }
    void clear() {
        method.clear();
        scheme.clear();
        authority.clear();
        path.clear();
        headers.clear();
        body.clear();
        for (auto& value : m_common_headers) {
            value.clear();
        }
        m_common_header_present.reset();
    }

    void shrink_for_pool(size_t max_retained_bytes) {
        clear();
        if (path.capacity() > 4096) {
            std::string{}.swap(path);
        }
        if (authority.capacity() > 4096) {
            std::string{}.swap(authority);
        }
        if (headers.capacity() > 64) {
            std::vector<Http2HeaderField>{}.swap(headers);
        }
        body.shrink_for_pool(max_retained_bytes);
        for (auto& value : m_common_headers) {
            if (value.capacity() > 4096) {
                std::string{}.swap(value);
            }
        }
    }
    size_t body_size() const { return body.size(); }
    size_t body_chunk_count() const { return body.chunk_count(); }
    const std::vector<std::string>& body_chunks() const { return body.view(); }
    std::vector<std::string> take_body_chunks() { return body.take_chunks(); }
    std::string coalesced_body() const { return body.coalesce(); }
    std::string take_coalesced_body() { return body.take_coalesced(); }
    std::string take_single_body_chunk() { return body.take_single_chunk(); }

    /**
     * @brief 显式深拷贝请求状态，包括伪头、普通头、常用头缓存和 body。
     * @return 独立持有相同请求数据的新对象。
     */
    Http2Request clone() const {
        Http2Request copy;
        copy.method = method;
        copy.scheme = scheme;
        copy.authority = authority;
        copy.path = path;
        copy.headers = headers;
        copy.body = body.clone();
        copy.m_common_headers = m_common_headers;
        copy.m_common_header_present = m_common_header_present;
        return copy;
    }

private:
    Http2Request(const Http2Request&) = delete;
    Http2Request& operator=(const Http2Request&) = delete;

    const std::string* get_common_header_ptr(std::string_view name) const {
        auto slot = detail::match_http2_request_common_header(name);
        if (!slot) {
            return nullptr;
        }

        const size_t index = static_cast<size_t>(*slot);
        if (!m_common_header_present.test(index)) {
            return nullptr;
        }
        return &m_common_headers[index];
    }

    std::array<std::string, static_cast<size_t>(detail::Http2RequestCommonHeaderIndex::Count)> m_common_headers{};
    std::bitset<static_cast<size_t>(detail::Http2RequestCommonHeaderIndex::Count)> m_common_header_present;
};

/**
 * @brief HTTP/2 响应结构
 */
struct Http2Response
{
    Http2Response() = default;
    Http2Response(Http2Response&&) noexcept = default;
    Http2Response& operator=(Http2Response&&) noexcept = default;

    int status = 200;
    std::vector<Http2HeaderField> headers;
    std::string body;
    
    void set_header(const std::string& name, const std::string& value) {
        for (auto& h : headers) {
            if (h.name == name) {
                h.value = value;
                return;
            }
        }
        headers.push_back({name, value});
    }
    
    void set_status(int code) { status = code; }
    void set_body(std::string data) { body = std::move(data); }
    void clear() {
        status = 200;
        headers.clear();
        body.clear();
    }

    void shrink_for_pool(size_t max_retained_bytes) {
        clear();
        if (headers.capacity() > 64) {
            std::vector<Http2HeaderField>{}.swap(headers);
        }
        if (body.capacity() > max_retained_bytes) {
            std::string{}.swap(body);
        }
    }

    /**
     * @brief 显式深拷贝响应状态。
     * @return 独立持有相同 status、headers 和 body 的新对象。
     */
    Http2Response clone() const {
        Http2Response copy;
        copy.status = status;
        copy.headers = headers;
        copy.body = body;
        return copy;
    }

private:
    Http2Response(const Http2Response&) = delete;
    Http2Response& operator=(const Http2Response&) = delete;
};

/**
 * @brief HTTP/2 流
 */
enum class Http2StreamEvent : uint32_t {
    None = 0,
    HeadersReady = 1u << 0,
    DataArrived = 1u << 1,
    RequestComplete = 1u << 2,
    ResponseComplete = 1u << 3,
    Reset = 1u << 4,
    WindowUpdated = 1u << 5,
};

constexpr Http2StreamEvent operator|(Http2StreamEvent lhs, Http2StreamEvent rhs) noexcept {
    using U = std::underlying_type_t<Http2StreamEvent>;
    return static_cast<Http2StreamEvent>(static_cast<U>(lhs) | static_cast<U>(rhs));
}

constexpr Http2StreamEvent operator&(Http2StreamEvent lhs, Http2StreamEvent rhs) noexcept {
    using U = std::underlying_type_t<Http2StreamEvent>;
    return static_cast<Http2StreamEvent>(static_cast<U>(lhs) & static_cast<U>(rhs));
}

inline Http2StreamEvent& operator|=(Http2StreamEvent& lhs, Http2StreamEvent rhs) noexcept {
    lhs = lhs | rhs;
    return lhs;
}

constexpr bool has_http2_stream_event(Http2StreamEvent events, Http2StreamEvent event) noexcept {
    using U = std::underlying_type_t<Http2StreamEvent>;
    return (static_cast<U>(events & event) != 0);
}

class Http2Stream : public std::enable_shared_from_this<Http2Stream>
{
public:
    using ptr = std::shared_ptr<Http2Stream>;

    class ReplyAndWaitAwaitable
        : public galay::kernel::TimeoutSupport<ReplyAndWaitAwaitable>
    {
    public:
        explicit ReplyAndWaitAwaitable(Http2OutgoingFrame::WaiterPtr waiter)
            : m_waiter(std::move(waiter))
            , m_wait_awaitable(m_waiter ? m_waiter->wait() : Http2OutgoingFrame::Waiter::Awaitable(nullptr))
        {
        }

        bool await_ready() const noexcept {
            return m_wait_awaitable.await_ready();
        }

        template<typename Handle>
        bool await_suspend(Handle handle) {
            return m_wait_awaitable.await_suspend(handle);
        }

        ReplyAndWaitAwaitable& wait() & { return *this; }
        ReplyAndWaitAwaitable&& wait() && { return std::move(*this); }

        std::expected<void, galay::kernel::IOError> await_resume() {
            return m_wait_awaitable.await_resume();
        }

        void bind_timeout_timer(const galay::kernel::TimeoutTimer::ptr& timer) noexcept {
            m_wait_awaitable.bind_timeout_timer(timer);
        }

        void mark_timeout() noexcept {
            m_wait_awaitable.mark_timeout();
        }

    private:
        Http2OutgoingFrame::WaiterPtr m_waiter;
        Http2OutgoingFrame::Waiter::Awaitable m_wait_awaitable;
    };

    class CompletionAwaitable
        : public galay::kernel::TimeoutSupport<CompletionAwaitable>
    {
    public:
        CompletionAwaitable(std::shared_ptr<Http2Stream> keepalive,
                            galay::kernel::AsyncWaiter<void>* waiter)
            : m_keepalive(std::move(keepalive))
            , m_wait_awaitable(waiter)
        {
        }

        bool await_ready() const noexcept {
            return m_wait_awaitable.await_ready();
        }

        template<typename Handle>
        bool await_suspend(Handle handle) noexcept {
            return m_wait_awaitable.await_suspend(handle);
        }

        std::expected<void, galay::kernel::IOError> await_resume() {
            return m_wait_awaitable.await_resume();
        }

        void bind_timeout_timer(const galay::kernel::TimeoutTimer::ptr& timer) noexcept {
            m_wait_awaitable.bind_timeout_timer(timer);
        }

        void mark_timeout() noexcept {
            m_wait_awaitable.mark_timeout();
        }

    private:
        std::shared_ptr<Http2Stream> m_keepalive;
        galay::kernel::AsyncWaiterAwaitable<void> m_wait_awaitable;
    };

    ~Http2Stream() {
        notify_pending_data_waiters();
    }

    // 流 ID
    uint32_t stream_id() const { return m_stream_id; }
    
    // 流状态
    Http2StreamState state() const noexcept { return m_state; }
    void set_state(Http2StreamState state) noexcept { m_state = state; }
    
    // 流量控制窗口
    int32_t send_window() const noexcept { return m_send_window; }
    int32_t recv_window() const { return m_recv_window; }
    
    void adjust_send_window(int32_t delta) noexcept { m_send_window += delta; }
    void adjust_recv_window(int32_t delta) { m_recv_window += delta; }
    
    // END_STREAM 标志
    bool is_end_stream_received() const { return m_end_stream_received; }
    bool is_end_stream_sent() const { return m_end_stream_sent; }
    void set_end_stream_received() { m_end_stream_received = true; }
    void set_end_stream_sent() { m_end_stream_sent = true; }
    
    // END_HEADERS 标志
    bool is_end_headers_received() const { return m_end_headers_received; }
    void set_end_headers_received() { m_end_headers_received = true; }
    
    // 头部块累积（用于 CONTINUATION）
    void append_header_block(const std::string& data) { m_header_block.append(data); }
    void append_header_block(std::string_view data) { m_header_block.append(data.data(), data.size()); }
    const std::string& header_block() const { return m_header_block; }
    void clear_header_block() { m_header_block.clear(); }

    // 已解码的头部字段（由 StreamManager 在 reader_loop 中按帧顺序解码）
    void set_decoded_headers(std::vector<Http2HeaderField> fields) { m_decoded_headers = std::move(fields); }
    const std::vector<Http2HeaderField>& decoded_headers() const { return m_decoded_headers; }
    bool has_decoded_headers() const { return !m_decoded_headers.empty(); }
    void clear_decoded_headers() { m_decoded_headers.clear(); }
    
    // 请求/响应数据
    Http2Request& request() { return m_request; }
    const Http2Request& request() const { return m_request; }
    
    Http2Response& response() { return m_response; }
    const Http2Response& response() const { return m_response; }
    
    // 数据累积
    void append_data(const std::string& data) { m_request.body.append(data); }
    void append_data(std::string&& data) { m_request.body.append(std::move(data)); }
    
    // 状态转换
    bool can_receive_headers() const {
        return m_state == Http2StreamState::Idle || 
               m_state == Http2StreamState::ReservedRemote ||
               m_state == Http2StreamState::Open ||
               m_state == Http2StreamState::HalfClosedLocal;
    }
    
    bool can_receive_data() const {
        return m_state == Http2StreamState::Open ||
               m_state == Http2StreamState::HalfClosedLocal;
    }
    
    bool can_send_headers() const {
        return m_state == Http2StreamState::Idle ||
               m_state == Http2StreamState::ReservedLocal ||
               m_state == Http2StreamState::Open ||
               m_state == Http2StreamState::HalfClosedRemote;
    }
    
    bool can_send_data() const {
        return m_state == Http2StreamState::Idle ||
               m_state == Http2StreamState::Open ||
               m_state == Http2StreamState::HalfClosedRemote;
    }
    
    // 处理接收到的帧后的状态转换
    void on_headers_received(bool end_stream) {
        if (m_state == Http2StreamState::Idle) {
            m_state = Http2StreamState::Open;
        } else if (m_state == Http2StreamState::ReservedRemote) {
            m_state = Http2StreamState::HalfClosedLocal;
        }
        if (end_stream) {
            m_end_stream_received = true;
            if (m_state == Http2StreamState::Open) {
                m_state = Http2StreamState::HalfClosedRemote;
            } else if (m_state == Http2StreamState::HalfClosedLocal) {
                m_state = Http2StreamState::Closed;
            }
        }
        notify_retire_if_closed();
    }
    
    void on_data_received(bool end_stream) {
        if (end_stream) {
            m_end_stream_received = true;
            if (m_state == Http2StreamState::Open) {
                m_state = Http2StreamState::HalfClosedRemote;
            } else if (m_state == Http2StreamState::HalfClosedLocal) {
                m_state = Http2StreamState::Closed;
            }
        }
        notify_retire_if_closed();
    }
    
    // 处理发送帧后的状态转换
    void on_headers_sent(bool end_stream) {
        if (m_state == Http2StreamState::Idle) {
            m_state = Http2StreamState::Open;
        } else if (m_state == Http2StreamState::ReservedLocal) {
            m_state = Http2StreamState::HalfClosedRemote;
        }
        if (end_stream) {
            m_end_stream_sent = true;
            if (m_state == Http2StreamState::Open) {
                m_state = Http2StreamState::HalfClosedLocal;
            } else if (m_state == Http2StreamState::HalfClosedRemote) {
                m_state = Http2StreamState::Closed;
            }
        }
        notify_retire_if_closed();
    }
    
    void on_data_sent(bool end_stream) {
        if (m_state == Http2StreamState::Idle) {
            m_state = Http2StreamState::Open;
        }
        if (end_stream) {
            m_end_stream_sent = true;
            if (m_state == Http2StreamState::Open) {
                m_state = Http2StreamState::HalfClosedLocal;
            } else if (m_state == Http2StreamState::HalfClosedRemote) {
                m_state = Http2StreamState::Closed;
            }
        }
        notify_retire_if_closed();
    }
    
    void on_rst_stream_received() {
        m_state = Http2StreamState::Closed;
        notify_retire_if_closed();
    }
    
    void on_rst_stream_sent() {
        m_state = Http2StreamState::Closed;
        notify_retire_if_closed();
    }

private:
    enum class PendingSendKind : uint8_t {
        kData,
        kRawFrame,
        kHeaders,
        kEncodedHeaders,
    };

    struct PendingDataSend {
        PendingSendKind kind = PendingSendKind::kData;
        std::shared_ptr<const std::string> payload;
        Http2Frame::uptr raw_frame;
        std::vector<Http2HeaderField> headers;
        size_t offset = 0;
        bool end_stream = false;
        bool end_headers = true;
        Http2OutgoingFrame::WaiterPtr waiter;
    };

    static uint32_t normalize_max_frame_size(uint32_t max_frame_size) {
        if (max_frame_size < kDefaultMaxFrameSize) {
            return kDefaultMaxFrameSize;
        }
        return std::min<uint32_t>(max_frame_size, kMaxFrameSize);
    }

    int32_t available_conn_send_window() const {
        return m_conn_send_window != nullptr
            ? *m_conn_send_window
            : std::numeric_limits<int32_t>::max();
    }

    void consume_data_send_window(size_t bytes) {
        const auto delta = static_cast<int32_t>(bytes);
        m_send_window -= delta;
        if (m_conn_send_window != nullptr) {
            *m_conn_send_window -= delta;
        }
    }

    size_t available_data_chunk_size(const PendingDataSend& pending) const {
        if (!pending.payload || pending.offset >= pending.payload->size()) {
            return 0;
        }
        const auto stream_window = std::max<int32_t>(m_send_window, 0);
        const auto conn_window = std::max<int32_t>(available_conn_send_window(), 0);
        if (stream_window == 0 || conn_window == 0) {
            return 0;
        }
        return std::min<size_t>({
            pending.payload->size() - pending.offset,
            static_cast<size_t>(m_max_frame_size),
            static_cast<size_t>(stream_window),
            static_cast<size_t>(conn_window)
        });
    }

    bool is_on_io_owner() const noexcept {
        const auto* owner = m_io_owner.load(std::memory_order_acquire);
        return owner == nullptr || owner == galay::kernel::detail::current_scheduler();
    }

    bool is_send_channel_unavailable() const noexcept {
        return !is_on_io_owner() || (!m_send_queue && !m_send_channel) ||
               (m_send_channel != nullptr && m_send_channel->is_closed());
    }

    bool enqueue_outgoing_data_frame(Http2OutgoingFrame&& frame) {
        if (is_send_channel_unavailable()) {
            if (frame.waiter) {
                frame.waiter->fail();
            }
            return false;
        }
        if (m_send_channel) {
            auto waiter = frame.waiter;
            const bool sent = m_send_channel->send(std::move(frame));
            if (sent) {
                if (m_on_enqueue) {
                    m_on_enqueue();
                }
            } else if (waiter) {
                waiter->fail();
            }
            return sent;
        }
        if (m_send_queue) {
            m_send_queue->push_back(std::move(frame));
            return true;
        }
        return false;
    }

    enum class PendingDataFlushResult {
        Blocked,
        Progress,
        Complete
    };

    PendingDataFlushResult flush_pending_data_front(PendingDataSend& pending) {
        if (pending.kind == PendingSendKind::kRawFrame) {
            if (!pending.raw_frame) {
                if (pending.waiter) {
                    pending.waiter->fail();
                }
                return PendingDataFlushResult::Complete;
            }
            const bool is_hdr = pending.raw_frame->is_headers();
            const bool hdr_end_stream = is_hdr && pending.raw_frame->as_headers()->is_end_stream();
            const bool is_rst = pending.raw_frame->is_rst_stream();
            if (enqueue_outgoing_data_frame(
                    Http2OutgoingFrame{std::move(pending.raw_frame), pending.waiter})) {
                if (is_hdr) {
                    on_headers_sent(hdr_end_stream);
                } else if (is_rst) {
                    on_rst_stream_sent();
                }
            }
            return PendingDataFlushResult::Complete;
        }

        if (pending.kind == PendingSendKind::kHeaders) {
            if (is_send_channel_unavailable() || !m_encoder || !can_send_headers() ||
                !within_outbound_header_list_limit(pending.headers)) {
                if (pending.waiter) {
                    pending.waiter->fail();
                }
                return PendingDataFlushResult::Complete;
            }
            auto encoded = std::make_shared<const std::string>(m_encoder->encode(pending.headers));
            const bool sent = emit_encoded_headers_now(
                std::move(encoded), pending.end_stream, pending.end_headers, pending.waiter);
            // Waiter is notified inside emit_encoded_headers_now on failure.
            (void)sent;
            return PendingDataFlushResult::Complete;
        }

        if (pending.kind == PendingSendKind::kEncodedHeaders) {
            const bool sent = emit_encoded_headers_now(
                std::move(pending.payload), pending.end_stream, pending.end_headers, pending.waiter);
            // Waiter is notified inside emit_encoded_headers_now on failure.
            (void)sent;
            return PendingDataFlushResult::Complete;
        }

        const size_t payload_size = pending.payload ? pending.payload->size() : 0;
        if (payload_size == 0) {
            auto header_bytes = Http2FrameBuilder::data_header_bytes(
                m_stream_id, 0, pending.end_stream);
            if (pending.end_stream) {
                on_data_sent(true);
            }
            auto payload = pending.payload
                ? pending.payload
                : std::make_shared<const std::string>();
            const bool enqueued = enqueue_outgoing_data_frame(
                Http2OutgoingFrame::segmented_shared(
                    std::move(header_bytes), std::move(payload), pending.waiter));
            // Empty DATA enqueue failure already notified pending.waiter above.
            (void)enqueued;
            return PendingDataFlushResult::Complete;
        }

        const size_t chunk_size = available_data_chunk_size(pending);
        if (chunk_size == 0) {
            return PendingDataFlushResult::Blocked;
        }

        const bool final_chunk = pending.offset + chunk_size == payload_size;
        const bool frame_end_stream = pending.end_stream && final_chunk;
        auto header_bytes = Http2FrameBuilder::data_header_bytes(
            m_stream_id, chunk_size, frame_end_stream);
        auto waiter = final_chunk ? pending.waiter : nullptr;
        if (!enqueue_outgoing_data_frame(
                Http2OutgoingFrame::segmented_shared(
                    std::move(header_bytes),
                    pending.payload,
                    pending.offset,
                    chunk_size,
                    std::move(waiter)))) {
            return PendingDataFlushResult::Blocked;
        }

        consume_data_send_window(chunk_size);
        pending.offset += chunk_size;
        if (frame_end_stream) {
            on_data_sent(true);
        }
        return final_chunk ? PendingDataFlushResult::Complete
                           : PendingDataFlushResult::Progress;
    }

    bool flush_pending_data() {
        bool made_progress = false;
        while (!m_pending_data.empty() && (m_send_queue || m_send_channel)) {
            auto result = flush_pending_data_front(m_pending_data.front());
            if (result == PendingDataFlushResult::Blocked) {
                break;
            }
            made_progress = true;
            if (result == PendingDataFlushResult::Complete) {
                m_pending_data.pop_front();
            }
        }
        if (m_pending_data.empty()) {
            m_pending_end_stream = false;
        }
        return made_progress;
    }

    void notify_pending_data_waiters() {
        m_pending_end_stream = false;
        if (m_pending_data.empty()) {
            return;
        }
        std::vector<Http2OutgoingFrame::WaiterPtr> waiters;
        waiters.reserve(m_pending_data.size());
        for (auto& pending : m_pending_data) {
            if (pending.waiter) {
                waiters.push_back(std::move(pending.waiter));
            }
        }
        m_pending_data.clear();
        for (auto& w : waiters) {
            w->fail();
        }
    }

    bool queue_data_for_send(std::shared_ptr<const std::string> payload,
                             bool end_stream,
                             const Http2OutgoingFrame::WaiterPtr& waiter) {
        if (is_send_channel_unavailable() ||
            m_frame_queue_closed ||
            m_pending_end_stream ||
            !can_send_data()) {
            if (waiter) {
                waiter->fail();
            }
            return false;
        }
        if (end_stream) {
            m_pending_end_stream = true;
        }
        m_pending_data.push_back(PendingDataSend{
            .kind = PendingSendKind::kData,
            .payload = payload ? std::move(payload) : std::make_shared<const std::string>(),
            .offset = 0,
            .end_stream = end_stream,
            .waiter = waiter
        });
        const bool made_progress = flush_pending_data();
        // Remaining bytes stay in m_pending_data when window-blocked and flush on WINDOW_UPDATE.
        (void)made_progress;
        return true;
    }

public:
    // ==================== 帧队列 ====================

    /**
     * @brief 推入帧（由 StreamManager 调用）
     * @param frame 帧对象
     * @return 无返回值
     */
    void push_frame(Http2Frame::uptr frame) {
        if (!m_frame_queue_enabled) {
            return;
        }
        m_frame_channel.send(std::move(frame));
    }

    /**
     * @brief 标记帧队列关闭（由 StreamManager 在 RST_STREAM/GOAWAY 时调用）
     * @return 无返回值
     */
    void close_frame_queue() {
        if (m_frame_queue_closed) {
            return;
        }
        m_frame_queue_closed = true;
        notify_pending_data_waiters();
        mark_request_completed();
        mark_response_completed();
        m_frame_channel.send(Http2Frame::uptr{});
    }

    bool is_frame_queue_closed() const noexcept {
        return m_frame_queue_closed;
    }

    void set_frame_queue_enabled(bool enabled) { m_frame_queue_enabled = enabled; }
    bool is_frame_queue_enabled() const { return m_frame_queue_enabled; }

    void set_go_away_error(Http2GoAwayError error) { m_goaway_error = std::move(error); }
    bool has_go_away_error() const { return m_goaway_error.has_value(); }
    const std::optional<Http2GoAwayError>& go_away_error() const { return m_goaway_error; }

    Http2StreamEvent take_events() {
        auto events = m_pending_events;
        m_pending_events = Http2StreamEvent::None;
        m_active_queued = false;
        return events;
    }

    /**
     * @brief 获取下一帧的 Awaitable
     * @return co_await 后得到 expected<uptr, IOError>，空指针表示流已关闭
     */
    auto get_frame() {
        return m_frame_channel.recv();
    }

    /**
     * @brief 批量获取帧（至少 1 帧，最多 max_count）
     * @param max_count 最多处理的元素数量
     * @return co_await 后得到 expected<vector<uptr>, IOError>
     */
    auto get_frames(size_t max_count = galay::spsc::UnboundedChannel<Http2Frame::uptr>::DEFAULT_BATCH_SIZE) {
        return m_frame_channel.recv_batch(max_count);
    }

    /**
     * @brief 解码头部块
     * @param header_block 编码后的头部块
     * @return 解码后的头部字段；解码器缺失或解码失败时为空
     */
    std::vector<Http2HeaderField> decode_headers(const std::string& header_block) {
        if (!is_on_io_owner() || !m_decoder) return {};
        auto result = m_decoder->decode(header_block);
        if (!result) return {};
        return std::move(result.value());
    }

    void consume_decoded_headers_as_request() {
        if (!m_decoded_headers.empty()) {
            m_request.headers.reserve(m_request.headers.size() + m_decoded_headers.size());
        }
        for (auto& f : m_decoded_headers) {
            if (f.name == ":method") m_request.method = std::move(f.value);
            else if (f.name == ":scheme") m_request.scheme = std::move(f.value);
            else if (f.name == ":authority") m_request.authority = std::move(f.value);
            else if (f.name == ":path") m_request.path = std::move(f.value);
            else if (f.name == "content-length") {
                m_request.set_common_header(detail::Http2RequestCommonHeaderIndex::ContentLength,
                                          std::move(f.value));
            }
            else if (f.name == "content-type") {
                m_request.set_common_header(detail::Http2RequestCommonHeaderIndex::ContentType,
                                          std::move(f.value));
            }
            else if (f.name == "accept-encoding") {
                m_request.set_common_header(detail::Http2RequestCommonHeaderIndex::AcceptEncoding,
                                          std::move(f.value));
            }
            else if (f.name == "user-agent") {
                m_request.set_common_header(detail::Http2RequestCommonHeaderIndex::UserAgent,
                                          std::move(f.value));
            }
            else m_request.headers.push_back(std::move(f));
        }
        clear_decoded_headers();
    }

    void consume_decoded_headers_as_response() {
        if (!m_decoded_headers.empty()) {
            m_response.headers.reserve(m_response.headers.size() + m_decoded_headers.size());
        }
        bool seen_regular = false;
        bool seen_status = false;
        const bool is_trailer_block = m_has_valid_response_status && m_response.status >= 200;
        for (auto& f : m_decoded_headers) {
            if (!f.name.empty() && f.name.front() == ':') {
                if (is_trailer_block || seen_regular || f.name != ":status" || seen_status ||
                    !is_valid_http2_header_value(f.value)) {
                    m_response_headers_invalid = true;
                    continue;
                }
                int status = 0;
                const char* begin = f.value.data();
                const char* end = begin + f.value.size();
                const auto [ptr, ec] = std::from_chars(begin, end, status);
                if (ec != std::errc{} || ptr != end || f.value.size() != 3 ||
                    status < 100 || status > 599) {
                    m_response_headers_invalid = true;
                    continue;
                }
                seen_status = true;
                m_response.status = status;
                m_has_valid_response_status = true;
            } else {
                seen_regular = true;
                if (!is_valid_http2_regular_request_header(f.name, f.value)) {
                    m_response_headers_invalid = true;
                    continue;
                }
                m_response.headers.push_back(std::move(f));
            }
        }
        if (!is_trailer_block && !seen_status) {
            m_response_headers_invalid = true;
        }
        clear_decoded_headers();
    }

    bool has_invalid_response_headers() const noexcept {
        return m_response_headers_invalid;
    }

    void append_request_data(const std::string& data) {
        m_request.body.append(data);
    }

    void append_request_data(std::string&& data) {
        m_request.body.append(std::move(data));
    }

    void append_request_data(std::string_view data) {
        m_request.body.append(data);
    }

    void append_response_data(const std::string& data) {
        m_response.body.append(data);
    }

    void mark_request_completed() {
        if (m_request_completed) {
            return;
        }
        m_request_completed = true;
        m_request_waiter.notify();
    }

    void mark_response_completed() {
        if (m_response_completed) {
            return;
        }
        m_response_completed = true;
        m_response_waiter.notify();
    }

    bool is_request_completed() const {
        return m_request_completed;
    }

    bool is_response_completed() const {
        return m_response_completed;
    }

    CompletionAwaitable wait_request_complete() {
        return CompletionAwaitable(shared_from_this(), &m_request_waiter);
    }

    CompletionAwaitable wait_response_complete() {
        return CompletionAwaitable(shared_from_this(), &m_response_waiter);
    }

    // ==================== 发送接口 ====================

    /**
     * @brief 发送 HEADERS 帧
     * @param headers 头部字段集合
     * @param end_stream 是否结束当前流
     * @param end_headers 是否结束头部块
     * @return 无返回值
     */
    void send_headers(const std::vector<Http2HeaderField>& headers,
                     bool end_stream = false, bool end_headers = true) {
        const bool ok = send_headers_internal(headers, end_stream, end_headers, nullptr);
        // Fire-and-forget API; callers requiring status check use try_send_headers.
        (void)ok;
    }

    [[nodiscard]] bool try_send_headers(const std::vector<Http2HeaderField>& headers,
                                        bool end_stream = false,
                                        bool end_headers = true) {
        return send_headers_internal(headers, end_stream, end_headers, nullptr);
    }

    void send_encoded_headers(const std::string& header_block,
                            bool end_stream = false,
                            bool end_headers = true) {
        const bool ok = send_encoded_headers_internal(header_block, end_stream, end_headers, nullptr);
        (void)ok;
    }

    void send_encoded_headers(std::string&& header_block,
                            bool end_stream = false,
                            bool end_headers = true) {
        const bool ok = send_encoded_headers_internal(std::move(header_block), end_stream, end_headers, nullptr);
        (void)ok;
    }

    void send_encoded_headers(std::shared_ptr<const std::string> header_block,
                            bool end_stream = false,
                            bool end_headers = true) {
        const bool ok = send_encoded_headers_internal(std::move(header_block), end_stream, end_headers, nullptr);
        (void)ok;
    }

    /**
     * @brief 发送 DATA 帧
     * @param data 输入数据引用
     * @param end_stream 是否结束当前流
     * @return 无返回值
     */
    void send_data(const std::string& data, bool end_stream = false) {
        const bool ok = send_data_internal(data, end_stream, nullptr);
        // Fire-and-forget API; callers requiring status check use try_send_data.
        (void)ok;
    }

    void send_data(std::string&& data, bool end_stream = false) {
        const bool ok = send_data_internal(std::move(data), end_stream, nullptr);
        (void)ok;
    }

    void send_data(std::shared_ptr<const std::string> data, bool end_stream = false) {
        const bool ok = send_data_internal(std::move(data), end_stream, nullptr);
        (void)ok;
    }

    [[nodiscard]] bool try_send_data(const std::string& data, bool end_stream = false) {
        return send_data_internal(data, end_stream, nullptr);
    }

    [[nodiscard]] bool try_send_data(std::string&& data, bool end_stream = false) {
        return send_data_internal(std::move(data), end_stream, nullptr);
    }

    [[nodiscard]] bool try_send_data(std::shared_ptr<const std::string> data, bool end_stream = false) {
        return send_data_internal(std::move(data), end_stream, nullptr);
    }

    /**
     * @brief 发送 RST_STREAM 帧
     * @param error 错误信息
     * @return 无返回值
     */
    void send_rst_stream(Http2ErrorCode error) {
        send_rst_stream_internal(error, nullptr);
    }

    /**
     * @brief 批量发送帧（按顺序入队）
     * @param frames 帧集合
     * @return 无返回值
     */
    void send_frames(std::vector<Http2Frame::uptr> frames) {
        send_frame_batch_internal(std::move(frames), nullptr);
    }

    /**
     * @brief 批量发送 DATA 帧（最后一帧可带 END_STREAM）
     * @param chunks 数据块集合
     * @param end_stream 是否结束当前流
     * @return 无返回值
     */
    void send_data_batch(const std::vector<std::string>& chunks, bool end_stream = false) {
        send_data_batch_internal(chunks, end_stream, nullptr);
    }

    void send_data_chunks(std::vector<std::string>&& chunks, bool end_stream = false) {
        send_data_chunks_internal(std::move(chunks), end_stream, nullptr);
    }

    void send_headers_and_data(const std::vector<Http2HeaderField>& headers,
                            std::string data,
                            bool end_headers = true) {
        send_headers_and_data_internal(headers, std::move(data), end_headers, nullptr);
    }

    void send_headers_and_data_chunks(const std::vector<Http2HeaderField>& headers,
                                  std::vector<std::string>&& chunks,
                                  bool end_headers = true) {
        send_headers_and_data_chunks_internal(headers, std::move(chunks), end_headers, nullptr);
    }

    void send_encoded_headers_and_data(std::string header_block,
                                   std::string data,
                                   bool end_headers = true) {
        send_encoded_headers_and_data_internal(
            std::move(header_block), std::move(data), end_headers, nullptr);
    }

    void send_encoded_headers_and_data(std::shared_ptr<const std::string> header_block,
                                   std::string data,
                                   bool end_headers = true) {
        send_encoded_headers_and_data_internal(
            std::move(header_block), std::move(data), end_headers, nullptr);
    }

    void send_encoded_headers_and_data_chunks(std::string header_block,
                                         std::vector<std::string>&& chunks,
                                         bool end_headers = true) {
        send_encoded_headers_and_data_chunks_internal(
            std::move(header_block), std::move(chunks), end_headers, nullptr);
    }

    /**
     * @brief 帧优先 API：发送 HEADERS 并等待入队完成
     * @param headers 头部字段集合
     * @param end_stream 是否结束当前流
     * @param end_headers 是否结束头部块
     * @return ReplyAndWaitAwaitable 等待体，通过 co_await 执行并取得操作结果
     */
    ReplyAndWaitAwaitable reply_header(const std::vector<Http2HeaderField>& headers,
                                      bool end_stream = false,
                                      bool end_headers = true) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        const bool ok = send_headers_internal(headers, end_stream, end_headers, waiter);
        // Waiter is already notified on failure inside send_headers_internal.
        (void)ok;
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    ReplyAndWaitAwaitable reply_encoded_headers(const std::string& header_block,
                                             bool end_stream = false,
                                             bool end_headers = true) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        const bool ok = send_encoded_headers_internal(header_block, end_stream, end_headers, waiter);
        (void)ok;
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    ReplyAndWaitAwaitable reply_encoded_headers(std::string&& header_block,
                                             bool end_stream = false,
                                             bool end_headers = true) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        const bool ok = send_encoded_headers_internal(std::move(header_block), end_stream, end_headers, waiter);
        (void)ok;
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    ReplyAndWaitAwaitable reply_encoded_headers(std::shared_ptr<const std::string> header_block,
                                             bool end_stream = false,
                                             bool end_headers = true) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        const bool ok = send_encoded_headers_internal(std::move(header_block), end_stream, end_headers, waiter);
        (void)ok;
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    /**
     * @brief 帧优先 API：发送 DATA 并等待入队完成
     * @param data 输入数据引用
     * @param end_stream 是否结束当前流
     * @return ReplyAndWaitAwaitable 等待体，通过 co_await 执行并取得操作结果
     */
    ReplyAndWaitAwaitable reply_data(const std::string& data, bool end_stream = false) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        const bool ok = send_data_internal(data, end_stream, waiter);
        (void)ok;
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    ReplyAndWaitAwaitable reply_data(std::string&& data, bool end_stream = false) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        const bool ok = send_data_internal(std::move(data), end_stream, waiter);
        (void)ok;
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    ReplyAndWaitAwaitable reply_data(std::shared_ptr<const std::string> data, bool end_stream = false) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        const bool ok = send_data_internal(std::move(data), end_stream, waiter);
        (void)ok;
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    /**
     * @brief 帧优先 API：发送 RST_STREAM 并等待入队完成
     * @param error 错误信息
     * @return ReplyAndWaitAwaitable 等待体，通过 co_await 执行并取得操作结果
     */
    ReplyAndWaitAwaitable reply_rst(Http2ErrorCode error) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        send_rst_stream_internal(error, waiter);
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    /**
     * @brief 帧优先 API：批量发送帧并等待“最后一帧入队”完成
     * @param frames 帧集合
     * @return ReplyAndWaitAwaitable 等待体，通过 co_await 执行并取得操作结果
     */
    ReplyAndWaitAwaitable reply_frames(std::vector<Http2Frame::uptr> frames) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        send_frame_batch_internal(std::move(frames), waiter);
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    /**
     * @brief 帧优先 API：批量发送 DATA 并等待最后一帧入队
     * @param chunks 数据块集合
     * @param end_stream 是否结束当前流
     * @return ReplyAndWaitAwaitable 等待体，通过 co_await 执行并取得操作结果
     */
    ReplyAndWaitAwaitable reply_data_batch(const std::vector<std::string>& chunks,
                                         bool end_stream = false) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        send_data_batch_internal(chunks, end_stream, waiter);
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    ReplyAndWaitAwaitable reply_data_chunks(std::vector<std::string>&& chunks,
                                          bool end_stream = false) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        send_data_chunks_internal(std::move(chunks), end_stream, waiter);
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    ReplyAndWaitAwaitable reply_headers_and_data(const std::vector<Http2HeaderField>& headers,
                                             std::string data,
                                             bool end_headers = true) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        send_headers_and_data_internal(headers, std::move(data), end_headers, waiter);
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    ReplyAndWaitAwaitable reply_headers_and_data_chunks(const std::vector<Http2HeaderField>& headers,
                                                    std::vector<std::string>&& chunks,
                                                    bool end_headers = true) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        send_headers_and_data_chunks_internal(headers, std::move(chunks), end_headers, waiter);
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    ReplyAndWaitAwaitable reply_encoded_headers_and_data(std::string header_block,
                                                     std::string data,
                                                     bool end_headers = true) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        send_encoded_headers_and_data_internal(
            std::move(header_block), std::move(data), end_headers, waiter);
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    ReplyAndWaitAwaitable reply_encoded_headers_and_data(std::shared_ptr<const std::string> header_block,
                                                     std::string data,
                                                     bool end_headers = true) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        send_encoded_headers_and_data_internal(
            std::move(header_block), std::move(data), end_headers, waiter);
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    ReplyAndWaitAwaitable reply_encoded_headers_and_data_chunks(std::string header_block,
                                                           std::vector<std::string>&& chunks,
                                                           bool end_headers = true) {
        auto waiter = std::make_shared<Http2OutgoingFrame::Waiter>();
        send_encoded_headers_and_data_chunks_internal(
            std::move(header_block), std::move(chunks), end_headers, waiter);
        return ReplyAndWaitAwaitable(std::move(waiter));
    }

    /**
     * @brief 发送 WINDOW_UPDATE 帧
     * @param increment 窗口增量，单位为字节
     * @return 无返回值
     */
    void send_window_update(uint32_t increment) {
        if (is_send_channel_unavailable()) return;

        Http2OutgoingFrame outgoing = Http2OutgoingFrame::window_update(m_stream_id, increment);
        if (m_send_channel) {
            const bool sent = m_send_channel->send(std::move(outgoing));
            if (sent && m_on_enqueue) {
                m_on_enqueue();
            }
        } else {
            m_send_queue->push_back(std::move(outgoing));
        }
    }

public:
    // ==================== 优先级 ====================

    uint8_t weight() const { return m_weight; }
    uint32_t stream_dependency() const { return m_stream_dependency; }
    bool exclusive() const { return m_exclusive; }

    void set_priority(bool exclusive, uint32_t dependency, uint8_t weight) {
        m_exclusive = exclusive;
        m_stream_dependency = dependency;
        m_weight = weight;
    }

private:
    explicit Http2Stream(uint32_t stream_id)
        : m_stream_id(stream_id)
        , m_state(Http2StreamState::Idle)
        , m_send_window(kDefaultInitialWindowSize)
        , m_recv_window(kDefaultInitialWindowSize)
        , m_end_stream_received(false)
        , m_end_stream_sent(false)
        , m_end_headers_received(false)
    {
    }

    static ptr create(uint32_t stream_id) {
        return ptr(new Http2Stream(stream_id));
    }

    void attach_io(std::vector<Http2OutgoingFrame>* send_queue,
                  HpackEncoder* encoder,
                  HpackDecoder* decoder,
                  int32_t* conn_send_window = nullptr,
                  uint32_t max_frame_size = kDefaultMaxFrameSize,
                  uint32_t max_header_list_size = kDefaultMaxHeaderListSize) {
        m_send_queue = send_queue;
        m_shared_send_channel.reset();
        m_send_channel = nullptr;
        m_on_enqueue = nullptr;
        m_encoder = encoder;
        m_decoder = decoder;
        m_conn_send_window = conn_send_window;
        m_max_frame_size = normalize_max_frame_size(max_frame_size);
        m_max_header_list_size = max_header_list_size;
        m_io_attached = true;
        const bool made_progress = flush_pending_data();
        // made_progress only reports whether queued DATA was flushed after attaching IO.
        (void)made_progress;
    }

    void attach_io(galay::mpsc::UnboundedChannel<Http2OutgoingFrame>* send_channel,
                  HpackEncoder* encoder,
                  HpackDecoder* decoder,
                  int32_t* conn_send_window = nullptr,
                  uint32_t max_frame_size = kDefaultMaxFrameSize,
                  uint32_t max_header_list_size = kDefaultMaxHeaderListSize,
                  std::function<void()> on_enqueue = nullptr) {
        m_shared_send_channel.reset();
        m_send_channel = send_channel;
        m_on_enqueue = std::move(on_enqueue);
        m_send_queue = nullptr;
        m_encoder = encoder;
        m_decoder = decoder;
        m_conn_send_window = conn_send_window;
        m_max_frame_size = normalize_max_frame_size(max_frame_size);
        m_max_header_list_size = max_header_list_size;
        m_io_attached = true;
        const bool made_progress = flush_pending_data();
        // made_progress only reports whether queued DATA was flushed after attaching IO.
        (void)made_progress;
    }

    void attach_io(std::shared_ptr<galay::mpsc::UnboundedChannel<Http2OutgoingFrame>> send_channel,
                  HpackEncoder* encoder,
                  HpackDecoder* decoder,
                  int32_t* conn_send_window,
                  uint32_t max_frame_size,
                  uint32_t max_header_list_size,
                  std::function<void()> on_enqueue,
                  galay::kernel::Scheduler* io_owner) {
        m_io_owner = io_owner;
        m_shared_send_channel = std::move(send_channel);
        m_send_channel = m_shared_send_channel.get();
        m_on_enqueue = std::move(on_enqueue);
        m_send_queue = nullptr;
        m_encoder = encoder;
        m_decoder = decoder;
        m_conn_send_window = conn_send_window;
        m_max_frame_size = normalize_max_frame_size(max_frame_size);
        m_max_header_list_size = max_header_list_size;
        m_io_attached = true;
        const bool made_progress = flush_pending_data();
        // made_progress only reports whether queued DATA was flushed after attaching IO.
        (void)made_progress;
    }

    void detach_io() {
        m_retire_callback = nullptr;
        m_encoder = nullptr;
        m_decoder = nullptr;
        m_conn_send_window = nullptr;
        m_send_queue = nullptr;
        m_send_channel = nullptr;
        m_shared_send_channel.reset();
        m_on_enqueue = nullptr;
        m_io_attached = false;
        close_frame_queue();
    }

    void set_retire_callback(std::function<void(uint32_t)> callback) {
        m_retire_callback = std::move(callback);
    }

    uint32_t m_stream_id;
    Http2StreamState m_state;
    int32_t m_send_window;
    int32_t m_recv_window;
    bool m_end_stream_received;
    bool m_end_stream_sent;
    bool m_end_headers_received;
    std::string m_header_block;
    std::vector<Http2HeaderField> m_decoded_headers;
    Http2Request m_request;
    Http2Response m_response;

    // 帧通道
    galay::spsc::UnboundedChannel<Http2Frame::uptr> m_frame_channel;
    bool m_frame_queue_closed = false;
    bool m_frame_queue_enabled = true;
    std::optional<Http2GoAwayError> m_goaway_error;
    Http2StreamEvent m_pending_events = Http2StreamEvent::None;
    bool m_active_queued = false;
    galay::kernel::AsyncWaiter<void> m_request_waiter;
    galay::kernel::AsyncWaiter<void> m_response_waiter;
    bool m_request_completed = false;
    bool m_response_completed = false;
    bool m_response_headers_invalid = false;
    bool m_has_valid_response_status = false;

    // 优先级
    uint8_t m_weight = 16;
    uint32_t m_stream_dependency = 0;
    bool m_exclusive = false;

    // 发送队列和编解码器（由 StreamManager 绑定，全部状态在所属 IO 调度器线程内串行访问）
    std::atomic<galay::kernel::Scheduler*> m_io_owner{nullptr};
    std::shared_ptr<galay::mpsc::UnboundedChannel<Http2OutgoingFrame>> m_shared_send_channel;
    galay::mpsc::UnboundedChannel<Http2OutgoingFrame>* m_send_channel = nullptr;
    std::function<void()> m_on_enqueue;
    std::vector<Http2OutgoingFrame>* m_send_queue = nullptr;
    HpackEncoder* m_encoder = nullptr;
    HpackDecoder* m_decoder = nullptr;
    int32_t* m_conn_send_window = nullptr;
    uint32_t m_max_frame_size = kDefaultMaxFrameSize;
    uint32_t m_max_header_list_size = kDefaultMaxHeaderListSize;
    std::deque<PendingDataSend> m_pending_data;
    bool m_pending_end_stream = false;
    bool m_io_attached = false;
    std::function<void(uint32_t)> m_retire_callback;

    template<typename SocketType, ::galay::utils::RingBufferBackendStrategy Strategy>
    friend class Http2StreamManagerImpl;
    template<typename SocketType, ::galay::utils::RingBufferBackendStrategy Strategy>
    friend class Http2ConnImpl;
    friend class Http2StreamPool;
    friend class Http2ActiveStreamBatch;

    void notify_retire_if_closed() {
        if (m_state == Http2StreamState::Closed && m_retire_callback) {
            m_retire_callback(m_stream_id);
        }
    }

    static constexpr size_t kPoolRetainedBufferCap = 16384;

    void release_to_pool() {
        notify_pending_data_waiters();
        if (m_header_block.capacity() > kPoolRetainedBufferCap) {
            std::string{}.swap(m_header_block);
        } else {
            m_header_block.clear();
        }
        if (m_decoded_headers.capacity() > 64) {
            std::vector<Http2HeaderField>{}.swap(m_decoded_headers);
        } else {
            m_decoded_headers.clear();
        }
        m_request.shrink_for_pool(kPoolRetainedBufferCap);
        m_response.shrink_for_pool(kPoolRetainedBufferCap);

        std::destroy_at(&m_frame_channel);
        std::construct_at(&m_frame_channel);
        m_state = Http2StreamState::Idle;
        m_send_window = kDefaultInitialWindowSize;
        m_recv_window = kDefaultInitialWindowSize;
        m_end_stream_received = false;
        m_end_stream_sent = false;
        m_end_headers_received = false;
        m_frame_queue_closed = false;
        m_frame_queue_enabled = true;
        m_goaway_error.reset();
        m_pending_events = Http2StreamEvent::None;
        m_active_queued = false;

        std::destroy_at(&m_request_waiter);
        std::construct_at(&m_request_waiter);
        std::destroy_at(&m_response_waiter);
        std::construct_at(&m_response_waiter);
        m_request_completed = false;
        m_response_completed = false;
        m_response_headers_invalid = false;
        m_has_valid_response_status = false;

        m_weight = 16;
        m_stream_dependency = 0;
        m_exclusive = false;

        m_shared_send_channel.reset();
        m_io_owner = nullptr;
        m_send_channel = nullptr;
        m_on_enqueue = nullptr;
        m_send_queue = nullptr;
        m_encoder = nullptr;
        m_decoder = nullptr;
        m_conn_send_window = nullptr;
        m_max_frame_size = kDefaultMaxFrameSize;
        m_max_header_list_size = kDefaultMaxHeaderListSize;
        m_pending_data.clear();
        m_pending_end_stream = false;
        m_io_attached = false;
        m_retire_callback = nullptr;
    }

    bool within_outbound_header_list_limit(const std::vector<Http2HeaderField>& headers) const noexcept {
        size_t total = 0;
        for (const auto& h : headers) {
            const size_t field_size = h.size();
            if (field_size > m_max_header_list_size || total > m_max_header_list_size - field_size) {
                return false;
            }
            total += field_size;
        }
        return true;
    }

    bool send_headers_internal(const std::vector<Http2HeaderField>& headers,
                               bool end_stream,
                               bool end_headers,
                               const Http2OutgoingFrame::WaiterPtr& waiter) {
        if (is_send_channel_unavailable() || !m_encoder || m_pending_end_stream ||
            !can_send_headers() || !within_outbound_header_list_limit(headers)) {
            if (waiter) {
                waiter->fail();
            }
            return false;
        }
        if (!m_pending_data.empty()) {
            if (end_stream) {
                m_pending_end_stream = true;
            }
            m_pending_data.push_back(PendingDataSend{
                .kind = PendingSendKind::kHeaders,
                .headers = headers,
                .end_stream = end_stream,
                .end_headers = end_headers,
                .waiter = waiter
            });
            return true;
        }
        std::string header_block = m_encoder->encode(headers);
        return send_encoded_headers_internal(std::move(header_block), end_stream, end_headers, waiter);
    }

    bool send_encoded_headers_internal(const std::string& header_block,
                                       bool end_stream,
                                       bool end_headers,
                                       const Http2OutgoingFrame::WaiterPtr& waiter) {
        return send_encoded_headers_internal(
            std::make_shared<const std::string>(header_block), end_stream, end_headers, waiter);
    }

    bool send_encoded_headers_internal(std::string&& header_block,
                                       bool end_stream,
                                       bool end_headers,
                                       const Http2OutgoingFrame::WaiterPtr& waiter) {
        if (is_send_channel_unavailable() || m_pending_end_stream || !can_send_headers()) {
            if (waiter) {
                waiter->fail();
            }
            return false;
        }
        if (header_block.size() > m_max_header_list_size) {
            if (waiter) {
                waiter->fail();
            }
            return false;
        }
        if (m_pending_data.empty() && header_block.size() <= m_max_frame_size) {
            auto header_bytes = Http2FrameBuilder::headers_header_bytes(
                m_stream_id, header_block.size(), end_stream, end_headers);
            if (!enqueue_outgoing_data_frame(
                    Http2OutgoingFrame::segmented(
                        std::move(header_bytes), std::move(header_block), waiter))) {
                return false;
            }
            on_headers_sent(end_stream);
            return true;
        }
        return send_encoded_headers_internal(
            std::make_shared<const std::string>(std::move(header_block)),
            end_stream,
            end_headers,
            waiter);
    }

    bool send_encoded_headers_internal(std::shared_ptr<const std::string> header_block,
                                       bool end_stream,
                                       bool end_headers,
                                       const Http2OutgoingFrame::WaiterPtr& waiter) {
        if (is_send_channel_unavailable() || m_pending_end_stream || !can_send_headers()) {
            if (waiter) {
                waiter->fail();
            }
            return false;
        }

        auto payload = header_block ? std::move(header_block) : empty_shared_payload();
        if (payload->size() > m_max_header_list_size) {
            if (waiter) {
                waiter->fail();
            }
            return false;
        }

        if (!m_pending_data.empty()) {
            if (end_stream) {
                m_pending_end_stream = true;
            }
            m_pending_data.push_back(PendingDataSend{
                .kind = PendingSendKind::kEncodedHeaders,
                .payload = std::move(payload),
                .end_stream = end_stream,
                .end_headers = end_headers,
                .waiter = waiter
            });
            return true;
        }

        return emit_encoded_headers_now(std::move(payload), end_stream, end_headers, waiter);
    }

    bool emit_encoded_headers_now(std::shared_ptr<const std::string> header_block,
                                  bool end_stream,
                                  bool end_headers,
                                  const Http2OutgoingFrame::WaiterPtr& waiter) {
        if (is_send_channel_unavailable() || !can_send_headers()) {
            if (waiter) {
                waiter->fail();
            }
            return false;
        }

        auto payload = header_block ? std::move(header_block) : empty_shared_payload();
        if (payload->size() > m_max_header_list_size) {
            if (waiter) {
                waiter->fail();
            }
            return false;
        }

        const size_t total = payload->size();
        if (total == 0) {
            auto header_bytes = Http2FrameBuilder::headers_header_bytes(
                m_stream_id, 0, end_stream, end_headers);
            if (!enqueue_outgoing_data_frame(
                    Http2OutgoingFrame::segmented_shared(
                        std::move(header_bytes), std::move(payload), waiter))) {
                return false;
            }
            on_headers_sent(end_stream);
            return true;
        }

        // 单帧快速路径
        if (total <= m_max_frame_size) {
            auto header_bytes = Http2FrameBuilder::headers_header_bytes(
                m_stream_id, total, end_stream, end_headers);
            if (!enqueue_outgoing_data_frame(
                    Http2OutgoingFrame::segmented_shared(
                        std::move(header_bytes),
                        std::move(payload),
                        0,
                        total,
                        waiter))) {
                return false;
            }
            on_headers_sent(end_stream);
            return true;
        }

        // 多帧 HEADERS + CONTINUATION：复用 thread_local 缓冲并 send_batch 原子入队，零堆分配、零插帧
        auto& frames = outgoing_scratch((total + m_max_frame_size - 1) / m_max_frame_size);
        size_t offset = 0;
        bool first = true;
        while (offset < total) {
            const size_t chunk_size =
                std::min<size_t>(m_max_frame_size, total - offset);
            const bool final_chunk = offset + chunk_size == total;
            auto frame_waiter = final_chunk ? waiter : nullptr;
            if (first) {
                auto header_bytes = Http2FrameBuilder::headers_header_bytes(
                    m_stream_id, chunk_size, end_stream, final_chunk && end_headers);
                frames.push_back(Http2OutgoingFrame::segmented_shared(
                    std::move(header_bytes),
                    payload,
                    offset,
                    chunk_size,
                    std::move(frame_waiter)));
                first = false;
            } else {
                auto header_bytes = Http2FrameBuilder::continuation_header_bytes(
                    m_stream_id, chunk_size, final_chunk && end_headers);
                frames.push_back(Http2OutgoingFrame::segmented_shared(
                    std::move(header_bytes),
                    payload,
                    offset,
                    chunk_size,
                    std::move(frame_waiter)));
            }
            offset += chunk_size;
        }

        if (m_send_channel) {
            if (!m_send_channel->send_batch(std::move(frames))) {
                frames.clear();
                if (waiter) {
                    waiter->fail();
                }
                return false;
            }
            frames.clear();
            if (m_on_enqueue) {
                m_on_enqueue();
            }
        } else if (m_send_queue) {
            for (auto& f : frames) {
                m_send_queue->push_back(std::move(f));
            }
            frames.clear();
        } else {
            frames.clear();
            if (waiter) {
                waiter->fail();
            }
            return false;
        }
        on_headers_sent(end_stream);
        return true;
    }

    bool queue_or_send_owned_data(std::string&& data,
                                  bool end_stream,
                                  const Http2OutgoingFrame::WaiterPtr& waiter) {
        if (is_send_channel_unavailable() ||
            m_frame_queue_closed ||
            m_pending_end_stream ||
            !can_send_data()) {
            if (waiter) {
                waiter->fail();
            }
            return false;
        }
        if (m_pending_data.empty() && !is_send_channel_unavailable()) {
            const size_t len = data.size();
            if (len == 0) {
                auto header_bytes = Http2FrameBuilder::data_header_bytes(
                    m_stream_id, 0, end_stream);
                if (!enqueue_outgoing_data_frame(
                        Http2OutgoingFrame::segmented(
                            std::move(header_bytes), std::string{}, waiter))) {
                    return false;
                }
                if (end_stream) {
                    on_data_sent(true);
                }
                return true;
            }
            const auto stream_win = std::max<int32_t>(m_send_window, 0);
            const auto conn_win = std::max<int32_t>(available_conn_send_window(), 0);
            if (len <= static_cast<size_t>(m_max_frame_size) &&
                len <= static_cast<size_t>(stream_win) &&
                len <= static_cast<size_t>(conn_win)) {
                auto header_bytes = Http2FrameBuilder::data_header_bytes(
                    m_stream_id, len, end_stream);
                if (!enqueue_outgoing_data_frame(
                        Http2OutgoingFrame::segmented(
                            std::move(header_bytes), std::move(data), waiter))) {
                    return false;
                }
                consume_data_send_window(len);
                if (end_stream) {
                    on_data_sent(true);
                }
                return true;
            }
        }
        return queue_data_for_send(
            std::make_shared<const std::string>(std::move(data)), end_stream, waiter);
    }

    bool send_data_internal(const std::string& data,
                            bool end_stream,
                            const Http2OutgoingFrame::WaiterPtr& waiter) {
        return queue_data_for_send(std::make_shared<const std::string>(data), end_stream, waiter);
    }

    bool send_data_internal(std::string&& data,
                            bool end_stream,
                            const Http2OutgoingFrame::WaiterPtr& waiter) {
        return queue_or_send_owned_data(std::move(data), end_stream, waiter);
    }

    bool send_data_internal(std::shared_ptr<const std::string> data,
                            bool end_stream,
                            const Http2OutgoingFrame::WaiterPtr& waiter) {
        return queue_data_for_send(std::move(data), end_stream, waiter);
    }

    void send_rst_stream_internal(Http2ErrorCode error,
                               const Http2OutgoingFrame::WaiterPtr& waiter) {
        if (is_send_channel_unavailable()) {
            if (waiter) {
                waiter->fail();
            }
            return;
        }

        notify_pending_data_waiters();
        on_rst_stream_sent();
        Http2OutgoingFrame outgoing = Http2OutgoingFrame::rst_stream(m_stream_id, error, waiter);
        if (m_send_channel) {
            auto send_waiter = outgoing.waiter;
            const bool sent = m_send_channel->send(std::move(outgoing));
            if (sent) {
                if (m_on_enqueue) {
                    m_on_enqueue();
                }
            } else if (send_waiter) {
                send_waiter->fail();
            }
        } else {
            m_send_queue->push_back(std::move(outgoing));
        }
    }

    static std::shared_ptr<const std::string> empty_shared_payload() {
        static const auto payload = std::make_shared<const std::string>();
        return payload;
    }

    static std::vector<Http2OutgoingFrame>& outgoing_scratch(size_t min_capacity) {
        static thread_local std::vector<Http2OutgoingFrame> scratch;
        scratch.clear();
        if (scratch.capacity() < min_capacity) {
            scratch.reserve(min_capacity);
        }
        return scratch;
    }

    void send_headers_and_data_internal(const std::vector<Http2HeaderField>& headers,
                                       std::string data,
                                       bool end_headers,
                                       const Http2OutgoingFrame::WaiterPtr& waiter) {
        const bool header_end_stream = data.empty();
        if (!send_headers_internal(headers, header_end_stream, end_headers,
                                   header_end_stream ? waiter : nullptr)) {
            if (!header_end_stream && waiter) {
                waiter->fail();
            }
            return;
        }
        if (!header_end_stream) {
            // The waiter receives failure if DATA cannot be queued.
            [[maybe_unused]] const bool queued = queue_or_send_owned_data(std::move(data), true, waiter);
        }
    }

    void send_headers_and_data_chunks_internal(const std::vector<Http2HeaderField>& headers,
                                              std::vector<std::string>&& chunks,
                                              bool end_headers,
                                              const Http2OutgoingFrame::WaiterPtr& waiter) {
        if (chunks.size() == 1) {
            send_headers_and_data_internal(headers, std::move(chunks.front()), end_headers, waiter);
            return;
        }
        const bool header_end_stream = chunks.empty();
        if (!send_headers_internal(headers, header_end_stream, end_headers,
                                   header_end_stream ? waiter : nullptr)) {
            if (!header_end_stream && waiter) {
                waiter->fail();
            }
            return;
        }
        if (!header_end_stream) {
            send_data_chunks_internal(std::move(chunks), true, waiter);
        }
    }

    void send_encoded_headers_and_data_internal(std::string&& header_block,
                                           std::string&& data,
                                           bool end_headers,
                                           const Http2OutgoingFrame::WaiterPtr& waiter) {
        const bool header_end_stream = data.empty();
        const auto header_waiter = header_end_stream ? waiter : nullptr;
        if (is_send_channel_unavailable() ||
            header_block.size() > m_max_header_list_size) {
            if (waiter) {
                waiter->fail();
            }
            return;
        }
        if (!send_encoded_headers_internal(
                std::move(header_block), header_end_stream, end_headers, header_waiter)) {
            if (!header_end_stream && waiter) {
                waiter->fail();
            }
            return;
        }
        if (!data.empty()) {
            const bool queued = queue_or_send_owned_data(std::move(data), true, waiter);
            (void)queued;
        }
    }

    void send_encoded_headers_and_data_internal(std::shared_ptr<const std::string> header_block,
                                           std::string&& data,
                                           bool end_headers,
                                           const Http2OutgoingFrame::WaiterPtr& waiter) {
        const bool header_end_stream = data.empty();
        const auto header_waiter = header_end_stream ? waiter : nullptr;
        const size_t header_block_size = header_block ? header_block->size() : 0;
        if (is_send_channel_unavailable() ||
            header_block_size > m_max_header_list_size) {
            if (waiter) {
                waiter->fail();
            }
            return;
        }
        if (!send_encoded_headers_internal(
                std::move(header_block), header_end_stream, end_headers, header_waiter)) {
            if (!header_end_stream && waiter) {
                waiter->fail();
            }
            return;
        }
        if (!data.empty()) {
            const bool queued = queue_or_send_owned_data(std::move(data), true, waiter);
            (void)queued;
        }
    }

    void send_encoded_headers_and_data_chunks_internal(std::string&& header_block,
                                                 std::vector<std::string>&& chunks,
                                                 bool end_headers,
                                                 const Http2OutgoingFrame::WaiterPtr& waiter) {
        if (chunks.size() == 1) {
            send_encoded_headers_and_data_internal(
                std::move(header_block), std::move(chunks.front()), end_headers, waiter);
            return;
        }

        const bool header_end_stream = chunks.empty();
        const auto header_waiter = header_end_stream ? waiter : nullptr;
        if (is_send_channel_unavailable() ||
            header_block.size() > m_max_header_list_size) {
            if (waiter) {
                waiter->fail();
            }
            return;
        }
        if (!send_encoded_headers_internal(
                std::move(header_block), header_end_stream, end_headers, header_waiter)) {
            if (!header_end_stream && waiter) {
                waiter->fail();
            }
            return;
        }
        if (!chunks.empty()) {
            for (size_t i = 0; i < chunks.size(); ++i) {
                auto& chunk = chunks[i];
                const bool last = (i + 1 == chunks.size());
                const bool queued = queue_data_for_send(
                    std::make_shared<const std::string>(std::move(chunk)),
                    last,
                    last ? waiter : nullptr);
                if (!queued) {
                    if (!last && waiter) {
                        waiter->fail();
                    }
                    break;
                }
            }
        }
    }

    void send_data_batch_internal(const std::vector<std::string>& chunks,
                               bool end_stream,
                               const Http2OutgoingFrame::WaiterPtr& waiter) {
        if (chunks.empty()) {
            if (end_stream) {
                const bool queued = queue_data_for_send(empty_shared_payload(), true, waiter);
                (void)queued;
            } else if (waiter) {
                waiter->notify();
            }
            return;
        }

        for (size_t i = 0; i < chunks.size(); ++i) {
            const bool is_last_chunk = (i + 1 == chunks.size());
            const bool chunk_end_stream = end_stream && is_last_chunk;
            const bool queued = queue_data_for_send(
                std::make_shared<const std::string>(chunks[i]),
                chunk_end_stream,
                is_last_chunk ? waiter : nullptr);
            if (!queued) {
                if (!is_last_chunk && waiter) {
                    waiter->fail();
                }
                break;
            }
        }
    }

    void send_data_chunks_internal(std::vector<std::string>&& chunks,
                                bool end_stream,
                                const Http2OutgoingFrame::WaiterPtr& waiter) {
        if (chunks.size() == 1) {
            const bool queued = send_data_internal(std::move(chunks.front()), end_stream, waiter);
            (void)queued;
            return;
        }

        if (chunks.empty()) {
            if (end_stream) {
                const bool queued = queue_data_for_send(empty_shared_payload(), true, waiter);
                (void)queued;
            } else if (waiter) {
                waiter->notify();
            }
            return;
        }

        for (size_t i = 0; i < chunks.size(); ++i) {
            auto& chunk = chunks[i];
            const bool is_last_chunk = (i + 1 == chunks.size());
            const bool chunk_end_stream = end_stream && is_last_chunk;
            const bool queued = queue_data_for_send(
                std::make_shared<const std::string>(std::move(chunk)),
                chunk_end_stream,
                is_last_chunk ? waiter : nullptr);
            if (!queued) {
                if (!is_last_chunk && waiter) {
                    waiter->fail();
                }
                break;
            }
        }
    }

    void send_frame_batch_internal(std::vector<Http2Frame::uptr> frames,
                                const Http2OutgoingFrame::WaiterPtr& waiter) {
        if (is_send_channel_unavailable()) {
            if (waiter) {
                waiter->fail();
            }
            return;
        }

        std::vector<Http2Frame::uptr> valid_frames;
        valid_frames.reserve(frames.size());
        for (auto& f : frames) {
            if (f) {
                valid_frames.push_back(std::move(f));
            }
        }
        if (valid_frames.empty()) {
            if (waiter) {
                waiter->fail();
            }
            return;
        }

        std::vector<Http2OutgoingFrame> outgoing;
        outgoing.reserve(valid_frames.size());

        auto flush_non_data_outgoing = [&](const Http2OutgoingFrame::WaiterPtr& batch_waiter) -> bool {
            if (outgoing.empty()) {
                return true;
            }
            if (batch_waiter) {
                outgoing.back().waiter = batch_waiter;
            }
            if (m_send_channel) {
                auto send_waiter = outgoing.back().waiter;
                const bool sent = m_send_channel->send_batch(std::move(outgoing));
                outgoing.clear();
                if (sent) {
                    if (m_on_enqueue) {
                        m_on_enqueue();
                    }
                    return true;
                }
                if (send_waiter) {
                    send_waiter->fail();
                }
                return false;
            }
            m_send_queue->insert(
                m_send_queue->end(),
                std::make_move_iterator(outgoing.begin()),
                std::make_move_iterator(outgoing.end()));
            outgoing.clear();
            return true;
        };

        for (size_t idx = 0; idx < valid_frames.size(); ++idx) {
            auto& frame = valid_frames[idx];
            const bool is_last = (idx + 1 == valid_frames.size());
            frame->header().stream_id = m_stream_id;

            if (frame->is_data()) {
                auto* data = frame->as_data();
                const size_t fc_len = data->flow_controlled_length();
                const auto cur_stream_win = std::max<int32_t>(m_send_window, 0);
                const auto cur_conn_win = std::max<int32_t>(available_conn_send_window(), 0);
                if (data->is_padded() &&
                    m_pending_data.empty() &&
                    !m_pending_end_stream &&
                    can_send_data() &&
                    fc_len <= m_max_frame_size &&
                    fc_len <= static_cast<size_t>(cur_stream_win) &&
                    fc_len <= static_cast<size_t>(cur_conn_win)) {
                    consume_data_send_window(fc_len);
                    if (data->is_end_stream()) {
                        on_data_sent(true);
                    }
                    outgoing.push_back(Http2OutgoingFrame{std::move(frame)});
                    continue;
                }

                if (!flush_non_data_outgoing(nullptr)) {
                    if (waiter) {
                        waiter->fail();
                    }
                    return;
                }
                const bool queued = queue_data_for_send(
                    std::make_shared<const std::string>(std::move(data->data())),
                    data->is_end_stream(),
                    is_last ? waiter : nullptr);
                if (!queued && !is_last && waiter) {
                    waiter->fail();
                    return;
                }
                continue;
            }

            if (frame->is_rst_stream()) {
                notify_pending_data_waiters();
                on_rst_stream_sent();
                outgoing.push_back(Http2OutgoingFrame{std::move(frame)});
                continue;
            }

            if (!m_pending_data.empty()) {
                if (!flush_non_data_outgoing(nullptr)) {
                    if (waiter) {
                        waiter->fail();
                    }
                    return;
                }
                if (frame->is_headers()) {
                    if (m_pending_end_stream || !can_send_headers()) {
                        if (waiter) {
                            waiter->fail();
                        }
                        return;
                    }
                    if (frame->as_headers()->is_end_stream()) {
                        m_pending_end_stream = true;
                    }
                }
                m_pending_data.push_back(PendingDataSend{
                    .kind = PendingSendKind::kRawFrame,
                    .raw_frame = std::move(frame),
                    .waiter = is_last ? waiter : nullptr
                });
                continue;
            }

            if (frame->is_headers()) {
                if (m_pending_end_stream || !can_send_headers()) {
                    if (!flush_non_data_outgoing(nullptr)) {
                        if (waiter) {
                            waiter->fail();
                        }
                        return;
                    }
                    if (waiter) {
                        waiter->fail();
                    }
                    return;
                }
                on_headers_sent(frame->as_headers()->is_end_stream());
            }

            outgoing.push_back(Http2OutgoingFrame{std::move(frame)});
        }

        if (!outgoing.empty()) {
            (void)flush_non_data_outgoing(waiter);
        }
    }
};

class Http2StreamPool
{
public:
    static constexpr size_t kDefaultMaxCapacity = 256;

    explicit Http2StreamPool(size_t max_capacity = kDefaultMaxCapacity)
        : m_state(std::make_shared<State>(max_capacity))
    {
    }

    Http2Stream::ptr acquire(uint32_t stream_id) {
        Http2Stream* stream = nullptr;
        if (m_state->free_list.try_dequeue(stream)) {
            m_state->retained.fetch_sub(1, std::memory_order_relaxed);
            stream->m_stream_id = stream_id;
        } else {
            stream = new Http2Stream(stream_id);
        }

        // Cached streams retain enable_shared_from_this's weak control block;
        // capture m_state via weak_ptr so pooled streams never extend pool lifetime.
        std::weak_ptr<State> state = m_state;
        return Http2Stream::ptr(stream, [state = std::move(state)](Http2Stream* ptr) {
            if (!ptr) {
                return;
            }
            if (auto cache = state.lock()) {
                size_t count = cache->retained.load(std::memory_order_relaxed);
                while (count < cache->max_capacity) {
                    if (cache->retained.compare_exchange_weak(
                            count, count + 1, std::memory_order_relaxed)) {
                        ptr->release_to_pool();
                        if (cache->free_list.enqueue(ptr)) {
                            return;
                        }
                        cache->retained.fetch_sub(1, std::memory_order_relaxed);
                        break;
                    }
                }
            }
            delete ptr;
        });
    }

    size_t available() const noexcept {
        return m_state->retained.load(std::memory_order_relaxed);
    }

private:
    struct State {
        explicit State(size_t cap)
            : max_capacity(cap)
        {
        }

        ~State() {
            Http2Stream* stream = nullptr;
            while (free_list.try_dequeue(stream)) {
                delete stream;
            }
        }

        const size_t max_capacity;
        std::atomic<size_t> retained{0};
        moodycamel::ConcurrentQueue<Http2Stream*> free_list;
    };

    std::shared_ptr<State> m_state;
};

} // namespace galay::http2

#endif // GALAY_HTTP2_STREAM_H
