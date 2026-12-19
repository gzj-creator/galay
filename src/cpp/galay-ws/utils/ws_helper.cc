#include "ws_helper.h"

#include <array>
#include <cstring>
#if defined(__APPLE__)
#include <stdlib.h>
#else
#include <cerrno>
#include <fcntl.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#include <unistd.h>
#endif

namespace galay::websocket
{

namespace {

struct ThreadLocalCsprngPool
{
    static constexpr size_t kPoolBytes = 256;
    std::array<uint8_t, kPoolBytes> buffer{};
    size_t offset = kPoolBytes;

    static void fill_from_os(uint8_t* dst, size_t len) noexcept
    {
#if defined(__APPLE__)
        ::arc4random_buf(dst, len);
#else
        size_t filled = 0;
#if defined(__linux__)
        while (filled < len) {
            const ssize_t n = ::getrandom(dst + filled, len - filled, 0);
            if (n > 0) {
                filled += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        if (filled >= len) {
            return;
        }
#endif

        const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            while (filled < len) {
                const ssize_t n = ::read(fd, dst + filled, len - filled);
                if (n > 0) {
                    filled += static_cast<size_t>(n);
                    continue;
                }
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                break;
            }
            // 关闭只读 /dev/urandom 描述符失败无可恢复动作。
            (void)::close(fd);
        }
        if (filled < len) {
            std::memset(dst + filled, 0xA5, len - filled);
        }
#endif
    }

    void generate(void* dst, size_t len) noexcept
    {
        if (dst == nullptr || len == 0) {
            return;
        }
        auto* out = static_cast<uint8_t*>(dst);
        if (len >= kPoolBytes) {
            fill_from_os(out, len);
            return;
        }
        size_t copied = 0;
        while (copied < len) {
            if (offset >= kPoolBytes) {
                fill_from_os(buffer.data(), kPoolBytes);
                offset = 0;
            }
            const size_t take = (len - copied) < (kPoolBytes - offset)
                ? (len - copied)
                : (kPoolBytes - offset);
            std::memcpy(out + copied, buffer.data() + offset, take);
            offset += take;
            copied += take;
        }
    }
};

void fill_masking_key(uint8_t masking_key[4])
{
    fill_ws_random_bytes(masking_key, 4);
}

} // namespace

void fill_ws_random_bytes(void* dst, size_t len) noexcept
{
    thread_local ThreadLocalCsprngPool pool;
    pool.generate(dst, len);
}

size_t ws_frame_header_length(uint64_t payload_len, bool use_mask)
{
    size_t header_len = 2;
    if (payload_len >= 126 && payload_len <= 0xFFFF) {
        header_len += 2;
    } else if (payload_len > 0xFFFF) {
        header_len += 8;
    }
    if (use_mask) {
        header_len += 4;
    }
    return header_len;
}

void append_ws_frame_header(std::string& out,
                         WsOpcode opcode,
                         bool fin,
                         bool rsv1,
                         bool rsv2,
                         bool rsv3,
                         uint64_t payload_len,
                         bool use_mask,
                         uint8_t masking_key[4])
{
    uint8_t byte1 = 0;
    if (fin) byte1 |= 0x80;
    if (rsv1) byte1 |= 0x40;
    if (rsv2) byte1 |= 0x20;
    if (rsv3) byte1 |= 0x10;
    byte1 |= static_cast<uint8_t>(opcode) & 0x0F;
    out.push_back(static_cast<char>(byte1));

    uint8_t byte2 = 0;
    if (use_mask) byte2 |= 0x80;

    if (payload_len < 126) {
        byte2 |= static_cast<uint8_t>(payload_len);
        out.push_back(static_cast<char>(byte2));
    } else if (payload_len <= 0xFFFF) {
        byte2 |= 126;
        out.push_back(static_cast<char>(byte2));
        out.push_back(static_cast<char>((payload_len >> 8) & 0xFF));
        out.push_back(static_cast<char>(payload_len & 0xFF));
    } else {
        byte2 |= 127;
        out.push_back(static_cast<char>(byte2));
        for (int i = 7; i >= 0; --i) {
            out.push_back(static_cast<char>((payload_len >> (i * 8)) & 0xFF));
        }
    }

    if (use_mask) {
        fill_masking_key(masking_key);
        for (int i = 0; i < 4; ++i) {
            out.push_back(static_cast<char>(masking_key[i]));
        }
    }
}

void append_ws_frame_header(std::string& out,
                         const WsFrame& frame,
                         uint64_t payload_len,
                         bool use_mask,
                         uint8_t masking_key[4])
{
    append_ws_frame_header(out,
                        frame.header.opcode,
                        frame.header.fin,
                        frame.header.rsv1,
                        frame.header.rsv2,
                        frame.header.rsv3,
                        payload_len,
                        use_mask,
                        masking_key);
}

std::string build_ws_close_payload(WsCloseCode code, const std::string& reason)
{
    std::string payload;
    payload.reserve(2 + reason.size());
    payload.push_back((static_cast<uint16_t>(code) >> 8) & 0xFF);
    payload.push_back(static_cast<uint16_t>(code) & 0xFF);
    payload += reason;
    return payload;
}

} // namespace galay::websocket
