/**
 * @file arg.hpp
 * @brief 类型安全的命令行选项与位置参数定义
 * @author galay-utils
 * @version 1.0.0
 *
 * @details `Opt<T>` 在编译期确定类型，解析后可直接 `value()` 取值，
 *          也可 `bind(&var)` 让解析结果自动写回外部变量。
 */

#ifndef GALAY_UTILS_APP_ARG_HPP
#define GALAY_UTILS_APP_ARG_HPP

#include "value.hpp"

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace galay::utils {

/// 选项与位置参数的公共接口，供解析器以类型无关方式驱动
class ArgBase {
public:
    ArgBase(std::string name, char shortName, std::string description)
        : m_name(std::move(name))
        , m_description(std::move(description))
        , m_shortName(shortName) {}

    ArgBase(const ArgBase&) = delete;
    ArgBase& operator=(const ArgBase&) = delete;
    virtual ~ArgBase() = default;

    [[nodiscard]] const std::string& name() const noexcept { return m_name; }
    [[nodiscard]] const std::string& description() const noexcept { return m_description; }
    [[nodiscard]] char short_name() const noexcept { return m_shortName; }
    [[nodiscard]] bool is_required() const noexcept { return m_required; }
    [[nodiscard]] bool is_set() const noexcept { return m_set; }

    /// 是否为标志位（无需取值）
    /// @return 满足所检查条件时返回 true，否则返回 false
    [[nodiscard]] virtual bool is_flag() const noexcept = 0;
    /// 是否可重复出现并累积多个取值
    /// @return 满足所检查条件时返回 true，否则返回 false
    [[nodiscard]] virtual bool is_multi() const noexcept = 0;
    /// 帮助输出中的类型名
    /// @return 处理后的 std::string_view 结果
    [[nodiscard]] virtual std::string_view type_name() const noexcept = 0;
    /// 帮助输出中的默认值文本，空表示无默认值
    /// @return 处理后的 std::string 结果
    [[nodiscard]] virtual std::string default_text() const = 0;
    /// 候选取值集合，空表示不限制
    /// @return const std::vector<std::string>& 只读引用
    [[nodiscard]] virtual const std::vector<std::string>& choices() const noexcept = 0;
    /// 从文本解析并写入，失败返回原因
    /// @param text 文本
    /// @return 成功时返回空值，失败时返回 std::string 错误
    virtual std::expected<void, std::string> assign(std::string_view text) = 0;
    /// 标志位赋值，`negated` 为 `--no-xxx` 形式
    /// @param negated 是否取反
    /// @return 成功时返回空值，失败时返回 std::string 错误
    virtual std::expected<void, std::string> assign_flag(bool negated) = 0;
    /// 解析开始前重置为初始状态
    /// @return 无返回值
    virtual void reset() = 0;
    /// 解析结束后把最终值同步到绑定变量
    /// @return 无返回值
    virtual void flush() const = 0;

protected:
    void mark_set() noexcept { m_set = true; }
    void clear_set() noexcept { m_set = false; }

    std::string m_name;
    std::string m_description;
    char m_shortName{'\0'};
    bool m_required{false};
    bool m_set{false};
};

namespace detail {

template<typename T, typename Derived>
class TypedArgBase : public ArgBase {
public:
    using ValueType = T;

    TypedArgBase(std::string name, char shortName, std::string description)
        : ArgBase(std::move(name), shortName, std::move(description)) {}

    /// 设置默认值
    Derived& def(T value) {
        m_default = std::move(value);
        m_value = *m_default;
        return derived();
    }

    /// 标记为必选
    Derived& required(bool value = true) {
        m_required = value;
        return derived();
    }

    /// 限定候选取值集合
    Derived& choices(std::vector<std::string> values) {
        m_choices = std::move(values);
        return derived();
    }

    /// 绑定外部变量，解析完成后自动写回
    Derived& bind(T* target) {
        m_bound = target;
        return derived();
    }

    /// 绑定外部 vector，多值模式下写回全部取值
    Derived& bind_all(std::vector<T>* target) {
        m_bound_all = target;
        return derived();
    }

    /// 取当前值：命令行未提供时为默认值
    [[nodiscard]] const T& value() const noexcept { return m_value; }
    /// 取全部取值，多值模式下包含多个元素
    [[nodiscard]] const std::vector<T>& values() const noexcept { return m_values; }

    [[nodiscard]] bool is_multi() const noexcept override { return m_multi; }
    [[nodiscard]] std::string_view type_name() const noexcept override { return CliValue<T>::type_name(); }
    [[nodiscard]] const std::vector<std::string>& choices() const noexcept override { return m_choices; }

    [[nodiscard]] std::string default_text() const override {
        if (!m_default.has_value()) {
            return {};
        }
        return CliValue<T>::to_string(*m_default);
    }

    std::expected<void, std::string> assign(std::string_view text) override {
        auto parsed = CliValue<T>::parse(text);
        if (!parsed) {
            return std::unexpected(std::move(parsed.error()));
        }
        if (!m_choices.empty()) {
            const std::string normalized = CliValue<T>::to_string(*parsed);
            bool allowed = false;
            for (const auto& choice : m_choices) {
                if (choice == normalized || choice == text) {
                    allowed = true;
                    break;
                }
            }
            if (!allowed) {
                return std::unexpected(std::string("not in choices"));
            }
        }
        store(std::move(*parsed));
        return {};
    }

    void reset() override {
        clear_set();
        m_values.clear();
        m_value = m_default.value_or(T{});
    }

    void flush() const override {
        if (m_bound != nullptr) {
            *m_bound = m_value;
        }
        if (m_bound_all != nullptr) {
            *m_bound_all = m_values;
        }
    }

protected:
    Derived& derived() noexcept { return static_cast<Derived&>(*this); }

    void set_multi(bool value) noexcept { m_multi = value; }

    void store(T parsed) {
        m_value = parsed;
        m_values.push_back(std::move(parsed));
        mark_set();
    }

private:
    T m_value{};
    std::optional<T> m_default{};
    std::vector<T> m_values{};
    std::vector<std::string> m_choices{};
    T* m_bound{nullptr};
    std::vector<T>* m_bound_all{nullptr};
    bool m_multi{false};
};

} // namespace detail

/**
 * @brief 类型安全的命令行选项
 * @tparam T 取值类型，支持 bool、整数、浮点、`std::string`
 * @details 通过链式方法配置，解析后用 `value()` 取值；
 *          `multi()` 模式下用 `values()` 取全部出现过的取值。
 */
template<typename T>
class Opt final : public detail::TypedArgBase<T, Opt<T>> {
public:
    Opt(std::string name, char shortName, std::string description)
        : detail::TypedArgBase<T, Opt<T>>(std::move(name), shortName, std::move(description)) {}

    /// 允许重复出现并累积取值
    /// @param value 是否启用该选项
    /// @return 当前对象引用
    Opt& multi(bool value = true) {
        this->set_multi(value);
        return *this;
    }

    [[nodiscard]] bool is_flag() const noexcept override { return std::is_same_v<T, bool>; }

    std::expected<void, std::string> assign_flag(bool negated) override {
        if constexpr (std::is_same_v<T, bool>) {
            this->store(!negated);
            return {};
        } else {
            return std::unexpected(std::string("option requires a value"));
        }
    }
};

} // namespace galay::utils

#endif // GALAY_UTILS_APP_ARG_HPP
