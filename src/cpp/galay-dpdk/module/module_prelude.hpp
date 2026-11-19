/** @file module_prelude.hpp
 *  @brief 在全局模块片段引入标准库和 DPDK 头文件，再导出 Galay 声明。
 */
#ifndef GALAY_DPDK_MODULE_PRELUDE_H
#define GALAY_DPDK_MODULE_PRELUDE_H

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <deque>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#if defined(GALAY_DPDK_HAS_IO)
#include <atomic>
#include <cerrno>
#include <string>
#include <rte_cycles.h>
#include <rte_mbuf.h>
#include <rte_pause.h>
#include <rte_thread.h>
#endif

#endif
