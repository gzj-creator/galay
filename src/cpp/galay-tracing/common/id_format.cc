/**
 * @file id_format.cc
 * @brief 追踪标识符的十六进制解析、格式化与随机生成实现
 * @author galay-tracing
 * @version 1.0.0
 *
 * @details 实现十六进制字符串与字节数组的双向转换，以及基于系统 CSPRNG
 * 的 TraceId / SpanId 随机生成。
 */

#include "id_format.h"

#include "span_id.h"
#include "trace_id.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>

#include <openssl/rand.h>

#if defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
#include <unistd.h>
#endif

namespace galay::tracing::detail {

namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

std::uint64_t fallback_word() noexcept {
    static std::atomic<std::uint64_t> counter{0};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto value = static_cast<std::uint64_t>(now) ^
                 (counter.fetch_add(1, std::memory_order_relaxed) + 0x9e3779b97f4a7c15ULL);
    value ^= value << 13U;
    value ^= value >> 7U;
    value ^= value << 17U;
    return value;
}

bool fill_with_csprng(std::byte* data, std::size_t size) noexcept {
    if (data == nullptr || size == 0) {
        return false;
    }
    return RAND_priv_bytes(reinterpret_cast<unsigned char*>(data), static_cast<int>(size)) == 1;
}

#if defined(__unix__) || defined(__APPLE__)
std::atomic<std::uint64_t> g_fork_generation{1};
std::atomic<bool> g_atfork_registered{false};

void on_fork_child() noexcept {
    g_fork_generation.fetch_add(1, std::memory_order_relaxed);
}

void ensure_atfork_registered() noexcept {
    static const bool registered = []() noexcept {
        const bool ok = (::pthread_atfork(nullptr, nullptr, &on_fork_child) == 0);
        g_atfork_registered.store(ok, std::memory_order_release);
        return ok;
    }();
    (void)registered;
}

[[nodiscard]] std::uint64_t current_fork_generation() noexcept {
    if (g_atfork_registered.load(std::memory_order_acquire)) [[likely]] {
        return g_fork_generation.load(std::memory_order_relaxed);
    }
    return static_cast<std::uint64_t>(::getpid());
}
#else
void ensure_atfork_registered() noexcept {}

[[nodiscard]] std::uint64_t current_fork_generation() noexcept {
    return 0;
}
#endif

struct ThreadLocalRng {
    std::array<std::uint64_t, 4> state{};
    std::uint64_t fork_generation{0};

    ThreadLocalRng() noexcept {
        ensure_atfork_registered();
        reseed(current_fork_generation());
    }

    void reseed(std::uint64_t generation) noexcept {
        fork_generation = generation;
        if (!fill_with_csprng(reinterpret_cast<std::byte*>(state.data()), sizeof(state))) {
            for (auto& word : state) {
                word = fallback_word();
            }
        }
        // Guarantee non-zero state for xoshiro256**.
        if ((state[0] | state[1] | state[2] | state[3]) == 0) {
            state[0] = fallback_word() | 1ULL;
        }
    }

    static std::uint64_t rotl(std::uint64_t x, int k) noexcept {
        return (x << k) | (x >> (64 - k));
    }

    std::uint64_t next() noexcept {
        const std::uint64_t generation = current_fork_generation();
        if (generation != fork_generation) [[unlikely]] {
            reseed(generation);
        }
        const std::uint64_t result = rotl(state[1] * 5ULL, 7) * 9ULL;
        const std::uint64_t t = state[1] << 17U;
        state[2] ^= state[0];
        state[3] ^= state[1];
        state[1] ^= state[2];
        state[0] ^= state[3];
        state[2] ^= t;
        state[3] = rotl(state[3], 45);
        return result;
    }
};

template <std::size_t N>
void fill_random_bytes(std::array<std::byte, N>& bytes) noexcept {
    thread_local ThreadLocalRng rng;
    std::size_t offset = 0;
    while (offset < N) {
        const std::uint64_t word = rng.next();
        const std::size_t copy_len = (N - offset) < sizeof(word) ? (N - offset) : sizeof(word);
        std::memcpy(bytes.data() + offset, &word, copy_len);
        offset += copy_len;
    }
}

} // namespace

bool parse_hex(std::string_view hex, std::byte* out, std::size_t len) noexcept {
    if (out == nullptr || hex.size() != len * 2) {
        return false;
    }

    for (std::size_t i = 0; i < len; ++i) {
        const int high = hex_value(hex[i * 2]);
        const int low = hex_value(hex[i * 2 + 1]);
        if (high < 0 || low < 0) {
            return false;
        }
        out[i] = static_cast<std::byte>((high << 4) | low);
    }
    return true;
}

bool format_hex(const std::byte* bytes, std::size_t byteLen, char* out, std::size_t outLen) noexcept {
    if (bytes == nullptr || out == nullptr || outLen < byteLen * 2) {
        return false;
    }

    for (std::size_t i = 0; i < byteLen; ++i) {
        const auto value = static_cast<unsigned char>(bytes[i]);
        out[i * 2] = kHexDigits[value >> 4];
        out[i * 2 + 1] = kHexDigits[value & 0x0fU];
    }
    return true;
}

TraceId make_random_trace_id() noexcept {
    TraceId::Bytes bytes{};
    do {
        fill_random_bytes(bytes);
    } while (!has_non_zero_byte(bytes.data(), bytes.size()));
    return TraceId(bytes);
}

SpanId make_random_span_id() noexcept {
    SpanId::Bytes bytes{};
    do {
        fill_random_bytes(bytes);
    } while (!has_non_zero_byte(bytes.data(), bytes.size()));
    return SpanId(bytes);
}

} // namespace galay::tracing::detail

namespace galay::tracing {

TraceId TraceId::random() noexcept {
    return detail::make_random_trace_id();
}

SpanId SpanId::random() noexcept {
    return detail::make_random_span_id();
}

} // namespace galay::tracing
