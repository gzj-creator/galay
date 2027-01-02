/**
 * @file kernel_config.h
 * @brief galay-kernel 运行时可调参数宏集中定义
 * @author galay-kernel
 *
 * @details 集中存放影响运行时行为的数值型调优宏，统一在此调整，
 *          避免散落在各实现文件中。均带 #ifndef 保护，允许编译期外部覆盖。
 */

#ifndef GALAY_KERNEL_CONFIG_H
#define GALAY_KERNEL_CONFIG_H

#include <cstddef>

// 后端选择是 kernel 的编译配置，所有内部头统一从本文件取得。
#if defined(__linux__)
#if defined(USE_EPOLL) && defined(USE_IOURING)
#error "USE_EPOLL 和 USE_IOURING 同时定义。请只选择一个后端。"
#endif
#if !defined(USE_EPOLL) && !defined(USE_IOURING)
#if defined(GALAY_KERNEL_FEATURE_ENABLED)
// mcpp 的 feature 宏会传给依赖方，build.mcpp 的默认宏只作用于本包。
#define USE_EPOLL
#else
#error "未定义 Linux 后端宏。请启用 mcpp 的 kernel 或 backend-io-uring feature。"
#endif
#endif
#elif defined(__APPLE__)
#ifndef USE_KQUEUE
#define USE_KQUEUE
#endif
#ifndef O_EVTONLY
#define O_EVTONLY 0x8000
#endif
#endif

// Galay 单向控制 common/poller 后端可见性（common/poller 自身不感知任何 Galay 宏）。
#if defined(USE_EPOLL)
#ifndef POLLER_DISABLE_URING
#define POLLER_DISABLE_URING 1
#endif
#ifndef POLLER_DISABLE_KQUEUE
#define POLLER_DISABLE_KQUEUE 1
#endif
#elif defined(USE_IOURING)
#ifndef POLLER_DISABLE_EPOLL
#define POLLER_DISABLE_EPOLL 1
#endif
#ifndef POLLER_DISABLE_KQUEUE
#define POLLER_DISABLE_KQUEUE 1
#endif
#elif defined(USE_KQUEUE)
#ifndef POLLER_DISABLE_URING
#define POLLER_DISABLE_URING 1
#endif
#ifndef POLLER_DISABLE_EPOLL
#define POLLER_DISABLE_EPOLL 1
#endif
#endif

// io_uring 能力宏必须和后端选择、liburing 版本在同一个配置入口解析。
#if defined(USE_IOURING)
#include <liburing.h>
#ifdef BLOCK_SIZE
#undef BLOCK_SIZE
#endif
#if IO_URING_VERSION_MAJOR > 2 || \
    (IO_URING_VERSION_MAJOR == 2 && IO_URING_VERSION_MINOR >= 2)
#define GALAY_HAS_IO_URING_RECVMSG_MULTISHOT 1
#else
#define GALAY_HAS_IO_URING_RECVMSG_MULTISHOT 0
#endif
#endif

/**
 * @def GALAY_KERNEL_HAS_LINUX_MEMBARRIER
 * @brief 当前平台是否提供 Linux membarrier 头文件。
 */
#if defined(__linux__) && __has_include(<linux/membarrier.h>)
#define GALAY_KERNEL_HAS_LINUX_MEMBARRIER 1
#else
#define GALAY_KERNEL_HAS_LINUX_MEMBARRIER 0
#endif

/**
 * @def GALAY_RUNTIME_SCHEDULER_COUNT_AUTO
 * @brief Runtime 自动按 CPU 数量推导 scheduler 数量的哨兵值。
 */
#ifndef GALAY_RUNTIME_SCHEDULER_COUNT_AUTO
#define GALAY_RUNTIME_SCHEDULER_COUNT_AUTO static_cast<size_t>(-1)
#endif

/**
 * @def GALAY_KERNEL_TIMER_WHEEL_TICK_NS
 * @brief IOScheduler 时间轮默认 tick 粒度（纳秒）
 *
 * 决定 IO 超时（.timeout()）与本地 sleep() 的触发精度上界：定时器在到期后的
 * 下一个 tick 边界触发，不会提前，晚到不超过一个 tick 加事件循环唤醒延迟（默认 1µs）。
 * 事件循环按下一个到期槽位等待，空 tick 不唤醒，细 tick 不增加空闲开销。
 */
#ifndef GALAY_KERNEL_TIMER_WHEEL_TICK_NS
#define GALAY_KERNEL_TIMER_WHEEL_TICK_NS 1000ULL
#endif

/**
 * @def GALAY_KERNEL_IO_POLL_IDLE_TIMEOUT_MS
 * @brief 时间轮为空时事件循环 poll 的空闲阻塞上限（毫秒）
 *
 * epoll/kqueue 使用该值作为空轮等待上限；io_uring 还会与
 * GALAY_KERNEL_IO_POLL_WAIT_MAX_NS 取最小值。
 */
#ifndef GALAY_KERNEL_IO_POLL_IDLE_TIMEOUT_MS
#define GALAY_KERNEL_IO_POLL_IDLE_TIMEOUT_MS 50
#endif

/**
 * @def GALAY_KERNEL_IO_POLL_TIMEOUT_MAX_MS
 * @brief 非空轮 poll 超时上限（毫秒）
 */
#ifndef GALAY_KERNEL_IO_POLL_TIMEOUT_MAX_MS
#define GALAY_KERNEL_IO_POLL_TIMEOUT_MAX_MS 1000
#endif

/**
 * @def GALAY_KERNEL_IO_POLL_WAIT_MAX_NS
 * @brief io_uring 完成等待的绝对上限（纳秒）。
 *
 * io_uring 最终等待时间取时间轮推导值、GALAY_KERNEL_IO_POLL_TIMEOUT_MAX_MS 与本上限
 * 三者中的最小值；epoll 与 kqueue 只受 GALAY_KERNEL_IO_POLL_TIMEOUT_MAX_MS 约束。
 */
#ifndef GALAY_KERNEL_IO_POLL_WAIT_MAX_NS
#define GALAY_KERNEL_IO_POLL_WAIT_MAX_NS 10000000ULL
#endif

/**
 * @def GALAY_KERNEL_TIMER_SCHEDULER_TICK_NS
 * @brief 全局 TimerScheduler 时间轮的 tick 粒度（纳秒）
 *
 * 定时器线程按下一事件阻塞，空 tick 不唤醒，细 tick 不增加空闲开销。截止时刻
 * 向上取整到 tick 边界：粗 tick 下周期性 sleep 会锁相到边界上，每次晚约一个 tick。
 * 1µs 时第 2 层级联点距到期不足 256µs，最后一次阻塞等待很短，受内核定时器
 * 合并（leeway/timer slack）的影响也小。
 */
#ifndef GALAY_KERNEL_TIMER_SCHEDULER_TICK_NS
#define GALAY_KERNEL_TIMER_SCHEDULER_TICK_NS 1000ULL
#endif

/**
 * @def GALAY_KERNEL_TIMER_SCHEDULER_WAIT_MAX_MS
 * @brief 时间轮非空时 TimerScheduler 线程单次阻塞等待的上限（毫秒）
 *
 * 定时器线程等到下一个到期槽位或非空级联点；提交更早的定时器会提前唤醒它。
 * 该上限保证待处理队列定期排空、已取消的长定时器被渐进扫描回收；时间轮为空时
 * 不设上限，空闲不唤醒。
 */
#ifndef GALAY_KERNEL_TIMER_SCHEDULER_WAIT_MAX_MS
#define GALAY_KERNEL_TIMER_SCHEDULER_WAIT_MAX_MS 50
#endif

/**
 * @def GALAY_SCHEDULER_MAX_EVENTS
 * @brief 调度器单次 poll 处理的最大事件数
 */
#ifndef GALAY_SCHEDULER_MAX_EVENTS
#define GALAY_SCHEDULER_MAX_EVENTS 1024
#endif

/**
 * @def GALAY_SCHEDULER_BATCH_SIZE
 * @brief 调度器单批恢复的协程批量大小
 */
#ifndef GALAY_SCHEDULER_BATCH_SIZE
#define GALAY_SCHEDULER_BATCH_SIZE 256
#endif

/**
 * @def GALAY_SCHEDULER_QUEUE_DEPTH
 * @brief io_uring 提交/完成队列深度
 */
#ifndef GALAY_SCHEDULER_QUEUE_DEPTH
#define GALAY_SCHEDULER_QUEUE_DEPTH 4096
#endif

/**
 * @def GALAY_KERNEL_TIMEOUT_TIMER_POOL_MAX_CACHED
 * @brief 每个调度线程本地 TimeoutTimer 池最多缓存的对象数
 */
#ifndef GALAY_KERNEL_TIMEOUT_TIMER_POOL_MAX_CACHED
#define GALAY_KERNEL_TIMEOUT_TIMER_POOL_MAX_CACHED 4096
#endif

#endif  // GALAY_KERNEL_CONFIG_H
