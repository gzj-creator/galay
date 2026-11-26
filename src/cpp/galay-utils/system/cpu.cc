#include "cpu.hpp"

#include <array>
#include <atomic>
#include <cstdint>

namespace galay::utils {
namespace {

constexpr std::size_t kClaimBitmapWords = CPU::kMaxClaimableCpus / 64U;
std::array<std::atomic<std::uint64_t>, kClaimBitmapWords> g_claimed_cpus{};

} // namespace

bool CPU::try_claim(unsigned cpu) noexcept
{
    if (cpu >= kMaxClaimableCpus) {
        return false;
    }
    const std::size_t word = cpu / 64U;
    const std::uint64_t bit = std::uint64_t{1} << (cpu % 64U);
    return (g_claimed_cpus[word].fetch_or(bit, std::memory_order_acq_rel) & bit) == 0;
}

void CPU::release_claim(unsigned cpu) noexcept
{
    if (cpu >= kMaxClaimableCpus) {
        return;
    }
    const std::size_t word = cpu / 64U;
    const std::uint64_t bit = std::uint64_t{1} << (cpu % 64U);
    g_claimed_cpus[word].fetch_and(~bit, std::memory_order_release);
}

bool CPU::is_claimed(unsigned cpu) noexcept
{
    if (cpu >= kMaxClaimableCpus) {
        return false;
    }
    const std::size_t word = cpu / 64U;
    const std::uint64_t bit = std::uint64_t{1} << (cpu % 64U);
    return (g_claimed_cpus[word].load(std::memory_order_acquire) & bit) != 0;
}

} // namespace galay::utils
