/**
 * @file bytes.hpp
 * @brief Move-only byte container with optional ownership
 * @author galay-utils
 * @version 2.0.0
 *
 * @details Provides a raw byte metadata descriptor and a move-only container
 *          for owned byte buffers or non-owning views. Allocation failures are
 *          reported explicitly via `std::expected<..., BytesError>` without
 *          exceptions. Owned buffers maintain a physical trailing NUL byte at
 *          `data[size]` on every allocation/mutation so `c_str() const` is a
 *          pure, race-free read.
 */

#ifndef GALAY_UTILS_CACHE_BYTES_HPP
#define GALAY_UTILS_CACHE_BYTES_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <limits>
#include <string>
#include <string_view>

namespace galay::utils {

/// 字节分配与扩容错误码
enum class BytesError {
    kAllocationFailed, ///< malloc/realloc 内存分配失败
    kSizeOverflow,     ///< 请求长度或附加字节超出安全寻址上界
};

/**
 * @brief 获取 BytesError 的静态描述字符串
 */
[[nodiscard]] inline constexpr const char* bytes_error_string(BytesError error) noexcept {
    switch (error) {
    case BytesError::kAllocationFailed:
        return "byte buffer memory allocation failed";
    case BytesError::kSizeOverflow:
        return "byte buffer requested size overflow";
    }
    return "unknown bytes error";
}

/**
 * @brief Raw byte buffer metadata
 */
struct ByteMetaData {
    ByteMetaData() = default;

    explicit ByteMetaData(std::string& str) noexcept
        : data(reinterpret_cast<uint8_t*>(str.data()))
        , size(str.size())
        , capacity(str.capacity()) {}

    explicit ByteMetaData(std::string_view str) noexcept
        : data(reinterpret_cast<uint8_t*>(const_cast<char*>(str.data())))
        , size(str.size())
        , capacity(str.size()) {}

    explicit ByteMetaData(const char* str) noexcept
        : data(reinterpret_cast<uint8_t*>(const_cast<char*>(str))) {
        size = str == nullptr ? 0 : std::strlen(str);
        capacity = size;
    }

    explicit ByteMetaData(const uint8_t* str) noexcept
        : ByteMetaData(reinterpret_cast<const char*>(str)) {}

    ByteMetaData(const char* str, size_t length) noexcept
        : data(reinterpret_cast<uint8_t*>(const_cast<char*>(str)))
        , size(str == nullptr ? 0 : length)
        , capacity(str == nullptr ? 0 : length) {}

    ByteMetaData(const uint8_t* str, size_t length) noexcept
        : ByteMetaData(reinterpret_cast<const char*>(str), length) {}

    uint8_t* data = nullptr; ///< Pointer to the first byte
    size_t size = 0;         ///< Number of readable bytes
    size_t capacity = 0;     ///< Visible logical capacity in bytes
};

/**
 * @brief Allocate raw byte metadata with the requested capacity
 * @param length Visible logical capacity to allocate
 * @param spare_bytes Extra physical bytes (e.g. 1 for trailing '\0')
 * @return Metadata with size 0 and capacity `length`, or BytesError
 */
[[nodiscard]] inline std::expected<ByteMetaData, BytesError>
malloc_bytes(size_t length, size_t spare_bytes = 0) noexcept {
    ByteMetaData meta;
    if (length == 0) {
        return meta;
    }

    constexpr auto maximum = static_cast<size_t>(std::numeric_limits<std::ptrdiff_t>::max());
    if (spare_bytes > maximum || length > maximum - spare_bytes) {
        return std::unexpected(BytesError::kSizeOverflow);
    }

    meta.data = static_cast<uint8_t*>(std::malloc(length + spare_bytes));
    if (meta.data == nullptr) {
        return std::unexpected(BytesError::kAllocationFailed);
    }
    if (spare_bytes > 0) {
        meta.data[0] = '\0';
    }
    meta.size = 0;
    meta.capacity = length;
    return meta;
}

/**
 * @brief Deep-copy byte metadata into newly allocated storage
 */
[[nodiscard]] inline std::expected<ByteMetaData, BytesError>
deep_copy_bytes(const ByteMetaData& meta, size_t spare_bytes = 0) noexcept {
    auto allocated = malloc_bytes(meta.capacity, spare_bytes);
    if (!allocated) {
        return std::unexpected(allocated.error());
    }
    ByteMetaData copy = *allocated;
    copy.size = std::min(meta.size, copy.capacity);
    if (copy.data != nullptr && meta.data != nullptr && copy.size > 0) {
        std::memcpy(copy.data, meta.data, copy.size);
    }
    if (spare_bytes > 0 && copy.data != nullptr) {
        copy.data[copy.size] = '\0';
    }
    return copy;
}

/**
 * @brief Reallocate raw byte metadata to a new capacity
 */
[[nodiscard]] inline std::expected<void, BytesError>
realloc_bytes(ByteMetaData& meta, size_t length, size_t spare_bytes = 0) noexcept {
    if (length == 0) {
        if (meta.data != nullptr) {
            std::free(meta.data);
        }
        meta.data = nullptr;
        meta.size = 0;
        meta.capacity = 0;
        return {};
    }

    constexpr auto maximum = static_cast<size_t>(std::numeric_limits<std::ptrdiff_t>::max());
    if (spare_bytes > maximum || length > maximum - spare_bytes) {
        return std::unexpected(BytesError::kSizeOverflow);
    }

    void* resized = std::realloc(meta.data, length + spare_bytes);
    if (resized == nullptr) {
        return std::unexpected(BytesError::kAllocationFailed);
    }

    meta.data = static_cast<uint8_t*>(resized);
    meta.capacity = length;
    if (meta.size > length) {
        meta.size = length;
    }
    if (spare_bytes > 0) {
        meta.data[meta.size] = '\0';
    }
    return {};
}

/**
 * @brief Clear logical byte length without freeing allocated storage
 */
inline void clear_bytes(ByteMetaData& meta) noexcept {
    meta.size = 0;
}

/**
 * @brief Free raw byte metadata storage and reset all fields
 */
inline void free_bytes(ByteMetaData& meta) noexcept {
    if (meta.data != nullptr) {
        std::free(meta.data);
    }
    meta.data = nullptr;
    meta.size = 0;
    meta.capacity = 0;
}

/**
 * @brief Move-only byte sequence container with optional ownership
 * @details Owning instances are created via `create()` / `with_capacity()` and
 *          always allocate `capacity + 1` physical bytes (`>= size + 1`),
 *          keeping `data[size] == '\0'` on creation and every mutation so
 *          `c_str() const` never writes to memory.
 */
class Bytes {
public:
    Bytes() = default;

    Bytes(Bytes&& other) noexcept
        : m_meta(other.m_meta)
        , m_owned(other.m_owned) {
        other.reset();
    }

    Bytes(const Bytes&) = delete;

    Bytes& operator=(Bytes&& other) noexcept {
        if (this != &other) {
            clear();
            m_meta = other.m_meta;
            m_owned = other.m_owned;
            other.reset();
        }
        return *this;
    }

    Bytes& operator=(const Bytes&) = delete;

    ~Bytes() {
        clear();
    }

    /**
     * @brief Deep-copy an explicit byte range into owned storage
     */
    [[nodiscard]] static std::expected<Bytes, BytesError>
    create(const void* str, size_t length) noexcept {
        Bytes out;
        if (str == nullptr || length == 0) {
            if (str == nullptr && length > 0) {
                constexpr auto maximum =
                    static_cast<size_t>(std::numeric_limits<std::ptrdiff_t>::max());
                if (length > maximum - 1) {
                    return std::unexpected(BytesError::kSizeOverflow);
                }
            }
            return out;
        }

        auto allocated = malloc_bytes(length, 1);
        if (!allocated) {
            return std::unexpected(allocated.error());
        }
        out.m_meta = *allocated;
        std::memcpy(out.m_meta.data, str, length);
        out.m_meta.size = length;
        out.m_meta.data[out.m_meta.size] = '\0';
        out.m_owned = true;
        return out;
    }

    /**
     * @brief Deep-copy a string view into owned storage
     */
    [[nodiscard]] static std::expected<Bytes, BytesError>
    create(std::string_view str) noexcept {
        return create(str.data(), str.size());
    }

    /**
     * @brief Deep-copy a null-terminated C string into owned storage
     */
    [[nodiscard]] static std::expected<Bytes, BytesError>
    create(const char* str) noexcept {
        if (str == nullptr) {
            return Bytes{};
        }
        return create(str, std::strlen(str));
    }

    /**
     * @brief Deep-copy a null-terminated byte string into owned storage
     */
    [[nodiscard]] static std::expected<Bytes, BytesError>
    create(const uint8_t* str) noexcept {
        return create(reinterpret_cast<const char*>(str));
    }

    /**
     * @brief Allocate owned storage with size 0 and logical `capacity`
     *        (physically allocates `capacity + 1` bytes and writes leading `'\0'`)
     */
    [[nodiscard]] static std::expected<Bytes, BytesError>
    with_capacity(size_t capacity) noexcept {
        Bytes out;
        if (capacity == 0) {
            return out;
        }
        auto allocated = malloc_bytes(capacity, 1);
        if (!allocated) {
            return std::unexpected(allocated.error());
        }
        out.m_meta = *allocated;
        out.m_meta.data[0] = '\0';
        out.m_owned = true;
        return out;
    }

    /**
     * @brief Deep-copy readable bytes into a new owned container
     */
    [[nodiscard]] std::expected<Bytes, BytesError> clone() const noexcept {
        return create(m_meta.data, m_meta.size);
    }

    /**
     * @brief Create a non-owning view over a mutable string
     */
    static Bytes from_string(std::string& str) noexcept {
        Bytes bytes;
        bytes.m_meta = ByteMetaData(str);
        bytes.m_owned = false;
        return bytes;
    }

    /**
     * @brief Create a non-owning view over a string view
     */
    static Bytes from_string(std::string_view str) noexcept {
        Bytes bytes;
        bytes.m_meta = ByteMetaData(str);
        bytes.m_owned = false;
        return bytes;
    }

    /**
     * @brief Create a non-owning view over an explicit char range
     */
    static Bytes from_c_string(const char* str, size_t length, size_t capacity) noexcept {
        Bytes bytes;
        bytes.m_meta.data = reinterpret_cast<uint8_t*>(const_cast<char*>(str));
        bytes.m_meta.size = str == nullptr ? 0 : length;
        bytes.m_meta.capacity = str == nullptr ? 0 : capacity;
        bytes.m_owned = false;
        return bytes;
    }

    /**
     * @brief Get the byte data pointer
     */
    [[nodiscard]] const uint8_t* data() const noexcept {
        return m_meta.data;
    }

    /**
     * @brief Get data as a C string without mutating underlying storage
     * @details Owned byte buffers maintain `data[size] == '\0'` in their spare
     *          byte on creation/mutation, so `c_str() const` is data-race free.
     *          Non-owning views are returned as-is without writing to borrowed memory.
     */
    [[nodiscard]] const char* c_str() const noexcept {
        if (m_meta.data == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<const char*>(m_meta.data);
    }

    [[nodiscard]] size_t size() const noexcept {
        return m_meta.size;
    }

    [[nodiscard]] size_t capacity() const noexcept {
        return m_meta.capacity;
    }

    [[nodiscard]] bool empty() const noexcept {
        return m_meta.size == 0;
    }

    void clear() noexcept {
        if (m_owned) {
            free_bytes(m_meta);
            m_owned = false;
        } else {
            reset();
        }
    }

    [[nodiscard]] std::string to_string() const {
        if (m_meta.data == nullptr || m_meta.size == 0) {
            return {};
        }
        return std::string(reinterpret_cast<const char*>(m_meta.data), m_meta.size);
    }

    [[nodiscard]] std::string_view to_string_view() const noexcept {
        if (m_meta.data == nullptr || m_meta.size == 0) {
            return {};
        }
        return std::string_view(reinterpret_cast<const char*>(m_meta.data), m_meta.size);
    }

    [[nodiscard]] bool operator==(const Bytes& other) const noexcept {
        if (m_meta.size != other.m_meta.size) {
            return false;
        }
        if (m_meta.size == 0) {
            return true;
        }
        if (m_meta.data == other.m_meta.data) {
            return true;
        }
        if (m_meta.data == nullptr || other.m_meta.data == nullptr) {
            return false;
        }
        return std::memcmp(m_meta.data, other.m_meta.data, m_meta.size) == 0;
    }

    [[nodiscard]] bool operator!=(const Bytes& other) const noexcept {
        return !(*this == other);
    }

private:
    void reset() noexcept {
        m_meta.data = nullptr;
        m_meta.size = 0;
        m_meta.capacity = 0;
        m_owned = false;
    }

    ByteMetaData m_meta;
    bool m_owned = false;
};

} // namespace galay::utils

#endif // GALAY_UTILS_CACHE_BYTES_HPP
