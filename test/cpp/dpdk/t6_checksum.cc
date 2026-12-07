#include "check.h"
#include <galay/cpp/galay-net/common/binary.h>
#include <galay/cpp/galay-net/common/checksum.h>

#include <array>
#include <vector>

namespace net = galay::net;

namespace {

uint16_t reference_checksum(std::span<const std::byte> bytes) noexcept {
    uint64_t sum = 0;
    size_t i = 0;
    while (i + 1 < bytes.size()) {
        sum += net::read_be16(bytes, i);
        i += 2;
    }
    if (i < bytes.size()) {
        sum += static_cast<uint64_t>(net::read_u8(bytes, i)) << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffffULL) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum);
}

} // namespace

int main() {
    const std::array<uint8_t, 8> rfc_sample{0x00, 0x01, 0xf2, 0x03, 0xf4, 0xf5, 0xf6, 0xf7};
    CHECK(net::internet_checksum(std::as_bytes(std::span{rfc_sample})) == 0x220d);
    CHECK(net::internet_checksum(std::as_bytes(std::span{rfc_sample}).first(7)) == 0x2304);
    const std::array<std::byte, 4> zero{};
    CHECK(net::internet_checksum(zero) == 0xffff);
    const std::array<uint8_t, 3> ones{0xff, 0xff, 0xff};
    CHECK(net::internet_checksum(std::as_bytes(std::span{ones})) == 0x00ff);
    const std::array<uint8_t, 4> source{192, 0, 2, 1};
    const std::array<uint8_t, 4> destination{198, 51, 100, 2};
    const auto sum = net::pseudo_header_sum(std::as_bytes(std::span{source}),
                                            std::as_bytes(std::span{destination}), 17, 11);
    CHECK(net::internet_checksum_finish(sum) == 0x13ac);
    auto header = rfc_sample;
    auto bytes = std::as_writable_bytes(std::span{header});
    const auto updated = net::internet_checksum_replace(0x220d, 0xf203, 0x0063);
    net::write_be16(bytes, 2, 0x0063);
    CHECK(updated == net::internet_checksum(bytes));

    // Verify AVX2 + carry-free 64-bit scalar paths across unaligned offsets, odd/even lengths, and all-0xff carries.
    std::vector<std::byte> pattern(600);
    for (size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<std::byte>((i * 131u + 17u) & 0xffu);
    }
    for (size_t align_off = 0; align_off < 8; ++align_off) {
        for (size_t len = 0; len <= 520; ++len) {
            const auto slice = std::span<const std::byte>{pattern}.subspan(align_off, len);
            CHECK(net::internet_checksum(slice) == reference_checksum(slice));
        }
    }
    std::vector<std::byte> all_ones(515, std::byte{0xff});
    for (size_t len : {size_t{63}, size_t{64}, size_t{65}, size_t{127}, size_t{128}, size_t{257}, size_t{515}}) {
        const auto slice = std::span<const std::byte>{all_ones}.first(len);
        CHECK(net::internet_checksum(slice) == reference_checksum(slice));
    }
    return 0;
}
