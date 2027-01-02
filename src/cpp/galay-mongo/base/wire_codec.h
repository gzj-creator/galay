#ifndef GALAY_MONGO_BASE_WIRE_CODEC_H
#define GALAY_MONGO_BASE_WIRE_CODEC_H

#include "mongo_error.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <string>

namespace galay::mongo::detail
{

inline constexpr size_t kMaxPipelineReserveHint = 48u * 1024u * 1024u;

[[nodiscard]] inline uint32_t read_uint32_le(const char* p) noexcept
{
    return (static_cast<uint32_t>(static_cast<uint8_t>(p[0]))      ) |
           (static_cast<uint32_t>(static_cast<uint8_t>(p[1])) <<  8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(p[2])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(p[3])) << 24);
}

[[nodiscard]] inline int32_t read_int32_le(const char* p) noexcept
{
    return static_cast<int32_t>(read_uint32_le(p));
}

[[nodiscard]] inline int64_t read_int64_le(const char* p) noexcept
{
    uint64_t value = 0;
    for (size_t i = 0; i < 8; ++i) {
        value |= (static_cast<uint64_t>(static_cast<uint8_t>(p[i])) << (8 * i));
    }
    return static_cast<int64_t>(value);
}

inline void write_int32_le(char* p, int32_t value) noexcept
{
    const auto u = static_cast<uint32_t>(value);
    p[0] = static_cast<char>(u & 0xFFu);
    p[1] = static_cast<char>((u >> 8) & 0xFFu);
    p[2] = static_cast<char>((u >> 16) & 0xFFu);
    p[3] = static_cast<char>((u >> 24) & 0xFFu);
}

inline void write_int32_le_at(std::string& out, size_t pos, int32_t value) noexcept
{
    write_int32_le(out.data() + pos, value);
}

inline void append_uint32_le(std::string& out, uint32_t value)
{
    out.push_back(static_cast<char>(value & 0xFFu));
    out.push_back(static_cast<char>((value >> 8) & 0xFFu));
    out.push_back(static_cast<char>((value >> 16) & 0xFFu));
    out.push_back(static_cast<char>((value >> 24) & 0xFFu));
}

inline void append_int32_le(std::string& out, int32_t value)
{
    append_uint32_le(out, static_cast<uint32_t>(value));
}

inline void append_int64_le(std::string& out, int64_t value)
{
    const auto u = static_cast<uint64_t>(value);
    for (size_t i = 0; i < 8; ++i) {
        out.push_back(static_cast<char>((u >> (8 * i)) & 0xFFu));
    }
}

inline void append_double_le(std::string& out, double value)
{
    static_assert(sizeof(double) == sizeof(uint64_t), "Unexpected double size");
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    append_int64_le(out, static_cast<int64_t>(bits));
}

[[nodiscard]] inline int decode_hex_nibble(char ch) noexcept
{
    const auto c = static_cast<unsigned char>(ch);
    if (c >= '0' && c <= '9') return static_cast<int>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<int>(10 + (c - 'a'));
    if (c >= 'A' && c <= 'F') return static_cast<int>(10 + (c - 'A'));
    return -1;
}

[[nodiscard]] inline int32_t allocate_request_id_block(int32_t& next_request_id,
                                                       size_t count = 1) noexcept
{
    constexpr uint64_t kMaxId = static_cast<uint64_t>(std::numeric_limits<int32_t>::max());
    if (next_request_id <= 0) {
        next_request_id = 1;
    }
    const int32_t first = next_request_id;
    if (count == 0) {
        return first;
    }
    const uint64_t step = static_cast<uint64_t>(count) % kMaxId;
    uint64_t next = static_cast<uint64_t>(first - 1) + step;
    if (next >= kMaxId) {
        next -= kMaxId;
    }
    next_request_id = static_cast<int32_t>(next + 1);
    return first;
}

[[nodiscard]] inline int32_t request_id_at_offset(int32_t first_request_id,
                                                  size_t offset) noexcept
{
    constexpr uint64_t kMaxId = static_cast<uint64_t>(std::numeric_limits<int32_t>::max());
    if (first_request_id <= 0) {
        first_request_id = 1;
    }
    const uint64_t step = static_cast<uint64_t>(offset) % kMaxId;
    uint64_t value = static_cast<uint64_t>(first_request_id - 1) + step;
    if (value >= kMaxId) {
        value -= kMaxId;
    }
    return static_cast<int32_t>(value + 1);
}

[[nodiscard]] inline size_t compute_pipeline_reserve_hint(size_t command_count,
                                                          size_t reserve_per_command) noexcept
{
    if (command_count == 0) {
        return 0;
    }
    const size_t per_cmd = std::max<size_t>(32u, reserve_per_command);
    if (per_cmd >= kMaxPipelineReserveHint || command_count > kMaxPipelineReserveHint / per_cmd) {
        return kMaxPipelineReserveHint;
    }
    return per_cmd * command_count;
}

[[nodiscard]] inline std::string make_oom_error_string() noexcept
{
    try {
        return std::string("out of memory");
    } catch (...) {
        return std::string{};
    }
}

[[nodiscard]] inline std::string make_unknown_error_string() noexcept
{
    try {
        return std::string("internal error");
    } catch (...) {
        return std::string{};
    }
}

[[nodiscard]] inline std::string make_exception_error_string(const std::exception& e) noexcept
{
    try {
        const char* what = e.what();
        if (what != nullptr && what[0] != '\0') {
            return std::string(what);
        }
        return std::string("internal error");
    } catch (...) {
        return make_unknown_error_string();
    }
}

[[nodiscard]] inline MongoError make_oom_mongo_error() noexcept
{
    try {
        return MongoError(MongoErrorType::kInternal, "out of memory");
    } catch (...) {
        return MongoError(MongoErrorType::kInternal);
    }
}

[[nodiscard]] inline MongoError make_unknown_mongo_error() noexcept
{
    try {
        return MongoError(MongoErrorType::kInternal, "internal error");
    } catch (...) {
        return MongoError(MongoErrorType::kInternal);
    }
}

[[nodiscard]] inline MongoError make_exception_mongo_error(const std::exception& e) noexcept
{
    try {
        const char* what = e.what();
        if (what != nullptr && what[0] != '\0') {
            return MongoError(MongoErrorType::kInternal, std::string(what));
        }
        return MongoError(MongoErrorType::kInternal, "internal error");
    } catch (...) {
        return make_unknown_mongo_error();
    }
}

} // namespace galay::mongo::detail

#endif // GALAY_MONGO_BASE_WIRE_CODEC_H
