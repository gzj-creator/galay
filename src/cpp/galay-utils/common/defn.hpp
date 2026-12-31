/**
 * @file defn.hpp
 * @brief 公共类型定义和无异常存储分配辅助
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 定义常用整数/浮点/字符串/函数类型别名与无异常原始对象构造辅助。
 */

#ifndef GALAY_UTILS_DEFN_HPP
#define GALAY_UTILS_DEFN_HPP

#include "cache_line.hpp"

#include <cstdint>
#include <cstddef>
#include <memory>
#include <new>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace galay::utils {

/// 通用类型别名
using i8  = int8_t;
using i16 = int16_t;
using i32 = int32_t;
using i64 = int64_t;

using u8  = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;

using f32 = float;
using f64 = double;

using usize = size_t;
using isize = ptrdiff_t;

/// 函数类型别名
template<typename T>
using Func = std::function<T>;

/// 字符串类型别名
using String = std::string;
using StringView = std::string_view;

/// 平台相关的短时 CPU 自旋提示（不阻塞线程、不主动让出时间片）
inline void cpu_pause() noexcept {
#if defined(_MSC_VER)
    YieldProcessor();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__APPLE__) && defined(__aarch64__)
    __asm__ __volatile__("isb" ::: "memory");
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}

/// 统一的 SSL Socket 类型特征（由 galay-ssl 头文件按需特化，避免 HTTP/HTTP2/WS 重复定义）
template<typename T>
struct IsSslSocket : std::false_type {};

template<typename T>
inline constexpr bool is_ssl_socket_v = IsSslSocket<T>::value;

} // namespace galay::utils

#endif // GALAY_UTILS_DEFN_HPP
