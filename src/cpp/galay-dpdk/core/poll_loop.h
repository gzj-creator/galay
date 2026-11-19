/** @file poll_loop.h
 *  @brief 模板分发的每核忙轮询循环。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details Handler 与 QueueContext 必须活得比 PollLoop 久。
 */
#ifndef GALAY_DPDK_CORE_POLL_LOOP_H
#define GALAY_DPDK_CORE_POLL_LOOP_H

#include "queue_context.h"

#include <atomic>
#include <concepts>
#include <rte_cycles.h>
#include <rte_pause.h>
#include <rte_thread.h>

namespace galay::dpdk {
namespace detail {

/// @brief 管理当前轮询线程的亲和性，并在需要时为其注册 DPDK lcore。
class PollThread {
public:
    /// @brief 绑定当前线程到指定 CPU；-1 选择当前亲和性掩码中的首个 CPU。
    static std::expected<PollThread, DpdkError> bind(int cpu) noexcept;
    /// @brief 转移回滚线程设置的责任，移动后仍须在原线程上清理。
    PollThread(PollThread&& other) noexcept;
    /// @brief 在原线程回滚尚未清理的设置，失败时只作诊断报告。
    ~PollThread();
    /// @brief 在原线程注销本对象注册的 lcore，并还原其原有亲和性。
    std::expected<void, DpdkError> close() noexcept;

private:
    /// @brief 保存修改前的 CPU 亲和性，此时尚未绑定或注册线程。
    explicit PollThread(rte_cpuset_t affinity) noexcept : m_previous(affinity) {}

    rte_cpuset_t m_previous;
    bool m_bound = false;
    bool m_registered = false;
};

} // namespace detail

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
    /// @brief 每轮 RX 批次和连续空转时的暂停提示配置。
    struct Config {
        /// @brief 要绑定的 CPU；-1 使用当前允许的首个 CPU。
        int cpu = -1;
        /// @brief 单轮最多读取的报文数；run 要求位于 [1, kMaxBurst]。
        uint16_t rx_burst = 32;
        /// @brief RX mbuf 元数据的预取距离；0 禁用预取。
        uint16_t rx_prefetch = 4;
        /// @brief 连续空轮达到该数量时执行 rte_pause；0 禁用暂停提示。
        uint32_t idle_pause_every = 1;
    };

    /// @brief 借用 Handler 和队列上下文；二者应比本对象活得更久。
    PollLoop(Handler& handler, QueueContext& context, Config config = {}) noexcept
        : m_handler(handler), m_context(context), m_config(config) {}

    /** @brief 在当前线程绑定 CPU 并持续轮询直到收到停止请求，不创建线程。
     *  @return 正常停止并清理线程状态时返回空值；配置、绑定或清理失败时返回错误。
     */
    std::expected<void, DpdkError> run() {
        if (m_config.rx_burst == 0 || m_config.rx_burst > kMaxBurst) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid});
        }
        auto thread = detail::PollThread::bind(m_config.cpu);
        if (!thread) {
            return std::unexpected(thread.error());
        }
        uint32_t idle = 0;
        while (!is_stopping()) {
            const auto iter = poll_once();
            if (iter.received || iter.tx.sent || iter.tx.dropped) {
                idle = 0;
            } else if (m_config.idle_pause_every && ++idle == m_config.idle_pause_every) {
                rte_pause();
                idle = 0;
            }
        }
        return thread->close();
    }

    /** @brief 执行一轮 RX、回调和 TX 提交；不绑定线程，也不检查停止标志。
     *  @return 本轮交付的 RX 数及 TX 提交统计（包括回调内提前 flush 的结果）。
     *  @note 只能由队列拥有者调用；on_packets 返回后，未移走的 mbuf 当轮释放。
     */
    PollIteration poll_once() {
        const auto tx_before = m_context.stats().tx_packets;
        const auto drops_before = m_context.stats().tx_dropped;
        const auto limit = m_config.rx_burst > kMaxBurst ? kMaxBurst : m_config.rx_burst;
        const auto received = m_context.receive(std::span{m_packets}.first(limit), m_config.rx_prefetch);
        m_context.set_now_tsc(rte_get_tsc_cycles());
        if (received) {
            auto packets = std::span{m_packets}.first(received);
            m_handler.on_packets(m_context, packets);
            for (auto& packet : packets) {
                packet = Mbuf{};
            }
        } else if constexpr (requires { { m_handler.on_idle(m_context) } -> std::same_as<void>; }) {
            m_handler.on_idle(m_context);
        }
        if constexpr (requires { { m_handler.on_tick(m_context, m_context.now_tsc()) } -> std::same_as<void>; }) {
            m_handler.on_tick(m_context, m_context.now_tsc());
        }
        const auto submitted = m_context.stats().tx_packets - tx_before;
        const auto dropped = m_context.stats().tx_dropped - drops_before;
        const auto remaining = m_context.flush();
        return {received, {submitted + remaining.sent, dropped + remaining.dropped}};
    }

    /// @brief 从任意线程请求 run 在轮次之间退出；不等待线程结束或重置停止标志。
    void request_stop() noexcept { m_stopping.store(true, std::memory_order_relaxed); }
    /// @brief 查询是否已请求停止，不表示工作线程已退出。
    bool is_stopping() const noexcept { return m_stopping.load(std::memory_order_relaxed); }

private:
    Handler& m_handler;
    QueueContext& m_context;
    Config m_config;
    std::atomic<bool> m_stopping{false};
    std::array<Mbuf, kMaxBurst> m_packets{};
};

} // namespace galay::dpdk

#endif
