#include "check.h"
#include <galay/cpp/galay-dpdk/common/binary.h>
#include <galay/cpp/galay-dpdk/common/checksum.h>

namespace dpdk = galay::dpdk;

int main() {
    const std::array<uint8_t, 8> rfc_sample{0x00, 0x01, 0xf2, 0x03, 0xf4, 0xf5, 0xf6, 0xf7};
    CHECK(dpdk::internet_checksum(std::as_bytes(std::span{rfc_sample})) == 0x220d);
    CHECK(dpdk::internet_checksum(std::as_bytes(std::span{rfc_sample}).first(7)) == 0x2304);
    const std::array<std::byte, 4> zero{};
    CHECK(dpdk::internet_checksum(zero) == 0xffff);
    const std::array<uint8_t, 3> ones{0xff, 0xff, 0xff};
    CHECK(dpdk::internet_checksum(std::as_bytes(std::span{ones})) == 0x00ff);
    const std::array<uint8_t, 4> source{192, 0, 2, 1};
    const std::array<uint8_t, 4> destination{198, 51, 100, 2};
    const auto sum = dpdk::pseudo_header_sum(std::as_bytes(std::span{source}),
                                            std::as_bytes(std::span{destination}), 17, 11);
    CHECK(dpdk::internet_checksum_finish(sum) == 0x13ac);
    auto header = rfc_sample;
    auto bytes = std::as_writable_bytes(std::span{header});
    const auto updated = dpdk::internet_checksum_replace(0x220d, 0xf203, 0x0063);
    dpdk::write_be16(bytes, 2, 0x0063);
    CHECK(updated == dpdk::internet_checksum(bytes));
    return 0;
}
