#include "ws_frame.h"
#include "../common/macro.hpp"

#include "../utils/ws_helper.h"

#include <algorithm>
#include <cstring>
#include <limits>

#if defined(GALAY_WS_SIMD_X86)
    #include <immintrin.h>
#elif defined(GALAY_WS_SIMD_NEON)
    #include <arm_neon.h>
#endif

namespace galay::websocket
{

namespace {

void apply_mask_bytes_impl(char* data, size_t len, const uint8_t masking_key[4]) {
    if (data == nullptr || len == 0) {
        return;
    }

    size_t i = 0;
    uint8_t* ptr = reinterpret_cast<uint8_t*>(data);

#if defined(GALAY_WS_SIMD_NEON)
    if (len >= 16) {
        uint8_t mask_array[16];
        for (int j = 0; j < 16; ++j) {
            mask_array[j] = masking_key[j % 4];
        }
        uint8x16_t mask_vec = vld1q_u8(mask_array);

        for (; i + 16 <= len; i += 16) {
            uint8x16_t data_vec = vld1q_u8(ptr + i);
            uint8x16_t result = veorq_u8(data_vec, mask_vec);
            vst1q_u8(ptr + i, result);
        }
    }
#elif defined(GALAY_WS_SIMD_X86)
    if (len >= 16) {
        uint32_t mask32;
        // memcpy 支持未对齐的 key；返回的目标地址无需使用。
        (void)std::memcpy(&mask32, masking_key, sizeof(mask32));
        __m128i mask_vec = _mm_set1_epi32(static_cast<int>(mask32));

        for (; i + 16 <= len; i += 16) {
            __m128i data_vec = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + i));
            __m128i result = _mm_xor_si128(data_vec, mask_vec);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(ptr + i), result);
        }
    }
#endif

    if (i + 8 <= len) {
        uint64_t mask64;
        std::memcpy(&mask64, masking_key, 4);
        std::memcpy(reinterpret_cast<uint8_t*>(&mask64) + 4, masking_key, 4);

        for (; i + 8 <= len; i += 8) {
            uint64_t chunk;
            std::memcpy(&chunk, ptr + i, sizeof(chunk));
            chunk ^= mask64;
            std::memcpy(ptr + i, &chunk, sizeof(chunk));
        }
    }

    if (i + 4 <= len) {
        uint32_t mask32;
        std::memcpy(&mask32, masking_key, 4);
        uint32_t chunk;
        std::memcpy(&chunk, ptr + i, sizeof(chunk));
        chunk ^= mask32;
        std::memcpy(ptr + i, &chunk, sizeof(chunk));
        i += 4;
    }

    for (; i < len; ++i) {
        ptr[i] ^= masking_key[i % 4];
    }
}

class IovecCursor {
public:
    IovecCursor(const iovec* iovecs, size_t iovec_count, size_t total_length)
        : m_iovecs(iovecs)
        , m_iov_count(iovec_count)
        , m_total_length(total_length)
        , m_iov_index(0)
        , m_iov_offset(0)
        , m_consumed(0)
    {
    }

    size_t consumed() const {
        return m_consumed;
    }

    size_t remaining() const {
        return m_total_length - m_consumed;
    }

    bool read_byte(uint8_t& out) {
        return read_bytes(&out, 1);
    }

    bool skip_bytes(size_t len) noexcept {
        size_t need = len;
        while (need > 0) {
            if (m_iovecs == nullptr || m_iov_index >= m_iov_count) {
                return false;
            }
            const auto& iov = m_iovecs[m_iov_index];
            if (m_iov_offset >= iov.iov_len) {
                ++m_iov_index;
                m_iov_offset = 0;
                continue;
            }
            const size_t available = iov.iov_len - m_iov_offset;
            const size_t take = std::min(available, need);
            need -= take;
            m_iov_offset += take;
            m_consumed += take;
            if (m_iov_offset == iov.iov_len) {
                ++m_iov_index;
                m_iov_offset = 0;
            }
        }
        return true;
    }

    bool read_bytes(void* dst, size_t len) {
        uint8_t* out = static_cast<uint8_t*>(dst);
        size_t need = len;

        while (need > 0) {
            if (m_iovecs == nullptr || m_iov_index >= m_iov_count) {
                return false;
            }

            const auto& iov = m_iovecs[m_iov_index];
            if (m_iov_offset >= iov.iov_len) {
                ++m_iov_index;
                m_iov_offset = 0;
                continue;
            }

            const size_t available = iov.iov_len - m_iov_offset;
            const size_t take = std::min(available, need);

            std::memcpy(out,
                       static_cast<const uint8_t*>(iov.iov_base) + m_iov_offset,
                       take);

            out += take;
            need -= take;
            m_iov_offset += take;
            m_consumed += take;

            if (m_iov_offset == iov.iov_len) {
                ++m_iov_index;
                m_iov_offset = 0;
            }
        }

        return true;
    }

private:
    const iovec* m_iovecs;
    size_t m_iov_count;
    size_t m_total_length;
    size_t m_iov_index;
    size_t m_iov_offset;
    size_t m_consumed;
};

alignas(64) constexpr uint8_t kUtf8Dfa[364] = {
    // Character classes for 0x00..0xFF:
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,  9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,
    7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,  7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
    8,8,2,2,2,2,2,2,2,2,2,2,2,2,2,2,  2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,
    10,3,3,3,3,3,3,3,3,3,3,3,3,4,3,3, 11,6,6,6,5,8,8,8,8,8,8,8,8,8,8,8,

    // State transition table (9 states x 12 classes):
    0,12,24,36,60,96,84,12,12,12,48,72,  // state 0  (accept)
    12,12,12,12,12,12,12,12,12,12,12,12, // state 12 (reject)
    12, 0,12,12,12,12,12, 0,12, 0,12,12, // state 24
    12,24,12,12,12,12,12,24,12,24,12,12, // state 36
    12,12,12,12,12,12,12,24,12,12,12,12, // state 48 (after 0xE0)
    12,24,12,12,12,12,12,12,12,24,12,12, // state 60 (after 0xED)
    12,12,12,12,12,12,12,36,12,36,12,12, // state 72 (after 0xF0)
    12,36,12,12,12,12,12,36,12,36,12,12, // state 84 (after 0xF1..0xF3)
    12,36,12,12,12,12,12,12,12,12,12,12, // state 96 (after 0xF4)
};

inline uint32_t utf8_dfa_step(uint32_t state, uint8_t byte) noexcept
{
    const uint32_t type = kUtf8Dfa[byte];
    return kUtf8Dfa[256 + state + type];
}

constexpr bool is_valid_ws_wire_close_code(uint16_t code) noexcept
{
    return ((code >= 1000 && code <= 1014) &&
            code != 1004 &&
            code != 1005 &&
            code != 1006) ||
           (code >= 3000 && code <= 4999);
}

} // namespace

bool WsUtf8Validator::feed(const char* data, size_t len) noexcept
{
    if (state == kReject) {
        return false;
    }
    if (data == nullptr || len == 0) {
        return true;
    }

    const auto* ptr = reinterpret_cast<const uint8_t*>(data);
    size_t i = 0;
    uint32_t s = state;

    while (i < len) {
        if (s == kAccept && i + 16 <= len) {
#if defined(GALAY_WS_SIMD_NEON)
            const uint8x16_t high_bit_mask = vdupq_n_u8(0x80);
            while (i + 16 <= len) {
                const uint8x16_t chunk = vld1q_u8(ptr + i);
                const uint64x2_t result = vreinterpretq_u64_u8(vandq_u8(chunk, high_bit_mask));
                if (vgetq_lane_u64(result, 0) != 0 || vgetq_lane_u64(result, 1) != 0) {
                    break;
                }
                i += 16;
            }
#elif defined(GALAY_WS_SIMD_X86)
            const __m128i high_bit_mask = _mm_set1_epi8(static_cast<char>(0x80));
            while (i + 16 <= len) {
                const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + i));
                if (_mm_movemask_epi8(_mm_and_si128(chunk, high_bit_mask)) != 0) {
                    break;
                }
                i += 16;
            }
#endif
            if (i >= len) {
                break;
            }
        }
        s = utf8_dfa_step(s, ptr[i++]);
        if (s == kReject) {
            state = kReject;
            return false;
        }
    }

    state = s;
    return true;
}

bool WsUtf8Validator::feed_masked(const char* data,
                                  size_t len,
                                  const uint8_t masking_key[4],
                                  size_t mask_offset) noexcept
{
    if (state == kReject) {
        return false;
    }
    if (data == nullptr || len == 0) {
        return true;
    }

    const auto* ptr = reinterpret_cast<const uint8_t*>(data);
    size_t i = 0;
    uint32_t s = state;

#if defined(GALAY_WS_SIMD_NEON) || defined(GALAY_WS_SIMD_X86)
    uint8_t mask_array[16];
    for (size_t j = 0; j < 16; ++j) {
        mask_array[j] = masking_key[(mask_offset + j) & 3U];
    }
#endif

    while (i < len) {
        if (s == kAccept && ((i & 3U) == 0U) && i + 16 <= len) {
#if defined(GALAY_WS_SIMD_NEON)
            const uint8x16_t mask_vec = vld1q_u8(mask_array);
            const uint8x16_t high_bit_mask = vdupq_n_u8(0x80);
            while (i + 16 <= len) {
                const uint8x16_t unmasked = veorq_u8(vld1q_u8(ptr + i), mask_vec);
                const uint64x2_t result = vreinterpretq_u64_u8(vandq_u8(unmasked, high_bit_mask));
                if (vgetq_lane_u64(result, 0) != 0 || vgetq_lane_u64(result, 1) != 0) {
                    break;
                }
                i += 16;
            }
#elif defined(GALAY_WS_SIMD_X86)
            const __m128i mask_vec = _mm_loadu_si128(reinterpret_cast<const __m128i*>(mask_array));
            const __m128i high_bit_mask = _mm_set1_epi8(static_cast<char>(0x80));
            while (i + 16 <= len) {
                const __m128i unmasked =
                    _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + i)), mask_vec);
                if (_mm_movemask_epi8(_mm_and_si128(unmasked, high_bit_mask)) != 0) {
                    break;
                }
                i += 16;
            }
#endif
            if (i >= len) {
                break;
            }
        }

        const uint8_t byte = ptr[i] ^ masking_key[(mask_offset + i) & 3U];
        ++i;
        s = utf8_dfa_step(s, byte);
        if (s == kReject) {
            state = kReject;
            return false;
        }
    }

    state = s;
    return true;
}

std::expected<void, WsError>
WsFrameParser::parse_header_from_io_vec(const struct iovec* iovecs,
                                        size_t iovec_count,
                                        WsFrameHeader& header,
                                        size_t& header_bytes,
                                        bool is_server)
{
    header_bytes = 0;
    const size_t total_length = get_total_length(iovecs, iovec_count);
    if (total_length < 2) {
        return std::unexpected(WsError(kWsIncomplete));
    }

    IovecCursor cursor(iovecs, iovec_count, total_length);
    uint8_t byte1 = 0;
    uint8_t byte2 = 0;
    if (!cursor.read_byte(byte1)) {
        return std::unexpected(WsError(kWsIncomplete));
    }

    header.fin = (byte1 & 0x80) != 0;
    header.rsv1 = (byte1 & 0x40) != 0;
    header.rsv2 = (byte1 & 0x20) != 0;
    header.rsv3 = (byte1 & 0x10) != 0;

    if (header.rsv1 || header.rsv2 || header.rsv3) {
        return std::unexpected(WsError(kWsReservedBitsSet));
    }

    const uint8_t opcode_value = byte1 & 0x0F;
    if (opcode_value > 0x0A || (opcode_value > 0x02 && opcode_value < 0x08)) {
        return std::unexpected(WsError(kWsInvalidOpcode));
    }
    header.opcode = static_cast<WsOpcode>(opcode_value);

    if (is_control_frame(header.opcode) && !header.fin) {
        return std::unexpected(WsError(kWsControlFrameFragmented));
    }

    if (!cursor.read_byte(byte2)) {
        return std::unexpected(WsError(kWsIncomplete));
    }

    header.mask = (byte2 & 0x80) != 0;
    if (is_server && !header.mask) {
        return std::unexpected(WsError(kWsMaskRequired));
    }
    if (!is_server && header.mask) {
        return std::unexpected(WsError(kWsMaskNotAllowed));
    }

    const uint8_t payload_len = byte2 & 0x7F;
    if (payload_len < 126) {
        header.payload_length = payload_len;
    } else if (payload_len == 126) {
        uint8_t len_buf[2];
        if (!cursor.read_bytes(len_buf, sizeof(len_buf))) {
            return std::unexpected(WsError(kWsIncomplete));
        }
        const uint16_t extended_len = (static_cast<uint16_t>(len_buf[0]) << 8) | len_buf[1];
        if (extended_len < 126) {
            return std::unexpected(WsError(kWsInvalidPayloadLength));
        }
        header.payload_length = extended_len;
    } else {
        uint8_t len_buf[8];
        if (!cursor.read_bytes(len_buf, sizeof(len_buf))) {
            return std::unexpected(WsError(kWsIncomplete));
        }
        if ((len_buf[0] & 0x80) != 0) {
            return std::unexpected(WsError(kWsInvalidPayloadLength));
        }
        uint64_t extended_len = 0;
        for (size_t i = 0; i < sizeof(len_buf); ++i) {
            extended_len = (extended_len << 8) | len_buf[i];
        }
        if (extended_len <= 0xFFFF) {
            return std::unexpected(WsError(kWsInvalidPayloadLength));
        }
        header.payload_length = extended_len;
    }

    if (is_control_frame(header.opcode) && header.payload_length > 125) {
        return std::unexpected(WsError(kWsControlFrameTooLarge));
    }

    if (header.payload_length > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        return std::unexpected(WsError(kWsInvalidFrame));
    }

    if (header.mask) {
        if (!cursor.read_bytes(header.masking_key, sizeof(header.masking_key))) {
            return std::unexpected(WsError(kWsIncomplete));
        }
    } else {
        std::memset(header.masking_key, 0, sizeof(header.masking_key));
    }

    header_bytes = cursor.consumed();
    return {};
}

std::expected<void, WsError> WsFrameParser::validate_close_payload(std::string_view payload)
{
    if (payload.empty()) {
        return {};
    }
    if (payload.size() == 1) {
        return std::unexpected(WsError(kWsInvalidPayloadLength));
    }
    if (payload.size() > 125) {
        return std::unexpected(WsError(kWsControlFrameTooLarge));
    }
    const uint16_t code =
        (static_cast<uint16_t>(static_cast<uint8_t>(payload[0])) << 8) |
        static_cast<uint8_t>(payload[1]);
    if (!is_valid_ws_wire_close_code(code)) {
        return std::unexpected(WsError(kWsInvalidCloseCode));
    }
    if (payload.size() > 2 &&
        !is_valid_utf8_bytes(payload.data() + 2, payload.size() - 2)) {
        return std::unexpected(WsError(kWsInvalidUtf8));
    }
    return {};
}

std::expected<size_t, WsError>
WsFrameParser::from_io_vec(const std::vector<iovec>& iovecs, WsFrame& frame, bool is_server)
{
    return from_io_vec(iovecs.data(), iovecs.size(), frame, is_server);
}

std::expected<size_t, WsError>
WsFrameParser::from_io_vec(const struct iovec* iovecs, size_t iovec_count, WsFrame& frame, bool is_server)
{
    size_t header_bytes = 0;
    if (auto header_res = parse_header_from_io_vec(
            iovecs, iovec_count, frame.header, header_bytes, is_server);
        !header_res) {
        return std::unexpected(std::move(header_res.error()));
    }

    const size_t total_length = get_total_length(iovecs, iovec_count);
    const size_t payload_size = static_cast<size_t>(frame.header.payload_length);
    if (total_length < header_bytes || total_length - header_bytes < payload_size) {
        return std::unexpected(WsError(kWsIncomplete));
    }

    IovecCursor cursor(iovecs, iovec_count, total_length);
    if (!cursor.skip_bytes(header_bytes)) {
        return std::unexpected(WsError(kWsIncomplete));
    }

    frame.payload.clear();
    if (payload_size > 0) {
        bool read_ok = false;
        frame.payload.resize_and_overwrite(payload_size, [&](char* dst, size_t n) noexcept -> size_t {
            read_ok = cursor.read_bytes(dst, n);
            return read_ok ? n : 0;
        });
        if (!read_ok) {
            return std::unexpected(WsError(kWsInvalidFrame));
        }
    }

    if (frame.header.mask) {
        apply_mask(frame.payload, frame.header.masking_key);
    }

    if (frame.header.opcode == WsOpcode::Close) {
        if (auto valid = validate_close_payload(frame.payload); !valid) {
            return std::unexpected(std::move(valid.error()));
        }
    }

    // 验证文本帧的UTF-8编码（FIN=0 时利用增量 DFA 立即拒绝非法序列，允许合法截断尾字节）
    if (frame.header.opcode == WsOpcode::Text) {
        WsUtf8Validator utf8_validator;
        if (!utf8_validator.feed(frame.payload.data(), frame.payload.size()) ||
            (frame.header.fin && !utf8_validator.accepted())) {
            return std::unexpected(WsError(kWsInvalidUtf8));
        }
    }

    return cursor.consumed();
}

std::string WsFrameParser::to_bytes(const WsFrame& frame, bool use_mask)
{
    std::string result;
    encode_into(result, frame, use_mask);
    return result;
}

void WsFrameParser::encode_into(std::string& out, const WsFrame& frame, bool use_mask)
{
    const uint64_t payload_len = frame.payload.size();
    const size_t header_len = ws_frame_header_length(payload_len, use_mask);
    uint8_t masking_key[4] = {0, 0, 0, 0};

    out.clear();
    out.reserve(header_len + static_cast<size_t>(payload_len));
    append_ws_frame_header(out, frame, payload_len, use_mask, masking_key);
    if (payload_len == 0) {
        return;
    }

    const size_t payload_offset = out.size();
    out.append(frame.payload.data(), frame.payload.size());
    if (use_mask) {
        WsFrameParser::apply_mask_bytes(out.data() + payload_offset, static_cast<size_t>(payload_len), masking_key);
    }
}

void WsFrameParser::encode_message_into(std::string& out,
                                      WsOpcode opcode,
                                      std::string_view payload,
                                      bool fin,
                                      bool use_mask)
{
    const uint64_t payload_len = payload.size();
    const size_t header_len = ws_frame_header_length(payload_len, use_mask);
    uint8_t masking_key[4] = {0, 0, 0, 0};

    out.clear();
    out.reserve(header_len + static_cast<size_t>(payload_len));
    append_ws_frame_header(out, opcode, fin, false, false, false, payload_len, use_mask, masking_key);
    if (payload_len == 0) {
        return;
    }

    const size_t payload_offset = out.size();
    out.append(payload.data(), payload.size());
    if (use_mask) {
        WsFrameParser::apply_mask_bytes(out.data() + payload_offset, static_cast<size_t>(payload_len), masking_key);
    }
}

void WsFrameParser::encode_message_into(std::string& out,
                                      WsOpcode opcode,
                                      std::string&& payload,
                                      bool fin,
                                      bool use_mask)
{
    const size_t payload_size = payload.size();
    const uint64_t payload_len = static_cast<uint64_t>(payload_size);
    const size_t header_len = ws_frame_header_length(payload_len, use_mask);
    uint8_t masking_key[4] = {0, 0, 0, 0};

    if (payload_size == 0) {
        out.clear();
        out.reserve(header_len);
        append_ws_frame_header(out, opcode, fin, false, false, false, 0, use_mask, masking_key);
        return;
    }

    const size_t total_len = header_len + payload_size;
    if (&out != &payload && out.capacity() >= total_len) {
        out.clear();
        append_ws_frame_header(out, opcode, fin, false, false, false, payload_len, use_mask, masking_key);
        const size_t payload_offset = out.size();
        out.append(payload.data(), payload_size);
        if (use_mask) {
            WsFrameParser::apply_mask_bytes(out.data() + payload_offset, payload_size, masking_key);
        }
        return;
    }

    if (payload.capacity() >= total_len) {
        std::string header;
        header.reserve(header_len);
        append_ws_frame_header(header, opcode, fin, false, false, false, payload_len, use_mask, masking_key);

        if (&out != &payload) {
            out.clear();
            out.swap(payload);
        }
        out.resize(header.size() + payload_size);
        std::memmove(out.data() + header.size(), out.data(), payload_size);
        std::memcpy(out.data(), header.data(), header.size());
        if (use_mask) {
            WsFrameParser::apply_mask_bytes(out.data() + header.size(), payload_size, masking_key);
        }
        return;
    }

    std::string fresh;
    fresh.reserve(total_len);
    append_ws_frame_header(fresh, opcode, fin, false, false, false, payload_len, use_mask, masking_key);
    const size_t payload_offset = fresh.size();
    fresh.append(payload.data(), payload_size);
    if (use_mask) {
        WsFrameParser::apply_mask_bytes(fresh.data() + payload_offset, payload_size, masking_key);
    }
    out = std::move(fresh);
}

std::string WsFrameParser::to_bytes_header(const WsFrame& frame, bool use_mask, uint8_t masking_key[4])
{
    std::string result;
    const uint64_t payload_len = frame.payload.size();
    const size_t header_len = ws_frame_header_length(payload_len, use_mask);
    result.reserve(header_len);
    append_ws_frame_header(result, frame, payload_len, use_mask, masking_key);
    return result;
}

WsFrame WsFrameParser::create_close_frame(WsCloseCode code, const std::string& reason)
{
    return WsFrameBuilder().close(code, reason).build_move();
}

void WsFrameParser::apply_mask_bytes(char* data, size_t len, const uint8_t masking_key[4])
{
    apply_mask_bytes_impl(data, len, masking_key);
}

void WsFrameParser::apply_mask(std::string& data, const uint8_t masking_key[4])
{
    apply_mask_bytes(data.data(), data.size(), masking_key);
}

bool WsFrameParser::is_valid_utf8_bytes(const char* data, size_t len)
{
    if (data == nullptr) {
        return len == 0;
    }
    WsUtf8Validator validator;
    return validator.feed(data, len) && validator.accepted();
}

bool WsFrameParser::is_valid_utf8_masked_bytes(const char* data,
                                               size_t len,
                                               const uint8_t masking_key[4])
{
    if (data == nullptr) {
        return len == 0;
    }
    if (len == 0) {
        return true;
    }
    if (masking_key == nullptr) {
        return is_valid_utf8_bytes(data, len);
    }
    WsUtf8Validator validator;
    return validator.feed_masked(data, len, masking_key) && validator.accepted();
}

bool WsFrameParser::is_valid_utf8(const std::string& data)
{
    return is_valid_utf8_bytes(data.data(), data.size());
}

size_t WsFrameParser::get_total_length(const struct iovec* iovecs, size_t iovec_count)
{
    if (iovecs == nullptr || iovec_count == 0) {
        return 0;
    }
    if (iovec_count == 1) {
        return iovecs[0].iov_len;
    }
    if (iovec_count == 2) {
        return iovecs[0].iov_len + iovecs[1].iov_len;
    }

    size_t total = 0;
    for (size_t i = 0; i < iovec_count; ++i) {
        total += iovecs[i].iov_len;
    }
    return total;
}

} // namespace galay::websocket
