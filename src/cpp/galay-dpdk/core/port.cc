/** @file port.cc
 *  @brief 配置收发队列，并验证设备实际启用的对称 RSS 参数。
 */
#include "port.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <utility>
#include <rte_ethdev.h>

namespace galay::dpdk {
namespace {

constexpr uint64_t kRssTypes = RTE_ETH_RSS_IPV4 | RTE_ETH_RSS_NONFRAG_IPV4_TCP | RTE_ETH_RSS_NONFRAG_IPV4_UDP;
constexpr std::array<uint8_t, 2> kSymmetricKey{0x6d, 0x5a};

} // namespace

/// @brief 记录已完成配置的端口、队列数及卸载标志，不执行启动操作。
Port::Port(const PortConfig& config, const Mempool& pool) noexcept
    : m_pool(&pool), m_id(config.port_id), m_queues(config.queue_count), m_rx_offloads(config.rx_offloads),
      m_tx_offloads(config.tx_offloads) {}

/// @brief 转移端口清理责任和读回的 RSS 配置，源句柄不再停止或关闭设备。
Port::Port(Port&& other) noexcept
    : m_pool(other.m_pool), m_id(other.m_id), m_queues(other.m_queues), m_rx_offloads(other.m_rx_offloads),
      m_tx_offloads(other.m_tx_offloads), m_configured(std::exchange(other.m_configured, false)),
      m_started(std::exchange(other.m_started, false)), m_rss_key(std::move(other.m_rss_key)),
      m_rss_reta(std::move(other.m_rss_reta)) {}

/// @brief 尝试停止并关闭仍持有的端口，析构失败只作诊断报告。
Port::~Port() { detail::report_cleanup_error(close()); }

/// @brief 验证 PMD 能力后配置并启动收发队列；需要 RSS 时还要校验设备读回值。
std::expected<Port, DpdkError> Port::start(const PortConfig& config, const Mempool& pool) {
    if (!pool.m_pool || config.queue_count == 0 || config.rx_descriptors == 0 || config.tx_descriptors == 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const auto id = config.port_id;
    if (rte_eth_dev_is_valid_port(id) == 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPortNotFound, ENODEV});
    }
    rte_eth_dev_info info{};
    if (const auto status = rte_eth_dev_info_get(id, &info); status < 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPortConfigureFailed, -status});
    }
    if ((config.rx_offloads & ~info.rx_offload_capa) || (config.tx_offloads & ~info.tx_offload_capa) ||
        (config.rx_offloads & RTE_ETH_RX_OFFLOAD_SCATTER)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kUnsupportedOffload, ENOTSUP});
    }

    const bool rss = config.queue_count > 1;
    rte_eth_conf eth_config{};
    eth_config.rxmode.offloads = config.rx_offloads;
    eth_config.txmode.offloads = config.tx_offloads;
    std::vector<uint8_t> key;
    auto algorithm = RTE_ETH_HASH_FUNCTION_DEFAULT;
    if (rss) {
        if ((info.flow_type_rss_offloads & kRssTypes) != kRssTypes || !std::has_single_bit(info.reta_size) ||
            info.hash_key_size < 16) {
            return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, ENOTSUP});
        }
        if (info.rss_algo_capa & RTE_ETH_HASH_ALGO_CAPA_MASK(TOEPLITZ)) {
            algorithm = RTE_ETH_HASH_FUNCTION_TOEPLITZ;
        } else if (info.rss_algo_capa & ~(RTE_ETH_HASH_ALGO_CAPA_MASK(DEFAULT))) {
            return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, ENOTSUP});
        }
        key.resize(info.hash_key_size);
        for (size_t index = 0; index < key.size(); ++index) {
            key[index] = kSymmetricKey[index % kSymmetricKey.size()];
        }
        eth_config.rxmode.mq_mode = RTE_ETH_MQ_RX_RSS;
        eth_config.rx_adv_conf.rss_conf = {key.data(), static_cast<uint8_t>(key.size()), kRssTypes,
                                          algorithm};
    }
    if (config.queue_count > info.max_rx_queues || config.queue_count > info.max_tx_queues) {
        return std::unexpected(DpdkError{DpdkErrorCode::kQueueSetupFailed, EINVAL});
    }
    if (const auto status = rte_eth_dev_configure(id, config.queue_count, config.queue_count, &eth_config); status < 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPortConfigureFailed, -status});
    }
    // 配置成功后立即交给 Port；后续队列设置或验证失败时由其析构清理。
    Port port{config, pool};
    auto rx_descriptors = config.rx_descriptors;
    auto tx_descriptors = config.tx_descriptors;
    if (const auto status = rte_eth_dev_adjust_nb_rx_tx_desc(id, &rx_descriptors, &tx_descriptors); status < 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kQueueSetupFailed, -status});
    }
    const auto socket = rte_eth_dev_socket_id(id);
    auto rx_config = info.default_rxconf;
    auto tx_config = info.default_txconf;
    rx_config.offloads = config.rx_offloads;
    tx_config.offloads = config.tx_offloads;
    for (uint16_t queue = 0; queue < config.queue_count; ++queue) {
        const auto rx_status = rte_eth_rx_queue_setup(id, queue, rx_descriptors, socket, &rx_config, pool.m_pool);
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
        const auto status = port.read_rss(info.reta_size, key, algorithm == RTE_ETH_HASH_FUNCTION_DEFAULT);
        if (!status) {
            return std::unexpected(status.error());
        }
    }
    return port;
}

/// @brief 读回哈希配置及完整 RETA，拒绝与所需配置不符或指向无效队列的结果。
std::expected<void, DpdkError> Port::read_rss(uint16_t reta_size, std::span<const uint8_t> expected_key,
                                            bool legacy_default) {
    // 软件选源端口使用读回值，而不是假定 PMD 已应用请求的哈希配置。
    m_rss_key.resize(expected_key.size());
    rte_eth_rss_conf hash{};
    hash.rss_key = m_rss_key.data();
    hash.rss_key_len = static_cast<uint8_t>(m_rss_key.size());
    if (const auto status = rte_eth_dev_rss_hash_conf_get(m_id, &hash); status < 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, -status});
    }
    if ((hash.algorithm != RTE_ETH_HASH_FUNCTION_TOEPLITZ &&
         !(legacy_default && hash.algorithm == RTE_ETH_HASH_FUNCTION_DEFAULT)) ||
        (hash.rss_hf & kRssTypes) != kRssTypes || hash.rss_key_len != expected_key.size() ||
        !std::ranges::equal(m_rss_key, expected_key)) {
        return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, ENOTSUP});
    }
    std::vector<rte_eth_rss_reta_entry64> table((reta_size + RTE_ETH_RETA_GROUP_SIZE - 1) / RTE_ETH_RETA_GROUP_SIZE);
    for (size_t index = 0; index < reta_size; ++index) {
        table[index / RTE_ETH_RETA_GROUP_SIZE].mask |= uint64_t{1} << (index % RTE_ETH_RETA_GROUP_SIZE);
    }
    if (const auto status = rte_eth_dev_rss_reta_query(m_id, table.data(), reta_size); status < 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, -status});
    }
    m_rss_reta.reserve(reta_size);
    for (size_t index = 0; index < reta_size; ++index) {
        const auto queue = table[index / RTE_ETH_RETA_GROUP_SIZE].reta[index % RTE_ETH_RETA_GROUP_SIZE];
        if (queue >= m_queues) {
            return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, EINVAL});
        }
        m_rss_reta.push_back(queue);
    }
    return {};
}

/// @brief 从 PMD 查询当前 MAC 地址，失败时保留底层错误号。
std::expected<MacAddress, DpdkError> Port::mac_address() const noexcept {
    rte_ether_addr address{};
    if (const auto status = rte_eth_macaddr_get(m_id, &address); status < 0) {
        return std::unexpected(DpdkError{DpdkErrorCode::kPortNotFound, -status});
    }
    return std::to_array(address.addr_bytes);
}

/// @brief 按启动和配置状态依次停止、关闭端口，只在各步成功后清除对应状态。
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
    return {};
}

} // namespace galay::dpdk
