/** @file app.h
 *  @brief 调用线程上的单端口、单队列 DPDK 应用入口。
 */
#ifndef GALAY_DPDK_CORE_APP_H
#define GALAY_DPDK_CORE_APP_H

#include "poll_loop.h"

#include <atomic>
#include <stop_token>
#include <utility>

namespace galay::dpdk {

struct AppConfig {
    EalConfig eal{};
    PortConfig port{};
    MempoolConfig pool{};
    /// @brief 执行应用的 Linux CPU 编号。必须属于调用线程原有的亲和性掩码。
    int cpu = -1;
    uint16_t rx_burst = 32;
    uint16_t tx_burst = 32;
    uint16_t rx_prefetch = 4;
    /// @brief 连续空轮达到该数量时执行 rte_pause；0 禁用暂停提示。
    uint32_t idle_pause_every = 1;
};

namespace detail {

using AppRun = std::expected<void, DpdkError> (*)(void*, Port&, QueueContext&, const std::atomic<bool>&);
std::expected<void, DpdkError> run_app_resources(const AppConfig& config, std::stop_token stop,
                                               void* app_run, AppRun run);

} // namespace detail

/** @brief 初始化进程级 EAL，在调用线程构造、运行并销毁一个应用。
 *  @details App 实现 PacketHandler，可提供 on_start(Port&, QueueContext&) 返回
 *  std::expected<void, DpdkError>。它在绑核后、轮询前调用。回调在队列线程执行。
 *  已请求停止时直接返回。成功初始化 EAL 后，同一进程不能再次启动此入口。
 *  应用应在销毁前归还对外借出的 mbuf。若关闭时仍有借用或端口未能关闭，返回错误，
 *  仍在使用的 DPDK 资源保留至进程退出。
 */
template <PacketHandler App, typename... Args>
    requires std::constructible_from<App, Args...>
std::expected<void, DpdkError> run_app(const AppConfig& config, std::stop_token stop, Args&&... args) {
    auto run = [&](Port& port, QueueContext& context, const std::atomic<bool>& stopping)
        -> std::expected<void, DpdkError> {
        App app = App(std::forward<Args>(args)...);
        if constexpr (requires { app.on_start(port, context); }) {
            static_assert(std::same_as<decltype(app.on_start(port, context)), std::expected<void, DpdkError>>);
            auto started = app.on_start(port, context);
            if (!started) {
                return std::unexpected(started.error());
            }
        }
        PollLoop loop{app, context,
                      {.rx_burst = config.rx_burst,
                       .rx_prefetch = config.rx_prefetch,
                       .idle_pause_every = config.idle_pause_every}};
        return loop.run_bound(stopping);
    };
    return detail::run_app_resources(config, std::move(stop), &run,
        [](void* app_run, Port& port, QueueContext& context, const std::atomic<bool>& stopping) {
            return (*static_cast<decltype(run)*>(app_run))(port, context, stopping);
        });
}

} // namespace galay::dpdk

#endif
