/**
 * @file defn.hpp
 * @brief 公共类型定义和平台检测宏
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 定义平台检测宏、架构检测宏、编译器检测宏、常用类型别名、
 *          智能指针别名、不可拷贝/不可移动基类和单例基类等基础设施。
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

/// 智能指针别名
template<typename T>
using UniquePtr = std::unique_ptr<T>;

template<typename T>
using SharedPtr = std::shared_ptr<T>;

template<typename T>
using WeakPtr = std::weak_ptr<T>;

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

/**
 * @brief 不可拷贝基类
 * @details 继承此类的对象不可被拷贝构造和拷贝赋值。
 */
class NonCopyable {
protected:
    NonCopyable() = default;
    ~NonCopyable() = default;

    NonCopyable(const NonCopyable&) = delete;
    NonCopyable& operator=(const NonCopyable&) = delete;
};

/**
 * @brief 不可移动基类
 * @details 继承此类的对象不可被移动构造和移动赋值。
 */
class NonMovable {
protected:
    NonMovable() = default;
    ~NonMovable() = default;

    NonMovable(NonMovable&&) = delete;
    NonMovable& operator=(NonMovable&&) = delete;
};

/**
 * @brief 单例基类
 * @details 继承此类的对象将获得线程安全的单例模式。
 * @tparam T 单例类型
 */
template<typename T>
class Singleton : public NonCopyable, public NonMovable {
public:
    /**
     * @brief 获取单例实例
     * @return 单例的引用
     */
    static T& instance() {
        static T instance;
        return instance;
    }

protected:
    Singleton() = default;
    ~Singleton() = default;
};

} // namespace galay::utils

#endif // GALAY_UTILS_DEFN_HPP
