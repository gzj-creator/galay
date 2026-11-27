/**
 * @file t176_io_worker_ring_mode.cc
 * @brief 验证 owner 线程本地 FIFO 就绪环形队列的容量、顺序、自动扩容和所有权。
 */

#include <galay/cpp/galay-kernel/core/io_scheduler.hpp>
#include <galay/cpp/galay-kernel/core/ready_entry.h>

#include <array>
#include <coroutine>
#include <iostream>

using namespace galay::kernel;

namespace {
struct FakeCoro {
    detail::ReadyEntryCoroHeader header;
    size_t releases = 0;
};

void release_fake(void* ptr) noexcept {
    ++static_cast<FakeCoro*>(ptr)->releases;
}

constexpr detail::ReadyEntryHooks kHooks{
    .owner_scheduler = nullptr,
    .resume = nullptr,
    .release = release_fake,
};

bool verify_empty_and_single_task() {
    FakeCoro coro{};
    coro.header.hooks = &kHooks;
    LocalReadyRing ring(256);
    detail::ReadyEntry out;
    for (size_t cycle = 0; cycle < 4096; ++cycle) {
        for (size_t poll = 0; poll < 8; ++poll) {
            if (ring.pop_front(out) || out.is_valid() || !ring.empty() ||
                ring.size() != 0 || ring.remaining_capacity() != 256) {
                return false;
            }
        }
        detail::ReadyEntry entry(detail::ReadyEntryKind::CCoroutine, &coro);
        if (!ring.push_back(entry) || entry.is_valid() || ring.size() != 1 ||
            ring.remaining_capacity() != 255 ||
            !ring.pop_front(out) || out.state() != &coro) {
            return false;
        }
        detail::release_ready_entry(out);
        if (coro.releases != cycle + 1 || !ring.empty()) {
            return false;
        }
    }
    detail::ReadyEntry invalid;
    return !ring.push_back(invalid);
}

bool verify_capacity_fifo_order_and_ownership() {
    constexpr size_t capacity = 256;
    std::array<TaskRef, capacity> tasks;
    std::array<FakeCoro, capacity> coros{};
    for (size_t i = 0; i < capacity; ++i) {
        tasks[i] = TaskRef(new TaskState(std::coroutine_handle<>{}), false);
        coros[i].header.hooks = &kHooks;
    }
    LocalReadyRing ring(capacity);
    detail::ReadyEntry out;
    for (size_t cycle = 0; cycle < 4; ++cycle) {
        for (size_t i = 0; i < capacity; ++i) {
            detail::ReadyEntry entry = (i % 2 == 0)
                ? detail::ReadyEntry(TaskRef(tasks[i]))
                : detail::ReadyEntry(detail::ReadyEntryKind::CCoroutine, &coros[i]);
            if (!ring.push_back(entry) || entry.is_valid()) { return false; }
        }
        detail::ReadyEntry extra{TaskRef(tasks[0])};
        if (ring.push_back(extra) || !extra.is_valid() ||
            ring.size() != capacity || ring.remaining_capacity() != 0) {
            return false;
        }
        detail::release_ready_entry(extra);
        // FIFO order: oldest item (index 0) pops first.
        for (size_t index = 0; index < capacity; ++index) {
            if (!ring.pop_front(out) ||
                out.state() != (index % 2 == 0
                    ? static_cast<void*>(tasks[index].state())
                    : static_cast<void*>(&coros[index]))) { return false; }
            detail::release_ready_entry(out);
        }
        if (!ring.empty() || ring.pop_front(out)) { return false; }
        for (size_t i = 0; i < capacity; ++i) {
            if (tasks[i].state()->m_refs.load() != 1 ||
                (i % 2 != 0 && coros[i].releases != cycle + 1)) { return false; }
        }
    }
    // Verify push_back_grow preserves FIFO order across wrap-around + resize.
    for (size_t i = 0; i < capacity; ++i) {
        detail::ReadyEntry e{TaskRef(tasks[i])};
        ring.push_back_grow(e);
    }
    detail::ReadyEntry extra_grow{TaskRef(tasks[0])};
    ring.push_back_grow(extra_grow);
    if (ring.capacity() != capacity * 2 || ring.size() != capacity + 1) {
        return false;
    }
    for (size_t i = 0; i < capacity; ++i) {
        if (!ring.pop_front(out) || out.state() != tasks[i].state()) { return false; }
        detail::release_ready_entry(out);
    }
    if (!ring.pop_front(out) || out.state() != tasks[0].state()) { return false; }
    detail::release_ready_entry(out);
    if (!ring.empty()) { return false; }

    const size_t releases_before_clear = coros[0].releases;
    detail::ReadyEntry cpp{TaskRef(tasks[0])};
    detail::ReadyEntry c(detail::ReadyEntryKind::CCoroutine, &coros[0]);
    if (!ring.push_back(cpp) || !ring.push_back(c) || !ring.pop_front(out)) {
        return false;
    }
    detail::release_ready_entry(out);
    ring.clear();
    ring.clear();
    return tasks[0].state()->m_refs.load() == 1 &&
        coros[0].releases == releases_before_clear + 1 && ring.empty();
}
} // namespace

int main() {
    if (!verify_empty_and_single_task()) {
        std::cerr << "[T176] empty polling or single-task roundtrip failure\n";
        return 1;
    }
    if (!verify_capacity_fifo_order_and_ownership()) {
        std::cerr << "[T176] local ring capacity/order/ownership failure\n";
        return 1;
    }
    IOReadyQueue worker;

    TaskRef queued = TaskRef(new TaskState(std::coroutine_handle<>{}), false);
    TaskState* const queued_state = queued.state();
    if (!worker.local_ring.push_back(std::move(queued))) {
        std::cerr << "[T176] failed to populate local ring\n";
        return 1;
    }

    TaskRef popped;
    if (!worker.local_ring.pop_front(popped) ||
        !popped.is_valid() || popped.state() != queued_state) {
        std::cerr << "[T176] failed to pop the owner-local task\n";
        return 1;
    }

    std::cout << "T176-LocalReadyRing PASS\n";
    return 0;
}
