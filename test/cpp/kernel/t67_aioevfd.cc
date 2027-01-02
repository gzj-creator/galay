/**
 * @file t67_aioevfd.cc
 * @brief 用途：验证 `epoll + AsyncAio` 在同一文件对象上连续两次 `commit()` 时会重新注册 AIO eventfd。
 * 关键覆盖点：第一次 AIO 完成后的 `EPOLL_CTL_DEL` 收尾、第二次 `commit()` 的重新注册、顺序 write->read 链路。
 * 通过条件：测试在超时前完成，第二次 read 成功返回并读回第一次 write 的内容。
 */

#include <galay/cpp/galay-kernel/core/task.h>

#include <iostream>

#ifdef USE_EPOLL

#include <galay/cpp/galay-kernel/async/async_aio.h>
#include <galay/cpp/galay-kernel/core/epoll_scheduler.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <optional>
#include <thread>

using namespace galay::kernel;

namespace {

Task<void> unexpected_resume(bool& resumed)
{
    resumed = true;
    co_return;
}

Task<bool> abandon_on_foreign_thread(galay::async::AsyncAio& file, char* buffer)
{
    bool resumed = false;
    auto parked = unexpected_resume(resumed);
    auto* state = detail::TaskAccess::task_ref(parked).state();
    state->m_scheduler = detail::current_scheduler();
    auto handle = std::coroutine_handle<TaskPromise<void>>::from_address(state->m_handle.address());
    file.pre_read(buffer, 4096, 0);
    std::optional batch(file.commit());
    if (!batch->await_suspend(handle)) co_return false;
    auto* controller = file.get_controller();
    auto* registered = controller->m_awaitable[IOController::READ];
    // Keep the owner in this pass until the other thread releases the awaiter.
    std::thread releaser([&batch] { batch.reset(); });
    releaser.join();
    const bool still_registered = registered && controller->m_awaitable[IOController::READ] == registered;
    file.pre_read(buffer, 4096, 0);
    auto overlap = co_await file.commit();
    const bool busy = !overlap && IOError::contains(overlap.error().code(), kNotReady);
    while (controller->m_awaitable[IOController::READ]) {
        co_await sleep(std::chrono::milliseconds(1));
    }
    co_return still_registered && busy && !resumed && !controller->has_active_registration();
}

Task<void> aio_write_then_read(std::atomic<bool>* done, std::atomic<bool>* passed)
{
    const auto path = "/tmp/galay_epoll_aio_rearm_" + std::to_string(::getpid()) + ".dat";
    galay::async::AsyncAio file;

    char* write_buffer = galay::async::AsyncAio::alloc_aligned_buffer(4096);
    char* read_buffer = galay::async::AsyncAio::alloc_aligned_buffer(4096);
    if (!write_buffer || !read_buffer) {
        galay::async::AsyncAio::free_aligned_buffer(write_buffer);
        galay::async::AsyncAio::free_aligned_buffer(read_buffer);
        done->store(true, std::memory_order_release);
        co_return;
    }

    // Invalid batches must not leave a registration behind.
    file.pre_read(read_buffer, 4096, 0);
    auto bad_submit = co_await file.commit();
    if (bad_submit.has_value() ||
        file.get_controller()->m_awaitable[IOController::READ] != nullptr ||
        (static_cast<uint32_t>(file.get_controller()->m_type) & AIO) != 0) {
        galay::async::AsyncAio::free_aligned_buffer(write_buffer);
        galay::async::AsyncAio::free_aligned_buffer(read_buffer);
        done->store(true, std::memory_order_release);
        co_return;
    }

    auto open_result = file.open(path, galay::async::AioOpenMode::ReadWrite);
    if (!open_result) {
        galay::async::AsyncAio::free_aligned_buffer(write_buffer);
        galay::async::AsyncAio::free_aligned_buffer(read_buffer);
        done->store(true, std::memory_order_release);
        co_return;
    }

    std::memset(write_buffer, 0, 4096);
    std::memset(read_buffer, 0, 4096);
    std::memcpy(write_buffer, "epoll-aio-rearm-ok", sizeof("epoll-aio-rearm-ok"));

    file.clear();
    file.pre_write(write_buffer, 4096, 0);
    auto write_result = co_await file.commit();
    const bool write_ok = write_result.has_value() &&
                          !write_result->empty() &&
                          write_result->front() == 4096;

    if (write_ok) {
        // A committed batch owns its file and completion resources until it is consumed.
        std::optional<galay::async::AioCommitAwaitable> deferred;
        int fd = -1;
        {
            galay::async::AsyncAio temporary;
            if (!temporary.open(path, galay::async::AioOpenMode::Read)) {
                galay::async::AsyncAio::free_aligned_buffer(write_buffer);
                galay::async::AsyncAio::free_aligned_buffer(read_buffer);
                done->store(true, std::memory_order_release);
                co_return;
            }
            fd = temporary.handle().fd;
            temporary.pre_read(read_buffer, 4096, 0);
            deferred.emplace(temporary.commit());
        }
        bool retained = ::fcntl(fd, F_GETFD) >= 0;
        if (retained) {
            auto read = co_await *deferred;
            retained = read && read->size() == 1 && read->front() == 4096 &&
                       std::memcmp(write_buffer, read_buffer, 4096) == 0;
        }
        deferred.reset();
        if (!retained || ::fcntl(fd, F_GETFD) >= 0 || errno != EBADF) {
            std::cerr << "AIO deferred batch lost or leaked its file\n";
            galay::async::AsyncAio::free_aligned_buffer(write_buffer);
            galay::async::AsyncAio::free_aligned_buffer(read_buffer);
            done->store(true, std::memory_order_release);
            co_return;
        }
        auto abandoned = co_await abandon_on_foreign_thread(file, read_buffer);
        std::memset(read_buffer, 0, 4096);
        file.clear();
        file.pre_read(read_buffer, 4096, 0);
        auto read_result = co_await file.commit();
        const bool read_ok = abandoned && *abandoned && read_result.has_value() &&
                             !read_result->empty() &&
                             read_result->front() == 4096 &&
                             std::memcmp(write_buffer, read_buffer, 4096) == 0;
        passed->store(read_ok, std::memory_order_release);
    }

    galay::async::AsyncAio::free_aligned_buffer(write_buffer);
    galay::async::AsyncAio::free_aligned_buffer(read_buffer);
    if (std::remove(path.c_str()) != 0) passed->store(false, std::memory_order_release);
    done->store(true, std::memory_order_release);
    co_return;
}

}  // namespace

int main()
{
    EpollScheduler scheduler;
    if (!scheduler.start()) return 1;

    std::atomic<bool> done{false};
    std::atomic<bool> passed{false};
    if (!schedule_task(scheduler, aio_write_then_read(&done, &passed))) {
        scheduler.stop();
        std::cerr << "T67 scheduleTask failed\n";
        return 1;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    scheduler.stop();

    if (!done.load(std::memory_order_acquire)) {
        std::cerr << "T67 timeout waiting for second AIO completion\n";
        return 1;
    }
    if (!passed.load(std::memory_order_acquire)) {
        std::cerr << "T67 read-after-write verification failed\n";
        return 1;
    }

    std::cout << "T67-EpollAioEventfdRearm PASS\n";
    return 0;
}

#else

int main()
{
    std::cout << "T67-EpollAioEventfdRearm SKIP (non-epoll backend)\n";
    return 0;
}

#endif
