#ifndef GALAY_DPDK_EXAMPLE_RING_FIXTURE_H
#define GALAY_DPDK_EXAMPLE_RING_FIXTURE_H

#include "ring_prelude.h"

namespace galay::dpdk::example {

inline EalConfig ring_eal_config() {
    rte_cpuset_t affinity;
    const int status = rte_thread_get_affinity_by_id(rte_thread_self(), &affinity);
    int cpu = 0;
    if (status == 0) {
        while (cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &affinity)) {
            ++cpu;
        }
    }
    return {{"--lcores=0@" + std::to_string(cpu), "--no-huge", "--no-pci", "--no-shconf",
             "--iova-mode=va", "--no-telemetry", "--log-level=warning"}};
}

class RingPair {
public:
    static std::expected<RingPair, DpdkError> create(unsigned capacity = 1024) {
        RingPair pair;
        pair.m_forward = rte_ring_create("galay_dpdk_to_peer", capacity, SOCKET_ID_ANY, RING_F_SP_ENQ | RING_F_SC_DEQ);
        if (!pair.m_forward) {
            return std::unexpected(DpdkError{DpdkErrorCode::kQueueSetupFailed, rte_errno});
        }
        pair.m_reverse = rte_ring_create("galay_dpdk_to_local", capacity, SOCKET_ID_ANY, RING_F_SP_ENQ | RING_F_SC_DEQ);
        if (!pair.m_reverse) {
            return std::unexpected(DpdkError{DpdkErrorCode::kQueueSetupFailed, rte_errno});
        }
        pair.m_local = rte_eth_from_rings("galay_local", &pair.m_reverse, 1, &pair.m_forward, 1, SOCKET_ID_ANY);
        if (pair.m_local < 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kQueueSetupFailed, rte_errno});
        }
        pair.m_peer = rte_eth_from_rings("galay_peer", &pair.m_forward, 1, &pair.m_reverse, 1, SOCKET_ID_ANY);
        if (pair.m_peer < 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kQueueSetupFailed, rte_errno});
        }
        return pair;
    }

    RingPair(RingPair&& other) noexcept
        : m_forward(std::exchange(other.m_forward, nullptr)), m_reverse(std::exchange(other.m_reverse, nullptr)),
          m_local(std::exchange(other.m_local, -1)), m_peer(std::exchange(other.m_peer, -1)) {}

    ~RingPair() {
        close_port(m_peer);
        close_port(m_local);
        drain(m_forward);
        drain(m_reverse);
    }

    uint16_t local() const noexcept { return static_cast<uint16_t>(m_local); }
    uint16_t peer() const noexcept { return static_cast<uint16_t>(m_peer); }

private:
    RingPair() = default;

    static void close_port(int port) noexcept {
        if (port >= 0 && rte_eth_dev_is_valid_port(port)) {
            if (const int status = rte_eth_dev_close(port); status < 0) {
                if (std::fprintf(stderr, "ring fixture: close port %d: %d\n", port, status) < 0) {
                    return;
                }
            }
        }
    }

    static void drain(rte_ring* ring) noexcept {
        if (!ring) {
            return;
        }
        void* entry = nullptr;
        while (rte_ring_dequeue(ring, &entry) == 0) {
            rte_pktmbuf_free(static_cast<rte_mbuf*>(entry));
        }
        rte_ring_free(ring);
    }

    rte_ring* m_forward = nullptr;
    rte_ring* m_reverse = nullptr;
    int m_local = -1;
    int m_peer = -1;
};

inline int example_error(const DpdkError& error) {
    return std::fprintf(stderr, "galay-dpdk: %s\n", error.message().c_str()) < 0 ? 2 : 1;
}

} // namespace galay::dpdk::example

#endif
