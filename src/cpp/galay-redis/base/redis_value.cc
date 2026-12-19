#include "redis_value.h"

namespace galay::redis
{
    RedisArrayView RedisValueView::to_array() const noexcept
    {
        if (m_reply && m_reply->is_array()) {
            return RedisArrayView(m_reply->as_array());
        }
        return RedisArrayView{};
    }

    std::map<std::string, RedisValue> RedisValueView::to_map() const
    {
        std::map<std::string, RedisValue> result;
        if (m_reply && (m_reply->is_map() || m_reply->is_attribute())) {
            for (const auto& [key, value] : m_reply->as_map()) {
                result.emplace(key.as_string(), RedisValue(value.clone()));
            }
        }
        return result;
    }

    std::vector<RedisValue> RedisValueView::to_set() const
    {
        std::vector<RedisValue> result;
        if (m_reply && m_reply->is_set()) {
            const auto& set_data = m_reply->as_array();
            result.reserve(set_data.size());
            for (const auto& elem : set_data) {
                result.emplace_back(elem.clone());
            }
        }
        return result;
    }

    std::vector<RedisValue> RedisValueView::to_push() const
    {
        std::vector<RedisValue> result;
        if (m_reply && m_reply->is_push()) {
            const auto& push_data = m_reply->as_array();
            result.reserve(push_data.size());
            for (const auto& elem : push_data) {
                result.emplace_back(elem.clone());
            }
        }
        return result;
    }

    const protocol::RedisReply& RedisValueView::get_reply() const noexcept
    {
        static const protocol::RedisReply empty;
        return m_reply ? *m_reply : empty;
    }

    RedisValue RedisValueView::clone() const
    {
        return m_reply ? RedisValue(m_reply->clone()) : RedisValue{};
    }

    RedisValueView::operator RedisValue() const
    {
        return clone();
    }

    std::vector<RedisValue> RedisArrayView::to_vector() const
    {
        std::vector<RedisValue> result;
        result.reserve(m_span.size());
        for (const auto& elem : m_span) {
            result.emplace_back(elem.clone());
        }
        return result;
    }

    RedisArrayView::operator std::vector<RedisValue>() const
    {
        return to_vector();
    }

    // ======================== RedisValue ========================

    RedisValue::RedisValue()
        : m_reply()
    {
    }

    RedisValue::RedisValue(protocol::RedisReply reply)
        : m_reply(std::move(reply))
    {
    }

    RedisValue::RedisValue(RedisValue&& other) noexcept
        : m_reply(std::move(other.m_reply))
    {
    }

    RedisValue& RedisValue::operator=(RedisValue&& other) noexcept
    {
        if (this != &other) {
            m_reply = std::move(other.m_reply);
        }
        return *this;
    }

    RedisValue RedisValue::clone() const
    {
        return RedisValue(m_reply.clone());
    }

    RedisValue RedisValue::from_error(const std::string& error_msg)
    {
        protocol::RedisReply reply(protocol::RespType::Error, error_msg);
        return RedisValue(std::move(reply));
    }

    bool RedisValue::is_null() const
    {
        return m_reply.is_null();
    }

    bool RedisValue::is_status() const
    {
        return m_reply.is_simple_string();
    }

    std::string RedisValue::to_status() const &
    {
        return m_reply.as_string();
    }

    std::string RedisValue::to_status() &&
    {
        return m_reply.take_string();
    }

    bool RedisValue::is_error() const
    {
        return m_reply.is_error();
    }

    std::string RedisValue::to_error() const &
    {
        return m_reply.as_string();
    }

    std::string RedisValue::to_error() &&
    {
        return m_reply.take_string();
    }

    bool RedisValue::is_integer() const
    {
        return m_reply.is_integer();
    }

    int64_t RedisValue::to_integer() const
    {
        return m_reply.as_integer();
    }

    bool RedisValue::is_string() const
    {
        return m_reply.is_bulk_string();
    }

    std::string RedisValue::to_string() const &
    {
        return m_reply.as_string();
    }

    std::string RedisValue::to_string() &&
    {
        return m_reply.take_string();
    }

    bool RedisValue::is_array() const
    {
        return m_reply.is_array();
    }

    RedisArrayView RedisValue::to_array() const & noexcept
    {
        if (m_reply.is_array()) {
            return RedisArrayView(m_reply.as_array());
        }
        return RedisArrayView{};
    }

    std::vector<RedisValue> RedisValue::to_array() &&
    {
        std::vector<RedisValue> result;
        if (m_reply.is_array()) {
            auto arr = m_reply.take_array();
            result.reserve(arr.size());
            for (auto& elem : arr) {
                result.emplace_back(std::move(elem));
            }
        }
        return result;
    }

    bool RedisValue::is_double() const
    {
        return m_reply.is_double();
    }

    double RedisValue::to_double() const
    {
        return m_reply.as_double();
    }

    bool RedisValue::is_bool() const
    {
        return m_reply.is_boolean();
    }

    bool RedisValue::to_bool() const
    {
        return m_reply.as_boolean();
    }

    bool RedisValue::is_map() const
    {
        return m_reply.is_map();
    }

    std::map<std::string, RedisValue> RedisValue::to_map() const &
    {
        std::map<std::string, RedisValue> result;
        if (m_reply.is_map() || m_reply.is_attribute()) {
            const auto& map_data = m_reply.as_map();
            for (const auto& [key, value] : map_data) {
                result.emplace(key.as_string(), RedisValue(value.clone()));
            }
        }
        return result;
    }

    std::map<std::string, RedisValue> RedisValue::to_map() &&
    {
        std::map<std::string, RedisValue> result;
        if (m_reply.is_map() || m_reply.is_attribute()) {
            auto map_data = m_reply.take_map();
            for (auto& [key, value] : map_data) {
                result.emplace(key.take_string(), RedisValue(std::move(value)));
            }
        }
        return result;
    }

    bool RedisValue::is_set() const
    {
        return m_reply.is_set();
    }

    std::vector<RedisValue> RedisValue::to_set() const &
    {
        std::vector<RedisValue> result;
        if (m_reply.is_set()) {
            const auto& set_data = m_reply.as_array();
            result.reserve(set_data.size());
            for (const auto& elem : set_data) {
                result.emplace_back(elem.clone());
            }
        }
        return result;
    }

    std::vector<RedisValue> RedisValue::to_set() &&
    {
        std::vector<RedisValue> result;
        if (m_reply.is_set()) {
            auto set_data = m_reply.take_array();
            result.reserve(set_data.size());
            for (auto& elem : set_data) {
                result.emplace_back(std::move(elem));
            }
        }
        return result;
    }

    bool RedisValue::is_attr() const
    {
        return m_reply.is_attribute();
    }

    bool RedisValue::is_push() const
    {
        return m_reply.is_push();
    }

    std::vector<RedisValue> RedisValue::to_push() const &
    {
        std::vector<RedisValue> result;
        if (m_reply.is_push()) {
            const auto& push_data = m_reply.as_array();
            result.reserve(push_data.size());
            for (const auto& elem : push_data) {
                result.emplace_back(elem.clone());
            }
        }
        return result;
    }

    std::vector<RedisValue> RedisValue::to_push() &&
    {
        std::vector<RedisValue> result;
        if (m_reply.is_push()) {
            auto push_data = m_reply.take_array();
            result.reserve(push_data.size());
            for (auto& elem : push_data) {
                result.emplace_back(std::move(elem));
            }
        }
        return result;
    }

    bool RedisValue::is_big_number() const
    {
        return m_reply.is_big_number();
    }

    std::string RedisValue::to_big_number() const
    {
        return m_reply.is_big_number() ? m_reply.as_string() : std::string{};
    }

    bool RedisValue::is_verb() const
    {
        return m_reply.is_verbatim_string();
    }

    std::string RedisValue::to_verb() const
    {
        return m_reply.is_verbatim_string() ? m_reply.as_string() : std::string{};
    }

    // ======================== RedisAsyncValue ========================

    RedisAsyncValue::RedisAsyncValue()
        : RedisValue()
    {
    }

    RedisAsyncValue::RedisAsyncValue(protocol::RedisReply reply)
        : RedisValue(std::move(reply))
    {
    }

    RedisAsyncValue::RedisAsyncValue(RedisAsyncValue&& other) noexcept
        : RedisValue(std::move(other))
    {
    }

    RedisAsyncValue& RedisAsyncValue::operator=(RedisAsyncValue&& other) noexcept
    {
        RedisValue::operator=(std::move(other));
        return *this;
    }

    RedisAsyncValue RedisAsyncValue::clone() const
    {
        return RedisAsyncValue(m_reply.clone());
    }

} // namespace galay::redis
