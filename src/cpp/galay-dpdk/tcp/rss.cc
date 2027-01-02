/** @file rss.cc
 *  @brief 对称 RSS 队列预测（含 SYMMETRIC_TOEPLITZ_SORT）与预分桶 O(1) 源端口池实现。
 */
#include "rss.h"
#include <galay/cpp/galay-net/common/binary.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <rte_thash.h>

namespace galay::dpdk::tcp {

std::expected<uint16_t, DpdkError>
rss_queue(const galay::tcp::TcpFlow& flow, std::span<const uint8_t> key, std::span<const uint16_t> reta,
          RssHashMode mode) noexcept {
    if (key.size() < 16 || reta.empty()) {
        return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, EINVAL});
    }
    std::array<uint32_t, 4> aligned_key;
    auto key_bytes = std::as_writable_bytes(std::span{aligned_key});
    for (size_t index = 0; index < key_bytes.size(); ++index) {
        key_bytes[index] = static_cast<std::byte>(key[index]);
    }
    uint32_t ip0 = net::read_be32(std::as_bytes(std::span{flow.local_address}), 0);
    uint32_t ip1 = net::read_be32(std::as_bytes(std::span{flow.remote_address}), 0);
    uint16_t p0 = flow.local_port;
    uint16_t p1 = flow.remote_port;
    if (mode == RssHashMode::kSymmetricToeplitzSort) {
        if (ip0 > ip1) {
            std::swap(ip0, ip1);
        }
        if (p0 > p1) {
            std::swap(p0, p1);
        }
    }
    std::array<uint32_t, 3> tuple{ip0, ip1, (static_cast<uint32_t>(p0) << 16) | p1};
    const auto hash = rte_softrss(tuple.data(), tuple.size(), reinterpret_cast<const uint8_t*>(aligned_key.data()));
    const size_t idx = std::has_single_bit(reta.size()) ? (hash & (reta.size() - 1)) : (hash % reta.size());
    return reta[idx];
}

std::expected<uint16_t, DpdkError>
select_source_port(const galay::tcp::TcpStack& stack, net::Ipv4Address remote, uint16_t remote_port,
                   uint32_t entropy, EphemeralPorts range) noexcept {
    if (!range.first || range.first > range.last || !remote_port) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const auto count = static_cast<uint32_t>(range.last) - range.first + 1;
    const auto start = entropy % count;
    std::optional<uint16_t> reusable_tw;
    for (uint32_t offset = 0; offset < count; ++offset) {
        const auto candidate = static_cast<uint16_t>(range.first + (start + offset) % count);
        if (stack.port_available(remote, remote_port, candidate)) {
            return candidate;
        }
        if (!reusable_tw && stack.port_reusable_time_wait(remote, remote_port, candidate)) {
            reusable_tw = candidate;
        }
    }
    if (reusable_tw) {
        return *reusable_tw;
    }
    return std::unexpected(DpdkError{DpdkErrorCode::kSourcePortUnavailable, EADDRNOTAVAIL});
}

std::expected<uint16_t, DpdkError>
select_source_port(const galay::tcp::TcpStack& stack, const Port& port, uint16_t queue,
                   net::Ipv4Address remote, uint16_t remote_port, uint32_t entropy,
                   EphemeralPorts range) noexcept {
    if (queue >= port.queue_count()) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    if (port.queue_count() == 1) {
        return select_source_port(stack, remote, remote_port, entropy, range);
    }
    if (!range.first || range.first > range.last || !remote_port) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const auto count = static_cast<uint32_t>(range.last) - range.first + 1;
    const auto start = entropy % count;
    const auto mode = port.rss_mode();
    std::optional<uint16_t> reusable_tw;
    for (uint32_t offset = 0; offset < count; ++offset) {
        const auto candidate = static_cast<uint16_t>(range.first + (start + offset) % count);
        const bool free_now = stack.port_available(remote, remote_port, candidate);
        const bool tw_reusable = !free_now && !reusable_tw.has_value() &&
                                 stack.port_reusable_time_wait(remote, remote_port, candidate);
        if (!free_now && !tw_reusable) {
            continue;
        }
        const auto target = rss_queue(
            galay::tcp::TcpFlow{stack.config().address, remote, candidate, remote_port},
            port.rss_key(), port.rss_reta(), mode);
        if (!target) {
            return std::unexpected(target.error());
        }
        if (*target != queue) {
            continue;
        }
        if (free_now) {
            return candidate;
        }
        reusable_tw = candidate;
    }
    if (reusable_tw) {
        return *reusable_tw;
    }
    return std::unexpected(DpdkError{DpdkErrorCode::kSourcePortUnavailable, EADDRNOTAVAIL});
}

std::expected<SourcePortPool, DpdkError>
SourcePortPool::create(const Port& port, uint16_t queue, net::Ipv4Address local_ip,
                       net::Ipv4Address remote_ip, uint16_t remote_port, EphemeralPorts range) {
    if (queue >= port.queue_count() || !range.first || range.first > range.last || !remote_port) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    try {
        const size_t total = static_cast<size_t>(range.last) - range.first + 1;
        std::vector<uint16_t> ports;
        ports.reserve(std::max<size_t>(1, total / port.queue_count()));
        const auto mode = port.rss_mode();
        for (uint32_t p = range.first; p <= range.last; ++p) {
            const auto candidate = static_cast<uint16_t>(p);
            if (port.queue_count() == 1) {
                ports.push_back(candidate);
                continue;
            }
            const auto target = rss_queue(galay::tcp::TcpFlow{local_ip, remote_ip, candidate, remote_port},
                                          port.rss_key(), port.rss_reta(), mode);
            if (!target) {
                return std::unexpected(target.error());
            }
            if (*target == queue) {
                ports.push_back(candidate);
            }
        }
        if (ports.empty()) {
            return std::unexpected(DpdkError{DpdkErrorCode::kSourcePortUnavailable, EADDRNOTAVAIL});
        }
        return SourcePortPool{port.id(), queue, local_ip, remote_ip, remote_port, std::move(ports)};
    } catch (...) {
        return std::unexpected(DpdkError{DpdkErrorCode::kResourceAllocFailed, ENOMEM});
    }
}

std::expected<uint16_t, DpdkError> SourcePortPool::acquire(const galay::tcp::TcpStack& stack) noexcept {
    if (stack.config().address != m_local_ip) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const size_t n = m_ports.size();
    std::optional<uint16_t> reusable_tw;
    for (size_t probed = 0; probed < n; ++probed) {
        const uint16_t candidate = m_ports[m_cursor];
        m_cursor = (m_cursor + 1 == n) ? 0 : m_cursor + 1;
        if (stack.port_available(m_remote_ip, m_remote_port, candidate)) {
            return candidate;
        }
        if (!reusable_tw && stack.port_reusable_time_wait(m_remote_ip, m_remote_port, candidate)) {
            reusable_tw = candidate;
        }
    }
    if (reusable_tw) {
        return *reusable_tw;
    }
    return std::unexpected(DpdkError{DpdkErrorCode::kSourcePortUnavailable, EADDRNOTAVAIL});
}

} // namespace galay::dpdk::tcp
