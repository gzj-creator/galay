/**
 * @file redis_value.h
 * @brief Redis 值类型与零拷贝视图封装
 * @author galay-redis
 * @version 1.0.0
 */

#ifndef GALAY_REDIS_VALUE_H
#define GALAY_REDIS_VALUE_H

#include "../protoc/redis_protocol.h"

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace galay::redis
{
    class RedisValue;
    class RedisArrayView;

    /**
     * @brief 轻量级零拷贝只读 Redis 值视图（8 字节指针包装，零深拷贝、零堆分配）
     */
    class RedisValueView
    {
    public:
        constexpr RedisValueView() noexcept = default;
        constexpr explicit RedisValueView(const protocol::RedisReply* reply) noexcept
            : m_reply(reply)
        {
        }

        [[nodiscard]] bool is_null() const noexcept { return !m_reply || m_reply->is_null(); }
        [[nodiscard]] bool is_status() const noexcept { return m_reply && m_reply->is_simple_string(); }
        [[nodiscard]] std::string to_status() const { return m_reply ? m_reply->as_string() : std::string{}; }
        [[nodiscard]] std::string_view to_status_view() const noexcept
        {
            return (m_reply && m_reply->is_simple_string()) ? m_reply->as_string_view() : std::string_view{};
        }

        [[nodiscard]] bool is_error() const noexcept { return m_reply && m_reply->is_error(); }
        [[nodiscard]] std::string to_error() const { return m_reply ? m_reply->as_string() : std::string{}; }
        [[nodiscard]] std::string_view to_error_view() const noexcept
        {
            return (m_reply && m_reply->is_error()) ? m_reply->as_string_view() : std::string_view{};
        }

        [[nodiscard]] bool is_integer() const noexcept { return m_reply && m_reply->is_integer(); }
        [[nodiscard]] int64_t to_integer() const noexcept { return m_reply ? m_reply->as_integer() : 0; }

        [[nodiscard]] bool is_string() const noexcept { return m_reply && m_reply->is_bulk_string(); }
        [[nodiscard]] std::string to_string() const { return m_reply ? m_reply->as_string() : std::string{}; }
        [[nodiscard]] std::string_view to_string_view() const noexcept
        {
            return m_reply ? m_reply->as_string_view() : std::string_view{};
        }

        [[nodiscard]] bool is_array() const noexcept { return m_reply && m_reply->is_array(); }
        [[nodiscard]] RedisArrayView to_array() const noexcept;

        [[nodiscard]] bool is_double() const noexcept { return m_reply && m_reply->is_double(); }
        [[nodiscard]] double to_double() const noexcept { return m_reply ? m_reply->as_double() : 0.0; }

        [[nodiscard]] bool is_bool() const noexcept { return m_reply && m_reply->is_boolean(); }
        [[nodiscard]] bool to_bool() const noexcept { return m_reply ? m_reply->as_boolean() : false; }

        [[nodiscard]] bool is_map() const noexcept { return m_reply && m_reply->is_map(); }
        [[nodiscard]] std::map<std::string, RedisValue> to_map() const;

        [[nodiscard]] bool is_set() const noexcept { return m_reply && m_reply->is_set(); }
        [[nodiscard]] std::vector<RedisValue> to_set() const;

        [[nodiscard]] bool is_attr() const noexcept { return m_reply && m_reply->is_attribute(); }
        [[nodiscard]] bool is_push() const noexcept { return m_reply && m_reply->is_push(); }
        [[nodiscard]] std::vector<RedisValue> to_push() const;

        [[nodiscard]] bool is_big_number() const noexcept { return m_reply && m_reply->is_big_number(); }
        [[nodiscard]] std::string to_big_number() const
        {
            return is_big_number() ? m_reply->as_string() : std::string{};
        }

        [[nodiscard]] bool is_verb() const noexcept { return m_reply && m_reply->is_verbatim_string(); }
        [[nodiscard]] std::string to_verb() const
        {
            return is_verb() ? m_reply->as_string() : std::string{};
        }
        [[nodiscard]] std::string_view verb_format() const noexcept
        {
            return m_reply ? m_reply->verbatim_format() : std::string_view{};
        }
        [[nodiscard]] std::string_view verb_payload() const noexcept
        {
            return m_reply ? m_reply->verbatim_payload() : std::string_view{};
        }

        [[nodiscard]] const protocol::RedisReply& get_reply() const noexcept;
        [[nodiscard]] RedisValue clone() const;
        operator RedisValue() const;

    private:
        const protocol::RedisReply* m_reply = nullptr;
    };

    /**
     * @brief 轻量级零拷贝数组视图（支持随机访问、range-for 及按需显式/隐式转换到 std::vector<RedisValue>）
     */
    class RedisArrayView
    {
    public:
        class Iterator
        {
        public:
            using iterator_category = std::random_access_iterator_tag;
            using value_type = RedisValueView;
            using difference_type = std::ptrdiff_t;
            using pointer = void;
            using reference = RedisValueView;

            constexpr Iterator() noexcept = default;
            constexpr explicit Iterator(const protocol::RedisReply* ptr) noexcept : m_ptr(ptr) {}

            constexpr RedisValueView operator*() const noexcept { return RedisValueView(m_ptr); }
            constexpr RedisValueView operator[](difference_type n) const noexcept
            {
                return RedisValueView(m_ptr + n);
            }

            constexpr Iterator& operator++() noexcept
            {
                ++m_ptr;
                return *this;
            }
            constexpr Iterator operator++(int) noexcept
            {
                Iterator tmp = *this;
                ++m_ptr;
                return tmp;
            }
            constexpr Iterator& operator--() noexcept
            {
                --m_ptr;
                return *this;
            }
            constexpr Iterator operator--(int) noexcept
            {
                Iterator tmp = *this;
                --m_ptr;
                return tmp;
            }
            constexpr Iterator& operator+=(difference_type n) noexcept
            {
                m_ptr += n;
                return *this;
            }
            constexpr Iterator& operator-=(difference_type n) noexcept
            {
                m_ptr -= n;
                return *this;
            }
            friend constexpr Iterator operator+(Iterator it, difference_type n) noexcept
            {
                return Iterator(it.m_ptr + n);
            }
            friend constexpr Iterator operator+(difference_type n, Iterator it) noexcept
            {
                return Iterator(it.m_ptr + n);
            }
            friend constexpr Iterator operator-(Iterator it, difference_type n) noexcept
            {
                return Iterator(it.m_ptr - n);
            }
            friend constexpr difference_type operator-(Iterator lhs, Iterator rhs) noexcept
            {
                return lhs.m_ptr - rhs.m_ptr;
            }
            friend constexpr bool operator==(Iterator lhs, Iterator rhs) noexcept = default;
            friend constexpr auto operator<=>(Iterator lhs, Iterator rhs) noexcept = default;

        private:
            const protocol::RedisReply* m_ptr = nullptr;
        };

        using value_type = RedisValueView;
        using size_type = size_t;
        using const_iterator = Iterator;
        using iterator = Iterator;

        constexpr RedisArrayView() noexcept = default;
        constexpr RedisArrayView(const protocol::RedisReply* data, size_t size) noexcept
            : m_span(data, size)
        {
        }
        explicit RedisArrayView(std::span<const protocol::RedisReply> span) noexcept
            : m_span(span)
        {
        }

        [[nodiscard]] constexpr size_t size() const noexcept { return m_span.size(); }
        [[nodiscard]] constexpr bool empty() const noexcept { return m_span.empty(); }
        [[nodiscard]] constexpr Iterator begin() const noexcept { return Iterator(m_span.data()); }
        [[nodiscard]] constexpr Iterator end() const noexcept
        {
            return Iterator(m_span.data() + m_span.size());
        }
        [[nodiscard]] constexpr RedisValueView operator[](size_t index) const noexcept
        {
            return RedisValueView(&m_span[index]);
        }
        [[nodiscard]] constexpr RedisValueView front() const noexcept
        {
            return RedisValueView(&m_span.front());
        }
        [[nodiscard]] constexpr RedisValueView back() const noexcept
        {
            return RedisValueView(&m_span.back());
        }
        [[nodiscard]] constexpr std::span<const protocol::RedisReply> replies() const noexcept
        {
            return m_span;
        }

        [[nodiscard]] std::vector<RedisValue> to_vector() const;
        operator std::vector<RedisValue>() const { return to_vector(); }

    private:
        std::span<const protocol::RedisReply> m_span{};
    };

    /**
     * @brief Redis 值类，基于 protocol::RedisReply 实现
     * @note 禁止拷贝，仅支持移动语义；左值 to_array() 返回零拷贝 RedisArrayView，右值移动提取
     */
    class RedisValue
    {
    public:
        RedisValue();
        explicit RedisValue(protocol::RedisReply reply);
        RedisValue(RedisValue&& other) noexcept;
        RedisValue& operator=(RedisValue&& other) noexcept;
        RedisValue(const RedisValue&) = delete;
        RedisValue& operator=(const RedisValue&) = delete;

        [[nodiscard]] RedisValue clone() const;
        static RedisValue from_error(const std::string& error_msg);

        bool is_null() const;
        bool is_status() const;
        std::string to_status() const &;
        std::string to_status() &&;
        [[nodiscard]] std::string_view to_status_view() const noexcept
        {
            return m_reply.is_simple_string() ? m_reply.as_string_view() : std::string_view{};
        }

        bool is_error() const;
        std::string to_error() const &;
        std::string to_error() &&;
        [[nodiscard]] std::string_view to_error_view() const noexcept
        {
            return m_reply.is_error() ? m_reply.as_string_view() : std::string_view{};
        }

        bool is_integer() const;
        int64_t to_integer() const;

        bool is_string() const;
        std::string to_string() const &;
        std::string to_string() &&;
        [[nodiscard]] std::string_view to_string_view() const noexcept
        {
            return m_reply.as_string_view();
        }

        bool is_array() const;

        /**
         * @brief 左值零拷贝获取数组视图（0 堆分配、0 深拷贝；需要独立容器时可赋给 std::vector<RedisValue>）
         */
        RedisArrayView to_array() const & noexcept;
        /**
         * @brief 右值移动提取数组元素（避免深拷贝）
         */
        std::vector<RedisValue> to_array() &&;

        bool is_double() const;
        double to_double() const;
        bool is_bool() const;
        bool to_bool() const;

        bool is_map() const;
        std::map<std::string, RedisValue> to_map() const &;
        std::map<std::string, RedisValue> to_map() &&;

        bool is_set() const;
        std::vector<RedisValue> to_set() const &;
        std::vector<RedisValue> to_set() &&;

        bool is_attr() const;
        bool is_push() const;
        std::vector<RedisValue> to_push() const &;
        std::vector<RedisValue> to_push() &&;

        bool is_big_number() const;
        std::string to_big_number() const;

        bool is_verb() const;
        std::string to_verb() const;
        [[nodiscard]] std::string_view verb_format() const noexcept { return m_reply.verbatim_format(); }
        [[nodiscard]] std::string_view verb_payload() const noexcept { return m_reply.verbatim_payload(); }

        const protocol::RedisReply& get_reply() const { return m_reply; }
        protocol::RedisReply& get_reply() { return m_reply; }

        ~RedisValue() = default;

    protected:
        protocol::RedisReply m_reply;
    };

    /**
     * @brief 异步 Redis 值类
     */
    class RedisAsyncValue : public RedisValue
    {
    public:
        RedisAsyncValue();
        explicit RedisAsyncValue(protocol::RedisReply reply);
        RedisAsyncValue(RedisAsyncValue&& other) noexcept;
        RedisAsyncValue& operator=(RedisAsyncValue&& other) noexcept;
        RedisAsyncValue(const RedisAsyncValue&) = delete;
        RedisAsyncValue& operator=(const RedisAsyncValue&) = delete;
        [[nodiscard]] RedisAsyncValue clone() const;
        ~RedisAsyncValue() = default;
    };

} // namespace galay::redis

#endif // GALAY_REDIS_VALUE_H
