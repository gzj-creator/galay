/** @file galay_dpdk.cppm
 *  @brief galay.dpdk 的 C++ 模块入口。
 *  @details 始终导出报文协议与 TCP 核心，启用 DPDK I/O 时才导出队列和端点接口。
 */
module;
#include "module_prelude.hpp"

export module galay.dpdk;

export extern "C++" {
#include "../common/binary.h"
#include "../common/checksum.h"
#include "../protocol/ethernet.h"
#include "../protocol/ipv4.h"
#include "../protocol/tcp.h"
#include "../protocol/udp.h"
#include "../stack/arp.h"
#include "../stack/icmp.h"
#include "../tcp/stack.h"

#if defined(GALAY_DPDK_HAS_IO)
#include "../common/config.h"
#include "../common/error.h"
#include "../core/eal.h"
#include "../core/mbuf.h"
#include "../core/mempool.h"
#include "../core/port.h"
#include "../core/queue_context.h"
#include "../core/poll_thread.h"
#include "../core/poll_loop.h"
#include "../stack/ipv4_router.h"
#include "../tcp/endpoint.h"
#endif
}
