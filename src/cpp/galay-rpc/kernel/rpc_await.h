/**
 * @file rpc_await.h
 * @brief RPC builder/state-machine awaitable 辅助骨架
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 为 RPC 仓库内的读写 facade 提供共享的 state-machine helper，
 *          让上层 awaitable 通过 `AwaitableBuilder::from_state_machine(...)`
 *          暴露，而不是继续继承手写 IO awaitable。
 */

#ifndef GALAY_RPC_AWAIT_H
#define GALAY_RPC_AWAIT_H

#include "../protoc/rpc_error.h"
#include "../../galay-kernel/core/awaitable.h"
#include "../../galay-utils/buffer/ring_buffer.hpp"

#include <algorithm>
#include <array>
#include <expected>
#include <limits.h>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace galay::rpc
{

using namespace galay::kernel;
using ::galay::utils::RingBufferBackendStrategy;
using ::galay::utils::RingBuffer;

namespace detail {

#if defined(IOV_MAX)
inline constexpr size_t kRpcMaxWritevIovecs = static_cast<size_t>(IOV_MAX);
#elif defined(UIO_MAXIOV)
inline constexpr size_t kRpcMaxWritevIovecs = static_cast<size_t>(UIO_MAXIOV);
#else
inline constexpr size_t kRpcMaxWritevIovecs = 1024;
#endif

inline constexpr size_t kRpcBatchZeroCopyPayloadThreshold = 512;
inline constexpr size_t kRpcOversizedInitialAlloc = 64 * 1024;

inline void prepare_progressive_oversized_buffer(
    std::vector<char>& vec,
    size_t total_len,
    size_t initial_needed)
{
    const size_t initial_cap = std::min(total_len, std::max(kRpcOversizedInitialAlloc, initial_needed));
    vec.resize(initial_cap);
}

/**
 * @brief 准备环形缓冲区的读取窗口
 * @param ring_buffer 环形缓冲区引用
 * @param read_iovecs 输出的iovec数组
 * @param read_iov_count 输出的iovec数量
 * @return 是否有可写空间
 */
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
inline bool prepare_ring_buffer_read_window(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                                        std::array<struct iovec, 2>& read_iovecs,
                                        size_t& read_iov_count)
{
    read_iov_count = ring_buffer.get_write_iovecs(read_iovecs);
    size_t writable = 0;
    for (size_t i = 0; i < read_iov_count; ++i) {
        writable += read_iovecs[i].iov_len;
    }
    return writable > 0;
}

/**
 * @brief 将IO错误映射为RPC错误
 * @param io_error 底层IO错误
 * @param default_code 默认RPC错误码
 * @return 映射后的RPC错误
 */
inline RpcError map_rpc_read_error(const IOError& io_error,
                                RpcErrorCode default_code = RpcErrorCode::kInternalError)
{
    if (IOError::contains(io_error.code(), kDisconnectError)) {
        return RpcError(RpcErrorCode::kConnectionClosed, "Connection closed");
    }
    return RpcError::from(io_error, default_code);
}

/**
 * @brief RPC环形缓冲区读取状态基类
 *
 * @details 管理从RingBuffer中读取数据的通用状态机逻辑，
 *          包括准备读取窗口、处理接收错误和对端关闭事件。
 * @tparam ResultT 结果类型，默认为std::expected<bool, RpcError>
 */
template<typename ResultT = std::expected<bool, RpcError>,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RpcRingBufferReadStateBase
{
public:
    using ResultType = ResultT;
    using RingBufferType = RingBuffer<Strategy, std::dynamic_extent>;

    /**
     * @brief 构造读取状态基类
     * @param ring_buffer 环形缓冲区引用
     */
    explicit RpcRingBufferReadStateBase(RingBufferType& ring_buffer)
        : m_ring_buffer(&ring_buffer)
    {
    }

    /// @brief 准备读取窗口，返回是否成功
    /// @return 读取窗口准备成功时返回 true，否则返回 false
    bool prepare_read_window()
    {
        if (m_direct_vec != nullptr && m_direct_filled < m_direct_target_total) {
            if (m_direct_filled == m_direct_vec->size()) {
                const size_t next_cap = std::min(
                    m_direct_target_total,
                    std::max(kRpcOversizedInitialAlloc, m_direct_vec->size() * 2));
                m_direct_vec->resize(next_cap);
            }
            m_read_iovecs[0] = iovec{
                m_direct_vec->data() + m_direct_filled,
                m_direct_vec->size() - m_direct_filled};
            m_read_iov_count = 1;
            return true;
        }
        if (m_direct_ptr != nullptr && m_direct_remaining > 0) {
            m_read_iovecs[0] = iovec{m_direct_ptr, m_direct_remaining};
            m_read_iov_count = 1;
            return true;
        }
        if (!prepare_ring_buffer_read_window(*m_ring_buffer, m_read_iovecs, m_read_iov_count)) {
            m_error.emplace(RpcErrorCode::kInternalError, "No writable ring buffer space");
            return false;
        }
        return true;
    }

    /// @brief 获取接收iovec数组指针
    /// @return struct iovec* 指针
    const struct iovec* recv_iovecs_data() const { return m_read_iovecs.data(); }
    /// @brief 获取接收iovec数量
    /// @return 对应的大小或数量
    size_t recv_iovecs_count() const { return m_read_iov_count; }

    /// @brief 设置接收错误
    /// @param io_error 底层 IO 错误
    /// @return 无返回值
    void set_recv_error(const IOError& io_error)
    {
        m_error = map_rpc_read_error(io_error);
    }

    /// @brief 处理对端关闭事件
    /// @return 无返回值
    void on_peer_closed()
    {
        m_error.emplace(RpcErrorCode::kConnectionClosed, "Connection closed");
    }

    /// @brief 处理接收到的字节数
    /// @param bytes_read 已读取字节数
    /// @return 无返回值
    void on_bytes_received(size_t bytes_read)
    {
        if (m_direct_vec != nullptr && m_direct_filled < m_direct_target_total) {
            const size_t rem = m_direct_target_total - m_direct_filled;
            const size_t step = bytes_read < rem ? bytes_read : rem;
            m_direct_filled += step;
            if (m_direct_filled >= m_direct_target_total) {
                m_direct_vec = nullptr;
                m_direct_target_total = 0;
                m_direct_filled = 0;
            }
            return;
        }
        if (m_direct_ptr != nullptr && m_direct_remaining > 0) {
            const size_t step = bytes_read < m_direct_remaining ? bytes_read : m_direct_remaining;
            m_direct_ptr += step;
            m_direct_remaining -= step;
            if (m_direct_remaining == 0) {
                m_direct_ptr = nullptr;
            }
            return;
        }
        m_ring_buffer->produce(bytes_read);
    }

    /// @brief 取出最终结果
    /// @return 操作完成结果；失败时携带已记录的 RPC 错误
    ResultType take_result()
    {
        if (m_error.has_value()) {
            return std::unexpected(std::move(*m_error));
        }
        return true;
    }

protected:
    /// @brief 获取环形缓冲区引用
    /// @return RingBufferType& 引用
    RingBufferType& ring_buffer() { return *m_ring_buffer; }

    /// @brief 设置超大帧直接读取目标缓冲区（绕过 RingBuffer 容量上限）
    void set_direct_read_target(char* ptr, size_t len) noexcept
    {
        m_direct_vec = nullptr;
        m_direct_target_total = 0;
        m_direct_filled = 0;
        m_direct_ptr = len > 0 ? ptr : nullptr;
        m_direct_remaining = len;
    }

    /// @brief 启动按块渐进扩容的超大帧直接读取（避免仅凭 16 字节帧头提交 16MB 内存）
    void begin_progressive_direct_read(std::vector<char>& vec,
                                       size_t total_len,
                                       size_t initial_filled)
    {
        m_direct_ptr = nullptr;
        m_direct_remaining = 0;
        if (initial_filled >= total_len) {
            vec.resize(total_len);
            m_direct_vec = nullptr;
            m_direct_target_total = 0;
            m_direct_filled = 0;
            return;
        }
        if (vec.size() < initial_filled || vec.empty()) {
            prepare_progressive_oversized_buffer(vec, total_len, initial_filled);
        }
        m_direct_vec = &vec;
        m_direct_target_total = total_len;
        m_direct_filled = initial_filled;
    }

    /// @brief 查询剩余待直接读取字节数
    size_t direct_read_remaining() const noexcept
    {
        if (m_direct_vec != nullptr && m_direct_filled < m_direct_target_total) {
            return m_direct_target_total - m_direct_filled;
        }
        return m_direct_remaining;
    }

    /// @brief 设置读取错误
    /// @param error 错误信息
    /// @return 无返回值
    void set_read_error(RpcError error)
    {
        m_error = std::move(error);
    }

private:
    RingBufferType* m_ring_buffer = nullptr;      ///< 环形缓冲区指针
    std::array<struct iovec, 2> m_read_iovecs{}; ///< 读取iovec数组
    size_t m_read_iov_count = 0;                  ///< 读取iovec数量
    char* m_direct_ptr = nullptr;                 ///< 超大帧直接读取缓冲区指针
    size_t m_direct_remaining = 0;                ///< 超大帧剩余待读字节数
    std::vector<char>* m_direct_vec = nullptr;    ///< 按需渐进扩容目标缓冲区
    size_t m_direct_target_total = 0;             ///< 超大帧总目标字节数
    size_t m_direct_filled = 0;                   ///< 超大帧已读字节数
    std::optional<RpcError> m_error;              ///< 可选的错误信息
};

/**
 * @brief RPC写入状态基类
 *
 * @details 管理向连接写入数据的通用状态机逻辑，
 *          包括准备写入iovec、处理已写字节和发送错误。
 * @tparam ResultT 结果类型，默认为std::expected<bool, RpcError>
 */
template<typename ResultT = std::expected<bool, RpcError>>
class RpcWriteStateBase
{
public:
    using ResultType = ResultT;

    RpcWriteStateBase() = default;
private:
    RpcWriteStateBase(const RpcWriteStateBase&) = delete;
    RpcWriteStateBase& operator=(const RpcWriteStateBase&) = delete;
public:
    RpcWriteStateBase(RpcWriteStateBase&&) noexcept = default;
    RpcWriteStateBase& operator=(RpcWriteStateBase&&) noexcept = default;
    ~RpcWriteStateBase() = default;

    static constexpr size_t kMaxInlineIovecs = 8;

    /// @brief 判断写入是否完成（出错或所有iovec已消耗）
    /// @return 满足所检查条件时返回 true，否则返回 false
    bool is_complete() const
    {
        return m_error.has_value() || m_iovec_head >= active_iovec_total();
    }

    /// @brief 准备写入iovec（默认无额外准备）
    /// @return 准备成功时返回 true，否则返回 false
    bool prepare_write_iovecs()
    {
        return true;
    }

    /// @brief 获取写入iovec数组指针
    /// @return struct iovec* 指针
    const struct iovec* write_iovecs_data() const
    {
        return active_iovecs_ptr() + m_iovec_head;
    }
    /// @brief 获取写入iovec数量
    /// @return 对应的大小或数量
    size_t write_iovecs_count() const
    {
        const size_t total = active_iovec_total();
        return m_iovec_head >= total ? 0 : (total - m_iovec_head);
    }

    /// @brief 处理已写入的字节数
    /// @param bytes_written 已写入字节数
    /// @return 无返回值
    void on_bytes_written(size_t bytes_written)
    {
        size_t consumed = bytes_written;
        struct iovec* iovs = active_iovecs_mutable_ptr();
        const size_t total = active_iovec_total();
        while (m_iovec_head < total && consumed >= iovs[m_iovec_head].iov_len) {
            consumed -= iovs[m_iovec_head].iov_len;
            ++m_iovec_head;
        }
        if (m_iovec_head < total && consumed > 0) {
            auto* base = static_cast<char*>(iovs[m_iovec_head].iov_base);
            iovs[m_iovec_head].iov_base = base + consumed;
            iovs[m_iovec_head].iov_len -= consumed;
        }
    }

    /// @brief 设置发送错误
    /// @param io_error 底层 IO 错误
    /// @return 无返回值
    void set_send_error(const IOError& io_error)
    {
        m_error = RpcError::from(io_error, RpcErrorCode::kInternalError);
    }

    /// @brief 处理零字节写入（发送失败）
    /// @return 无返回值
    void on_zero_write()
    {
        m_error = RpcError::from(IOError(kSendFailed, 0), RpcErrorCode::kInternalError);
    }

    /// @brief 取出最终结果
    /// @return 操作完成结果；失败时携带已记录的 RPC 错误
    ResultType take_result()
    {
        if (m_error.has_value()) {
            return std::unexpected(std::move(*m_error));
        }
        return true;
    }

protected:
    /// @brief 清空写入 iovec
    void clear_iovecs() noexcept
    {
        m_iovec_head = 0;
        m_iovec_count = 0;
        m_overflow_iovecs.clear();
        m_using_overflow = false;
    }

    /// @brief 预留写入 iovec 容量（超过内联上限时自动提升为堆数组）
    void reserve_iovecs(size_t capacity)
    {
        if (capacity <= kMaxInlineIovecs && !m_using_overflow) {
            return;
        }
        if (!m_using_overflow) {
            m_overflow_iovecs.reserve(std::max(capacity, m_iovec_count));
            for (size_t i = m_iovec_head; i < m_iovec_count; ++i) {
                m_overflow_iovecs.push_back(m_iovecs[i]);
            }
            m_iovec_head = 0;
            m_iovec_count = 0;
            m_using_overflow = true;
        } else {
            m_overflow_iovecs.reserve(capacity);
        }
    }

    /// @brief 追加一个写入 iovec（<= 8 段栈上内联，> 8 段自动溢出）
    void push_iovec(void* base, size_t len)
    {
        if (len == 0) {
            return;
        }
        if (!m_using_overflow) {
            if (m_iovec_count < kMaxInlineIovecs) {
                m_iovecs[m_iovec_count++] = iovec{base, len};
                return;
            }
            reserve_iovecs(kMaxInlineIovecs * 2);
        }
        m_overflow_iovecs.push_back(iovec{base, len});
    }

    /// @brief 设置写入错误
    /// @param error 错误信息
    /// @return 无返回值
    void set_write_error(RpcError error)
    {
        m_error = std::move(error);
    }

    bool has_write_error() const noexcept
    {
        return m_error.has_value();
    }

private:
    size_t active_iovec_total() const noexcept
    {
        return m_using_overflow ? m_overflow_iovecs.size() : m_iovec_count;
    }

    const struct iovec* active_iovecs_ptr() const noexcept
    {
        return m_using_overflow ? m_overflow_iovecs.data() : m_iovecs.data();
    }

    struct iovec* active_iovecs_mutable_ptr() noexcept
    {
        return m_using_overflow ? m_overflow_iovecs.data() : m_iovecs.data();
    }

    std::array<struct iovec, kMaxInlineIovecs> m_iovecs{};  ///< 内联写入iovec数组（0堆分配）
    std::vector<struct iovec> m_overflow_iovecs;            ///< 大批次溢出iovec数组
    size_t m_iovec_head = 0;                                ///< 当前未写完的首段索引
    size_t m_iovec_count = 0;                               ///< 有效内联iovec总数
    bool m_using_overflow = false;                          ///< 是否启用溢出存储
    std::optional<RpcError> m_error;                        ///< 可选的错误信息
};

/**
 * @brief 向量写入状态（持有数据所有权）
 *
 * @details 将数据向量移动到状态内部，并构建对应的iovec用于writev发送。
 */
class RpcVectorWriteState : public RpcWriteStateBase<>
{
public:
    /**
     * @brief 构造向量写入状态
     * @param data 待发送的数据（移动语义）
     */
    explicit RpcVectorWriteState(std::vector<char>&& data)
        : m_data(std::move(data))
    {
    }

private:
    RpcVectorWriteState(const RpcVectorWriteState&) = delete;
    RpcVectorWriteState& operator=(const RpcVectorWriteState&) = delete;
public:
    RpcVectorWriteState(RpcVectorWriteState&& other) noexcept
        : RpcWriteStateBase<>(std::move(other))
        , m_data(std::move(other.m_data))
        , m_prepared(false)
    {
        this->clear_iovecs();
        other.m_prepared = false;
    }
    RpcVectorWriteState& operator=(RpcVectorWriteState&& other) noexcept
    {
        if (this != &other) {
            RpcWriteStateBase<>::operator=(std::move(other));
            m_data = std::move(other.m_data);
            this->clear_iovecs();
            m_prepared = false;
            other.m_prepared = false;
        }
        return *this;
    }

    bool prepare_write_iovecs()
    {
        if (has_write_error()) {
            return false;
        }
        if (!m_prepared) {
            m_prepared = true;
            this->clear_iovecs();
            if (!m_data.empty()) {
                push_iovec(m_data.data(), m_data.size());
            }
        }
        return true;
    }

private:
    std::vector<char> m_data;  ///< 持有的数据缓冲区
    bool m_prepared = false;
};

/**
 * @brief 字符串持有写入状态（移动持有 std::string，0 拷贝，支持 SSO 延迟绑定）
 */
class RpcStringWriteState : public RpcWriteStateBase<>
{
public:
    explicit RpcStringWriteState(std::string&& data)
        : m_data(std::move(data))
    {
    }

private:
    RpcStringWriteState(const RpcStringWriteState&) = delete;
    RpcStringWriteState& operator=(const RpcStringWriteState&) = delete;
public:
    RpcStringWriteState(RpcStringWriteState&& other) noexcept
        : RpcWriteStateBase<>(std::move(other))
        , m_data(std::move(other.m_data))
        , m_prepared(false)
    {
        this->clear_iovecs();
        other.m_prepared = false;
    }
    RpcStringWriteState& operator=(RpcStringWriteState&& other) noexcept
    {
        if (this != &other) {
            RpcWriteStateBase<>::operator=(std::move(other));
            m_data = std::move(other.m_data);
            this->clear_iovecs();
            m_prepared = false;
            other.m_prepared = false;
        }
        return *this;
    }

    bool prepare_write_iovecs()
    {
        if (has_write_error()) {
            return false;
        }
        if (!m_prepared) {
            m_prepared = true;
            this->clear_iovecs();
            if (!m_data.empty()) {
                push_iovec(m_data.data(), m_data.size());
            }
        }
        return true;
    }

private:
    std::string m_data;
    bool m_prepared = false;
};

/**
 * @brief RPC环形缓冲区读取状态机
 *
 * @details 驱动从RingBuffer中逐步读取并解析数据的状态机。
 *          每次advance尝试从环形缓冲区解析，不完整时等待readv填入更多数据。
 *          状态对象直接内联在状态机中，消除每次读等待体的堆分配。
 * @tparam StateT 状态类型，必须提供parse_from_ring_buffer等接口
 */
template<typename StateT>
struct RpcRingBufferReadMachine
{
    using result_type = typename StateT::ResultType;
    static constexpr auto kSequenceOwnerDomain = galay::kernel::SequenceOwnerDomain::Read;

    /**
     * @brief 构造读取状态机（值内联状态对象）
     * @param args 透传给 StateT 构造函数的参数
     */
    template<typename... Args>
    explicit RpcRingBufferReadMachine(Args&&... args)
        : m_state(std::forward<Args>(args)...)
    {
    }

    /// @brief 推进状态机，返回下一步动作
    /// @return 状态机的下一步动作或最终结果
    MachineAction<result_type> advance()
    {
        if (m_result.has_value()) {
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        if (m_state.parse_from_ring_buffer()) {
            m_result = m_state.take_result();
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        if (!m_state.prepare_read_window()) {
            m_result = m_state.take_result();
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        return MachineAction<result_type>::wait_readv(
            m_state.recv_iovecs_data(),
            m_state.recv_iovecs_count());
    }

    /// @brief 处理readv完成事件
    /// @param result 结果对象
    /// @return 无返回值
    void on_read(std::expected<size_t, IOError> result)
    {
        if (!result.has_value()) {
            m_state.set_recv_error(result.error());
            m_result = m_state.take_result();
            return;
        }

        if (result.value() == 0) {
            m_state.on_peer_closed();
            m_result = m_state.take_result();
            return;
        }

        m_state.on_bytes_received(result.value());
    }

    /// @brief 写入完成回调（读取状态机中无操作）
    /// @return 无返回值
    void on_write(std::expected<size_t, IOError>)
    {
    }

    StateT m_state;                          ///< 内联状态对象
    std::optional<result_type> m_result;     ///< 缓存的最终结果
};

/**
 * @brief RPC writev写入状态机
 *
 * @details 驱动向连接逐步写入iovec数据的状态机。
 *          每次advance检查是否完成，未完成时等待writev发送更多数据。
 * @tparam StateT 状态类型，必须提供isComplete、prepareWriteIovecs等接口
 */
template<typename StateT>
struct RpcWritevMachine
{
    using result_type = typename StateT::ResultType;
    static constexpr auto kSequenceOwnerDomain = galay::kernel::SequenceOwnerDomain::Write;

    /**
     * @brief 构造写入状态机（值内联状态对象，零堆分配）
     * @param args 透传给 StateT 构造函数的参数
     */
    template<typename... Args>
        requires (!std::same_as<std::remove_cvref_t<Args>, RpcWritevMachine> && ...)
    explicit RpcWritevMachine(Args&&... args)
        : m_state(std::forward<Args>(args)...)
    {
    }

    RpcWritevMachine(RpcWritevMachine&&) noexcept = default;
    RpcWritevMachine& operator=(RpcWritevMachine&&) noexcept = default;
    RpcWritevMachine(const RpcWritevMachine&) = delete;
    RpcWritevMachine& operator=(const RpcWritevMachine&) = delete;

    /// @brief 推进状态机，返回下一步动作
    /// @return 状态机的下一步动作或最终结果
    MachineAction<result_type> advance()
    {
        if (m_result.has_value()) {
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        if (!m_state.prepare_write_iovecs()) {
            m_result = m_state.take_result();
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        if (m_state.is_complete()) {
            m_result = m_state.take_result();
            return MachineAction<result_type>::complete(std::move(*m_result));
        }

        return MachineAction<result_type>::wait_writev(
            m_state.write_iovecs_data(),
            std::min<size_t>(m_state.write_iovecs_count(), kRpcMaxWritevIovecs));
    }

    /// @brief 读取完成回调（写入状态机中无操作）
    /// @return 无返回值
    void on_read(std::expected<size_t, IOError>)
    {
    }

    /// @brief 处理writev完成事件
    /// @param result 结果对象
    /// @return 无返回值
    void on_write(std::expected<size_t, IOError> result)
    {
        if (!result.has_value()) {
            m_state.set_send_error(result.error());
            m_result = m_state.take_result();
            return;
        }

        if (result.value() == 0) {
            m_state.on_zero_write();
            m_result = m_state.take_result();
            return;
        }

        m_state.on_bytes_written(result.value());
        if (m_state.is_complete()) {
            m_result = m_state.take_result();
        }
    }

    StateT m_state;                          ///< 值内联状态对象
    std::optional<result_type> m_result;     ///< 缓存的最终结果
};

} // namespace detail

} // namespace galay::rpc

#endif // GALAY_RPC_AWAIT_H
