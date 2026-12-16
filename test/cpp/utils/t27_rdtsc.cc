#ifdef NDEBUG
#undef NDEBUG
#endif

#include <galay/cpp/galay-utils/system/rdtsc.hpp>
#include <galay/cpp/galay-utils/system/cpu.hpp>

#include <cassert>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <system_error>
#include <thread>
#include <type_traits>

#if defined(__linux__) && defined(__x86_64__)
#include <sys/prctl.h>
#include <time.h>
#endif

namespace {

void test_conversion(const galay::utils::Rdtsc& counter) {
    const auto zero = counter.to_nanoseconds(0);
    assert(zero && zero->count() == 0);

    const auto one_second = counter.to_nanoseconds(counter.frequency_hz());
    assert(one_second);
    assert(one_second->count() >= 1'000'000'000 -
           static_cast<std::int64_t>((counter.frequency_hz() >> 32U) + 1));
    assert(one_second->count() <= 1'000'000'000);

    const auto sixty_seconds = counter.to_nanoseconds(counter.frequency_hz() * 60);
    assert(sixty_seconds);
    assert(sixty_seconds->count() >= 60'000'000'000 -
           static_cast<std::int64_t>(((counter.frequency_hz() * 60) >> 32U) + 1));
    assert(sixty_seconds->count() <= 60'000'000'000);

#if defined(__SIZEOF_INT128__)
    using Wide = unsigned __int128;
    const std::uint64_t ticks[] = {1, 31, 123456, counter.frequency_hz() * 100,
                                   std::numeric_limits<std::uint64_t>::max()};
    for (const auto value : ticks) {
        const auto actual = counter.to_nanoseconds(value);
        const Wide exact = static_cast<Wide>(value) * 1'000'000'000 / counter.frequency_hz();
        const Wide error_bound = (static_cast<Wide>(value) >> 32U) + 1;
        if (exact <= static_cast<Wide>(std::numeric_limits<std::int64_t>::max())) {
            assert(actual);
            assert(static_cast<Wide>(actual->count()) <= exact);
            assert(exact - static_cast<Wide>(actual->count()) <= error_bound);
        } else if (exact - error_bound > static_cast<Wide>(std::numeric_limits<std::int64_t>::max())) {
            assert(!actual && actual.error() == std::errc::value_too_large);
        }
    }
#endif

    if (counter.frequency_hz() <= 1'000'000'000) {
        const auto overflow = counter.to_nanoseconds(std::numeric_limits<std::uint64_t>::max());
        assert(!overflow);
        assert(overflow.error() == std::errc::value_too_large);
    }
}

void test_access_error() {
#if defined(__linux__) && defined(__x86_64__)
    const int disabled = prctl(PR_SET_TSC, PR_TSC_SIGSEGV);
    assert(disabled == 0);
    const auto denied = galay::utils::Rdtsc::create();
    // 在断言或可能读取 TSC 的库代码执行前恢复权限，避免触发访问陷阱。
    const int restored = prctl(PR_SET_TSC, PR_TSC_ENABLE);
    assert(restored == 0);
    assert(!denied && denied.error() == std::errc::operation_not_permitted);
#endif
}

std::chrono::nanoseconds reference_time() {
#if defined(__linux__) && defined(__x86_64__)
    // The TSC is calibrated against raw time. CLOCK_MONOTONIC can be slewed
    // independently, especially while the guest catches up after VM resume.
    timespec now{};
    const int rc = ::clock_gettime(CLOCK_MONOTONIC_RAW, &now);
    assert(rc == 0);
    return std::chrono::seconds{now.tv_sec} + std::chrono::nanoseconds{now.tv_nsec};
#else
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
#endif
}

void test_reads(const galay::utils::Rdtsc& counter) {
    auto previous = counter.read_end();
    for (std::size_t index = 0; index < 100'000; ++index) {
        const auto current = counter.read_start();
        assert(current >= previous);
        previous = current;
    }
    const auto relaxed = counter.read_relaxed();
    assert(relaxed >= previous);

    // Bound the time spent between the two clock reads at either endpoint.
    // Pick the tightest bracket before comparing the elapsed times, so a
    // preemption between reads cannot look like a change in counter frequency.
    struct Stamp {
        std::chrono::nanoseconds reference{};
        std::chrono::nanoseconds width = std::chrono::nanoseconds::max();
        std::uint64_t ticks{};
    };
    const auto stamp = [](auto read) {
        Stamp best{};
        for (int i = 0; i < 5; ++i) {
            const auto before = reference_time();
            const auto ticks = read();
            const auto width = reference_time() - before;
            assert(width >= std::chrono::nanoseconds::zero());
            if (width < best.width) {
                best = {before + width / 2, width, ticks};
            }
        }
        return best;
    };
    const auto start = stamp([&] { return counter.read_start(); });
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    const auto end = stamp([&] { return counter.read_end(); });
    assert(end.ticks > start.ticks);
    const auto elapsed = counter.to_nanoseconds(end.ticks - start.ticks);
    assert(elapsed);
    const auto reference = end.reference - start.reference;
    assert(reference > std::chrono::nanoseconds::zero());
    const auto difference = reference > *elapsed ? reference - *elapsed : *elapsed - reference;
    const auto tolerance = reference / 200 + std::chrono::microseconds{50};
    if (difference >= tolerance) {
        std::cerr << "RDTSC interval " << *elapsed << ", reference " << reference
                  << ", clock read widths " << start.width << " and " << end.width
                  << ", frequency_hz=" << counter.frequency_hz() << '\n';
    }
    assert(difference < tolerance);
}

} // namespace

int main() {
    static_assert(!std::is_default_constructible_v<galay::utils::Rdtsc>);
#if defined(__linux__)
    const auto inherited = galay::utils::CPU::cpu_affinity();
    assert(inherited && !inherited->empty());
    const unsigned cpu = inherited->front();
    const auto pinned = galay::utils::CPU::bind_current_thread(std::span{&cpu, 1});
    assert(pinned && pinned->size() == 1 && pinned->front() == cpu);
#endif
    const auto counter = galay::utils::Rdtsc::create();
    if (!galay::utils::Rdtsc::is_supported) {
        assert(!counter && counter.error() == std::errc::operation_not_supported);
        return 0;
    }
    if (!counter) {
        std::cerr << "RDTSC initialization failed: " << counter.error().message() << '\n';
        return 1;
    }
    assert(counter->frequency_hz() > 0);
    test_conversion(*counter);
    test_reads(*counter);
    test_access_error();
    std::cout << "RDTSC tests passed, frequency_hz=" << counter->frequency_hz() << '\n';
    return 0;
}
