/** @file rss.cc
 *  @brief 以设备 RSS 参数预测队列，并选择符合本队列分流的源端口。
 */
#include "rss.h"
#include "../common/binary.h"

#include <bit>
#include <cerrno>
#include <rte_thash.h>

namespace galay::dpdk::tcp {

std::expected<uint16_t, DpdkError> rss_queue(const TcpFlow& flow, std::span<const uint8_t> key,
                                            std::span<const uint16_t> reta) noexcept {
    if (key.size() < 16 || !std::has_single_bit(reta.size())) {
        return std::unexpected(DpdkError{DpdkErrorCode::kRssConfigFailed, EINVAL});
    }
    std::array<uint32_t, 4> aligned_key;
    auto key_bytes = std::as_writable_bytes(std::span{aligned_key});
    for (size_t index = 0; index < key_bytes.size(); ++index) {
        key_bytes[index] = static_cast<std::byte>(key[index]);
    }
    std::array tuple{read_be32(std::as_bytes(std::span{flow.local_address}), 0),
                     read_be32(std::as_bytes(std::span{flow.remote_address}), 0),
                     (static_cast<uint32_t>(flow.local_port) << 16) | flow.remote_port};
    const auto hash = rte_softrss(tuple.data(), tuple.size(), reinterpret_cast<const uint8_t*>(aligned_key.data()));
    return reta[hash & (reta.size() - 1)];
}

std::expected<uint16_t, DpdkError> select_source_port(const TcpStack& stack, const Port& port,
    uint16_t queue, Ipv4Address remote, uint16_t remote_port, uint32_t entropy, EphemeralPorts range) noexcept {
    if (queue >= port.queue_count() || !range.first || range.first > range.last || !remote_port) {
        return std::unexpected(DpdkError{DpdkErrorCode::kParamInvalid, EINVAL});
    }
    const auto count = static_cast<uint32_t>(range.last) - range.first + 1;
    const auto start = entropy % count;
    for (uint32_t offset = 0; offset < count; ++offset) {
        const auto candidate = static_cast<uint16_t>(range.first + (start + offset) % count);
        if (!stack.port_available(remote, remote_port, candidate)) {
            continue;
        }
        if (port.queue_count() == 1) {
            return candidate;
        }
        const auto target = rss_queue(TcpFlow{stack.config().address, remote, candidate, remote_port},
                                      port.rss_key(), port.rss_reta());
        if (!target) {
            return std::unexpected(target.error());
        }
        if (*target == queue) {
            return candidate;
        }
    }
    return std::unexpected(DpdkError{DpdkErrorCode::kSourcePortUnavailable, EADDRNOTAVAIL});
}

} // namespace galay::dpdk::tcp
