/** @file eal.h
 *  @brief 进程级 EAL 所有权。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 进程只允许一次成功初始化；在所有其他 DPDK 资源销毁后关闭。
 */
#ifndef GALAY_DPDK_CORE_EAL_H
#define GALAY_DPDK_CORE_EAL_H

#include "../common/config.h"
#include "../common/error.h"

namespace galay::dpdk {

/// @brief 持有进程级 EAL 清理责任的句柄，只能移动构造，不能复制。
class Eal {
public:
    /** @brief 在创建任何 DPDK I/O 资源前初始化 EAL。
     *  @param config EAL 选项，不包含程序名。
     *  @return 成功返回 EAL 所有者；失败返回参数或初始化错误。
     *  @note 启动阶段调用；进程中一旦成功，包括 close 后，不可再次初始化。
     */
    static std::expected<Eal, DpdkError> init(const EalConfig& config);

    /// @brief 转移清理责任，源对象不再清理 EAL。
    Eal(Eal&& other) noexcept;
    /// @brief 禁止覆盖已有句柄，EAL 清理责任只能通过移动构造转移。
    Eal& operator=(Eal&&) = delete;
    /// @brief 尚未显式关闭时清理 EAL；析构失败仅作诊断报告。
    ~Eal();

    /** @brief 在所有其他 DPDK 资源销毁后清理 EAL。
     *  @return 成功或无需清理时返回空值；失败返回 kEalCleanupFailed。
     *  @note 调用底层清理后，不论结果如何，此对象均不会重复清理。
     */
    std::expected<void, DpdkError> close() noexcept;

private:
    /// @brief 根据 active 标记记录本句柄是否负责清理 EAL，不调用初始化接口。
    explicit Eal(bool active) noexcept : m_active(active) {}

    bool m_active;
};

} // namespace galay::dpdk

#endif
