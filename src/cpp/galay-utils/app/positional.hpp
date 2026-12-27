/**
 * @file positional.hpp
 * @brief 命名位置参数定义
 * @author galay-utils
 * @version 1.0.0
 *
 * @details `Positional<T>` 让位置参数拥有名称、类型与帮助描述，
 *          `many()` 模式吞掉剩余全部位置参数。
 */

#ifndef GALAY_UTILS_APP_POSITIONAL_HPP
#define GALAY_UTILS_APP_POSITIONAL_HPP

#include "arg.hpp"

namespace galay::utils {

/**
 * @brief 命名位置参数
 * @tparam T 取值类型
 */
template<typename T>
class Positional final : public detail::TypedArgBase<T, Positional<T>> {
public:
    Positional(std::string name, std::string description)
        : detail::TypedArgBase<T, Positional<T>>(std::move(name), '\0', std::move(description)) {}

    /// 吞掉剩余全部位置参数
    /// @param value 是否启用该选项
    /// @return 当前对象引用
    Positional& many(bool value = true) {
        this->set_multi(value);
        return *this;
    }

    [[nodiscard]] bool is_flag() const noexcept override { return false; }

    std::expected<void, std::string> assign_flag(bool) override {
        return std::unexpected(std::string("positional argument requires a value"));
    }
};

} // namespace galay::utils

#endif // GALAY_UTILS_APP_POSITIONAL_HPP
