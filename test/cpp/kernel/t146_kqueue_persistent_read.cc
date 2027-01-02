/**
 * @file t146_kqueue_persistent_read.cc
 * @brief 验证 kqueue 普通 recv 完成后保留 READ 注册，并可继续完成下一次 recv。
 */

#include <galay/cpp/galay-kernel/core/awaitable.h>
#include <galay/cpp/galay-kernel/core/task.h>

#include "test/cpp/common/sched_access.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef USE_KQUEUE
#include <galay/cpp/galay-kernel/core/kqueue_scheduler.h>
#include <sys/event.h>
#endif

using namespace galay::kernel;
using namespace std::chrono_literals;

#ifdef USE_KQUEUE
namespace {

struct RecvState {
    explicit RecvState(int fd)
        : controller(GHandle{.fd = fd}) {}

    IOController controller;
    std::atomic<bool> suspend_done{false};
    std::atomic<bool> done{false};
    std::atomic<int> value{0};
    std::atomic<int> error{0};
};

template <typename InnerAwaitable>
struct SuspendProbeAwaitable {
    InnerAwaitable inner;
    std::atomic<bool>* suspend_done = nullptr;

    bool await_ready() {
        return inner.await_ready();
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        const bool should_suspend = inner.await_suspend(handle);
        if (suspend_done != nullptr) {
            suspend_done->store(true, std::memory_order_release);
        }
        return should_suspend;
    }

    auto await_resume() {
        return inner.await_resume();
    }
};

Task<void> recv_one(RecvState* state) {
    char byte = 0;
    SuspendProbeAwaitable<RecvAwaitable> awaitable{
        .inner = RecvAwaitable(&state->controller, &byte, 1),
        .suspend_done = &state->suspend_done,
    };
    auto result = co_await awaitable;
    state->value.store(result ? static_cast<int>(result.value()) : -1,
                       std::memory_order_release);
    state->error.store(result ? 0 : static_cast<int>(result.error().code()),
                       std::memory_order_release);
    state->done.store(true, std::memory_order_release);
}

bool wait_until(auto&& predicate,
               std::chrono::milliseconds timeout = 1000ms,
               std::chrono::milliseconds step = 2ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(step);
    }
    return predicate();
}

bool set_non_blocking(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool send_byte(int fd, char byte) {
    while (true) {
        const ssize_t written = ::send(fd, &byte, 1, 0);
        if (written == 1) {
            return true;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
}

bool remove_read_registration(int kqueue_fd, int fd) {
    struct kevent change{};
    EV_SET(&change, fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
    return kevent(kqueue_fd, &change, 1, nullptr, 0, nullptr) == 0;
}

Task<void> send_on_invalid_deferred_fd(IOController* controller,
                                       std::atomic<bool>* done,
                                       std::atomic<uint32_t>* err_code) {
    const char payload = 'z';
    SendAwaitable awaitable(controller, &payload, 1);
    // 跳过乐观同步 ::send()，强制走 update_simple_interest -> flush_pending_changes 路径
    awaitable.m_optimistic_tried = true;
    auto result = co_await awaitable;
    if (!result && IOError::contains(result.error().code(), kSendFailed)) {
        err_code->store(static_cast<uint32_t>(result.error().code() >> 32),
                        std::memory_order_release);
    }
    done->store(true, std::memory_order_release);
}

bool close_fd(int fd) {
    if (::close(fd) == 0) {
        return true;
    }
    std::cerr << "[T146] close failed for fd=" << fd << ", errno=" << errno << '\n';
    return false;
}

struct BatchRecvSlot {
    explicit BatchRecvSlot(int fd)
        : controller(GHandle{.fd = fd}) {}

    IOController controller;
    std::atomic<int> resume_count{0};
    std::atomic<bool> done{false};
    std::atomic<bool> is_error{false};
    std::atomic<int> value{0};
    std::atomic<uint32_t> sys_error{0};
    std::atomic<char> received_byte{0};
};

Task<void> batch_recv_task(BatchRecvSlot* slot, bool skip_optimistic) {
    char byte = 0;
    RecvAwaitable awaitable(&slot->controller, &byte, 1);
    if (skip_optimistic) {
        awaitable.m_optimistic_tried = true;
    }
    auto result = co_await awaitable;
    slot->resume_count.fetch_add(1, std::memory_order_acq_rel);
    if (result) {
        slot->received_byte.store(byte, std::memory_order_release);
        slot->value.store(static_cast<int>(result.value()), std::memory_order_release);
    } else {
        slot->is_error.store(true, std::memory_order_release);
        slot->sys_error.store(static_cast<uint32_t>(result.error().code() >> 32),
                              std::memory_order_release);
    }
    slot->done.store(true, std::memory_order_release);
}

Task<void> launch_batch_recvs(KqueueScheduler* scheduler,
                              std::vector<std::unique_ptr<BatchRecvSlot>>* slots,
                              size_t bad_index,
                              std::atomic<bool>* launched) {
    for (size_t i = 0; i < slots->size(); ++i) {
        if (!schedule_task(*scheduler, batch_recv_task((*slots)[i].get(), i == bad_index))) {
            co_return;
        }
    }
    launched->store(true, std::memory_order_release);
    co_return;
}

bool verify_batch_threshold_flush_error(size_t bad_index, const char* case_name) {
    constexpr size_t kBatchCount = 32;
    struct Pair {
        int fds[2] = {-1, -1};
        bool closed = false;
    };
    std::vector<Pair> pairs(kBatchCount);
    bool setup_ok = true;
    for (size_t i = 0; i < kBatchCount; ++i) {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, pairs[i].fds) != 0 ||
            !set_non_blocking(pairs[i].fds[0]) ||
            !set_non_blocking(pairs[i].fds[1])) {
            std::cerr << "[T146] " << case_name << ": socketpair setup failed at " << i << '\n';
            setup_ok = false;
            break;
        }
    }

    const auto cleanup_pairs = [&]() {
        bool ok = true;
        for (auto& pair : pairs) {
            if (pair.closed) {
                continue;
            }
            if (pair.fds[0] >= 0 && !close_fd(pair.fds[0])) {
                ok = false;
            }
            if (pair.fds[1] >= 0 && !close_fd(pair.fds[1])) {
                ok = false;
            }
            pair.closed = true;
        }
        return ok;
    };

    if (!setup_ok) {
        (void)cleanup_pairs();
        return false;
    }

    KqueueScheduler scheduler;
    auto started = scheduler.start();
    if (!started) {
        std::cerr << "[T146] " << case_name << ": scheduler start failed: "
                  << started.error().message() << '\n';
        (void)cleanup_pairs();
        return false;
    }

    // 在 scheduler.start() 分配完内部 fd 且创建完所有 socketpair 后再关闭目标槽位，
    // 防止内核把刚释放的 bad_fd 复用给 kqueue fd 或其他 socket。
    const int bad_fd = pairs[bad_index].fds[0];
    if (!close_fd(pairs[bad_index].fds[0]) || !close_fd(pairs[bad_index].fds[1])) {
        pairs[bad_index].closed = true;
        scheduler.stop();
        (void)cleanup_pairs();
        return false;
    }
    pairs[bad_index].closed = true;

    std::vector<std::unique_ptr<BatchRecvSlot>> slots;
    slots.reserve(kBatchCount);
    for (size_t i = 0; i < kBatchCount; ++i) {
        slots.push_back(std::make_unique<BatchRecvSlot>(i == bad_index ? bad_fd : pairs[i].fds[0]));
    }

    bool ok = true;
    std::atomic<bool> launched{false};
    if (!schedule_task(scheduler, launch_batch_recvs(&scheduler, &slots, bad_index, &launched))) {
        std::cerr << "[T146] " << case_name << ": failed to schedule launcher\n";
        ok = false;
    }
    if (ok && !wait_until([&]() {
            return launched.load(std::memory_order_acquire) &&
                   slots[bad_index]->done.load(std::memory_order_acquire);
        })) {
        std::cerr << "[T146] " << case_name << ": bad slot did not complete\n";
        ok = false;
    }
    if (ok && (!slots[bad_index]->is_error.load(std::memory_order_acquire) ||
               slots[bad_index]->resume_count.load(std::memory_order_acquire) != 1 ||
               slots[bad_index]->sys_error.load(std::memory_order_acquire) !=
                   static_cast<uint32_t>(EBADF))) {
        std::cerr << "[T146] " << case_name << ": bad slot mismatch: is_error="
                  << slots[bad_index]->is_error.load()
                  << " resumes=" << slots[bad_index]->resume_count.load()
                  << " sys_err=" << slots[bad_index]->sys_error.load() << '\n';
        ok = false;
    }

    // 确认健康槽位未被错误唤醒，且在写入对端数据后全部正常完成 recv。
    if (ok) {
        for (size_t i = 0; i < kBatchCount; ++i) {
            if (i == bad_index) {
                continue;
            }
            if (slots[i]->done.load(std::memory_order_acquire)) {
                std::cerr << "[T146] " << case_name << ": healthy slot " << i
                          << " completed prematurely with is_error=" << slots[i]->is_error.load()
                          << '\n';
                ok = false;
                break;
            }
        }
    }
    if (ok) {
        for (size_t i = 0; i < kBatchCount; ++i) {
            if (i == bad_index) {
                continue;
            }
            const char marker = static_cast<char>('A' + (i % 26));
            if (!send_byte(pairs[i].fds[1], marker)) {
                std::cerr << "[T146] " << case_name << ": send_byte failed for slot " << i << '\n';
                ok = false;
                break;
            }
        }
    }
    if (ok) {
        for (size_t i = 0; i < kBatchCount; ++i) {
            if (i == bad_index) {
                continue;
            }
            if (!wait_until([&]() { return slots[i]->done.load(std::memory_order_acquire); })) {
                std::cerr << "[T146] " << case_name << ": healthy slot " << i
                          << " timed out waiting for data\n";
                ok = false;
                break;
            }
            const char expected = static_cast<char>('A' + (i % 26));
            if (slots[i]->is_error.load(std::memory_order_acquire) ||
                slots[i]->resume_count.load(std::memory_order_acquire) != 1 ||
                slots[i]->value.load(std::memory_order_acquire) != 1 ||
                slots[i]->received_byte.load(std::memory_order_acquire) != expected) {
                std::cerr << "[T146] " << case_name << ": healthy slot " << i
                          << " recv result mismatch\n";
                ok = false;
                break;
            }
        }
    }

    scheduler.stop();
    if (!cleanup_pairs()) {
        ok = false;
    }
    return ok;
}

}  // namespace
#endif

int main() {
#ifndef USE_KQUEUE
    std::cout << "T146-KqueuePersistentRead SKIP\n";
    return 0;
#else
    int persistent_fds[2] = {-1, -1};
    int repeat_fds[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, persistent_fds) != 0 ||
        socketpair(AF_UNIX, SOCK_STREAM, 0, repeat_fds) != 0) {
        std::cerr << "[T146] socketpair failed, errno=" << errno << '\n';
        if (persistent_fds[0] >= 0) {
            const bool first_closed = close_fd(persistent_fds[0]);
            const bool second_closed = close_fd(persistent_fds[1]);
            if (!first_closed || !second_closed) {
                return 2;
            }
        }
        return 1;
    }
    if (!set_non_blocking(persistent_fds[0]) || !set_non_blocking(persistent_fds[1]) ||
        !set_non_blocking(repeat_fds[0]) || !set_non_blocking(repeat_fds[1])) {
        std::cerr << "[T146] failed to set non-blocking mode\n";
        const bool first_closed = close_fd(persistent_fds[0]);
        const bool second_closed = close_fd(persistent_fds[1]);
        const bool third_closed = close_fd(repeat_fds[0]);
        const bool fourth_closed = close_fd(repeat_fds[1]);
        return first_closed && second_closed && third_closed && fourth_closed ? 1 : 2;
    }

    RecvState persistent_state(persistent_fds[0]);
    RecvState repeat_state(repeat_fds[0]);
    KqueueScheduler scheduler;
    auto started = scheduler.start();
    if (!started) {
        std::cerr << "[T146] scheduler start failed: " << started.error().message() << '\n';
        const bool first_closed = close_fd(persistent_fds[0]);
        const bool second_closed = close_fd(persistent_fds[1]);
        const bool third_closed = close_fd(repeat_fds[0]);
        const bool fourth_closed = close_fd(repeat_fds[1]);
        return first_closed && second_closed && third_closed && fourth_closed ? 1 : 2;
    }

    const int kqueue_fd = SchedulerTestAccess::kqueue_fd(scheduler);
    bool passed = true;

    if (!schedule_task(scheduler, recv_one(&persistent_state))) {
        std::cerr << "[T146] failed to schedule first recv\n";
        passed = false;
    }
    if (passed && !wait_until([&]() {
            return persistent_state.suspend_done.load(std::memory_order_acquire);
        })) {
        std::cerr << "[T146] first recv did not reach await_suspend\n";
        passed = false;
    }
    if (passed && !send_byte(persistent_fds[1], 'a')) {
        std::cerr << "[T146] failed to send first byte\n";
        passed = false;
    }
    if (passed && !wait_until([&]() {
            return persistent_state.done.load(std::memory_order_acquire);
        })) {
        std::cerr << "[T146] first recv did not complete\n";
        passed = false;
    }
    if (passed && (persistent_state.value.load(std::memory_order_acquire) != 1 ||
                   persistent_state.error.load(std::memory_order_acquire) != 0)) {
        std::cerr << "[T146] first recv result mismatch\n";
        passed = false;
    }
    if (passed && !remove_read_registration(kqueue_fd, persistent_fds[0])) {
        std::cerr << "[T146] recv completion removed persistent EVFILT_READ\n";
        passed = false;
    }

    if (passed && !schedule_task(scheduler, recv_one(&repeat_state))) {
        std::cerr << "[T146] failed to schedule second recv\n";
        passed = false;
    }
    if (passed && !wait_until([&]() {
            return repeat_state.suspend_done.load(std::memory_order_acquire);
        })) {
        std::cerr << "[T146] second recv did not reach await_suspend\n";
        passed = false;
    }
    if (passed && !send_byte(repeat_fds[1], 'b')) {
        std::cerr << "[T146] failed to send second byte\n";
        passed = false;
    }
    if (passed && !wait_until([&]() {
            return repeat_state.done.load(std::memory_order_acquire);
        })) {
        std::cerr << "[T146] second recv did not complete\n";
        passed = false;
    }
    if (passed && (repeat_state.value.load(std::memory_order_acquire) != 1 ||
                   repeat_state.error.load(std::memory_order_acquire) != 0)) {
        std::cerr << "[T146] second recv result mismatch\n";
        passed = false;
    }
    repeat_state.suspend_done.store(false, std::memory_order_release);
    repeat_state.done.store(false, std::memory_order_release);
    repeat_state.value.store(0, std::memory_order_release);
    repeat_state.error.store(0, std::memory_order_release);
    if (passed && !schedule_task(scheduler, recv_one(&repeat_state))) {
        std::cerr << "[T146] failed to schedule third recv\n";
        passed = false;
    }
    if (passed && !wait_until([&]() {
            return repeat_state.suspend_done.load(std::memory_order_acquire);
        })) {
        std::cerr << "[T146] third recv did not reach await_suspend\n";
        passed = false;
    }
    if (passed && !send_byte(repeat_fds[1], 'c')) {
        std::cerr << "[T146] failed to send third byte\n";
        passed = false;
    }
    if (passed && !wait_until([&]() {
            return repeat_state.done.load(std::memory_order_acquire);
        })) {
        std::cerr << "[T146] third recv did not complete\n";
        passed = false;
    }
    if (passed && (repeat_state.value.load(std::memory_order_acquire) != 1 ||
                   repeat_state.error.load(std::memory_order_acquire) != 0)) {
        std::cerr << "[T146] third recv result mismatch\n";
        passed = false;
    }

    // 验证延迟批量 flush_pending_changes 注册失败时回滚 armed_mask 并唤醒挂起协程（不永久卡死）
    if (passed) {
        IOController invalid_ctrl(GHandle{.fd = 9999});
        std::atomic<bool> invalid_done{false};
        std::atomic<uint32_t> invalid_sys_err{0};
        if (!schedule_task(
                scheduler,
                send_on_invalid_deferred_fd(&invalid_ctrl, &invalid_done, &invalid_sys_err))) {
            std::cerr << "[T146] failed to schedule deferred invalid-fd send\n";
            passed = false;
        } else if (!wait_until([&]() {
                       return invalid_done.load(std::memory_order_acquire);
                   })) {
            std::cerr << "[T146] deferred invalid-fd send hung without wakeup on flush error\n";
            passed = false;
        } else if (invalid_sys_err.load(std::memory_order_acquire) != static_cast<uint32_t>(EBADF) ||
                   invalid_ctrl.m_persistent_poll_mask != 0 ||
                   invalid_ctrl.m_registration_owner_slot != nullptr) {
            std::cerr << "[T146] deferred invalid-fd send did not rollback registration state: sys="
                      << invalid_sys_err.load() << " mask="
                      << static_cast<int>(invalid_ctrl.m_persistent_poll_mask) << '\n';
            passed = false;
        }
    }

    scheduler.stop();
    const bool first_closed = close_fd(persistent_fds[0]);
    const bool second_closed = close_fd(persistent_fds[1]);
    const bool third_closed = close_fd(repeat_fds[0]);
    const bool fourth_closed = close_fd(repeat_fds[1]);
    if (!first_closed || !second_closed || !third_closed || !fourth_closed) {
        passed = false;
    }

    // R5-02 回归：第 32 条触发 BATCH_THRESHOLD 内联 flush 时，自身失败与前序失败均不得破坏单个调用方。
    if (passed && !verify_batch_threshold_flush_error(31, "batch_32nd_self_fail")) {
        passed = false;
    }
    if (passed && !verify_batch_threshold_flush_error(0, "batch_1st_fail_32nd_healthy")) {
        passed = false;
    }

    if (!passed) {
        return 1;
    }
    std::cout << "T146-KqueuePersistentRead PASS\n";
    return 0;
#endif
}
