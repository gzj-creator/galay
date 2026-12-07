/** @file poll_loop.h
 *  @brief 模板分发的每核忙轮询循环，支持批量回收未移走 mbuf 与空闲 TX 描述符清理。
 *  @author galay-dpdk
 *  @version 2.0
 *  @details Handler 与 QueueContext 必须活得比 PollLoop 久。
 */
#ifndef GALAY_DPDK_CORE_POLL_LOOP_H
#define GALAY_DPDK_CORE_POLL_LOOP_H

#include "poll_thread.h"
#include "queue_context.h"

#include <atomic>
#include <cerrno>
#include <concepts>
#include <rte_cycles.h>
#include <rte_pause.h>

namespace galay::dpdk {

/// @brief 收到非空 RX 批次时调用 on_packets；可移走要保留的 Mbuf，但不可保留批次数组视图。
template <typename Handler>
concept PacketHandler = requires(Handler& handler, QueueContext& context, std::span<Mbuf> packets) {
    { handler.on_packets(context, packets) } -> std::same_as<void>;
};

/** @brief 由调用者管理工作线程的忙轮询循环，一个循环独占一个 QueueContext。
 *  @details 可选 on_idle(context) 只在没有可交付 RX 报文时执行，
 *  on_tick(context, now_tsc) 每轮执行；两者均在所属队列线程执行。
 */
template <PacketHandler Handler>
class PollLoop {
public:
    /// @brief 每轮 RX 批次、预取距离、空转暂停与 TX 环清理配置。
    struct Config {
        /// @brief 要绑定的 CPU；-1 自动选取首个未被占用的允许 CPU。
        int cpu = -1;
        /// @brief 当 cpu < 0 时可选限制在指定 NUMA 节点（如 Port::socket_id()）内选核。
        int socket_id = -1;
        /// @brief 当 cpu < 0 时可选仅挑选每物理核的首个超线程同胞。
        bool physical_only = false;
        /// @brief 单轮最多读取的报文数；run 要求位于 [1, kMaxBurst]。
        uint16_t rx_burst = 64;
        /// @brief RX 报文头预取距离；0 禁用预取。
        uint16_t rx_prefetch = 4;
        /// @brief 连续空轮达到该数量时执行 rte_pause；0 禁用暂停提示。
        uint32_t idle_pause_every = 1;
        /// @brief 连续空轮达到该次数时尝试清理已完成 TX 描述符；0 禁用空闲清理。
        uint32_t idle_tx_reclaim_every = 1024;
    };

    /// @brief 借用 Handler 和队列上下文；二者应比本对象活得更久。
    PollLoop(Handler& handler, QueueContext& context, Config config = {}) noexcept
        : m_handler(handler), m_context(context), m_config(config) {}

    /** @brief 在当前线程绑定 CPU 并持续轮询直到收到停止请求，不创建线程。
     *  @return 正常停止并清理线程状态时返回空值；配置、绑定或清理失败时返回错误。
     */
    std::expected<void, DpdkError> run() {
        if (m_config.rx_burst == 0 || m_config.rx_burst > kMaxBurst) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
        }
        auto thread = (m_config.cpu < 0 && (m_config.socket_id >= 0 || m_config.physical_only))
                          ? PollThread::bind_on_socket(m_config.socket_id, m_config.physical_only)
                          : PollThread::bind(m_config.cpu);
        if (!thread) {
            return std::unexpected(thread.error());
        }
        run_iterations(m_stopping);
        // 尽力排空并回收 TX 描述符，避免停机前遗留可发送报文。
        static_cast<void>(drain_tx_on_stop());
        return thread->close();
    }

    /// @brief 在已绑定的线程上轮询，直到外部停止标志生效，再有界排空积压的 TX 报文。
    std::expected<void, DpdkError> run_bound(const std::atomic<bool>& stopping) {
        if (m_config.rx_burst == 0 || m_config.rx_burst > kMaxBurst) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
        }
        run_iterations(stopping);
        if (drain_tx_on_stop().pending != 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kTxPendingOnStop, ENOBUFS});
        }
        return {};
    }
    /** @brief 执行一轮 RX、回调、批量回收未移走 mbuf 和 TX 提交；不绑定线程，也不检查停止标志。
     *  @return 本轮交付的 RX 数及 TX 提交统计（包括回调内提前 flush 的结果）。
     */
    PollIteration poll_once() {
        const auto tx_before = m_context.stats().tx_packets;
        const auto limit = m_config.rx_burst > kMaxBurst ? kMaxBurst : m_config.rx_burst;
        const auto received = m_context.receive(std::span{m_packets}.first(limit), m_config.rx_prefetch);
        m_context.set_now_tsc(detail::read_tsc());
        if (received) {
            auto packets = std::span{m_packets}.first(received);
            m_handler.on_packets(m_context, packets);
            std::array<rte_mbuf*, kMaxBurst> to_free;
            uint16_t free_count = 0;
            for (auto& packet : packets) {
                if (packet) {
                    to_free[free_count++] = packet.release();
                }
            }
            if (free_count > 0) {
                Mempool::free_bulk(std::span{to_free}.first(free_count));
            }
        } else if constexpr (requires { { m_handler.on_idle(m_context) } -> std::same_as<void>; }) {
            m_handler.on_idle(m_context);
        }
        if constexpr (requires { { m_handler.on_tick(m_context, m_context.now_tsc()) } -> std::same_as<void>; }) {
            m_handler.on_tick(m_context, m_context.now_tsc());
        }
        const auto tx = m_context.flush();
        return {received, {m_context.stats().tx_packets - tx_before, tx.pending}};
    }

    /// @brief 从任意线程请求 run 在轮次之间退出；不等待线程结束或重置停止标志。
    void request_stop() noexcept { m_stopping.store(true, std::memory_order_relaxed); }
    /// @brief 查询是否已请求停止，不表示工作线程已退出。
    bool is_stopping() const noexcept { return m_stopping.load(std::memory_order_relaxed); }

private:
    TxBurst drain_tx_on_stop() noexcept {
        constexpr uint32_t kMaxDrainAttempts = 64;
        TxBurst tx{0, m_context.tx_pending()};
        for (uint32_t attempt = 0; attempt < kMaxDrainAttempts; ++attempt) {
            // PMD 不支持回收时由 QueueContext 返回 0。
            static_cast<void>(m_context.reclaim_tx_done(0));
            tx = m_context.flush();
            if (tx.sent != 0) {
                static_cast<void>(m_context.reclaim_tx_done(0));
            }
            if (tx.pending == 0) {
                break;
            }
            detail::cpu_pause();
        }
        return tx;
    }

    void run_iterations(const std::atomic<bool>& stopping) {
        uint32_t idle = 0;
        uint32_t idle_reclaim = 0;
        while (!stopping.load(std::memory_order_relaxed)) {
            const auto iter = poll_once();
            if (iter.received || iter.tx.sent) {
                idle = 0;
                idle_reclaim = 0;
            } else {
                if (m_config.idle_tx_reclaim_every && ++idle_reclaim == m_config.idle_tx_reclaim_every) {
                    // 空闲清理只用于回收资源，无需记录 PMD 完成数。
                    static_cast<void>(m_context.reclaim_tx_done());
                    idle_reclaim = 0;
                }
                if (m_config.idle_pause_every && ++idle == m_config.idle_pause_every) {
                    detail::cpu_pause();
                    idle = 0;
                }
            }
        }
    }

    Handler& m_handler;
    QueueContext& m_context;
    Config m_config;
    std::atomic<bool> m_stopping{false};
    std::array<Mbuf, kMaxBurst> m_packets{};
};

} // namespace galay::dpdk

#endif
