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

class Eal {
public:
    static std::expected<Eal, DpdkError> init(const EalConfig& config);

    Eal(Eal&& other) noexcept;
    Eal& operator=(Eal&&) = delete;
    ~Eal();

    std::expected<void, DpdkError> close() noexcept;

private:
    explicit Eal(bool active) noexcept : m_active(active) {}

    bool m_active;
};

} // namespace galay::dpdk

#endif
