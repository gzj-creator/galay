/**
 * @file iovec_utils.h
 * @brief iovec 工具集，提供零拷贝 I/O 辅助类和函数
 * @author galay-http
 * @version 1.0.0
 *
 * @details 提供 BorrowedIovecs、IoVecWindow、IoVecBytes、IoVecCursor 等工具类，
 *          用于高效管理 iovec 数组、RingBuffer 读写窗口和分散/聚集 IO 操作。
 */

#ifndef GALAY_IOVEC_UTILS_H
#define GALAY_IOVEC_UTILS_H

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <sys/uio.h>
#include <vector>

namespace galay::kernel {

/**
 * @brief 固定容量的 iovec 借用数组
 * @tparam N 最大 iovec 数量（默认 2）
 * @details 从 RingBuffer 借用读/写 iovec，避免动态内存分配。
 *          用于 readv/writev 的分散/聚集 IO 操作。
 */
template<size_t N = 2>
class BorrowedIovecs {
public:
    BorrowedIovecs() = default;

    template<typename RingBuffer>
    void capture_read(const RingBuffer& ring_buffer) {
        m_count = ring_buffer.get_read_iovecs(m_iovecs.data(), m_iovecs.size());
    }

    template<typename RingBuffer>
    void capture_write(const RingBuffer& ring_buffer) {
        m_count = ring_buffer.get_write_iovecs(m_iovecs.data(), m_iovecs.size());
    }

    void assign(const struct iovec* source, size_t source_count) noexcept {
        m_count = copy_bounded_iovecs(source, source_count, m_iovecs);
    }

    void set_count(size_t count) noexcept {
        m_count = std::min(count, m_iovecs.size());
    }

    [[nodiscard]] const struct iovec* data() const noexcept {
        return m_count == 0 ? nullptr : m_iovecs.data();
    }

    [[nodiscard]] struct iovec* data() noexcept {
        return m_count == 0 ? nullptr : m_iovecs.data();
    }

    [[nodiscard]] size_t size() const noexcept {
        return m_count;
    }

    [[nodiscard]] bool empty() const noexcept {
        return m_count == 0;
    }

    [[nodiscard]] std::span<const struct iovec> span() const noexcept {
        return std::span<const struct iovec>(data(), size());
    }

    [[nodiscard]] const struct iovec& operator[](size_t index) const noexcept {
        return m_iovecs[index];
    }

    [[nodiscard]] struct iovec& operator[](size_t index) noexcept {
        return m_iovecs[index];
    }

    [[nodiscard]] const struct iovec* begin() const noexcept {
        return data();
    }

    [[nodiscard]] const struct iovec* end() const noexcept {
        return data() + size();
    }

    [[nodiscard]] struct iovec* begin() noexcept {
        return data();
    }

    [[nodiscard]] struct iovec* end() noexcept {
        return data() + size();
    }

    [[nodiscard]] std::array<struct iovec, N>& storage() noexcept {
        return m_iovecs;
    }

    [[nodiscard]] const std::array<struct iovec, N>& storage() const noexcept {
        return m_iovecs;
    }

private:
    std::array<struct iovec, N> m_iovecs{}; ///< 内部 iovec 存储
    size_t m_count = 0;                     ///< 有效 iovec 数量
};

/**
 * @brief 紧凑化 iovec 数组，移除长度为 0 的项
 * @tparam N 数组容量
 * @param iovecs iovec 数组
 * @param count 输入的 iovec 数量
 * @return 紧凑化后的 iovec 数量
 */
template<size_t N>
size_t compact_iovecs(std::array<struct iovec, N>& iovecs, size_t count) noexcept {
    const size_t bounded = std::min(count, N);
    size_t write_index = 0;
    for (size_t read_index = 0; read_index < bounded; ++read_index) {
        if (iovecs[read_index].iov_len == 0) {
            continue;
        }
        if (write_index != read_index) {
            iovecs[write_index] = iovecs[read_index];
        }
        ++write_index;
    }
    return write_index;
}

/**
 * @brief 将源 iovec 数组复制到固定大小的输出数组
 * @tparam N 输出数组容量
 * @param source 源 iovec 数组指针
 * @param source_count 源 iovec 数量
 * @param out 输出数组
 * @return 实际复制的 iovec 数量
 */
template<size_t N>
size_t copy_bounded_iovecs(const struct iovec* source,
                         size_t source_count,
                         std::array<struct iovec, N>& out) noexcept {
    if (source == nullptr || source_count == 0) {
        return 0;
    }

    const size_t bounded = std::min(source_count, N);
    for (size_t i = 0; i < bounded; ++i) {
        out[i] = source[i];
    }
    return bounded;
}

/**
 * @brief 从 RingBuffer 借用读 iovec
 * @tparam N 最大 iovec 数量
 * @tparam RingBuffer RingBuffer 类型
 * @param ring_buffer RingBuffer 引用
 * @return 借用的 iovec 数组
 */
template<size_t N = 2, typename RingBuffer>
BorrowedIovecs<N> borrow_read_iovecs(const RingBuffer& ring_buffer) {
    BorrowedIovecs<N> out;
    out.capture_read(ring_buffer);
    return out;
}

/**
 * @brief 从 RingBuffer 借用写 iovec
 * @tparam N 最大 iovec 数量
 * @tparam RingBuffer RingBuffer 类型
 * @param ring_buffer RingBuffer 引用
 * @return 借用的 iovec 数组
 */
template<size_t N = 2, typename RingBuffer>
BorrowedIovecs<N> borrow_write_iovecs(const RingBuffer& ring_buffer) {
    BorrowedIovecs<N> out;
    out.capture_write(ring_buffer);
    return out;
}

/**
 * @brief iovec 窗口工具类
 * @details 提供 iovec 数组的过滤、绑定和查找操作，
 *          用于构建零拷贝的读写窗口。
 */
class IoVecWindow {
public:
    static size_t build_window(const struct iovec* source,
                              size_t source_count,
                              std::vector<struct iovec>& out) {
        out.clear();
        if (source == nullptr || source_count == 0) {
            return 0;
        }

        out.reserve(source_count);
        for (size_t i = 0; i < source_count; ++i) {
            if (source[i].iov_len == 0) {
                continue;
            }
            out.push_back(source[i]);
        }
        return out.size();
    }

    static size_t build_window(const std::vector<struct iovec>& source,
                              std::vector<struct iovec>& out) {
        return build_window(source.data(), source.size(), out);
    }

    template<size_t N>
    static size_t build_window(const std::array<struct iovec, N>& source,
                              size_t source_count,
                              std::vector<struct iovec>& out) {
        return build_window(source.data(), std::min(source_count, N), out);
    }

    template<size_t N>
    static size_t build_window(const BorrowedIovecs<N>& source,
                              std::vector<struct iovec>& out) {
        return build_window(source.data(), source.size(), out);
    }

    static const struct iovec* first_non_empty(const struct iovec* source,
                                             size_t source_count) noexcept {
        if (source == nullptr || source_count == 0) {
            return nullptr;
        }
        for (size_t i = 0; i < source_count; ++i) {
            if (source[i].iov_len > 0) {
                return &source[i];
            }
        }
        return nullptr;
    }

    static const struct iovec* first_non_empty(const std::vector<struct iovec>& source) noexcept {
        return first_non_empty(source.data(), source.size());
    }

    template<size_t N>
    static const struct iovec* first_non_empty(const std::array<struct iovec, N>& source,
                                             size_t source_count) noexcept {
        return first_non_empty(source.data(), std::min(source_count, N));
    }

    template<size_t N>
    static const struct iovec* first_non_empty(const BorrowedIovecs<N>& source) noexcept {
        return first_non_empty(source.data(), source.size());
    }

    static bool bind_first_non_empty(const struct iovec* source,
                                  size_t source_count,
                                  char*& buffer,
                                  size_t& length) noexcept {
        const struct iovec* first = first_non_empty(source, source_count);
        if (first == nullptr) {
            buffer = nullptr;
            length = 0;
            return false;
        }

        buffer = static_cast<char*>(first->iov_base);
        length = first->iov_len;
        return length > 0;
    }

    static bool bind_first_non_empty(const std::vector<struct iovec>& source,
                                  char*& buffer,
                                  size_t& length) noexcept {
        return bind_first_non_empty(source.data(), source.size(), buffer, length);
    }

    template<size_t N>
    static bool bind_first_non_empty(const std::array<struct iovec, N>& source,
                                  size_t source_count,
                                  char*& buffer,
                                  size_t& length) noexcept {
        return bind_first_non_empty(source.data(), std::min(source_count, N), buffer, length);
    }

    template<size_t N>
    static bool bind_first_non_empty(const BorrowedIovecs<N>& source,
                                  char*& buffer,
                                  size_t& length) noexcept {
        return bind_first_non_empty(source.data(), source.size(), buffer, length);
    }
};

/**
 * @brief iovec 字节操作工具类
 * @details 提供 iovec 数组的字节统计和前缀复制操作
 */
class IoVecBytes {
public:
    static size_t sum(const struct iovec* source, size_t source_count) noexcept {
        if (source == nullptr || source_count == 0) {
            return 0;
        }

        size_t total = 0;
        for (size_t i = 0; i < source_count; ++i) {
            total += source[i].iov_len;
        }
        return total;
    }

    template<size_t N>
    static size_t sum(const std::array<struct iovec, N>& source, size_t source_count) noexcept {
        return sum(source.data(), std::min(source_count, N));
    }

    static size_t sum(const std::vector<struct iovec>& source) noexcept {
        return sum(source.data(), source.size());
    }

    static size_t copy_prefix(const struct iovec* source,
                             size_t source_count,
                             uint8_t* destination,
                             size_t requested) noexcept {
        if (source == nullptr || source_count == 0 || destination == nullptr || requested == 0) {
            return 0;
        }

        size_t copied = 0;
        for (size_t i = 0; i < source_count && copied < requested; ++i) {
            const auto* src = static_cast<const uint8_t*>(source[i].iov_base);
            if (src == nullptr || source[i].iov_len == 0) {
                continue;
            }

            const size_t bytes = std::min(source[i].iov_len, requested - copied);
            std::memcpy(destination + copied, src, bytes);
            copied += bytes;
        }
        return copied;
    }

    template<size_t N>
    static size_t copy_prefix(const std::array<struct iovec, N>& source,
                             size_t source_count,
                             uint8_t* destination,
                             size_t requested) noexcept {
        return copy_prefix(source.data(), std::min(source_count, N), destination, requested);
    }

    static size_t copy_prefix(const std::vector<struct iovec>& source,
                             uint8_t* destination,
                             size_t requested) noexcept {
        return copy_prefix(source.data(), source.size(), destination, requested);
    }
};

/**
 * @brief iovec 游标，用于跟踪 writev 的发送进度（内置 4 段栈上 SBO，常见 1–4 段零堆分配）
 */
class IoVecCursor {
public:
    static constexpr size_t kInlineCapacity = 4;

    IoVecCursor() noexcept = default;

    explicit IoVecCursor(const std::vector<struct iovec>& iovecs) {
        reset(iovecs);
    }

    explicit IoVecCursor(std::vector<struct iovec>&& iovecs) {
        reset(std::move(iovecs));
    }

    void reset(const std::vector<struct iovec>& iovecs) {
        clear();
        reserve(iovecs.size());
        for (const auto& seg : iovecs) {
            append(seg);
        }
    }

    void reset(std::vector<struct iovec>&& iovecs) {
        if (iovecs.size() <= kInlineCapacity) {
            clear();
            for (const auto& seg : iovecs) {
                append(seg);
            }
            return;
        }
        m_using_overflow = true;
        m_overflow = std::move(iovecs);
        normalize_overflow();
    }

    template<size_t N>
    void reset(const std::array<struct iovec, N>& iovecs, size_t count) {
        clear();
        const size_t bounded = std::min(count, N);
        reserve(bounded);
        for (size_t i = 0; i < bounded; ++i) {
            append(iovecs[i]);
        }
    }

    [[nodiscard]] const struct iovec* data() const noexcept {
        if (empty()) {
            return nullptr;
        }
        return raw_data() + m_index;
    }

    [[nodiscard]] struct iovec* data() noexcept {
        if (empty()) {
            return nullptr;
        }
        return raw_data() + m_index;
    }

    [[nodiscard]] size_t count() const noexcept {
        const size_t total = total_size();
        return m_index >= total ? 0 : (total - m_index);
    }

    [[nodiscard]] bool empty() const noexcept {
        return count() == 0;
    }

    [[nodiscard]] size_t remaining_bytes() const noexcept {
        return m_remaining_bytes;
    }

    void clear() noexcept {
        if (m_using_overflow) {
            m_overflow.clear();
            m_using_overflow = false;
        }
        m_inline_size = 0;
        m_index = 0;
        m_remaining_bytes = 0;
    }

    void reserve(size_t capacity) {
        if (capacity <= kInlineCapacity && !m_using_overflow) {
            return;
        }
        promote_to_overflow(capacity);
    }

    void append(const struct iovec& seg) {
        if (seg.iov_len == 0) {
            return;
        }
        if (m_index >= total_size()) {
            m_inline_size = 0;
            if (m_using_overflow) {
                m_overflow.clear();
                m_using_overflow = false;
            }
            m_index = 0;
        }
        if (!m_using_overflow) {
            if (m_inline_size < kInlineCapacity) {
                m_inline[m_inline_size++] = seg;
                m_remaining_bytes += seg.iov_len;
                return;
            }
            promote_to_overflow(kInlineCapacity * 2);
        }
        m_overflow.push_back(seg);
        m_remaining_bytes += seg.iov_len;
    }

    size_t advance(size_t bytes) noexcept {
        if (bytes == 0 || empty()) {
            return 0;
        }

        size_t to_advance = std::min(bytes, m_remaining_bytes);
        size_t remaining = to_advance;
        struct iovec* buf = raw_data();
        const size_t total = total_size();

        while (remaining > 0 && m_index < total) {
            auto& seg = buf[m_index];
            if (remaining < seg.iov_len) {
                seg.iov_base = static_cast<char*>(seg.iov_base) + remaining;
                seg.iov_len -= remaining;
                remaining = 0;
                break;
            }

            remaining -= seg.iov_len;
            seg.iov_len = 0;
            ++m_index;
        }

        const size_t advanced = to_advance - remaining;
        m_remaining_bytes -= advanced;
        skip_leading_empty();

        if (m_index >= total_size()) {
            clear();
        }

        return advanced;
    }

    void export_window(std::vector<struct iovec>& out) const {
        out.clear();
        if (empty()) {
            return;
        }
        const struct iovec* start = data();
        out.assign(start, start + count());
    }

private:
    [[nodiscard]] size_t total_size() const noexcept {
        return m_using_overflow ? m_overflow.size() : m_inline_size;
    }

    [[nodiscard]] const struct iovec* raw_data() const noexcept {
        return m_using_overflow ? m_overflow.data() : m_inline.data();
    }

    [[nodiscard]] struct iovec* raw_data() noexcept {
        return m_using_overflow ? m_overflow.data() : m_inline.data();
    }

    void promote_to_overflow(size_t capacity) {
        if (m_using_overflow) {
            m_overflow.reserve(capacity);
            return;
        }
        m_overflow.clear();
        m_overflow.reserve(std::max(capacity, m_inline_size));
        for (size_t i = m_index; i < m_inline_size; ++i) {
            if (m_inline[i].iov_len > 0) {
                m_overflow.push_back(m_inline[i]);
            }
        }
        m_inline_size = 0;
        m_index = 0;
        m_using_overflow = true;
    }

    void normalize_overflow() noexcept {
        size_t write_index = 0;
        m_remaining_bytes = 0;
        for (size_t read_index = 0; read_index < m_overflow.size(); ++read_index) {
            const auto& seg = m_overflow[read_index];
            if (seg.iov_len == 0) {
                continue;
            }
            if (write_index != read_index) {
                m_overflow[write_index] = seg;
            }
            m_remaining_bytes += seg.iov_len;
            ++write_index;
        }
        m_overflow.resize(write_index);
        m_index = 0;
    }

    void skip_leading_empty() noexcept {
        const struct iovec* buf = raw_data();
        const size_t total = total_size();
        while (m_index < total && buf[m_index].iov_len == 0) {
            ++m_index;
        }
    }

    std::array<struct iovec, kInlineCapacity> m_inline{};
    std::vector<struct iovec> m_overflow{};
    size_t m_inline_size = 0;
    size_t m_index = 0;
    size_t m_remaining_bytes = 0;
    bool m_using_overflow = false;
};

using IoVecWriteState = IoVecCursor;

} // namespace galay::kernel

#endif // GALAY_IOVEC_UTILS_H
