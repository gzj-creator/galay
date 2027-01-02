/**
 * @file io_scheduler_base.hpp
 * @brief 三个 IO 后端共用的调度器实现。
 * @details 统一持有线程、就绪队列、时间轮及 reactor；Derived 仅实现
 * poll_backend() 和 flush_backend()，把平台的超时格式及批量提交差异留在后端。
 * @note schedule* 可跨线程提交；IO 注册和时间轮只由 owner 线程使用。
 * start/stop 是同步生命周期边界，不可在其自身工作线程内调用 stop。
 */
#ifndef GALAY_KERNEL_IO_SCHEDULER_BASE_HPP
#define GALAY_KERNEL_IO_SCHEDULER_BASE_HPP

#include "scheduler.hpp"
#include "scheduler_core.h"
#include "sched_loop.hpp"
#include "io_engine.h"
#include "io_controller.hpp"
#include "timer_scheduler.h"
#include "../common/timer_manager.hpp"
#include <future>
#include <mutex>
#include <type_traits>
#include <utility>

namespace galay::kernel {

struct SchedulerTestAccess;

template <typename Derived>
class IOSchedulerBase : public SchedulerBase<Derived, kIOScheduler>
{
    friend Derived;
    friend class SchedulerBase<Derived, kIOScheduler>;
    friend struct SchedulerTestAccess;

protected:
    explicit IOSchedulerBase(int reactor_capacity, int batch_size)
        : m_worker(static_cast<size_t>(batch_size))
        , m_wake_coordinator(m_sleeping, m_wakeup_pending)
        , m_core(m_worker, static_cast<size_t>(batch_size))
        , m_io_engine(reactor_capacity, m_last_error_code)
        , m_batch_size(batch_size)
    {
        m_worker.close_resume_admission();
    }

public:
    /**
     * @brief 替换调度器的定时器管理器
     * @param manager 新的时间轮定时器管理器（右值引用）
     * @return 无返回值
     * @details 用于自定义时间轮配置（wheel_size、tick_duration）以适应不同的超时场景
     * @note 应在调度器启动前调用，避免运行时替换导致定时器丢失
     * @example
     * ```cpp
     * // 创建适合短超时场景的时间轮（60秒范围，1秒精度）
     * TimingWheelTimerManager manager(60, 1000000000ULL);
     * scheduler->replace_timer_manager(std::move(manager));
     * ```
     */
    void replace_timer_manager(TimingWheelTimerManager&& manager) {
        m_timer_manager = std::move(manager);
    }


    /**
     * @brief 在 owner 线程上直接向本地时间轮注册帧内联裸定时器（零堆分配、零 shared_ptr）
     * @param timer 非空裸定时器指针
     * @return true 已加入本地时间轮或已触发；false 失败
     */
    bool add_raw_timer(Timer* timer) {
        return detail::current_scheduler() == this && m_timer_manager.push_raw(timer);
    }

    /**
     * @brief 跨线程唤醒后端的阻塞 poll。
     * @return 无返回值
     */
    void notify() { m_io_engine.notify(); }

    /**
     * @brief 以下注册操作只允许 owner 线程访问；结果原样交回 awaitable。
     * @param controller IO 控制器
     * @return 1=立即完成，0=已登记，负数=错误；close/remove 的 0 表示成功。
     */
    /**
     * @brief accept；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_accept(IOController* controller) { return m_io_engine.add_accept(controller); }
    /**
     * @brief connect；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_connect(IOController* controller) { return m_io_engine.add_connect(controller); }
    /**
     * @brief recv；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_recv(IOController* controller) { return m_io_engine.add_recv(controller); }
    /**
     * @brief send；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_send(IOController* controller) { return m_io_engine.add_send(controller); }
    /**
     * @brief readv；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_readv(IOController* controller) { return m_io_engine.add_readv(controller); }
    /**
     * @brief writev；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_writev(IOController* controller) { return m_io_engine.add_writev(controller); }
    /**
     * @brief close；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_close(IOController* controller) { return m_io_engine.add_close(controller); }
    /**
     * @brief 文件读取；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_file_read(IOController* controller) { return m_io_engine.add_file_read(controller); }
    /**
     * @brief 文件写入；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_file_write(IOController* controller) { return m_io_engine.add_file_write(controller); }
    /**
     * @brief recvfrom；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_recv_from(IOController* controller) { return m_io_engine.add_recv_from(controller); }
    /**
     * @brief sendto；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_send_to(IOController* controller) { return m_io_engine.add_send_to(controller); }
    /**
     * @brief 文件监控；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_file_watch(IOController* controller) { return m_io_engine.add_file_watch(controller); }
    /**
     * @brief sendfile；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_send_file(IOController* controller) { return m_io_engine.add_send_file(controller); }
    /**
     * @brief 组合式序列；返回后端结果。
     * @param controller IO 控制器
     * @return int 操作结果
     */
    int add_sequence(IOController* controller) { return m_io_engine.add_sequence(controller); }
    /**
     * @brief 撤销指定槽位的注册；返回后端结果。
     * @param controller IO 控制器
     * @param slot 要撤销的读写槽位
     * @return int 操作结果
     */
    int remove(IOController* controller, IOController::Index slot) {
        return m_io_engine.remove(controller, slot);
    }

    /**
     * @brief 内部后端最近一次错误；无错误时为空。
     * @return std::optional<IOError> 结果，含义见函数说明
     */
    std::optional<IOError> last_error() const { return detail::load_backend_error(m_last_error_code); }

protected:
    // 具体调度器析构前先 stop，保证 reactor/队列直到工作线程退出后才析构。
    ~IOSchedulerBase() = default;

    std::expected<void, IOError> start_impl()
    {
        std::lock_guard<std::mutex> lock(m_lifecycle_mutex);
        // 仅第一次启动前允许直接预装时间轮。与预装互斥，停止排空时保持关闭。
        auto state = TimerAdmission::kInitial;
        if (!m_timer_admission.compare_exchange_strong(state, TimerAdmission::kStarted,
                                                       std::memory_order_acq_rel) &&
            state == TimerAdmission::kPreloading) {
            return std::unexpected(IOError(kNotReady, 0));
        }
        if (m_running.exchange(true, std::memory_order_acq_rel)) { return {}; }
        m_last_error_code.store(0, std::memory_order_release);
        if (!m_worker.reopen_resume_admission()) {
            m_running.store(false, std::memory_order_release);
            return std::unexpected(IOError(kNotReady, 0));
        }
        try {
            std::promise<std::expected<void, IOError>> thread_ready;
            auto ready = thread_ready.get_future();
            m_thread = std::thread([this, thread_ready = std::move(thread_ready)]() mutable {
                detail::SchedulerThreadScope scheduler_thread_scope(this);
                this->m_threadId = std::this_thread::get_id();
                this->m_timer_manager.bind_current_thread();
                // 沿用现有亲和性行为；先绑核再初始化 reactor，使 io_uring SINGLE_ISSUER 环与缓冲池落在工作线程本地 NUMA 节点。
                (void)this->apply_configured_affinity();
                const auto engine_ready = m_io_engine.start();
                if (!engine_ready) {
                    thread_ready.set_value(std::unexpected(engine_ready.error()));
                    return;
                }
                thread_ready.set_value({});
                event_loop();
            });
            const auto reactor_ready = ready.get();
            if (!reactor_ready) {
                if (m_thread.joinable()) {
                    m_thread.join();
                }
                m_worker.close_resume_admission();
                m_running.store(false, std::memory_order_release);
                return std::unexpected(reactor_ready.error());
            }
            return {};
        } catch (...) {
            if (m_thread.joinable()) {
                m_thread.join();
            }
            m_worker.close_resume_admission();
            m_running.store(false, std::memory_order_release);
            return std::unexpected(IOError(kNotReady, ENOMEM));
        }
    }

    void stop_impl()
    {
        std::lock_guard<std::mutex> lock(m_lifecycle_mutex);
        m_worker.close_resume_admission();
        if (!m_running.exchange(false, std::memory_order_acq_rel)) { return; }
        m_wake_coordinator.force_wake([this]() { notify(); });
        if (m_thread.joinable()) { m_thread.join(); }
        m_timer_manager.bind_current_thread();
    }

    bool schedule_impl(TaskRef task) noexcept
    {
        if (!this->bind_task(task)) { return false; }
        return schedule_to_owner(std::move(task), SchedulePolicy::kNormal);
    }

    bool schedule_resume_impl(TaskRef task) noexcept
    {
        if (!this->bind_task(task)) { return false; }
        return schedule_to_owner(std::move(task), SchedulePolicy::kResume);
    }

    bool schedule_ready_entry_impl(detail::ReadyEntry& entry) noexcept
    {
        if (!entry.is_valid() || detail::ready_entry_scheduler(entry) != this) { return false; }
        return schedule_to_owner(std::move(entry), SchedulePolicy::kNormal);
    }

    bool schedule_deferred_impl(TaskRef task) noexcept
    {
        if (!this->bind_task(task)) { return false; }
        return schedule_to_owner(std::move(task), SchedulePolicy::kDeferred);
    }

    bool schedule_immediately_impl(TaskRef task) noexcept
    {
        if (!this->bind_task(task)) { return false; }
        this->resume(task);
        return true;
    }

    /**
     * @brief 注册定时器
     * @details 添加任务量不大且数量不是特别多的定时任务，如IO超时，sleep等
     * @param timer 定时器共享指针
     * @return true 定时器已加入当前调度器的时间轮；false 插入失败
     */
    bool add_timer_impl(Timer::ptr timer) {
        if (detail::current_scheduler() == this) {
            return m_timer_manager.push(std::move(timer));
        }
        if (m_running.load(std::memory_order_acquire)) {
            return detail::add_timer_cross_thread_fallback(std::move(timer));
        }
        auto state = TimerAdmission::kInitial;
        if (!m_timer_admission.compare_exchange_strong(state, TimerAdmission::kPreloading,
                                                       std::memory_order_acq_rel)) {
            return false;
        }
        const bool added = m_timer_manager.push(std::move(timer));
        m_timer_admission.store(TimerAdmission::kInitial, std::memory_order_release);
        return added;
    }

    /**
     * @brief epoll / kqueue 纳秒 poll 接口的等待超时
     *
     * 空轮使用 idle 上限，非空轮等到下一个到期槽位或非空级联点的 tick 边界，
     * 空 tick 不唤醒；统一在纳秒域应用通用毫秒上限。
     * @return 轮询等待上限，单位为纳秒
     */
    uint64_t scheduler_poll_timeout_nanoseconds() const noexcept {
        constexpr uint64_t kNsPerMs = 1'000'000ULL;
        const uint64_t max_ns =
            static_cast<uint64_t>(GALAY_KERNEL_IO_POLL_TIMEOUT_MAX_MS) * kNsPerMs;
        uint64_t ns = m_timer_manager.empty()
            ? static_cast<uint64_t>(GALAY_KERNEL_IO_POLL_IDLE_TIMEOUT_MS) * kNsPerMs
            : m_timer_manager.ns_to_next_event();
        return std::min(max_ns, ns);
    }

    /**
     * @brief io_uring 完成等待的纳秒上限。
     * @return io_uring 完成等待上限，单位为纳秒
     * @details io_uring 的有效等待时间还会受空闲轮 50ms 默认值影响，最终
     *          取时间轮边界与 GALAY_KERNEL_IO_POLL_WAIT_MAX_NS 的较小值。
     */
    uint64_t scheduler_poll_timeout_io_uring_nanoseconds() const noexcept {
        return std::min<uint64_t>(scheduler_poll_timeout_nanoseconds(),
                                  GALAY_KERNEL_IO_POLL_WAIT_MAX_NS);
    }
    IOReadyQueue m_worker;
    TimingWheelTimerManager m_timer_manager{GALAY_KERNEL_TIMER_WHEEL_TICK_NS};
    std::thread m_thread;
    std::atomic<uint64_t> m_last_error_code{0};
    std::atomic<bool> m_sleeping{true};
    std::atomic<bool> m_wakeup_pending{false};
    WakeCoordinator m_wake_coordinator;
    SchedulerCore m_core;
    IoEngine m_io_engine;
    int m_batch_size;
    std::atomic<bool> m_running{false};
    enum class TimerAdmission : uint8_t { kInitial, kPreloading, kStarted };
    std::atomic<TimerAdmission> m_timer_admission{TimerAdmission::kInitial};

private:
    std::mutex m_lifecycle_mutex;
    enum class SchedulePolicy {
        kNormal,
        kResume,
        kDeferred,
    };

    template <typename Work>
    bool schedule_to_owner(Work&& work, SchedulePolicy policy) noexcept
    {
        if (detail::current_scheduler() == this) {
            if (policy == SchedulePolicy::kDeferred) {
                return m_worker.schedule_local_deferred(std::forward<Work>(work));
            }
            return m_worker.schedule_local(std::forward<Work>(work));
        }
        if constexpr (std::is_same_v<std::remove_cvref_t<Work>, TaskRef>) {
            if (policy == SchedulePolicy::kResume) {
                return wake_after_injection(
                    m_worker.schedule_resume(std::forward<Work>(work)));
            }
        }
        return wake_after_injection(
            m_worker.schedule_injected(std::forward<Work>(work)));
    }

    bool wake_after_injection(std::optional<bool> queue_was_empty) noexcept
    {
        if (!queue_was_empty) { return false; }
        // 返回值只表示唤醒是否合并；成功入队的任务始终已被接纳。
        (void)m_wake_coordinator.request_wake(*queue_was_empty, [this]() { notify(); });
        return true;
    }

    void drain_owner_work_after_stop(Derived& backend)
    {
        // 先排空时间轮以断开内联/共享定时器的 Waker 自引用环，再唤醒所有挂起的
        // accept 与非 accept IO awaitable（注入 kClosed），防止停机时残留协程泄漏或死锁。
        m_timer_manager.clear();
        m_io_engine.stop_accepts();
        m_io_engine.stop_non_accepts();
        while (m_core.has_pending_work()) {
            const auto ran = m_core.run_ready_pass(
                [this](TaskRef& task) { this->resume(task); },
                [this](size_t drained) { m_wake_coordinator.on_remote_collected(drained); });
            if (ran == 0) { break; }
            backend.flush_backend();
        }
        m_timer_manager.clear();
    }

    void event_loop()
    {
        auto& backend = static_cast<Derived&>(*this);
        detail::run_io_scheduler_event_loop(
            m_running, m_core, m_timer_manager, m_wake_coordinator,
            static_cast<size_t>(m_batch_size),
            [this](TaskRef& task) { this->resume(task); },
            [&backend](bool non_blocking) { backend.poll_backend(non_blocking); },
            [&backend]() { backend.flush_backend(); });
        drain_owner_work_after_stop(backend);
    }
};

} // namespace galay::kernel
#endif
