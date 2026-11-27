/**
 * @file route_params.h
 * @brief HTTP 路由参数与查询参数小容器（零红黑树分配）
 * @author galay-http
 * @version 1.0.0
 *
 * @details 为动态路由热路径与查询参数提供内联连续小容器，避免构造 std::map 节点。
 */

#ifndef GALAY_HTTP_ROUTE_PARAMS_H
#define GALAY_HTTP_ROUTE_PARAMS_H

#include <array>
#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace galay::http
{

/**
 * @brief 零拷贝路由参数视图（栈上内联，热路径零堆分配）
 */
class RouteParamsView
{
public:
    using Entry = std::pair<std::string_view, std::string_view>;
    static constexpr size_t kInlineCapacity = 8;

    void clear() noexcept
    {
        m_inline_size = 0;
        m_overflow.clear();
    }

    bool empty() const noexcept { return size() == 0; }
    size_t size() const noexcept { return m_inline_size + m_overflow.size(); }

    void emplace(std::string_view name, std::string_view value)
    {
        for (size_t i = 0; i < m_inline_size; ++i) {
            if (m_inline[i].first == name) {
                m_inline[i].second = value;
                return;
            }
        }
        for (auto& entry : m_overflow) {
            if (entry.first == name) {
                entry.second = value;
                return;
            }
        }
        if (m_inline_size < kInlineCapacity) {
            m_inline[m_inline_size++] = {name, value};
            return;
        }
        m_overflow.emplace_back(name, value);
    }

    std::string_view get(std::string_view name, std::string_view default_value = {}) const noexcept
    {
        for (size_t i = 0; i < m_inline_size; ++i) {
            if (m_inline[i].first == name) {
                return m_inline[i].second;
            }
        }
        for (const auto& entry : m_overflow) {
            if (entry.first == name) {
                return entry.second;
            }
        }
        return default_value;
    }

    bool contains(std::string_view name) const noexcept
    {
        for (size_t i = 0; i < m_inline_size; ++i) {
            if (m_inline[i].first == name) {
                return true;
            }
        }
        for (const auto& entry : m_overflow) {
            if (entry.first == name) {
                return true;
            }
        }
        return false;
    }

    const Entry& at(size_t index) const noexcept
    {
        return index < m_inline_size ? m_inline[index] : m_overflow[index - m_inline_size];
    }

private:
    std::array<Entry, kInlineCapacity> m_inline{};
    std::vector<Entry> m_overflow;
    size_t m_inline_size = 0;
};

/**
 * @brief 路由参数小容器（拥有存储，支持复用容量与范围遍历）
 * @details 前 8 个参数保存在对象内联数组中；超出后才使用 overflow vector。
 * @note 非线程安全；仅在单个请求处理路径内移动和读取。
 */
class RouteParams
{
public:
    using Entry = std::pair<std::string, std::string>;
    static constexpr size_t kInlineCapacity = 8;

    class ConstIterator
    {
    public:
        ConstIterator(const RouteParams* owner, size_t index) noexcept
            : m_owner(owner), m_index(index) {}

        const Entry& operator*() const noexcept { return m_owner->at_index(m_index); }
        const Entry* operator->() const noexcept { return &m_owner->at_index(m_index); }
        ConstIterator& operator++() noexcept { ++m_index; return *this; }
        bool operator==(const ConstIterator& other) const noexcept { return m_index == other.m_index; }
        bool operator!=(const ConstIterator& other) const noexcept { return m_index != other.m_index; }

    private:
        const RouteParams* m_owner;
        size_t m_index;
    };

    RouteParams() = default;
    RouteParams(std::initializer_list<std::pair<std::string_view, std::string_view>> items)
    {
        for (const auto& [name, value] : items) {
            (void)emplace(name, value);
        }
    }
    RouteParams(RouteParams&&) noexcept = default;
    RouteParams& operator=(RouteParams&&) noexcept = default;
    ~RouteParams() = default;

    RouteParams& operator=(std::initializer_list<std::pair<std::string_view, std::string_view>> items)
    {
        clear();
        for (const auto& [name, value] : items) {
            (void)emplace(name, value);
        }
        return *this;
    }

    RouteParams clone() const
    {
        RouteParams copy;
        for (size_t i = 0; i < m_inline_size; ++i) {
            (void)copy.emplace(m_inline[i].first, m_inline[i].second);
        }
        for (const auto& entry : m_overflow) {
            (void)copy.emplace(entry.first, entry.second);
        }
        return copy;
    }

    void clear() noexcept
    {
        for (size_t i = 0; i < m_inline_size; ++i) {
            m_inline[i].first.clear();
            m_inline[i].second.clear();
        }
        m_inline_size = 0;
        m_overflow.clear();
    }

    bool empty() const noexcept { return size() == 0; }
    size_t size() const noexcept { return m_inline_size + m_overflow.size(); }

    bool emplace(std::string_view name, std::string_view value)
    {
        if (Entry* existing = find_mutable(name); existing != nullptr) {
            existing->second.assign(value.data(), value.size());
            return true;
        }

        if (m_inline_size < kInlineCapacity) {
            Entry& entry = m_inline[m_inline_size];
            entry.first.assign(name.data(), name.size());
            entry.second.assign(value.data(), value.size());
            ++m_inline_size;
            return true;
        }

        m_overflow.emplace_back(std::string(name), std::string(value));
        return true;
    }

    const std::string* find(std::string_view name) const noexcept
    {
        for (size_t i = 0; i < m_inline_size; ++i) {
            if (m_inline[i].first == name) {
                return &m_inline[i].second;
            }
        }
        for (const auto& entry : m_overflow) {
            if (entry.first == name) {
                return &entry.second;
            }
        }
        return nullptr;
    }

    std::string_view get(std::string_view name, std::string_view default_value = {}) const noexcept
    {
        const std::string* value = find(name);
        return value != nullptr ? std::string_view(*value) : default_value;
    }

    bool contains(std::string_view name) const noexcept { return find(name) != nullptr; }

    size_t erase(std::string_view name) noexcept
    {
        for (size_t i = 0; i < m_inline_size; ++i) {
            if (m_inline[i].first == name) {
                if (!m_overflow.empty()) {
                    m_inline[i] = std::move(m_overflow.back());
                    m_overflow.pop_back();
                } else {
                    if (i + 1 < m_inline_size) {
                        m_inline[i] = std::move(m_inline[m_inline_size - 1]);
                    }
                    m_inline[m_inline_size - 1].first.clear();
                    m_inline[m_inline_size - 1].second.clear();
                    --m_inline_size;
                }
                return 1;
            }
        }
        for (size_t i = 0; i < m_overflow.size(); ++i) {
            if (m_overflow[i].first == name) {
                if (i + 1 < m_overflow.size()) {
                    m_overflow[i] = std::move(m_overflow.back());
                }
                m_overflow.pop_back();
                return 1;
            }
        }
        return 0;
    }

    std::string& operator[](std::string_view name)
    {
        if (Entry* existing = find_mutable(name); existing != nullptr) {
            return existing->second;
        }

        if (m_inline_size < kInlineCapacity) {
            Entry& entry = m_inline[m_inline_size];
            entry.first.assign(name.data(), name.size());
            entry.second.clear();
            ++m_inline_size;
            return entry.second;
        }

        return m_overflow.emplace_back(std::string(name), std::string{}).second;
    }

    ConstIterator begin() const noexcept { return ConstIterator(this, 0); }
    ConstIterator end() const noexcept { return ConstIterator(this, size()); }

private:
    RouteParams(const RouteParams&) = delete;
    RouteParams& operator=(const RouteParams&) = delete;

    const Entry& at_index(size_t index) const noexcept
    {
        return index < m_inline_size ? m_inline[index] : m_overflow[index - m_inline_size];
    }

    Entry* find_mutable(std::string_view name) noexcept
    {
        for (size_t i = 0; i < m_inline_size; ++i) {
            if (m_inline[i].first == name) {
                return &m_inline[i];
            }
        }
        for (auto& entry : m_overflow) {
            if (entry.first == name) {
                return &entry;
            }
        }
        return nullptr;
    }

    std::array<Entry, kInlineCapacity> m_inline;
    std::vector<Entry> m_overflow;
    size_t m_inline_size = 0;
};

using QueryParams = RouteParams;

} // namespace galay::http

#endif
