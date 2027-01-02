#ifndef GALAY_RPC_SPIN_GUARD_H
#define GALAY_RPC_SPIN_GUARD_H

#include <atomic>

namespace galay::rpc::detail
{

inline void spin_pause() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}

class SpinGuard {
public:
    explicit SpinGuard(std::atomic_flag& flag) noexcept
        : m_flag(flag) {
        while (m_flag.test_and_set(std::memory_order_acquire)) {
            spin_pause();
        }
    }

    ~SpinGuard() {
        m_flag.clear(std::memory_order_release);
    }

    SpinGuard(const SpinGuard&) = delete;
    SpinGuard& operator=(const SpinGuard&) = delete;

private:
    std::atomic_flag& m_flag;
};

} // namespace galay::rpc::detail

#endif // GALAY_RPC_SPIN_GUARD_H
