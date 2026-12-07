/** @file slab_pool.h
 *  @brief 预分配连续槽位对象池，支持 O(1) 代次校验与稳态零堆分配。
 *  @author galay-tcp
 *  @version 2.0
 *  @details 底层数组在构造后永不扩容，槽位元素内存地址在池存活期间（含移动后）保持稳定。
 */
#ifndef GALAY_TCP_STACK_SLAB_POOL_H
#define GALAY_TCP_STACK_SLAB_POOL_H

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace galay::tcp::detail {

inline constexpr uint32_t kInvalidSlot = std::numeric_limits<uint32_t>::max();

/// @brief 固定容量连续对象池；移动容器仅转移堆指针，不搬移任何槽位元素地址。
template <typename T>
class SlabPool {
public:
    struct Allocated {
        uint32_t slot;
        uint32_t generation;
        T* value;
    };

    explicit SlabPool(uint32_t capacity) : m_entries(capacity), m_capacity(capacity) {
        if (capacity == 0) {
            return;
        }
        for (uint32_t index = 0; index < capacity; ++index) {
            m_entries[index].next_free = index + 1 < capacity ? index + 1 : kInvalidSlot;
        }
        m_free_head = 0;
    }

    SlabPool(SlabPool&&) noexcept = default;
    SlabPool& operator=(SlabPool&&) noexcept = default;
    SlabPool(const SlabPool&) = delete;
    SlabPool& operator=(const SlabPool&) = delete;

    /// @brief O(1) 分配空闲槽位，返回槽位下标、非零代次与稳定对象指针。
    std::optional<Allocated> allocate() noexcept {
        if (m_free_head == kInvalidSlot) {
            return std::nullopt;
        }
        const uint32_t slot = m_free_head;
        auto& entry = m_entries[slot];
        m_free_head = entry.next_free;
        entry.next_free = kInvalidSlot;
        entry.active = true;
        reset_value(entry.value);
        ++m_size;
        return Allocated{slot, entry.generation, &entry.value};
    }

    /// @brief O(1) 归还槽位并递增代次（跳过 0），使旧句柄立即失效。
    void release(uint32_t slot) noexcept {
        if (slot >= m_capacity || !m_entries[slot].active) {
            return;
        }
        auto& entry = m_entries[slot];
        reset_value(entry.value);
        entry.active = false;
        ++entry.generation;
        if (entry.generation == 0) {
            entry.generation = 1;
        }
        entry.next_free = m_free_head;
        m_free_head = slot;
        --m_size;
    }

    /// @brief O(1) 按槽位和代次查找对象；句柄过期或越界时返回空指针。
    T* get(uint32_t slot, uint32_t generation) noexcept {
        if (slot >= m_capacity || generation == 0) {
            return nullptr;
        }
        auto& entry = m_entries[slot];
        return entry.active && entry.generation == generation ? &entry.value : nullptr;
    }

    const T* get(uint32_t slot, uint32_t generation) const noexcept {
        if (slot >= m_capacity || generation == 0) {
            return nullptr;
        }
        const auto& entry = m_entries[slot];
        return entry.active && entry.generation == generation ? &entry.value : nullptr;
    }

    /// @brief 直接按已校验的槽位下标访问活跃对象。
    T* at_slot(uint32_t slot) noexcept {
        return slot < m_capacity && m_entries[slot].active ? &m_entries[slot].value : nullptr;
    }

    const T* at_slot(uint32_t slot) const noexcept {
        return slot < m_capacity && m_entries[slot].active ? &m_entries[slot].value : nullptr;
    }

    uint32_t size() const noexcept { return m_size; }
    uint32_t capacity() const noexcept { return m_capacity; }

private:
    static void reset_value(T& value) noexcept {
        if constexpr (requires { value.reset(); }) {
            value.reset();
        } else {
            value = T{};
        }
    }

    struct Entry {
        uint32_t generation = 1;
        uint32_t next_free = kInvalidSlot;
        bool active = false;
        T value{};
    };

    std::vector<Entry> m_entries;
    uint32_t m_capacity = 0;
    uint32_t m_size = 0;
    uint32_t m_free_head = kInvalidSlot;
};

} // namespace galay::tcp::detail

#endif
