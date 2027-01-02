#include "h2_helper.h"

#include <algorithm>
#include <cstring>

namespace galay::http2
{

std::array<char, kHttp2FrameHeaderLength> build_h2_frame_header_bytes(Http2FrameType type,
                                                                  uint8_t flags,
                                                                  uint32_t stream_id,
                                                                  uint32_t payload_length)
{
    std::array<char, kHttp2FrameHeaderLength> bytes{};
    bytes[0] = static_cast<char>((payload_length >> 16) & 0xFF);
    bytes[1] = static_cast<char>((payload_length >> 8) & 0xFF);
    bytes[2] = static_cast<char>(payload_length & 0xFF);
    bytes[3] = static_cast<char>(type);
    bytes[4] = static_cast<char>(flags);

    const uint32_t sid = stream_id & kMaxStreamId;
    bytes[5] = static_cast<char>((sid >> 24) & 0xFF);
    bytes[6] = static_cast<char>((sid >> 16) & 0xFF);
    bytes[7] = static_cast<char>((sid >> 8) & 0xFF);
    bytes[8] = static_cast<char>(sid & 0xFF);
    return bytes;
}

std::string build_h2_frame_bytes(Http2FrameType type,
                              uint8_t flags,
                              uint32_t stream_id,
                              std::string_view payload)
{
    const size_t capped_len = std::min<size_t>(payload.size(), kMaxFrameSize);
    std::string result;
    result.resize(kHttp2FrameHeaderLength + capped_len);

    const auto header = build_h2_frame_header_bytes(
        type, flags, stream_id, static_cast<uint32_t>(capped_len));
    std::memcpy(result.data(), header.data(), header.size());

    if (capped_len > 0) {
        std::memcpy(result.data() + kHttp2FrameHeaderLength, payload.data(), capped_len);
    }
    return result;
}

} // namespace galay::http2
