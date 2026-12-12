/**
 * @file rpc_metadata.h
 * @brief RPC调用元数据
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 提供每次RPC调用可携带的键值元数据容器。键名采用ASCII token风格，
 *          值按字节串保存，可承载文本或二进制内容。
 */

#ifndef GALAY_RPC_METADATA_H
#define GALAY_RPC_METADATA_H

#include "../protoc/rpc_error.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace galay::rpc
{

inline constexpr size_t kRpcMetadataMaxKeySize = 128;  ///< metadata键名最大字节数
inline constexpr size_t kRpcMetadataMaxValueSize = 65535;  ///< metadata值最大字节数，受wire格式uint16长度约束
inline constexpr size_t kRpcMetadataMaxEntries = 256;  ///< 单次RPC最多metadata条目数
inline constexpr size_t kRpcMetadataMaxWireSize = 64 * 1024;  ///< 单次RPC metadata wire编码最大字节数

/**
 * @brief RPC metadata键值容器
 *
 * @details RpcMetadata负责保存和校验调用级元数据。所有键名必须
 *          非空、长度不超过kRpcMetadataMaxKeySize，并且只包含ASCII字母、数字、
 *          '_'、'-'、'.'。值按字节串保存，但长度不能超过wire格式可表达范围。
 *          成员函数不做内部同步；跨线程共享时由调用方负责外部同步。
 */
class RpcMetadata {
public:
    using Entry = std::pair<std::string, std::string>;
    using Storage = std::vector<Entry>;
    using const_iterator = Storage::const_iterator;

    RpcMetadata() = default;
    RpcMetadata(const RpcMetadata&) = default;
    RpcMetadata& operator=(const RpcMetadata&) = default;

    RpcMetadata(RpcMetadata&& other) noexcept
        : m_values(std::move(other.m_values))
        , m_encoded_bytes(std::exchange(other.m_encoded_bytes, 0))
    {
    }

    RpcMetadata& operator=(RpcMetadata&& other) noexcept {
        if (this != &other) {
            m_values = std::move(other.m_values);
            m_encoded_bytes = std::exchange(other.m_encoded_bytes, 0);
        }
        return *this;
    }

    /**
     * @brief 校验metadata键名
     * @param key 待校验键名
     * @return 成功或INVALID_REQUEST错误
     */
    static std::expected<void, RpcError> validate_key(std::string_view key) {
        if (key.empty()) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Metadata key is empty"));
        }
        if (key.size() > kRpcMetadataMaxKeySize) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Metadata key is too long"));
        }
        for (unsigned char ch : key) {
            if (std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.') {
                continue;
            }
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Metadata key contains invalid character"));
        }
        return {};
    }

    /**
     * @brief 插入或覆盖元数据
     * @param key ASCII token风格键名
     * @param value 字节串值，会被容器持有
     * @return 成功或INVALID_REQUEST错误
     */
    std::expected<void, RpcError> insert(std::string_view key, std::string_view value) {
        auto validation = validate_key(key);
        if (!validation.has_value()) {
            return std::unexpected(validation.error());
        }
        if (value.size() > kRpcMetadataMaxValueSize) {
            return std::unexpected(RpcError(RpcErrorCode::kInvalidRequest,
                                            "Metadata value is too large"));
        }
        auto existing = find_entry_mutable(key);
        if (existing == m_values.end() && m_values.size() >= kRpcMetadataMaxEntries) {
            return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                            "Metadata entry limit exceeded"));
        }
        const size_t previous_size = encoded_value_size();
        size_t next_size = previous_size == 0
            ? (sizeof(uint16_t) + sizeof(uint16_t))
            : previous_size;
        if (existing != m_values.end()) {
            next_size -= encoded_entry_size(existing->first, existing->second);
        }
        next_size += encoded_entry_size(key, value);
        if (next_size > kRpcMetadataMaxWireSize) {
            return std::unexpected(RpcError(RpcErrorCode::kResourceExhausted,
                                            "Metadata wire size limit exceeded"));
        }
        if (existing != m_values.end()) {
            existing->second.assign(value.data(), value.size());
        } else {
            if (m_values.capacity() == 0) {
                m_values.reserve(4);
            }
            m_values.emplace_back(std::string(key), std::string(value));
        }
        m_encoded_bytes = next_size;
        return {};
    }

    /**
     * @brief 查找元数据值
     * @param key 键名
     * @return 存在时返回只读字符串视图；不存在或键名非法时返回空
     * @note 返回视图借用容器内部存储，修改容器后可能失效。
     */
    std::optional<std::string_view> get(std::string_view key) const {
        if (!validate_key(key).has_value()) {
            return std::nullopt;
        }
        auto it = find_entry(key);
        if (it == m_values.end()) {
            return std::nullopt;
        }
        return std::string_view(it->second);
    }

    /**
     * @brief 移除元数据
     * @param key 键名
     * @return 是否移除了已存在的键
     */
    bool remove(std::string_view key) {
        if (!validate_key(key).has_value()) {
            return false;
        }
        auto it = find_entry_mutable(key);
        if (it == m_values.end()) {
            return false;
        }
        const size_t removed_bytes = encoded_entry_size(it->first, it->second);
        m_values.erase(it);
        if (m_values.empty()) {
            m_encoded_bytes = 0;
        } else if (m_encoded_bytes >= removed_bytes) {
            m_encoded_bytes -= removed_bytes;
        }
        return true;
    }

    /// @brief 清空所有元数据
    /// @return 无返回值
    void clear() {
        m_values.clear();
        m_encoded_bytes = 0;
    }
    /// @brief 当前键值数量
    /// @return 对应的大小或数量
    size_t size() const { return m_values.size(); }
    /// @brief 是否为空
    /// @return 为空时返回 true，否则返回 false
    bool empty() const { return m_values.empty(); }
    /// @brief 当前 wire 编码总字节数（空时返回 0）
    size_t encoded_wire_size() const noexcept { return m_encoded_bytes; }
    /// @brief 只读迭代起点
    /// @return 只读范围的起始迭代器
    const_iterator begin() const { return m_values.begin(); }
    /// @brief 只读迭代终点
    /// @return 只读范围的尾后迭代器
    const_iterator end() const { return m_values.end(); }

private:
    static size_t encoded_entry_size(std::string_view key, std::string_view value) {
        return sizeof(uint16_t) + sizeof(uint16_t) + key.size() + value.size();
    }

    const_iterator find_entry(std::string_view key) const {
        return std::find_if(m_values.begin(), m_values.end(),
                            [key](const Entry& item) { return item.first == key; });
    }

    Storage::iterator find_entry_mutable(std::string_view key) {
        return std::find_if(m_values.begin(), m_values.end(),
                            [key](const Entry& item) { return item.first == key; });
    }

    size_t encoded_value_size() const {
        return m_encoded_bytes;
    }

    Storage m_values;  ///< 持有的元数据键值（扁平存储，零哈希节点分配）
    size_t m_encoded_bytes = 0;  ///< 缓存的wire字节数
};

}  // namespace galay::rpc

#endif  // GALAY_RPC_METADATA_H
