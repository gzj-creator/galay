/**
 * @file span_json_utils.h
 * @brief galay-tracing 内部 Span JSON 序列化共享工具（仅限 .cc 实现文件包含）
 */

#pragma once

#include "span.h"

#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace galay::tracing::detail {

[[nodiscard]] constexpr bool is_utf8_cont(unsigned char b) noexcept {
    return (b & 0xC0U) == 0x80U;
}

inline void append_json_string(std::string& out, std::string_view value) {
    static constexpr char kHex[] = "0123456789abcdef";

    out.push_back('"');
    const std::size_t n = value.size();
    for (std::size_t i = 0; i < n;) {
        const auto ch = static_cast<unsigned char>(value[i]);
        if (ch < 0x80U) {
            ++i;
            switch (ch) {
            case '"':
                out.append("\\\"");
                break;
            case '\\':
                out.append("\\\\");
                break;
            case '\b':
                out.append("\\b");
                break;
            case '\f':
                out.append("\\f");
                break;
            case '\n':
                out.append("\\n");
                break;
            case '\r':
                out.append("\\r");
                break;
            case '\t':
                out.append("\\t");
                break;
            default:
                if (ch < 0x20U) {
                    out.append("\\u00");
                    out.push_back(kHex[ch >> 4U]);
                    out.push_back(kHex[ch & 0x0FU]);
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
            }
            continue;
        }

        if (ch >= 0xC2U && ch <= 0xDFU) {
            if (i + 1 < n && is_utf8_cont(static_cast<unsigned char>(value[i + 1]))) {
                out.append(value.data() + i, 2);
                i += 2;
                continue;
            }
            out.append("\\uFFFD");
            ++i;
            continue;
        }

        if (ch >= 0xE0U && ch <= 0xEFU) {
            if (i + 2 < n) {
                const auto b1 = static_cast<unsigned char>(value[i + 1]);
                const auto b2 = static_cast<unsigned char>(value[i + 2]);
                const bool valid_b1 = is_utf8_cont(b1) &&
                    !(ch == 0xE0U && b1 < 0xA0U) &&
                    !(ch == 0xEDU && b1 >= 0xA0U);
                if (valid_b1 && is_utf8_cont(b2)) {
                    out.append(value.data() + i, 3);
                    i += 3;
                    continue;
                }
                if (valid_b1) {
                    out.append("\\uFFFD");
                    i += 2;
                    continue;
                }
            } else if (i + 1 < n) {
                const auto b1 = static_cast<unsigned char>(value[i + 1]);
                const bool valid_b1 = is_utf8_cont(b1) &&
                    !(ch == 0xE0U && b1 < 0xA0U) &&
                    !(ch == 0xEDU && b1 >= 0xA0U);
                if (valid_b1) {
                    out.append("\\uFFFD");
                    i += 2;
                    continue;
                }
            }
            out.append("\\uFFFD");
            ++i;
            continue;
        }

        if (ch >= 0xF0U && ch <= 0xF4U) {
            const bool has1 = (i + 1 < n);
            const auto b1 = has1 ? static_cast<unsigned char>(value[i + 1]) : 0U;
            const bool valid_b1 = has1 && is_utf8_cont(b1) &&
                !(ch == 0xF0U && b1 < 0x90U) &&
                !(ch == 0xF4U && b1 >= 0x90U);
            if (valid_b1) {
                const bool valid_b2 = (i + 2 < n) && is_utf8_cont(static_cast<unsigned char>(value[i + 2]));
                if (valid_b2) {
                    const bool valid_b3 = (i + 3 < n) && is_utf8_cont(static_cast<unsigned char>(value[i + 3]));
                    if (valid_b3) {
                        out.append(value.data() + i, 4);
                        i += 4;
                        continue;
                    }
                    out.append("\\uFFFD");
                    i += 3;
                    continue;
                }
                out.append("\\uFFFD");
                i += 2;
                continue;
            }
            out.append("\\uFFFD");
            ++i;
            continue;
        }

        out.append("\\uFFFD");
        ++i;
    }
    out.push_back('"');
}

template <typename Number>
inline void append_number(std::string& out, Number value) {
    std::array<char, 32> buffer{};
    auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (error == std::errc{}) {
        out.append(buffer.data(), static_cast<std::size_t>(end - buffer.data()));
    } else {
        out.push_back('0');
    }
}

template <typename Id>
inline void append_hex_id(std::string& out, const Id& id) {
    const auto hex = id.to_hex_array();
    out.append(hex.data(), hex.size());
}

[[nodiscard]] inline std::int64_t steady_to_unix_nano(Span::Clock::time_point timestamp) noexcept {
    static const auto kSteadyBase = Span::Clock::now();
    static const auto kSystemBase = std::chrono::system_clock::now();
    const auto delta = timestamp - kSteadyBase;
    const auto wall = kSystemBase + std::chrono::duration_cast<std::chrono::system_clock::duration>(delta);
    return std::chrono::duration_cast<std::chrono::nanoseconds>(wall.time_since_epoch()).count();
}

} // namespace galay::tracing::detail
