#include "crc32c.h"

#include <array>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>
#include <nmmintrin.h>
#elif defined(__aarch64__) && defined(__linux__)
#include <arm_acle.h>
#include <sys/auxv.h>
#ifndef HWCAP_CRC32
#define HWCAP_CRC32 (1UL << 7)
#endif
#endif

namespace galay::mongo::protocol::detail
{

namespace
{

constexpr uint32_t kInitialCrc32c = 0xFFFFFFFFu;
constexpr uint32_t kCastagnoliReflectedPolynomial = 0x82F63B78u;

constexpr std::array<std::array<uint32_t, 256>, 8> make_crc32c_slicing_tables()
{
    std::array<std::array<uint32_t, 256>, 8> tables{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = 0u - (crc & 1u);
            crc = (crc >> 1) ^ (kCastagnoliReflectedPolynomial & mask);
        }
        tables[0][i] = crc;
    }
    for (size_t slice = 1; slice < 8; ++slice) {
        for (size_t i = 0; i < 256; ++i) {
            const uint32_t prev = tables[slice - 1][i];
            tables[slice][i] = (prev >> 8) ^ tables[0][prev & 0xFFu];
        }
    }
    return tables;
}

constexpr auto kCrc32cSlicingTables = make_crc32c_slicing_tables();

uint32_t read_u32_le(const unsigned char* p) noexcept
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

#if defined(__x86_64__) || defined(_M_X64)
bool detect_sse42() noexcept
{
    unsigned int eax = 0;
    unsigned int ebx = 0;
    unsigned int ecx = 0;
    unsigned int edx = 0;
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) == 0) {
        return false;
    }
    return (ecx & (1u << 20)) != 0;
}

__attribute__((target("sse4.2")))
uint32_t crc32c_sse42(const char* data, size_t len) noexcept
{
    uint64_t crc = kInitialCrc32c;
    const auto* bytes = reinterpret_cast<const unsigned char*>(data);
    while (len >= 8) {
        uint64_t word = 0;
        std::memcpy(&word, bytes, sizeof(word));
        crc = _mm_crc32_u64(crc, word);
        bytes += 8;
        len -= 8;
    }
    uint32_t crc32 = static_cast<uint32_t>(crc);
    while (len > 0) {
        crc32 = _mm_crc32_u8(crc32, *bytes);
        ++bytes;
        --len;
    }
    return ~crc32;
}
#elif defined(__aarch64__) && defined(__linux__)
bool detect_arm_crc32() noexcept
{
    return (::getauxval(AT_HWCAP) & HWCAP_CRC32) != 0;
}

__attribute__((target("+crc")))
uint32_t crc32c_arm64(const char* data, size_t len) noexcept
{
    uint32_t crc = kInitialCrc32c;
    const auto* bytes = reinterpret_cast<const unsigned char*>(data);
    while (len >= 8) {
        uint64_t word = 0;
        std::memcpy(&word, bytes, sizeof(word));
        crc = __crc32cd(crc, word);
        bytes += 8;
        len -= 8;
    }
    while (len > 0) {
        crc = __crc32cb(crc, *bytes);
        ++bytes;
        --len;
    }
    return ~crc;
}
#endif

using Crc32cFn = uint32_t (*)(const char*, size_t) noexcept;

Crc32cFn select_crc32c_impl() noexcept
{
#if defined(__x86_64__) || defined(_M_X64)
    if (detect_sse42()) {
        return &crc32c_sse42;
    }
#elif defined(__aarch64__) && defined(__linux__)
    if (detect_arm_crc32()) {
        return &crc32c_arm64;
    }
#endif
    return &crc32c_software;
}

} // namespace

uint32_t crc32c_software(const char* data, size_t len) noexcept
{
    if (data == nullptr || len == 0) {
        return 0u;
    }
    uint32_t crc = kInitialCrc32c;
    const auto* bytes = reinterpret_cast<const unsigned char*>(data);

    while (len >= 8) {
        const uint32_t lo = read_u32_le(bytes) ^ crc;
        const uint32_t hi = read_u32_le(bytes + 4);
        crc = kCrc32cSlicingTables[7][lo & 0xFFu] ^
              kCrc32cSlicingTables[6][(lo >> 8) & 0xFFu] ^
              kCrc32cSlicingTables[5][(lo >> 16) & 0xFFu] ^
              kCrc32cSlicingTables[4][(lo >> 24) & 0xFFu] ^
              kCrc32cSlicingTables[3][hi & 0xFFu] ^
              kCrc32cSlicingTables[2][(hi >> 8) & 0xFFu] ^
              kCrc32cSlicingTables[1][(hi >> 16) & 0xFFu] ^
              kCrc32cSlicingTables[0][(hi >> 24) & 0xFFu];
        bytes += 8;
        len -= 8;
    }
    while (len > 0) {
        crc = (crc >> 8) ^ kCrc32cSlicingTables[0][(crc ^ *bytes) & 0xFFu];
        ++bytes;
        --len;
    }
    return ~crc;
}

uint32_t crc32c(const char* data, size_t len) noexcept
{
    if (data == nullptr || len == 0) {
        return 0u;
    }
    static const Crc32cFn impl = select_crc32c_impl();
    return impl(data, len);
}

} // namespace galay::mongo::protocol::detail
