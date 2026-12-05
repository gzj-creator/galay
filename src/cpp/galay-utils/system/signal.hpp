#ifndef GALAY_UTILS_SIGNAL_HANDLER_HPP
#define GALAY_UTILS_SIGNAL_HANDLER_HPP

#include "../common/defn.hpp"
#include <array>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <functional>
#include <new>
#include <utility>

/**
 * @file signal.hpp
 * @brief 异步信号安全的免锁信号处理工具
 * @author galay-utils
 * @version 1.1.0
 *
 * @details 提供跨平台的信号处理器注册、移除、忽略和阻塞功能。
 *          采用固定信号槽 + `is_always_lock_free` 原子指针与在途引用计数：
 *          信号上下文内零 `std::mutex`、零哈希表查找、零堆内存分配/释放，彻底消除异步信号死锁 UB。
 */

namespace galay::utils {

class SignalHandler {
public:
    using Handler = std::function<void(int)>;

    static constexpr int kMaxSignals = 128;

    static SignalHandler& instance() {
        static SignalHandler instance;
        return instance;
    }

    bool set_handler(int signal, Handler handler) {
        if (!is_valid_signal(signal)) {
            return false;
        }
        reclaim_retired();

        HandlerSlot* next_slot = nullptr;
        if (handler) {
            next_slot = new (std::nothrow) HandlerSlot{std::move(handler), nullptr};
            if (next_slot == nullptr) {
                return false;
            }
        }

#if defined(_WIN32)
        if (std::signal(signal, &SignalHandler::signal_callback) == SIG_ERR) {
            delete next_slot;
            return false;
        }
#else
        struct sigaction sa{};
        sa.sa_handler = &SignalHandler::signal_callback;
        sa.sa_flags = SA_RESTART;
        sigemptyset(&sa.sa_mask);
        if (::sigaction(signal, &sa, nullptr) != 0) {
            delete next_slot;
            return false;
        }
#endif

        const auto idx = static_cast<size_t>(signal);
        m_registered[idx].store(true, std::memory_order_seq_cst);
        HandlerSlot* prev = m_slots[idx].exchange(next_slot, std::memory_order_seq_cst);
        retire_or_delete(signal, prev);
        return true;
    }

    template<int... Signals>
    bool set_handler(Handler handler) {
        bool success = true;
        ((success &= set_handler(Signals, handler)), ...);
        return success;
    }

    bool remove_handler(int signal) {
        if (!is_valid_signal(signal)) {
            return false;
        }
        reclaim_retired();

        const auto idx = static_cast<size_t>(signal);
        HandlerSlot* prev = m_slots[idx].exchange(nullptr, std::memory_order_seq_cst);
        retire_or_delete(signal, prev);

#if defined(_WIN32)
        const bool ok = std::signal(signal, SIG_DFL) != SIG_ERR;
#else
        struct sigaction sa{};
        sa.sa_handler = SIG_DFL;
        sigemptyset(&sa.sa_mask);
        const bool ok = ::sigaction(signal, &sa, nullptr) == 0;
#endif
        if (ok) {
            m_registered[idx].store(false, std::memory_order_seq_cst);
        }
        return ok;
    }

    bool restore_default(int signal) {
        return remove_handler(signal);
    }

    bool ignore_signal(int signal) {
        if (!is_valid_signal(signal)) {
            return false;
        }
        reclaim_retired();

        const auto idx = static_cast<size_t>(signal);
        HandlerSlot* prev = m_slots[idx].exchange(nullptr, std::memory_order_seq_cst);
        retire_or_delete(signal, prev);

#if defined(_WIN32)
        const bool ok = std::signal(signal, SIG_IGN) != SIG_ERR;
#else
        struct sigaction sa{};
        sa.sa_handler = SIG_IGN;
        sigemptyset(&sa.sa_mask);
        const bool ok = ::sigaction(signal, &sa, nullptr) == 0;
#endif
        if (ok) {
            m_registered[idx].store(false, std::memory_order_seq_cst);
        }
        return ok;
    }

    bool block_signal([[maybe_unused]] int signal) {
#if defined(_WIN32)
        return false;
#else
        if (!is_valid_signal(signal)) {
            return false;
        }
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, signal);
        return pthread_sigmask(SIG_BLOCK, &set, nullptr) == 0;
#endif
    }

    bool unblock_signal([[maybe_unused]] int signal) {
#if defined(_WIN32)
        return false;
#else
        if (!is_valid_signal(signal)) {
            return false;
        }
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, signal);
        return pthread_sigmask(SIG_UNBLOCK, &set, nullptr) == 0;
#endif
    }

    bool has_handler(int signal) const noexcept {
        if (!is_valid_signal(signal)) {
            return false;
        }
        const HandlerSlot* slot =
            m_slots[static_cast<size_t>(signal)].load(std::memory_order_seq_cst);
        return slot != nullptr && static_cast<bool>(slot->fn);
    }

private:
    struct HandlerSlot {
        Handler fn{};
        HandlerSlot* next_retired = nullptr;
    };

    static_assert(std::atomic<HandlerSlot*>::is_always_lock_free,
                  "SignalHandler requires lock-free pointer atomics");
    static_assert(std::atomic<uint32_t>::is_always_lock_free,
                  "SignalHandler requires lock-free counter atomics");

    SignalHandler() noexcept = default;
    ~SignalHandler() {
        for (int sig = 1; sig < kMaxSignals; ++sig) {
            if (m_registered[static_cast<size_t>(sig)].exchange(false, std::memory_order_seq_cst)) {
#if defined(_WIN32)
                if (std::signal(sig, SIG_DFL) == SIG_ERR) {
                    m_teardown_restore_failures.fetch_add(1, std::memory_order_seq_cst);
                }
#else
                struct sigaction sa{};
                sa.sa_handler = SIG_DFL;
                sigemptyset(&sa.sa_mask);
                if (::sigaction(sig, &sa, nullptr) != 0) {
                    m_teardown_restore_failures.fetch_add(1, std::memory_order_seq_cst);
                }
#endif
            }
        }
        for (auto& slot_atomic : m_slots) {
            delete slot_atomic.exchange(nullptr, std::memory_order_seq_cst);
        }
        HandlerSlot* retired = m_retired.exchange(nullptr, std::memory_order_seq_cst);
        while (retired != nullptr) {
            HandlerSlot* next = retired->next_retired;
            delete retired;
            retired = next;
        }
    }

    SignalHandler(const SignalHandler&) = delete;
    SignalHandler& operator=(const SignalHandler&) = delete;

    static constexpr bool is_valid_signal(int signal) noexcept {
        return signal > 0 && signal < kMaxSignals;
    }

    bool any_signal_in_flight() const noexcept {
        for (const auto& active : m_in_signal) {
            if (active.load(std::memory_order_seq_cst) != 0) {
                return true;
            }
        }
        return false;
    }

    void retire_or_delete(int signal, HandlerSlot* old_slot) noexcept {
        if (old_slot == nullptr) {
            return;
        }
        if (m_in_signal[static_cast<size_t>(signal)].load(std::memory_order_seq_cst) == 0) {
            delete old_slot;
            return;
        }
        HandlerSlot* head = m_retired.load(std::memory_order_seq_cst);
        do {
            old_slot->next_retired = head;
        } while (!m_retired.compare_exchange_weak(
            head, old_slot, std::memory_order_seq_cst, std::memory_order_seq_cst));
    }

    void reclaim_retired() noexcept {
        if (m_retired.load(std::memory_order_seq_cst) == nullptr || any_signal_in_flight()) {
            return;
        }
        HandlerSlot* list = m_retired.exchange(nullptr, std::memory_order_seq_cst);
        if (list == nullptr) {
            return;
        }
        if (any_signal_in_flight()) {
            // Re-queue if a signal arrived concurrently during exchange.
            while (list != nullptr) {
                HandlerSlot* next = list->next_retired;
                HandlerSlot* head = m_retired.load(std::memory_order_seq_cst);
                do {
                    list->next_retired = head;
                } while (!m_retired.compare_exchange_weak(
                    head, list, std::memory_order_seq_cst, std::memory_order_seq_cst));
                list = next;
            }
            return;
        }
        while (list != nullptr) {
            HandlerSlot* next = list->next_retired;
            delete list;
            list = next;
        }
    }

    static void signal_callback(int signal) noexcept {
        if (!is_valid_signal(signal)) {
            return;
        }
        auto& self = instance();
        const auto idx = static_cast<size_t>(signal);
        self.m_in_signal[idx].fetch_add(1, std::memory_order_seq_cst);
        const HandlerSlot* slot = self.m_slots[idx].load(std::memory_order_seq_cst);
        if (slot != nullptr && slot->fn) {
            slot->fn(signal);
        }
        self.m_in_signal[idx].fetch_sub(1, std::memory_order_seq_cst);
    }

    std::array<std::atomic<HandlerSlot*>, kMaxSignals> m_slots{};
    std::array<std::atomic<uint32_t>, kMaxSignals> m_in_signal{};
    std::array<std::atomic<bool>, kMaxSignals> m_registered{};
    std::atomic<uint32_t> m_teardown_restore_failures{0};
    std::atomic<HandlerSlot*> m_retired{nullptr};
};

} // namespace galay::utils

#endif // GALAY_UTILS_SIGNAL_HANDLER_HPP
