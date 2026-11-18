#ifndef GALAY_DPDK_MODULE_PRELUDE_H
#define GALAY_DPDK_MODULE_PRELUDE_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>

#if defined(GALAY_DPDK_HAS_IO)
#include <atomic>
#include <cerrno>
#include <concepts>
#include <string>
#include <vector>
#include <rte_cycles.h>
#include <rte_mbuf.h>
#include <rte_pause.h>
#include <rte_thread.h>
#endif

#endif
