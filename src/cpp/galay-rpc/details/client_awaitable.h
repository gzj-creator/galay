#ifndef GALAY_RPC_DETAILS_CLIENT_AWAITABLE_H
#define GALAY_RPC_DETAILS_CLIENT_AWAITABLE_H

/**
 * @file client_awaitable.h
 * @brief RPC 客户端自定义等待体声明
 * @details 保持 rpc_client.h 只承载客户端公开接口与配置。
 */

#include "../kernel/rpc_client.h"

namespace galay::rpc
{

namespace detail
{

/**
 * @brief 期望特定 request_id 的 RPC 响应读取状态
 */
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class ExpectedRpcResponseReadState
    : public RpcRingBufferReadStateBase<RpcAwaitableResult, Strategy>
{
public:
    using Base = RpcRingBufferReadStateBase<RpcAwaitableResult, Strategy>;

    ExpectedRpcResponseReadState(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                                 const RpcReaderSetting& setting,
                                 uint32_t expected_request_id,
                                 RpcResponse& response);

    bool parse_from_ring_buffer();

private:
    const RpcReaderSetting* m_setting = nullptr; ///< 读取配置
    RpcResponse* m_response = nullptr;           ///< 输出响应对象
    uint32_t m_expected_request_id = 0;          ///< 期望的请求 ID
    RpcHeader m_oversized_header{};              ///< 超大帧暂存消息头
    std::vector<char> m_oversized_body;          ///< 超大帧暂存消息体
    bool m_reading_oversized = false;            ///< 是否处于超大帧直读阶段
};

} // namespace detail

/**
 * @brief 接收 RPC 响应的链式等待体
 * @note 等待体通过状态机挂起协程，不阻塞调用线程；错误使用 RpcAwaitableResult 显式返回。
 */
template<typename SocketType,
         RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
class RecvRpcResponseChainAwaitable
    : public ForwardingAwaitable<RecvRpcResponseChainAwaitable<SocketType, Strategy>>
    , public TimeoutSupport<RecvRpcResponseChainAwaitable<SocketType, Strategy>>
{
public:
    friend class ForwardingAwaitable<RecvRpcResponseChainAwaitable<SocketType, Strategy>>;
    using Result = detail::RpcAwaitableResult;
    using ReadState = detail::ExpectedRpcResponseReadState<Strategy>;

    RecvRpcResponseChainAwaitable(RingBuffer<Strategy, std::dynamic_extent>& ring_buffer,
                                  const RpcReaderSetting& setting,
                                  uint32_t expected_request_id,
                                  RpcResponse& response);
    RecvRpcResponseChainAwaitable(RecvRpcResponseChainAwaitable&&) noexcept = default;
    RecvRpcResponseChainAwaitable& operator=(RecvRpcResponseChainAwaitable&&) noexcept = default;
    RecvRpcResponseChainAwaitable(const RecvRpcResponseChainAwaitable&) = delete;
    RecvRpcResponseChainAwaitable& operator=(const RecvRpcResponseChainAwaitable&) = delete;

private:
    using InnerAwaitable =
        StateMachineAwaitable<detail::RpcRingBufferReadMachine<ReadState>>;

    InnerAwaitable m_inner;             ///< 内部状态机等待体
};

} // namespace galay::rpc

#include "client_awaitable.inl"

#endif // GALAY_RPC_DETAILS_CLIENT_AWAITABLE_H
