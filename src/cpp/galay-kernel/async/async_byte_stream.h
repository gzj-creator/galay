/**
 * @file async_byte_stream.h
 * @brief 统一异步字节流 C++20 Concept 契约（零虚函数开销）
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 定义 `AsyncByteStream` 与 `HandleBackedAsyncByteStream` 概念，
 *          统一约束明文 TCP（`AsyncTcpSocket`）、TLS（`SslSocket`）及未来用户态
 *          传输（如 DPDK TCP 流）的协程收发与关闭契约，供上层协议服务器与客户端复用。
 */

#ifndef GALAY_KERNEL_ASYNC_BYTE_STREAM_H
#define GALAY_KERNEL_ASYNC_BYTE_STREAM_H

#include "../common/defn.hpp"
#include <concepts>
#include <cstddef>
#include <expected>
#include <span>
#include <string_view>
#include <sys/uio.h>
#include <type_traits>
#include <utility>

namespace galay::async
{

namespace byte_stream_detail
{

template<typename T>
struct ExpectedStreamTraits : std::false_type {};

template<typename T, typename E>
struct ExpectedStreamTraits<std::expected<T, E>> : std::true_type
{
    using value_type = T;
    using error_type = E;
};

template<typename T, typename ExpectedValue>
concept ExpectedOfValue =
    ExpectedStreamTraits<std::remove_cvref_t<T>>::value &&
    std::same_as<typename ExpectedStreamTraits<std::remove_cvref_t<T>>::value_type, ExpectedValue>;

template<typename Awaitable, typename ExpectedValue>
concept ByteStreamAwaitable = requires(Awaitable&& awaitable) {
    { awaitable.await_ready() } -> std::convertible_to<bool>;
    { awaitable.await_resume() } -> ExpectedOfValue<ExpectedValue>;
};

} // namespace byte_stream_detail

/**
 * @brief 统一异步字节流概念（零虚函数分发）
 * @details 约束流式异步传输必须支持移动，并提供：
 *          - `recv(char*, size_t)` -> 可 co_await 对象，结果为 `std::expected<size_t, E>`
 *          - `send(const char*, size_t)` -> 可 co_await 对象，结果为 `std::expected<size_t, E>`
 *          - `close()` -> 可 co_await 对象，结果为 `std::expected<void, E>`
 */
template<typename Stream>
concept AsyncByteStream =
    std::movable<Stream> &&
    requires(Stream& stream, char* read_buf, const char* write_buf, size_t len) {
        { stream.recv(read_buf, len) } -> byte_stream_detail::ByteStreamAwaitable<size_t>;
        { stream.send(write_buf, len) } -> byte_stream_detail::ByteStreamAwaitable<size_t>;
        { stream.close() } -> byte_stream_detail::ByteStreamAwaitable<void>;
    };

/**
 * @brief 基于底层内核句柄（`GHandle`）的异步字节流概念
 */
template<typename Stream>
concept HandleBackedAsyncByteStream =
    AsyncByteStream<Stream> &&
    requires(const Stream& stream) {
        { stream.handle() } -> std::same_as<GHandle>;
    };

/**
 * @brief 支持零拷贝视图与批量完整读写的异步字节流概念
 * @details 同时约束 `AsyncTcpSocket` 与 `SslSocket`，供上层协议无差别复用单段视图与多段批量写出能力。
 */
template<typename Stream>
concept AsyncBatchByteStream =
    AsyncByteStream<Stream> &&
    requires(Stream& stream,
             char* raw_read,
             const char* raw_write,
             size_t len,
             std::span<char> read_span,
             std::string_view write_view,
             std::span<const std::string_view> write_views,
             std::span<const struct iovec> write_iovs) {
        { stream.recv(read_span) } -> byte_stream_detail::ByteStreamAwaitable<size_t>;
        { stream.read_exact(raw_read, len) } -> byte_stream_detail::ByteStreamAwaitable<size_t>;
        { stream.read_exact(read_span) } -> byte_stream_detail::ByteStreamAwaitable<size_t>;
        { stream.send(write_view) } -> byte_stream_detail::ByteStreamAwaitable<size_t>;
        { stream.write_all(raw_write, len) } -> byte_stream_detail::ByteStreamAwaitable<size_t>;
        { stream.write_all(write_view) } -> byte_stream_detail::ByteStreamAwaitable<size_t>;
        { stream.write_all(write_views) } -> byte_stream_detail::ByteStreamAwaitable<size_t>;
        { stream.writev_all(write_iovs) } -> byte_stream_detail::ByteStreamAwaitable<size_t>;
    };

} // namespace galay::async

#endif // GALAY_KERNEL_ASYNC_BYTE_STREAM_H
