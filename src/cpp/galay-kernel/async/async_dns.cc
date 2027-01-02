/**
 * @file async_dns.cc
 * @brief 零分配快路径 + 无锁 TTL 缓存 + BlockingExecutor 异步 DNS 解析实现
 * @author galay-kernel
 * @version 1.0.0
 */

#include "async_dns.h"
#include "../core/blocking_executor.h"
#include "../core/runtime.h"
#include "../../galay-utils/common/cache_line.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>

#if defined(_WIN32)
#include <WS2tcpip.h>
#else
#include <netdb.h>
#endif

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace galay::kernel
{

namespace
{

constexpr size_t kDnsCacheSlotCount = 256;
constexpr size_t kDnsCacheMaxHostLen = 253;
constexpr int64_t kDnsPositiveTtlNs = 60'000'000'000LL;  // 60s

inline void cpu_pause() noexcept
{
    ::galay::utils::cpu_pause();
}

inline int64_t steady_now_ns() noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

inline char ascii_tolower(char ch) noexcept
{
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch - 'A' + 'a');
    }
    return ch;
}

inline bool ascii_iequals_localhost(std::string_view sv) noexcept
{
    constexpr std::string_view kLocalhost = "localhost";
    if (sv.ends_with('.')) {
        sv.remove_suffix(1);
    }
    if (sv.size() != kLocalhost.size()) {
        return false;
    }
    for (size_t i = 0; i < kLocalhost.size(); ++i) {
        if (ascii_tolower(sv[i]) != kLocalhost[i]) {
            return false;
        }
    }
    return true;
}

struct alignas(uint64_t) DnsPayloadSnapshot
{
    uint8_t hint = 0;
    uint8_t host_len = 0;
    uint16_t reserved = 0;
    Host host{};
    char host_key[256]{};
};

static_assert(sizeof(DnsPayloadSnapshot) % sizeof(uint64_t) == 0,
              "DnsPayloadSnapshot must pack cleanly into 64-bit atomic words");
constexpr size_t kPayloadWordCount = sizeof(DnsPayloadSnapshot) / sizeof(uint64_t);

struct alignas(::galay::utils::kCacheLineSize) DnsCacheSlot
{
    std::atomic<uint64_t> seq{0};
    std::atomic<uint64_t> key_hash{0};
    std::atomic<int64_t> expire_ns{0};
    std::array<std::atomic<uint64_t>, kPayloadWordCount> words{};
};

std::array<DnsCacheSlot, kDnsCacheSlotCount>& dns_cache_table() noexcept
{
    static std::array<DnsCacheSlot, kDnsCacheSlotCount> s_table{};
    return s_table;
}

uint64_t hash_dns_key(std::string_view lower_host, IPType hint) noexcept
{
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : lower_host) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    h ^= static_cast<uint64_t>(static_cast<uint8_t>(hint)) + 0x9e3779b97f4a7c15ULL;
    h *= 1099511628211ULL;
    return h == 0 ? 1ULL : h;
}

void stamp_host_port(Host& host, uint16_t port) noexcept
{
    if (host.is_ipv4()) {
        host.m_addr.v4.sin_port = htons(port);
    } else if (host.is_ipv6()) {
        host.m_addr.v6.sin6_port = htons(port);
    }
}

bool probe_dns_slot(const DnsCacheSlot& slot,
                    uint64_t expected_hash,
                    std::string_view lower_host,
                    IPType hint,
                    int64_t now_ns,
                    uint16_t port,
                    Host& out) noexcept
{
    const uint64_t seq1 = slot.seq.load(std::memory_order_acquire);
    if (seq1 == 0 || (seq1 & 1ULL) != 0) {
        return false;
    }

    const uint64_t key_hash = slot.key_hash.load(std::memory_order_relaxed);
    if (key_hash != expected_hash) {
        return false;
    }
    const int64_t expire_ns = slot.expire_ns.load(std::memory_order_relaxed);
    if (expire_ns <= now_ns) {
        return false;
    }
    alignas(uint64_t) DnsPayloadSnapshot snap{};
    uint64_t raw_words[kPayloadWordCount];
    for (size_t i = 0; i < kPayloadWordCount; ++i) {
        raw_words[i] = slot.words[i].load(std::memory_order_relaxed);
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t seq2 = slot.seq.load(std::memory_order_relaxed);
    if (seq1 != seq2) {
        return false;
    }

    std::memcpy(&snap, raw_words, sizeof(snap));
    if (snap.hint != static_cast<uint8_t>(hint) ||
        snap.host_len != lower_host.size() ||
        std::memcmp(snap.host_key, lower_host.data(), lower_host.size()) != 0 ||
        !snap.host.valid()) {
        return false;
    }

    out = snap.host;
    stamp_host_port(out, port);
    return true;
}

bool lookup_dns_cache(std::string_view lower_host,
                      IPType hint,
                      uint16_t port,
                      Host& out) noexcept
{
    const uint64_t h = hash_dns_key(lower_host, hint);
    const int64_t now_ns = steady_now_ns();
    auto& table = dns_cache_table();
    const size_t idx0 = static_cast<size_t>(h) & (kDnsCacheSlotCount - 1);
    const size_t idx1 = (idx0 + 1) & (kDnsCacheSlotCount - 1);

    if (probe_dns_slot(table[idx0], h, lower_host, hint, now_ns, port, out)) {
        return true;
    }
    return probe_dns_slot(table[idx1], h, lower_host, hint, now_ns, port, out);
}

void store_dns_cache(std::string_view lower_host,
                     IPType hint,
                     const Host& resolved) noexcept
{
    if (lower_host.empty() || lower_host.size() > kDnsCacheMaxHostLen || !resolved.valid()) {
        return;
    }

    const uint64_t h = hash_dns_key(lower_host, hint);
    const int64_t now_ns = steady_now_ns();
    const int64_t expire_ns = now_ns + kDnsPositiveTtlNs;
    auto& table = dns_cache_table();
    const size_t idx0 = static_cast<size_t>(h) & (kDnsCacheSlotCount - 1);
    const size_t idx1 = (idx0 + 1) & (kDnsCacheSlotCount - 1);

    size_t target = idx0;
    if (table[idx0].key_hash.load(std::memory_order_relaxed) != h &&
        table[idx0].expire_ns.load(std::memory_order_relaxed) > now_ns) {
        if (table[idx1].key_hash.load(std::memory_order_relaxed) == h ||
            table[idx1].expire_ns.load(std::memory_order_relaxed) <= now_ns) {
            target = idx1;
        }
    }

    DnsCacheSlot& slot = table[target];
    uint64_t expected_seq = slot.seq.load(std::memory_order_relaxed);
    if ((expected_seq & 1ULL) != 0) {
        return;
    }
    if (!slot.seq.compare_exchange_strong(
            expected_seq,
            expected_seq + 1,
            std::memory_order_acq_rel,
            std::memory_order_relaxed)) {
        return;
    }
    std::atomic_thread_fence(std::memory_order_release);

    alignas(uint64_t) DnsPayloadSnapshot snap{};
    snap.hint = static_cast<uint8_t>(hint);
    snap.host_len = static_cast<uint8_t>(lower_host.size());
    snap.host = resolved;
    stamp_host_port(snap.host, 0);
    std::memcpy(snap.host_key, lower_host.data(), lower_host.size());

    uint64_t raw_words[kPayloadWordCount];
    std::memcpy(raw_words, &snap, sizeof(snap));
    for (size_t i = 0; i < kPayloadWordCount; ++i) {
        slot.words[i].store(raw_words[i], std::memory_order_relaxed);
    }
    slot.expire_ns.store(expire_ns, std::memory_order_relaxed);
    slot.key_hash.store(h, std::memory_order_relaxed);
    slot.seq.store(expected_seq + 2, std::memory_order_release);
}

struct StrippedHost
{
    std::string_view host;
    bool had_brackets = false;
    bool valid = false;
};

StrippedHost strip_and_validate_host(std::string_view raw, IPType hint) noexcept
{
    if (raw.empty()) {
        return {};
    }
    bool had_brackets = false;
    if (raw.front() == '[' || raw.back() == ']') {
        if (raw.size() < 3 || raw.front() != '[' || raw.back() != ']') {
            return {};
        }
        if (hint == IPType::IPV4) {
            return {};
        }
        raw.remove_prefix(1);
        raw.remove_suffix(1);
        had_brackets = true;
    }
    if (raw.empty() || raw.size() > kDnsCacheMaxHostLen) {
        return {};
    }
    for (char ch : raw) {
        if (ch == '\0' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            return {};
        }
    }
    if (hint != IPType::IPV4 && hint != IPType::IPV6 && hint != IPType::AUTO) {
        return {};
    }
    return StrippedHost{raw, had_brackets, true};
}

bool try_parse_literal_or_localhost(const StrippedHost& parsed,
                                    uint16_t port,
                                    IPType hint,
                                    std::expected<Host, IOError>& out) noexcept
{
    if (!parsed.had_brackets && ascii_iequals_localhost(parsed.host)) {
        if (hint == IPType::IPV6) {
            sockaddr_in6 addr6{};
            addr6.sin6_family = AF_INET6;
            addr6.sin6_port = htons(port);
            addr6.sin6_addr = in6addr_loopback;
            out = Host(addr6);
            return true;
        }
        sockaddr_in addr4{};
        addr4.sin_family = AF_INET;
        addr4.sin_port = htons(port);
        addr4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        out = Host(addr4);
        return true;
    }

    if (parsed.host.size() < INET6_ADDRSTRLEN) {
        char ip_buf[INET6_ADDRSTRLEN];
        std::memcpy(ip_buf, parsed.host.data(), parsed.host.size());
        ip_buf[parsed.host.size()] = '\0';

        if (!parsed.had_brackets) {
            sockaddr_in addr4{};
            if (::inet_pton(AF_INET, ip_buf, &addr4.sin_addr) == 1) {
                if (hint == IPType::IPV6) {
                    out = std::unexpected(IOError(kParamInvalid, EINVAL));
                    return true;
                }
                addr4.sin_family = AF_INET;
                addr4.sin_port = htons(port);
                out = Host(addr4);
                return true;
            }
        }

        if (hint != IPType::IPV4) {
            sockaddr_in6 addr6{};
            if (::inet_pton(AF_INET6, ip_buf, &addr6.sin6_addr) == 1) {
                addr6.sin6_family = AF_INET6;
                addr6.sin6_port = htons(port);
                out = Host(addr6);
                return true;
            }
        }
    }

    if (parsed.had_brackets) {
        // `[...]` 仅允许包裹合法 IPv6 字面量，非法时直接失败，不进入 DNS 查询。
        out = std::unexpected(IOError(kParamInvalid, EINVAL));
        return true;
    }

    return false;
}

BlockingExecutor* fallback_dns_executor() noexcept
{
    try {
        static BlockingExecutor s_executor(0, 2, std::chrono::milliseconds(5000));
        return &s_executor;
    } catch (...) {
        return nullptr;
    }
}

} // namespace

namespace detail
{

bool try_resolve_host_fast(std::string_view host,
                           uint16_t port,
                           IPType hint,
                           std::expected<Host, IOError>& out) noexcept
{
    const StrippedHost parsed = strip_and_validate_host(host, hint);
    if (!parsed.valid) {
        out = std::unexpected(IOError(kParamInvalid, EINVAL));
        return true;
    }

    if (try_parse_literal_or_localhost(parsed, port, hint, out)) {
        return true;
    }

    char lower_buf[kDnsCacheMaxHostLen + 1];
    for (size_t i = 0; i < parsed.host.size(); ++i) {
        lower_buf[i] = ascii_tolower(parsed.host[i]);
    }
    lower_buf[parsed.host.size()] = '\0';
    const std::string_view lower_view(lower_buf, parsed.host.size());

    Host cached{};
    if (lookup_dns_cache(lower_view, hint, port, cached)) {
        out = cached;
        return true;
    }

    return false;
}

bool submit_dns_resolve_task(std::string_view host,
                             uint16_t port,
                             IPType hint,
                             Runtime* task_runtime,
                             std::shared_ptr<DnsAsyncState> state) noexcept
{
    if (!state || host.size() > DnsResolveAwaitable::kMaxHostBytes) {
        return false;
    }

    struct DnsJob
    {
        std::shared_ptr<DnsAsyncState> state;
        uint16_t port = 0;
        IPType hint = IPType::AUTO;
        uint8_t host_len = 0;
        char host_buf[DnsResolveAwaitable::kMaxHostBytes + 1]{};

        void operator()() noexcept
        {
            if (state->state.load(std::memory_order_acquire) != DnsAsyncState::kPending) {
                return;
            }

            auto resolved = resolve_host_sync(
                std::string_view(host_buf, host_len), port, hint);

            uint8_t expected = DnsAsyncState::kPending;
            if (!state->state.compare_exchange_strong(
                    expected,
                    DnsAsyncState::kCompleting,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return;
            }

            state->result = std::move(resolved);
            auto timer = std::move(state->timeout_timer);
            Waker waker = std::move(state->waker);
            state->state.store(DnsAsyncState::kCompleted, std::memory_order_release);

            if (timer) {
                if (timer->try_complete_operation()) {
                    if (!timer->completion_waker().request_wake()) {
                        // 超时包装器仍在 arming 阶段，arm_waker() 将同步感知完成。
                    }
                }
                return;
            }
            waker.wake_up();
        }
    };

    DnsJob job{};
    job.state = std::move(state);
    job.port = port;
    job.hint = hint;
    job.host_len = static_cast<uint8_t>(host.size());
    if (!host.empty()) {
        std::memcpy(job.host_buf, host.data(), host.size());
    }

    Runtime* rt = current_runtime();
    if (rt == nullptr) {
        rt = task_runtime;
    }

    if (rt != nullptr) {
        try {
            auto submitted = rt->blocking_executor().submit(std::move(job));
            return submitted.has_value();
        } catch (...) {
            return false;
        }
    }

    BlockingExecutor* fallback = fallback_dns_executor();
    if (fallback == nullptr) {
        return false;
    }
    try {
        auto submitted = fallback->submit(std::move(job));
        return submitted.has_value();
    } catch (...) {
        return false;
    }
}

void cancel_dns_async_state(const std::shared_ptr<DnsAsyncState>& state) noexcept
{
    if (!state) {
        return;
    }

    uint8_t current = state->state.load(std::memory_order_acquire);
    for (;;) {
        if (current == DnsAsyncState::kPending) {
            if (state->state.compare_exchange_weak(
                    current,
                    DnsAsyncState::kCancelled,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                state->waker.reset();
                state->timeout_timer.reset();
                return;
            }
            continue;
        }
        if (current == DnsAsyncState::kCompleting) {
            cpu_pause();
            current = state->state.load(std::memory_order_acquire);
            continue;
        }
        return;
    }
}

void clear_dns_cache() noexcept
{
    auto& table = dns_cache_table();
    for (auto& slot : table) {
        uint64_t seq = slot.seq.load(std::memory_order_acquire);
        for (;;) {
            if ((seq & 1ULL) != 0) {
                cpu_pause();
                seq = slot.seq.load(std::memory_order_acquire);
                continue;
            }
            if (slot.seq.compare_exchange_weak(
                    seq,
                    seq + 1,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                break;
            }
        }
        std::atomic_thread_fence(std::memory_order_release);
        slot.expire_ns.store(0, std::memory_order_relaxed);
        slot.key_hash.store(0, std::memory_order_relaxed);
        slot.seq.store(seq + 2, std::memory_order_release);
    }
}

} // namespace detail

std::expected<Host, IOError> resolve_host_sync(
    std::string_view host,
    uint16_t port,
    IPType hint) noexcept
{
    std::expected<Host, IOError> fast_result{std::unexpected(IOError(kNotReady, 0))};
    if (detail::try_resolve_host_fast(host, port, hint, fast_result)) {
        return fast_result;
    }

    const StrippedHost parsed = strip_and_validate_host(host, hint);
    if (!parsed.valid) {
        return std::unexpected(IOError(kParamInvalid, EINVAL));
    }

    char lower_buf[kDnsCacheMaxHostLen + 1];
    for (size_t i = 0; i < parsed.host.size(); ++i) {
        lower_buf[i] = ascii_tolower(parsed.host[i]);
    }
    lower_buf[parsed.host.size()] = '\0';
    const std::string_view lower_view(lower_buf, parsed.host.size());

    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    if (hint == IPType::IPV4) {
        hints.ai_family = AF_INET;
    } else if (hint == IPType::IPV6) {
        hints.ai_family = AF_INET6;
    } else {
        hints.ai_family = AF_UNSPEC;
    }

    addrinfo* res = nullptr;
    const int rc = ::getaddrinfo(lower_buf, nullptr, &hints, &res);
    if (rc != 0 || res == nullptr) {
        if (res != nullptr) {
            ::freeaddrinfo(res);
        }
        uint32_t sys_err = EINVAL;
#if !defined(_WIN32)
        if (rc == EAI_SYSTEM && errno != 0) {
            sys_err = static_cast<uint32_t>(errno);
        }
#endif
        return std::unexpected(IOError(kConnectFailed, sys_err));
    }

    Host chosen{};
    chosen = Host::from_sock_addr(nullptr, 0);
    for (const addrinfo* p = res; p != nullptr; p = p->ai_next) {
        if (p->ai_addr == nullptr) {
            continue;
        }
        if (hint == IPType::IPV4 && p->ai_family != AF_INET) {
            continue;
        }
        if (hint == IPType::IPV6 && p->ai_family != AF_INET6) {
            continue;
        }
        if (p->ai_family != AF_INET && p->ai_family != AF_INET6) {
            continue;
        }
        Host candidate = Host::from_sock_addr(
            p->ai_addr, static_cast<socklen_t>(p->ai_addrlen));
        if (candidate.valid()) {
            stamp_host_port(candidate, port);
            chosen = candidate;
            break;
        }
    }
    ::freeaddrinfo(res);

    if (!chosen.valid()) {
        return std::unexpected(IOError(kConnectFailed, EADDRNOTAVAIL));
    }

    store_dns_cache(lower_view, hint, chosen);
    return chosen;
}

} // namespace galay::kernel
