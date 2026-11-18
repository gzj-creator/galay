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

class PollThread {
public:
    static std::expected<PollThread, DpdkError> bind(int cpu) noexcept;
    PollThread(PollThread&& other) noexcept;
    ~PollThread();
    std::expected<void, DpdkError> close() noexcept;

private:
    explicit PollThread(rte_cpuset_t affinity) noexcept : m_previous(affinity) {}

    rte_cpuset_t m_previous;
    bool m_bound = false;
    bool m_registered = false;
};

} // namespace detail

template <typename Handler>
concept PacketHandler = requires(Handler& handler, QueueContext& context, std::span<Mbuf> packets) {
    { handler.on_packets(context, packets) } -> std::same_as<void>;
};

template <PacketHandler Handler>
class PollLoop {
public:
    struct Config {
        int cpu = -1;
        uint16_t rx_burst = 32;
        uint16_t rx_prefetch = 4;
        uint32_t idle_pause_every = 1;
    };

    PollLoop(Handler& handler, QueueContext& context, Config config = {}) noexcept
        : m_handler(handler), m_context(context), m_config(config) {}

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

    void request_stop() noexcept { m_stopping.store(true, std::memory_order_relaxed); }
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
