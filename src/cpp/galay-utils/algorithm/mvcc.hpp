/**
 * @file mvcc.hpp
 * @brief 多版本并发控制（MVCC）实现
 * @author galay-utils
 * @version 2.0.0
 *
 * @details 提供基于版本号的多版本并发控制机制，支持快照读、事务、
 *          CAS 操作和垃圾回收。读路径返回 `std::shared_ptr<const T>`，
 *          保证并发 GC/删除下绝不产生悬垂指针。
 */

#ifndef GALAY_UTILS_MVCC_HPP
#define GALAY_UTILS_MVCC_HPP

#include "../common/defn.hpp"
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace galay::utils {

/// 版本号类型
using Version = uint64_t;

/**
 * @brief 带版本号的值
 * @tparam T 值类型
 */
template<typename T>
struct VersionedValue {
    Version version;                    ///< 版本号
    std::shared_ptr<const T> value;     ///< 不可变共享值快照
    bool deleted;                       ///< 是否已删除

    VersionedValue(Version v, std::shared_ptr<const T> val, bool del = false)
        : version(v), value(std::move(val)), deleted(del) {}

    VersionedValue(Version v, std::unique_ptr<T> val, bool del = false)
        : version(v), value(std::shared_ptr<const T>(std::move(val))), deleted(del) {}

    VersionedValue(VersionedValue&&) noexcept = default;
    VersionedValue& operator=(VersionedValue&&) noexcept = default;

private:
    VersionedValue(const VersionedValue&) = delete;
    VersionedValue& operator=(VersionedValue&) = delete;
};

/**
 * @brief 多版本并发控制容器
 * @tparam T 值类型
 */
template<typename T>
class Mvcc {
public:
    Mvcc() : m_currentVersion(0) {}

    Mvcc(Mvcc&&) = delete;
    Mvcc& operator=(Mvcc&&) = delete;

    /**
     * @brief 获取指定版本号的值快照（并发 GC 安全）
     */
    [[nodiscard]] std::shared_ptr<const T> get_value(Version version) const {
        std::shared_lock<std::shared_mutex> lock(m_mutex);

        auto it = m_versions.upper_bound(version);
        if (it == m_versions.begin()) {
            return nullptr;
        }
        --it;

        if (it->second->deleted) {
            return nullptr;
        }

        return it->second->value;
    }

    /**
     * @brief 获取当前最新版本的值快照（并发 GC 安全）
     */
    [[nodiscard]] std::shared_ptr<const T> get_current_value() const {
        std::shared_lock<std::shared_mutex> lock(m_mutex);
        if (m_versions.empty()) {
            return nullptr;
        }
        const auto it = m_versions.rbegin();
        if (it->second->deleted) {
            return nullptr;
        }
        return it->second->value;
    }

    /**
     * @brief 获取指定版本的值快照和实际版本号
     */
    [[nodiscard]] std::pair<std::shared_ptr<const T>, Version>
    get_value_with_version(Version version) const {
        std::shared_lock<std::shared_mutex> lock(m_mutex);

        auto it = m_versions.upper_bound(version);
        if (it == m_versions.begin()) {
            return {nullptr, 0};
        }
        --it;

        if (it->second->deleted) {
            return {nullptr, it->first};
        }

        return {it->second->value, it->first};
    }

    /**
     * @brief 存入新值（shared_ptr）
     */
    Version put_value(std::shared_ptr<const T> value) {
        std::unique_lock<std::shared_mutex> lock(m_mutex);

        const Version new_version = m_currentVersion.fetch_add(1, std::memory_order_acq_rel) + 1;
        m_versions[new_version] = std::make_unique<VersionedValue<T>>(
            new_version, std::move(value), false);

        return new_version;
    }

    /**
     * @brief 存入新值（unique_ptr 转移所有权）
     */
    Version put_value(std::unique_ptr<T> value) {
        return put_value(std::shared_ptr<const T>(std::move(value)));
    }

    /**
     * @brief 存入新值（拷贝语义）
     */
    Version put_value(const T& value) {
        return put_value(std::make_shared<const T>(value));
    }

    /**
     * @brief 基于当前值更新
     */
    Version update_value(std::function<std::unique_ptr<T>(const T*)> update_fn) {
        std::unique_lock<std::shared_mutex> lock(m_mutex);

        const T* current = nullptr;
        if (!m_versions.empty()) {
            auto it = m_versions.rbegin();
            if (!it->second->deleted) {
                current = it->second->value.get();
            }
        }

        auto new_value = update_fn(current);
        const Version new_version = m_currentVersion.fetch_add(1, std::memory_order_acq_rel) + 1;
        m_versions[new_version] = std::make_unique<VersionedValue<T>>(
            new_version, std::move(new_value), false);

        return new_version;
    }

    /**
     * @brief 比较并交换（CAS）
     */
    Version compare_and_swap(Version expectedVersion, std::unique_ptr<T> newValue) {
        std::unique_lock<std::shared_mutex> lock(m_mutex);

        if (m_currentVersion.load(std::memory_order_acquire) != expectedVersion) {
            return 0;
        }

        const Version new_version = m_currentVersion.fetch_add(1, std::memory_order_acq_rel) + 1;
        m_versions[new_version] = std::make_unique<VersionedValue<T>>(
            new_version, std::move(newValue), false);

        return new_version;
    }

    /**
     * @brief 移除指定版本的值
     */
    bool remove_value(Version version) {
        std::unique_lock<std::shared_mutex> lock(m_mutex);

        auto it = m_versions.find(version);
        if (it == m_versions.end()) {
            return false;
        }

        m_versions.erase(it);
        return true;
    }

    /**
     * @brief 标记当前值为已删除
     */
    Version delete_value() {
        std::unique_lock<std::shared_mutex> lock(m_mutex);

        const Version new_version = m_currentVersion.fetch_add(1, std::memory_order_acq_rel) + 1;
        m_versions[new_version] = std::make_unique<VersionedValue<T>>(
            new_version, std::shared_ptr<const T>{}, true);

        return new_version;
    }

    bool is_valid(Version version) const {
        std::shared_lock<std::shared_mutex> lock(m_mutex);
        return m_versions.find(version) != m_versions.end();
    }

    Version current_version() const noexcept {
        return m_currentVersion.load(std::memory_order_acquire);
    }

    size_t version_count() const {
        std::shared_lock<std::shared_mutex> lock(m_mutex);
        return m_versions.size();
    }

    void gc(size_t keepVersions) {
        std::unique_lock<std::shared_mutex> lock(m_mutex);

        while (m_versions.size() > keepVersions) {
            m_versions.erase(m_versions.begin());
        }
    }

    void gc_older_than(Version olderThan) {
        std::unique_lock<std::shared_mutex> lock(m_mutex);

        auto it = m_versions.begin();
        while (it != m_versions.end() && it->first < olderThan) {
            it = m_versions.erase(it);
        }
    }

    std::vector<Version> get_all_versions() const {
        std::shared_lock<std::shared_mutex> lock(m_mutex);

        std::vector<Version> result;
        result.reserve(m_versions.size());
        for (const auto& [ver, _] : m_versions) {
            result.push_back(ver);
        }
        return result;
    }

    void clear() {
        std::unique_lock<std::shared_mutex> lock(m_mutex);
        m_versions.clear();
        // Invalidate transactions opened before clear, even before the next write.
        m_currentVersion.store(m_currentVersion.load(std::memory_order_relaxed) + 1,
                               std::memory_order_release);
    }

private:
    Mvcc(const Mvcc&) = delete;
    Mvcc& operator=(const Mvcc&) = delete;

    mutable std::shared_mutex m_mutex;
    std::atomic<Version> m_currentVersion;
    std::map<Version, std::unique_ptr<VersionedValue<T>>> m_versions;
};

/**
 * @brief 快照类
 */
class Snapshot {
public:
    explicit Snapshot(Version version) : m_version(version) {}

    Version version() const noexcept { return m_version; }

    template<typename T>
    [[nodiscard]] std::shared_ptr<const T> read(const Mvcc<T>& mvcc) const {
        return mvcc.get_value(m_version);
    }

private:
    Version m_version;
};

/**
 * @brief 事务类
 * @tparam T 值类型
 */
template<typename T>
class Transaction {
public:
    explicit Transaction(Mvcc<T>& mvcc)
        : m_mvcc(mvcc)
        , m_startVersion(mvcc.current_version())
        , m_committed(false) {}

    Transaction(Transaction&&) = delete;
    Transaction& operator=(Transaction&&) = delete;

    [[nodiscard]] std::shared_ptr<const T> read() const {
        return m_mvcc.get_value(m_startVersion);
    }

    void write(std::unique_ptr<T> value) {
        m_pendingValue = std::move(value);
    }

    bool commit() {
        if (m_committed || !m_pendingValue) {
            return false;
        }

        const Version new_version = m_mvcc.compare_and_swap(m_startVersion, std::move(m_pendingValue));
        m_committed = (new_version != 0);
        return m_committed;
    }

    bool is_committed() const noexcept { return m_committed; }

private:
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;

    Mvcc<T>& m_mvcc;
    Version m_startVersion;
    std::unique_ptr<T> m_pendingValue;
    bool m_committed;
};

} // namespace galay::utils

#endif // GALAY_UTILS_MVCC_HPP
