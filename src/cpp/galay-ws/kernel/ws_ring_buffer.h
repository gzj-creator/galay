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

#include <atomic>
#include <memory>
#include <utility>

#include "../../galay-utils/buffer/ring_buffer.hpp"
#ifdef GALAY_SSL_FEATURE_ENABLED
#include "../../galay-kernel/async/async_waiter.h"
#include "../../galay-kernel/core/awaitable.h"
#endif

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

namespace detail {

#ifdef GALAY_SSL_FEATURE_ENABLED
struct WsSslIoGate {
    std::atomic<galay::kernel::Scheduler*> owner_scheduler{nullptr};
    void* reader_ctx = nullptr;
    galay::kernel::SequenceAwaitableBase* reader_seq = nullptr;
    void (*on_preempted)(void*) noexcept = nullptr;
    void (*resume_reader)(void*) noexcept = nullptr;
    galay::kernel::AsyncWaiter<void>* waiting_writer = nullptr;
    bool writer_active = false;
    bool reader_preempted = false;
    bool reader_deferred = false;

    bool claim_or_match_current_io_scheduler() noexcept {
        auto* cur = galay::kernel::detail::current_scheduler();
        if (cur == nullptr || cur->type() != galay::kernel::kIOScheduler) {
            return false;
        }
        galay::kernel::Scheduler* expected = nullptr;
        if (owner_scheduler.compare_exchange_strong(
                expected, cur, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return true;
        }
        return expected == cur;
    }

    bool try_acquire_for_write() noexcept {
        if (!claim_or_match_current_io_scheduler()) {
            return false;
        }
        if (writer_active) {
            return false;
        }
        if (reader_ctx != nullptr) {
            if (reader_deferred || reader_preempted) {
                writer_active = true;
                return true;
            }
            if (reader_seq != nullptr && reader_seq->m_completed) {
                clear_reader();
                writer_active = true;
                return true;
            }
            auto* sched = (reader_seq != nullptr) ? reader_seq->m_waker.get_scheduler() : nullptr;
            if (reader_seq == nullptr || reader_seq->m_in_await_suspend ||
                reader_seq->active_event_type() != ::RECV ||
                sched == nullptr || galay::kernel::detail::current_scheduler() != sched) {
                return false;
            }
            if (const uint8_t mask = reader_seq->owned_io_slot_mask(); mask != 0) {
                (void)galay::kernel::detail::remove_timed_out_io_registration(
                    sched, reader_seq->io_registration_controller(), mask);
            }
            reader_seq->release_registered_domain();
            reader_preempted = true;
            if (on_preempted != nullptr) {
                on_preempted(reader_ctx);
            }
        }
        writer_active = true;
        return true;
    }

    void finish_write() noexcept {
        writer_active = false;
        if (reader_ctx != nullptr && (reader_preempted || reader_deferred)) {
            auto fn = resume_reader;
            void* ctx = reader_ctx;
            reader_preempted = false;
            reader_deferred = false;
            if (fn != nullptr) {
                fn(ctx);
            }
        }
    }

    void detach_reader(const void* ctx) noexcept {
        if (reader_ctx == ctx) {
            clear_reader();
            if (waiting_writer != nullptr) {
                std::exchange(waiting_writer, nullptr)->notify();
            }
        }
    }

private:
    void clear_reader() noexcept {
        reader_ctx = nullptr;
        reader_seq = nullptr;
        on_preempted = nullptr;
        resume_reader = nullptr;
        reader_preempted = false;
        reader_deferred = false;
    }
};
#else
struct WsSslIoGate {};
#endif

} // namespace detail

} // namespace galay::websocket

#endif // GALAY_WS_RING_BUFFER_H
