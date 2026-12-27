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

inline void* allocate_nothrow_storage(std::size_t size, std::size_t alignment) noexcept {
    if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
        return ::operator new(size, std::align_val_t{alignment}, std::nothrow);
    }
    return ::operator new(size, std::nothrow);
}

template<typename T, typename... Args>
[[nodiscard]] T* make_raw_nothrow(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
    void* storage = allocate_nothrow_storage(sizeof(T), alignof(T));
    if (storage == nullptr) {
        return nullptr;
    }
    return std::construct_at(static_cast<T*>(storage), std::forward<Args>(args)...);
}

} // namespace galay::utils

#endif // GALAY_UTILS_DEFN_HPP
