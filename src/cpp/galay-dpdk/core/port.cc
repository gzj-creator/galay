/** @file port.cc
 *  @brief 配置收发队列、硬件卸载自动协商、显式 RETA 对称 RSS、链路等待与硬件统计。
 */
#include "port.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <limits>
#include <memory>
#include <new>
#include <string_view>
#include <utility>
#include <rte_cycles.h>
#include <rte_errno.h>
#include <rte_ethdev.h>
#include <rte_mbuf_dyn.h>

namespace galay::dpdk {
namespace {

constexpr uint64_t kRssTypes = RTE_ETH_RSS_IPV4 | RTE_ETH_RSS_NONFRAG_IPV4_TCP | RTE_ETH_RSS_NONFRAG_IPV4_UDP;
constexpr std::array<uint8_t, 2> kSymmetricKey{0x6d, 0x5a};
// 符合 Microsoft NDIS 推荐分布的高熵默认 Toeplitz 密钥（仅用于硬件 SYMMETRIC_TOEPLITZ_SORT）。
constexpr std::array<uint8_t, 52> kHighEntropyKey{
    0x6d, 0x5a, 0x56, 0xda, 0x25, 0x5b, 0x0e, 0xc2, 0x41, 0x67, 0x25, 0x3d, 0x43, 0xa3, 0x8f, 0xb0,
    0xd0, 0xca, 0x2b, 0xcb, 0xae, 0x7b, 0x30, 0xb4, 0x77, 0xcb, 0x2d, 0xa3, 0x80, 0x30, 0xf2, 0x0c,
    0x6a, 0x42, 0xb7, 0x3b, 0xbe, 0xac, 0x01, 0xfa, 0x91, 0x4c, 0x7d, 0x23, 0xe8, 0x51, 0x3a, 0x9c,
    0x1b, 0x64, 0x82, 0xf5,
};

constexpr uint64_t kAutoRxOffloads =
    RTE_ETH_RX_OFFLOAD_IPV4_CKSUM | RTE_ETH_RX_OFFLOAD_UDP_CKSUM | RTE_ETH_RX_OFFLOAD_TCP_CKSUM;
constexpr uint64_t kAutoTxOffloads =
    RTE_ETH_TX_OFFLOAD_IPV4_CKSUM | RTE_ETH_TX_OFFLOAD_UDP_CKSUM | RTE_ETH_TX_OFFLOAD_TCP_CKSUM |
    RTE_ETH_TX_OFFLOAD_MULTI_SEGS | RTE_ETH_TX_OFFLOAD_TCP_TSO;

std::atomic<int> g_rx_timestamp_offset{-1};
std::atomic<uint64_t> g_rx_timestamp_flag{0};

} // namespace

std::optional<uint64_t> Mbuf::rx_timestamp() const noexcept {
    const int offset = g_rx_timestamp_offset.load(std::memory_order_acquire);
    if (!m_raw || offset < 0) {
        return std::nullopt;
    }
    const uint64_t flag = g_rx_timestamp_flag.load(std::memory_order_relaxed);
    if ((m_raw->ol_flags & flag) == 0) {
        return std::nullopt;
    }
    return *RTE_MBUF_DYNFIELD(m_raw, offset, const rte_mbuf_timestamp_t*);
}

Port::Port(uint16_t id, int socket_id, uint16_t mtu, uint16_t queues,
           uint64_t rx_offloads, uint64_t tx_offloads, rte_mempool* rx_pool) noexcept
    : m_rx_pool(rx_pool), m_id(id), m_socket_id(socket_id), m_mtu(mtu), m_queues(queues),
      m_rx_offloads(rx_offloads), m_tx_offloads(tx_offloads) {}

Port::Port(Port&& other) noexcept
    : m_rx_pool(std::exchange(other.m_rx_pool, nullptr)), m_id(other.m_id), m_socket_id(other.m_socket_id),
      m_mtu(other.m_mtu), m_queues(other.m_queues), m_rx_offloads(other.m_rx_offloads),
      m_tx_offloads(other.m_tx_offloads), m_rss_mode(other.m_rss_mode),
      m_configured(std::exchange(other.m_configured, false)),
      m_started(std::exchange(other.m_started, false)),
      m_rss_key(std::move(other.m_rss_key)), m_rss_reta(std::move(other.m_rss_reta)) {}

Port::~Port() { detail::report_cleanup_error(close()); }

bool Port::has_multi_seg_tx() const noexcept {
    return (m_tx_offloads & RTE_ETH_TX_OFFLOAD_MULTI_SEGS) != 0;
}

bool Port::has_tso() const noexcept {
    return (m_tx_offloads & RTE_ETH_TX_OFFLOAD_TCP_TSO) != 0;
}

std::expected<Port, DpdkError> Port::start(const PortConfig& config, const Mempool& pool) {
    try {
        rte_mempool* raw_pool = pool.native_handle();
        if (!raw_pool || config.queue_count == 0 || config.rx_descriptors == 0 || config.tx_descriptors == 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
        }
        if (config.mtu < 576) {
            return std::unexpected(DpdkError{DpdkErrorCode::kMtuInvalid, EINVAL});
        }
        const auto id = config.port_id;
        if (rte_eth_dev_is_valid_port(id) == 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kPortNotFound, ENODEV});
        }
        rte_eth_dev_info info{};
        if (const auto status = rte_eth_dev_info_get(id, &info); status < 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kPortConfigureFailed, -status});
        }
        if ((info.min_mtu != 0 && config.mtu < info.min_mtu) ||
            (info.max_mtu != 0 && config.mtu > info.max_mtu)) {
            return std::unexpected(DpdkError{DpdkErrorCode::kMtuInvalid, EINVAL});
        }
        const bool is_net_ring = info.driver_name && std::string_view{info.driver_name} == "net_ring";
        const uint64_t sw_rx_capa = is_net_ring ? RTE_ETH_RX_OFFLOAD_SCATTER : 0;
        const uint64_t sw_tx_capa = is_net_ring ? RTE_ETH_TX_OFFLOAD_MULTI_SEGS : 0;
        if ((config.rx_offloads & ~(info.rx_offload_capa | sw_rx_capa)) ||
            (config.tx_offloads & ~(info.tx_offload_capa | sw_tx_capa))) {
            return std::unexpected(DpdkError{DpdkErrorCode::kUnsupportedOffload, ENOTSUP});
        }

        uint64_t effective_rx_offloads = config.rx_offloads;
        uint64_t effective_tx_offloads = config.tx_offloads;
        if (config.auto_offloads) {
            effective_rx_offloads |= (kAutoRxOffloads & (info.rx_offload_capa | sw_rx_capa));
            uint64_t auto_tx = kAutoTxOffloads & (info.tx_offload_capa | sw_tx_capa);
            // DPDK net_tap 的软件 GSO 路径按 L2+L3+L4+tso_segsz <= *txq->mtu 校验（把以太网头计入 L3 MTU），
            // 标准 MTU=1500/MSS=1448 的 TSO 帧（1514 > 1500）会被 tap_tx_burst 永久拒收，因此不对其自动启用 TSO。
            if (info.driver_name && std::string_view{info.driver_name} == "net_tap") {
                auto_tx &= ~RTE_ETH_TX_OFFLOAD_TCP_TSO;
            }
            // 启用硬件 TCP TSO 必须同时具备 IPv4 与 TCP 校验和卸载。
            if ((auto_tx & RTE_ETH_TX_OFFLOAD_TCP_TSO) != 0 &&
                (auto_tx & (RTE_ETH_TX_OFFLOAD_IPV4_CKSUM | RTE_ETH_TX_OFFLOAD_TCP_CKSUM)) !=
                    (RTE_ETH_TX_OFFLOAD_IPV4_CKSUM | RTE_ETH_TX_OFFLOAD_TCP_CKSUM)) {
                auto_tx &= ~RTE_ETH_TX_OFFLOAD_TCP_TSO;
            }
            effective_tx_offloads |= auto_tx;
        }

        if ((effective_rx_offloads & RTE_ETH_RX_OFFLOAD_TIMESTAMP) != 0 &&
            g_rx_timestamp_offset.load(std::memory_order_acquire) < 0) {
            int offset = -1;
            uint64_t flag = 0;
            if (rte_mbuf_dyn_rx_timestamp_register(&offset, &flag) != 0 || offset < 0 || flag == 0) {
                return std::unexpected(DpdkError{DpdkErrorCode::kUnsupportedOffload, rte_errno != 0 ? rte_errno : ENOTSUP});
            }
            g_rx_timestamp_flag.store(flag, std::memory_order_relaxed);
            g_rx_timestamp_offset.store(offset, std::memory_order_release);
        }

        const uint16_t data_room = rte_pktmbuf_data_room_size(raw_pool);
        const bool rx_scatter = is_net_ring || (effective_rx_offloads & RTE_ETH_RX_OFFLOAD_SCATTER) != 0;
        if (!rx_scatter &&
            (data_room <= RTE_PKTMBUF_HEADROOM ||
             static_cast<size_t>(data_room - RTE_PKTMBUF_HEADROOM) <
                 static_cast<size_t>(config.mtu) + net::EthernetView::kHeaderLength)) {
            return std::unexpected(DpdkError{DpdkErrorCode::kMtuInvalid, ENOSPC});
        }

        const bool rss = config.queue_count > 1;
        const uint64_t hw_rx_offloads = effective_rx_offloads & info.rx_offload_capa;
        const uint64_t hw_tx_offloads = effective_tx_offloads & info.tx_offload_capa;
        rte_eth_conf eth_config{};
        eth_config.rxmode.offloads = hw_rx_offloads;
        eth_config.txmode.offloads = hw_tx_offloads;
        if (config.mtu != 1500) {
            eth_config.rxmode.mtu = config.mtu;
        }

        std::vector<uint8_t> key;
        auto algorithm = RTE_ETH_HASH_FUNCTION_DEFAULT;
        RssHashMode rss_mode = RssHashMode::kNone;
        if (rss) {
            if ((info.flow_type_rss_offloads & kRssTypes) != kRssTypes ||
                info.reta_size == 0 || info.hash_key_size < 16) {
                return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, ENOTSUP});
            }
            if ((info.rss_algo_capa & RTE_ETH_HASH_ALGO_CAPA_MASK(SYMMETRIC_TOEPLITZ_SORT)) != 0) {
                algorithm = RTE_ETH_HASH_FUNCTION_SYMMETRIC_TOEPLITZ_SORT;
                rss_mode = RssHashMode::kSymmetricToeplitzSort;
                key.resize(info.hash_key_size);
                for (size_t index = 0; index < key.size(); ++index) {
                    key[index] = kHighEntropyKey[index % kHighEntropyKey.size()];
                }
            } else {
                if ((info.rss_algo_capa & RTE_ETH_HASH_ALGO_CAPA_MASK(TOEPLITZ)) != 0) {
                    algorithm = RTE_ETH_HASH_FUNCTION_TOEPLITZ;
                } else if ((info.rss_algo_capa & ~(RTE_ETH_HASH_ALGO_CAPA_MASK(DEFAULT))) != 0) {
                    return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, ENOTSUP});
                }
                rss_mode = RssHashMode::kSymmetricKeyToeplitz;
                key.resize(info.hash_key_size);
                for (size_t index = 0; index < key.size(); ++index) {
                    key[index] = kSymmetricKey[index % kSymmetricKey.size()];
                }
            }
            eth_config.rxmode.mq_mode = RTE_ETH_MQ_RX_RSS;
            eth_config.rx_adv_conf.rss_conf = {key.data(), static_cast<uint8_t>(key.size()), kRssTypes, algorithm};
        }

        if (config.queue_count > info.max_rx_queues || config.queue_count > info.max_tx_queues) {
            return std::unexpected(DpdkError{DpdkErrorCode::kQueueSetupFailed, EINVAL});
        }
        if (const auto status = rte_eth_dev_configure(id, config.queue_count, config.queue_count, &eth_config);
            status < 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kPortConfigureFailed, -status});
        }

        const int socket = rte_eth_dev_socket_id(id);
        // 配置成功后立即交给 Port；后续队列设置、启动或验证失败时由其析构清理。
        Port port{id, socket, config.mtu, config.queue_count, effective_rx_offloads, effective_tx_offloads, raw_pool};

        auto rx_descriptors = config.rx_descriptors;
        auto tx_descriptors = config.tx_descriptors;
        if (const auto status = rte_eth_dev_adjust_nb_rx_tx_desc(id, &rx_descriptors, &tx_descriptors); status < 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kQueueSetupFailed, -status});
        }
        auto rx_config = info.default_rxconf;
        auto tx_config = info.default_txconf;
        rx_config.offloads = hw_rx_offloads;
        tx_config.offloads = hw_tx_offloads;
        for (uint16_t queue = 0; queue < config.queue_count; ++queue) {
            const auto rx_status = rte_eth_rx_queue_setup(id, queue, rx_descriptors, socket, &rx_config, raw_pool);
            if (rx_status < 0) {
                return std::unexpected(DpdkError{DpdkErrorCode::kQueueSetupFailed, -rx_status});
            }
            const auto tx_status = rte_eth_tx_queue_setup(id, queue, tx_descriptors, socket, &tx_config);
            if (tx_status < 0) {
                return std::unexpected(DpdkError{DpdkErrorCode::kQueueSetupFailed, -tx_status});
            }
        }

        if (const auto status = rte_eth_dev_start(id); status < 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kPortStartFailed, -status});
        }
        port.m_started = true;

        if (rss) {
            const auto status = port.configure_and_read_rss(info.reta_size, key, rss_mode,
                                                            algorithm == RTE_ETH_HASH_FUNCTION_DEFAULT);
            if (!status) {
                return std::unexpected(status.error());
            }
        }

        if (config.link_wait_ms > 0) {
            const uint64_t ticks_per_ms = std::max<uint64_t>(1, rte_get_tsc_hz() / 1000);
            const uint64_t deadline = rte_get_tsc_cycles() + static_cast<uint64_t>(config.link_wait_ms) * ticks_per_ms;
            bool up = false;
            while (true) {
                const auto link = port.link_status();
                if (link && link->link_up) {
                    up = true;
                    break;
                }
                if (rte_get_tsc_cycles() >= deadline) {
                    break;
                }
                rte_delay_us_sleep(10000);
            }
            if (!up) {
                // link_wait 超时仅停止端口，不调用 rte_eth_dev_close() 永久卸载设备，允许调用方重试。
                (void)rte_eth_dev_stop(id);
                port.m_started = false;
                port.m_configured = false;
                return std::unexpected(DpdkError{DpdkErrorCode::kLinkDown, ENETDOWN});
            }
        }
        return port;
    } catch (...) {
        return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
    }
}

std::expected<void, DpdkError> Port::configure_and_read_rss(uint16_t reta_size,
                                                            std::span<const uint8_t> expected_key,
                                                            RssHashMode mode, bool legacy_default) {
    m_rss_key.resize(expected_key.size());
    rte_eth_rss_conf hash{};
    hash.rss_key = m_rss_key.data();
    hash.rss_key_len = static_cast<uint8_t>(m_rss_key.size());
    if (const auto status = rte_eth_dev_rss_hash_conf_get(m_id, &hash); status < 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, -status});
    }
    const bool algo_ok =
        (mode == RssHashMode::kSymmetricToeplitzSort &&
         hash.algorithm == RTE_ETH_HASH_FUNCTION_SYMMETRIC_TOEPLITZ_SORT) ||
        (mode == RssHashMode::kSymmetricKeyToeplitz &&
         (hash.algorithm == RTE_ETH_HASH_FUNCTION_TOEPLITZ ||
          (legacy_default && hash.algorithm == RTE_ETH_HASH_FUNCTION_DEFAULT)));
    if (!algo_ok || (hash.rss_hf & kRssTypes) != kRssTypes || hash.rss_key_len != expected_key.size() ||
        !std::ranges::equal(m_rss_key, expected_key)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, ENOTSUP});
    }

    // 主动尝试均匀写入 RETA（忽略不支持动态修改 RETA 的虚拟 PMD 返回 -ENOTSUP），随后强制读回核对。
    const size_t groups = (static_cast<size_t>(reta_size) + RTE_ETH_RETA_GROUP_SIZE - 1) / RTE_ETH_RETA_GROUP_SIZE;
    std::vector<rte_eth_rss_reta_entry64> table(groups);
    for (uint16_t index = 0; index < reta_size; ++index) {
        auto& group = table[index / RTE_ETH_RETA_GROUP_SIZE];
        const size_t bit = index % RTE_ETH_RETA_GROUP_SIZE;
        group.mask |= uint64_t{1} << bit;
        group.reta[bit] = static_cast<uint16_t>(index % m_queues);
    }
    const int update_status = rte_eth_dev_rss_reta_update(m_id, table.data(), reta_size);
    if (update_status < 0 && update_status != -ENOTSUP && update_status != -EOPNOTSUPP) {
        return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, -update_status});
    }

    for (auto& group : table) {
        for (auto& entry : group.reta) {
            entry = 0;
        }
    }
    if (const auto status = rte_eth_dev_rss_reta_query(m_id, table.data(), reta_size); status < 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, -status});
    }
    m_rss_reta.clear();
    m_rss_reta.reserve(reta_size);
    for (uint16_t index = 0; index < reta_size; ++index) {
        const auto queue = table[index / RTE_ETH_RETA_GROUP_SIZE].reta[index % RTE_ETH_RETA_GROUP_SIZE];
        if (queue >= m_queues) {
            return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, EINVAL});
        }
        m_rss_reta.push_back(queue);
    }
    m_rss_mode = mode;
    return {};
}

std::expected<net::MacAddress, DpdkError> Port::mac_address() const noexcept {
    rte_ether_addr address{};
    if (const auto status = rte_eth_macaddr_get(m_id, &address); status < 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPortNotFound, -status});
    }
    return std::to_array(address.addr_bytes);
}

std::expected<PortLinkStatus, DpdkError> Port::link_status() const noexcept {
    rte_eth_link link{};
    if (const auto status = rte_eth_link_get_nowait(m_id, &link); status < 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPortNotFound, -status});
    }
    return PortLinkStatus{
        .link_up = link.link_status == RTE_ETH_LINK_UP,
        .full_duplex = link.link_duplex == RTE_ETH_LINK_FULL_DUPLEX,
        .speed_mbps = link.link_speed,
    };
}

std::expected<PortHardwareStats, DpdkError> Port::hardware_stats() const noexcept {
    rte_eth_stats stats{};
    if (const auto status = rte_eth_stats_get(m_id, &stats); status < 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPortNotFound, -status});
    }
    return PortHardwareStats{
        .rx_packets = stats.ipackets,
        .tx_packets = stats.opackets,
        .rx_bytes = stats.ibytes,
        .tx_bytes = stats.obytes,
        .rx_missed = stats.imissed,
        .rx_nombuf = stats.rx_nombuf,
        .rx_errors = stats.ierrors,
        .tx_errors = stats.oerrors,
    };
}

std::expected<void, DpdkError> Port::set_multicast_macs(std::span<const net::MacAddress> addresses) noexcept {
    if (!m_started) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPortNotFound, ENODEV});
    }
    if (addresses.size() > std::numeric_limits<uint32_t>::max()) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const std::unique_ptr<rte_ether_addr[]> native{
        addresses.empty() ? nullptr : new (std::nothrow) rte_ether_addr[addresses.size()]};
    if (!addresses.empty() && !native) {
        return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
    }
    for (size_t index = 0; index < addresses.size(); ++index) {
        constexpr net::MacAddress broadcast{255, 255, 255, 255, 255, 255};
        const auto& mac = addresses[index];
        if ((mac[0] & 1) == 0 || mac == broadcast) {
            return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
        }
        // 目标为固定长度 rte_ether_addr，拷贝算法的返回迭代器无需后续使用。
        static_cast<void>(std::copy(mac.begin(), mac.end(), native[index].addr_bytes));
    }
    if (const auto status = rte_eth_dev_set_mc_addr_list(m_id, native.get(), static_cast<uint32_t>(addresses.size()));
        status != 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kMulticastFilterFailed, -status});
    }
    return {};
}

std::expected<void, DpdkError> Port::close() noexcept {
    if (m_started) {
        if (const auto status = rte_eth_dev_stop(m_id); status < 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kPortStopFailed, -status});
        }
        m_started = false;
    }
    if (m_configured) {
        if (const auto status = rte_eth_dev_close(m_id); status < 0) {
            return std::unexpected(DpdkError{DpdkErrorCode::kPortCloseFailed, -status});
        }
        m_configured = false;
    }
    m_rx_pool = nullptr;
    return {};
}

} // namespace galay::dpdk
