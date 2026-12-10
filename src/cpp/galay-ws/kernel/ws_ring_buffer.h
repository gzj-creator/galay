/**
 * @file ws_ring_buffer.h
 * @brief WebSocket 读写使用的环形缓冲类型定义
 * @author galay-http
 * @version 1.0.0
 *
 * @details 默认采用 Vector 后端（零 std::variant 分派、零 mmap/munmap 开销，
 *          支持与 HttpConn 升级时 O(1) 移动接管缓冲）；大吞吐长连接场景可通过
 *          Strategy 模板参数显式选用 Mmap（跨回绕恒为单段连续窗口）或 Auto。
 */

#ifndef GALAY_WS_RING_BUFFER_H
#define GALAY_WS_RING_BUFFER_H

#include <memory>

#include "../../galay-utils/buffer/ring_buffer.hpp"

namespace galay::websocket {

using ::galay::utils::RingBufferBackendStrategy;

/**
 * @brief 按后端策略参数化的 WebSocket 环形缓冲类型别名
 */
template<RingBufferBackendStrategy Strategy = RingBufferBackendStrategy::Vector>
using WsRingBufferOf = ::galay::utils::RingBuffer<Strategy, std::dynamic_extent>;

/**
 * @brief 默认 WebSocket 环形缓冲类型（Vector 后端）
 */
using WsRingBuffer = WsRingBufferOf<RingBufferBackendStrategy::Vector>;

} // namespace galay::websocket

#endif // GALAY_WS_RING_BUFFER_H
