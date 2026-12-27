/**
 * @file t12_ws_frames_view.cc
 * @brief WsReader::get_frames 批量零拷贝视图接收测试
 *
 * 覆盖：单次唤醒多帧批量交付、视图直指 RingBuffer、掩码原地解掩、
 *       回绕边界拼接、超大帧流式读入、回调提前中断、控制帧/分片帧、
 *       协议错误边界，以及真实 socket 上的端到端批量读取。
 */

#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-http/kernel/http_conn.h>
#include <galay/cpp/galay-ws/kernel/ws_conn.h>
#include <galay/cpp/galay-ws/kernel/ws_reader.h>
#include <galay/cpp/galay-ws/protoc/ws_frame.h>
#include <galay/cpp/galay-utils/buffer/ring_buffer.hpp>

using namespace galay::websocket;
using galay::async::AsyncTcpSocket;

namespace {

using Ring = WsRingBuffer;

void check(bool cond, std::string_view msg)
{
    if (!cond) {
        std::cerr << "[T12] FAIL: " << msg << "\n";
        std::exit(1);
    }
}

std::string encode_frame(WsOpcode opcode, std::string payload, bool fin, bool mask)
{
    WsFrame frame(opcode, std::move(payload), fin);
    std::string encoded;
    WsFrameParser::encode_into(encoded, frame, mask);
    return encoded;
}

std::string encode_masked(WsOpcode opcode, std::string payload, bool fin = true)
{
    return encode_frame(opcode, std::move(payload), fin, true);
}

template<typename RingT>
void write_all(RingT& ring, std::string_view bytes)
{
    const size_t written = ring.try_write_batch(bytes.data(), bytes.size());
    if (written != bytes.size()) {
        throw std::runtime_error("ring buffer write truncated");
    }
}

template<typename RingT>
size_t readable_window(const RingT& ring, std::array<struct iovec, 2>& out)
{
    return ring.get_read_iovecs(out.data(), out.size());
}

bool inside_window(const std::array<struct iovec, 2>& window,
                   size_t count,
                   const char* pointer)
{
    for (size_t i = 0; i < count; ++i) {
        const auto* begin = static_cast<const char*>(window[i].iov_base);
        if (pointer >= begin && pointer < begin + window[i].iov_len) {
            return true;
        }
    }
    return false;
}

struct CollectedFrame
{
    WsOpcode opcode;
    bool fin;
    std::string payload;
    bool in_ring_buffer;
};

// 单次唤醒交付缓冲区内全部完整帧，视图直指 RingBuffer 且已完成解掩码
void test_batch_contiguous_frames()
{
    WsReaderSetting setting;
    Ring ring(1024);

    const std::string first = encode_masked(WsOpcode::Text, "alpha");
    const std::string second = encode_masked(WsOpcode::Text, "beta");
    const std::string third = encode_masked(WsOpcode::Binary, "gamma");
    write_all(ring, first + second + third);

    std::array<struct iovec, 2> window{};
    const size_t window_count = readable_window(ring, window);
    check(window_count == 1, "three small frames should live in one contiguous window");

    std::vector<CollectedFrame> frames;
    galay::websocket::detail::WsFramesReadState state(
        ring, setting, true,
        [&](const WsFrameView& view) {
            frames.push_back(CollectedFrame{
                view.opcode,
                view.fin,
                std::string(view.payload),
                inside_window(window, window_count, view.payload.data()),
            });
        });

    check(state.parse_from_buffer(), "batch parse should complete for three complete frames");
    const auto result = state.take_result();
    check(result.has_value(), "batch parse returned unexpected error");
    check(*result == 3, "batch parse should deliver three frames");
    check(frames.size() == 3, "visitor should observe three frames");
    check(frames[0].opcode == WsOpcode::Text && frames[0].fin, "frame 0 opcode/fin");
    check(frames[1].opcode == WsOpcode::Text && frames[1].fin, "frame 1 opcode/fin");
    check(frames[2].opcode == WsOpcode::Binary && frames[2].fin, "frame 2 opcode/fin");
    check(frames[0].payload == "alpha", "frame 0 payload must be unmasked");
    check(frames[1].payload == "beta", "frame 1 payload must be unmasked");
    check(frames[2].payload == "gamma", "frame 2 payload must be unmasked");
    check(frames[0].in_ring_buffer && frames[1].in_ring_buffer && frames[2].in_ring_buffer,
          "contiguous frames must be delivered directly from the ring buffer");
    check(ring.readable() == 0, "ring buffer must be fully consumed");
}

// 默认 Vector 后端：尾段帧零拷贝、跨边界单帧经 scratch 拼接、回到头段后立即恢复零拷贝；
// 显式 Mmap 后端：跨物理回绕边界读窗口仍恒为单段，全程零拷贝
void test_frame_across_physical_wrap_stays_contiguous()
{
    WsReaderSetting setting;

    // 1. 默认 Vector 后端三帧跨回绕：[tail 零拷贝][wrap 跨界帧][head 零拷贝]
    {
        Ring vec_ring(128);
        const std::string f1 = encode_masked(WsOpcode::Text, "tail-ok");
        const std::string f2 = encode_masked(WsOpcode::Binary, std::string(24, 'W'));
        const std::string f3 = encode_masked(WsOpcode::Text, "head-ok");

        // 让 vec_ring 的写指针停在末尾剩余 (f1.size() + 12) 字节处，使 f1 完整落在尾段、f2 横跨边界、f3 完整落在头段
        const size_t tail_room = f1.size() + 12;
        const std::string filler(vec_ring.capacity() - tail_room, 'p');
        write_all(vec_ring, filler);
        vec_ring.consume(filler.size() - 8);
        write_all(vec_ring, f1 + f2 + f3);
        vec_ring.consume(8);

        std::array<struct iovec, 2> window{};
        const size_t window_count = readable_window(vec_ring, window);
        check(window_count == 2, "vector backend wrap must expose two read segments");

        std::vector<CollectedFrame> frames;
        galay::websocket::detail::WsFramesReadState state(
            vec_ring, setting, true,
            [&](const WsFrameView& view) {
                frames.push_back(CollectedFrame{
                    view.opcode,
                    view.fin,
                    std::string(view.payload),
                    inside_window(window, window_count, view.payload.data()),
                });
            });
        check(state.parse_from_buffer(), "vector wrapped batch must complete");
        const auto res = state.take_result();
        check(res.has_value() && *res == 3, "vector wrapped batch must deliver 3 frames");
        check(frames[0].payload == "tail-ok" && frames[0].in_ring_buffer,
              "frame before wrap must be zero-copy inside tail segment");
        check(frames[1].payload == std::string(24, 'W') && !frames[1].in_ring_buffer,
              "boundary-straddling frame on vector backend must use scratch");
        check(frames[2].payload == "head-ok" && frames[2].in_ring_buffer,
              "frame after wrap must resume zero-copy inside head segment");
        check(vec_ring.readable() == 0, "vector wrapped batch must drain buffer");
    }

    // 2. 显式 Mmap 后端：跨物理回绕仍恒为单段零拷贝
    WsRingBufferOf<RingBufferBackendStrategy::Mmap> ring(256);

    const size_t capacity = ring.capacity();
    check(capacity >= 256, "mmap backend must provide at least the requested capacity");

    std::string filler(capacity - 16, 'a');
    write_all(ring, filler);
    ring.consume(filler.size());

    const std::string payload(48, 'W');
    write_all(ring, encode_masked(WsOpcode::Binary, payload));

    std::array<struct iovec, 2> window{};
    const size_t window_count = readable_window(ring, window);
    check(window_count == 1, "mmap backend must always expose a single read span");
    check(window[0].iov_len == ring.readable(),
          "single read span must cover every readable byte across the physical wrap");

    std::string delivered;
    bool in_ring_buffer = false;
    galay::websocket::detail::WsFramesReadState state(
        ring, setting, true,
        [&](const WsFrameView& view) {
            delivered = std::string(view.payload);
            in_ring_buffer = inside_window(window, window_count, view.payload.data());
        });

    check(state.parse_from_buffer(), "wrap-crossing frame parse should complete");
    const auto result = state.take_result();
    check(result.has_value() && *result == 1, "wrap-crossing frame should be delivered once");
    check(delivered == payload, "wrap-crossing frame payload must stay intact and unmasked");
    check(in_ring_buffer, "wrap-crossing frame must be served in place, without a copy");
    check(ring.readable() == 0, "wrap-crossing frame must be consumed");
}

// 帧大于 RingBuffer 容量时按块读入 scratch 后再交付
void test_oversized_frame_streamed_into_scratch()
{
    WsReaderSetting setting;
    setting.max_frame_size = 1 << 20;
    setting.max_message_size = 1 << 20;
    Ring ring(256);

    const size_t frame_payload = ring.capacity() + 1000;
    std::string payload;
    payload.reserve(frame_payload);
    for (size_t i = 0; i < frame_payload; ++i) {
        payload.push_back(static_cast<char>('A' + (i % 26)));
    }
    const std::string wire = encode_masked(WsOpcode::Binary, payload);
    check(wire.size() > ring.capacity(), "test frame must exceed ring buffer capacity");

    std::string delivered;
    size_t delivered_frames = 0;
    galay::websocket::detail::WsFramesReadState state(
        ring, setting, true,
        [&](const WsFrameView& view) {
            delivered.assign(view.payload.data(), view.payload.size());
            ++delivered_frames;
        });

    size_t offset = 0;
    bool completed = false;
    while (offset < wire.size() && !completed) {
        const size_t chunk = std::min(ring.writable(), wire.size() - offset);
        check(chunk > 0, "ring buffer must accept more bytes while streaming");
        write_all(ring, std::string_view(wire).substr(offset, chunk));
        offset += chunk;
        completed = state.parse_from_buffer();
    }

    check(completed, "oversized frame should complete once fully fed");
    const auto result = state.take_result();
    check(result.has_value(), "oversized frame parse returned unexpected error");
    check(*result == 1 && delivered_frames == 1, "oversized frame should be delivered once");
    check(delivered == payload, "oversized frame payload must be reassembled intact");
    check(ring.readable() == 0, "oversized frame must be fully consumed");
}

// 回调返回 false 时消费完当前帧即提前结束，剩余字节留在缓冲区
void test_visitor_early_stop()
{
    WsReaderSetting setting;
    Ring ring(1024);

    write_all(ring, encode_masked(WsOpcode::Text, "one") +
                        encode_masked(WsOpcode::Text, "two") +
                        encode_masked(WsOpcode::Text, "three"));

    size_t visited = 0;
    galay::websocket::detail::WsFramesReadState state(
        ring, setting, true,
        [&](const WsFrameView&) {
            ++visited;
            return false;
        });

    check(state.parse_from_buffer(), "early stop should complete the operation");
    const auto result = state.take_result();
    check(result.has_value() && *result == 1, "early stop should report one delivered frame");
    check(visited == 1, "visitor must not be called after returning false");
    check(ring.readable() > 0, "remaining frames must stay buffered after early stop");

    std::vector<std::string> rest;
    galay::websocket::detail::WsFramesReadState second(
        ring, setting, true,
        [&](const WsFrameView& view) { rest.emplace_back(view.payload); });
    check(second.parse_from_buffer(), "second batch parse should complete");
    const auto second_result = second.take_result();
    check(second_result.has_value() && *second_result == 2, "remaining two frames must be delivered");
    check(rest.size() == 2 && rest[0] == "two" && rest[1] == "three",
          "early stop must not corrupt frame boundaries");

    check(ring.readable() == 0, "ring buffer must be drained after second batch");
}

// 不完整帧：返回 false 等待更多字节，且不交付
void test_partial_frame_needs_more()
{
    WsReaderSetting setting;
    Ring ring(1024);

    const std::string wire = encode_masked(WsOpcode::Text, "incomplete-frame");
    write_all(ring, std::string_view(wire).substr(0, wire.size() - 4));

    size_t visited = 0;
    galay::websocket::detail::WsFramesReadState state(
        ring, setting, true,
        [&](const WsFrameView&) { ++visited; });

    check(!state.parse_from_buffer(), "partial frame must not complete the operation");
    const auto result = state.take_result();
    check(result.has_value() && *result == 0, "partial frame must deliver zero frames");
    check(visited == 0, "partial frame must not reach the visitor");
}

// 控制帧与分片数据帧按帧粒度交付，FIN 位原样传递
void test_control_and_fragment_frames()
{
    WsReaderSetting setting;
    Ring ring(1024);

    write_all(ring, encode_masked(WsOpcode::Text, "frag-", false) +
                        encode_masked(WsOpcode::Ping, "hb") +
                        encode_masked(WsOpcode::Continuation, "tail", true));

    std::vector<CollectedFrame> frames;
    galay::websocket::detail::WsFramesReadState state(
        ring, setting, true,
        [&](const WsFrameView& view) {
            frames.push_back(CollectedFrame{view.opcode, view.fin, std::string(view.payload), false});
        });

    check(state.parse_from_buffer(), "control + fragment batch should complete");
    const auto result = state.take_result();
    check(result.has_value() && *result == 3, "three frames expected");
    check(frames.size() == 3, "visitor should observe three frames");
    check(frames[0].opcode == WsOpcode::Text && !frames[0].fin && frames[0].payload == "frag-",
          "first fragment must keep fin=false");
    check(frames[1].opcode == WsOpcode::Ping && frames[1].payload == "hb",
          "interleaved control frame must be delivered as-is");
    check(frames[2].opcode == WsOpcode::Continuation && frames[2].fin && frames[2].payload == "tail",
          "continuation frame must keep fin=true");
}

// 协议错误：缺少掩码、超过 max_frame_size
void test_protocol_errors()
{
    {
        WsReaderSetting setting;
        Ring ring(1024);
        write_all(ring, encode_frame(WsOpcode::Text, "plain", true, false));

        galay::websocket::detail::WsFramesReadState state(
            ring, setting, true,
            [](const WsFrameView&) {});
        check(state.parse_from_buffer(), "unmasked client frame must fail immediately");
        const auto result = state.take_result();
        check(!result.has_value() && result.error().code() == kWsMaskRequired,
              "server-side reader must require masking");
    }
    {
        WsReaderSetting setting;
        setting.max_frame_size = 16;
        Ring ring(1024);
        write_all(ring, encode_masked(WsOpcode::Binary, std::string(64, 'x')));

        galay::websocket::detail::WsFramesReadState state(
            ring, setting, true,
            [](const WsFrameView&) {});
        check(state.parse_from_buffer(), "oversized frame must fail immediately");
        const auto result = state.take_result();
        check(!result.has_value() && result.error().code() == kWsMessageTooLarge,
              "frame above max_frame_size must report kWsMessageTooLarge");
    }
    // 已有交付帧后再遇到畸形帧：先返回已交付计数，畸形帧留给下一轮报错
    {
        WsReaderSetting setting;
        Ring ring(1024);
        write_all(ring, encode_masked(WsOpcode::Text, "ok-first") +
                            encode_frame(WsOpcode::Text, "bad-unmasked", true, false));

        std::vector<std::string> delivered;
        galay::websocket::detail::WsFramesReadState first(
            ring, setting, true,
            [&](const WsFrameView& view) { delivered.emplace_back(view.payload); });
        check(first.parse_from_buffer(), "batch with trailing bad frame should return delivered frames first");
        const auto first_res = first.take_result();
        check(first_res.has_value() && *first_res == 1, "first batch must deliver 1 valid frame");
        check(delivered.size() == 1 && delivered[0] == "ok-first", "first frame payload mismatch");

        galay::websocket::detail::WsFramesReadState second(
            ring, setting, true,
            [](const WsFrameView&) {});
        check(second.parse_from_buffer(), "second call must report error on remaining bad frame");
        const auto second_res = second.take_result();
        check(!second_res.has_value() && second_res.error().code() == kWsMaskRequired,
              "second call must surface kWsMaskRequired");
    }
    // R1-34: get_frames() must validate Close payload (1-byte, wire-forbidden codes, invalid UTF-8 reason)
    // and deliver preceding valid frames in the batch before surfacing the Close error!
    {
        WsReaderSetting setting;
        Ring ring(1024);
        write_all(ring, encode_masked(WsOpcode::Close, std::string("X")));
        galay::websocket::detail::WsFramesReadState one_byte(
            ring, setting, true, [](const WsFrameView&) {});
        check(one_byte.parse_from_buffer(), "1-byte Close in get_frames must fail");
        const auto r1 = one_byte.take_result();
        check(!r1.has_value() && r1.error().code() == kWsInvalidPayloadLength,
              "1-byte Close in get_frames must report kWsInvalidPayloadLength");
    }
    for (uint16_t bad_code : {uint16_t{999}, uint16_t{1005}, uint16_t{1006}, uint16_t{1015}}) {
        WsReaderSetting setting;
        Ring ring(1024);
        std::string close_payload(2, '\0');
        close_payload[0] = static_cast<char>((bad_code >> 8) & 0xFF);
        close_payload[1] = static_cast<char>(bad_code & 0xFF);
        write_all(ring,
                  encode_masked(WsOpcode::Text, "before-bad-close") +
                      encode_masked(WsOpcode::Close, close_payload));

        std::vector<std::string> got;
        galay::websocket::detail::WsFramesReadState batch1(
            ring, setting, true, [&](const WsFrameView& v) { got.emplace_back(v.payload); });
        check(batch1.parse_from_buffer(), "batch with trailing bad Close must deliver valid frame first");
        const auto b1 = batch1.take_result();
        check(b1.has_value() && *b1 == 1 && got.size() == 1 && got[0] == "before-bad-close",
              "preceding valid frame before bad Close must deliver intact");

        galay::websocket::detail::WsFramesReadState batch2(
            ring, setting, true, [](const WsFrameView&) {});
        check(batch2.parse_from_buffer(), "second get_frames call must fail on untouched bad Close");
        const auto b2 = batch2.take_result();
        check(!b2.has_value() && b2.error().code() == kWsInvalidCloseCode,
              "forbidden Close code in get_frames must report kWsInvalidCloseCode");
    }
    {
        WsReaderSetting setting;
        Ring ring(1024);
        std::string bad_reason("\x03\xE8\xFF\xFE", 4); // code 1000 + invalid UTF-8
        write_all(ring, encode_masked(WsOpcode::Close, bad_reason));
        galay::websocket::detail::WsFramesReadState bad_utf8(
            ring, setting, true, [](const WsFrameView&) {});
        check(bad_utf8.parse_from_buffer(), "invalid UTF-8 Close reason in get_frames must fail");
        const auto ru = bad_utf8.take_result();
        check(!ru.has_value() && ru.error().code() == kWsInvalidUtf8,
              "invalid UTF-8 Close reason in get_frames must report kWsInvalidUtf8");
    }
}

// WsConn::from(HttpConn&&) 迁移升级后紧随的 WS 字节到 WsRingBuffer
void test_ws_conn_from_http_conn_preserves_buffered_frames()
{
    const std::string wire = encode_masked(WsOpcode::Text, "pipelined-1") +
                             encode_masked(WsOpcode::Binary, "pipelined-2");
    // 1. 默认 Vector 策略：O(1) 移动接管 HttpConn 底层缓冲（指针地址不变）
    {
        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>
            http_ring(4096);
        check(http_ring.try_write_batch(wire.data(), wire.size()) == wire.size(),
              "seed http_conn ring_buffer failed");
        std::array<struct iovec, 2> before_window{};
        (void)http_ring.get_read_iovecs(before_window);
        const void* original_base = before_window[0].iov_base;

        galay::http::HttpConn http_conn(AsyncTcpSocket{}, std::move(http_ring));
        WsConn ws_conn = WsConn::from(std::move(http_conn), true);

        std::array<struct iovec, 2> after_window{};
        (void)ws_conn.ring_buffer().get_read_iovecs(after_window);
        check(after_window[0].iov_base == original_base,
              "default Vector WsConn::from must move-adopt HttpConn buffer in O(1) without copying");

        WsReaderSetting setting;
        std::vector<std::string> payloads;
        galay::websocket::detail::WsFramesReadState state(
            ws_conn.ring_buffer(), setting, true,
            [&](const WsFrameView& view) { payloads.emplace_back(view.payload); });
        check(state.parse_from_buffer(), "Vector WsConn::from frames must parse cleanly");
        const auto res = state.take_result();
        check(res.has_value() && *res == 2 && payloads[0] == "pipelined-1" && payloads[1] == "pipelined-2",
              "Vector WsConn::from frame payloads mismatch");
    }

    // 2. 显式 Mmap 策略：跨后端无损迁移已缓冲字节
    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>
        http_ring(4096);
    check(http_ring.try_write_batch(wire.data(), wire.size()) == wire.size(),
          "seed http_conn ring_buffer for Mmap failed");
    galay::http::HttpConn http_conn(AsyncTcpSocket{}, std::move(http_ring));

    auto ws_conn = WsConnImpl<AsyncTcpSocket, RingBufferBackendStrategy::Mmap>::from(
        std::move(http_conn), true);
    check(ws_conn.ring_buffer().readable() == wire.size(),
          "WsConn::from must preserve buffered trailing bytes");

    WsReaderSetting setting;
    std::vector<std::string> payloads;
    galay::websocket::detail::WsFramesReadState state(
        ws_conn.ring_buffer(), setting, true,
        [&](const WsFrameView& view) { payloads.emplace_back(view.payload); });
    check(state.parse_from_buffer(), "WsConn::from transferred frames must parse cleanly");
    const auto res = state.take_result();
    check(res.has_value() && *res == 2, "expected 2 transferred frames");
    check(payloads.size() == 2 && payloads[0] == "pipelined-1" && payloads[1] == "pipelined-2",
          "transferred frame payloads mismatch");
}

// 真实 socket 上的端到端批量读取
void test_socket_end_to_end()
{
    int fds[2]{-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair failed");
#ifdef SO_NOSIGPIPE
    int no_sigpipe = 1;
    check(::setsockopt(fds[1], SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) == 0,
          "setsockopt SO_NOSIGPIPE failed");
#endif

    const std::string big_payload(12 * 1024, 'L');
    const std::string wire = encode_masked(WsOpcode::Text, "socket-a") +
                             encode_masked(WsOpcode::Text, "socket-b") +
                             encode_masked(WsOpcode::Binary, "socket-c") +
                             encode_masked(WsOpcode::Binary, big_payload);
    bool peer_ok = true;
    std::thread peer([&] {
        constexpr int kSendFlags =
#ifdef MSG_NOSIGNAL
            MSG_NOSIGNAL;
#else
            0;
#endif
        size_t sent = 0;
        while (sent < wire.size()) {
            const ssize_t written = ::send(fds[1], wire.data() + sent, wire.size() - sent, kSendFlags);
            if (written > 0) {
                sent += static_cast<size_t>(written);
                continue;
            }
            if (written < 0 && errno == EINTR) {
                continue;
            }
            peer_ok = false;
            break;
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
                                         .io_scheduler_count(1)
                                         .parallel_scheduler_count(0)
                                         .build();
    check(runtime.start().has_value(), "runtime start failed");

    auto read_fn = [fd = fds[0], &big_payload]() -> galay::kernel::Task<bool> {
        AsyncTcpSocket sock(::GHandle{.fd = fd});
        if (!sock.option().handle_non_block()) {
            auto closed = co_await sock.close();
            check(closed.has_value(), "close after handle_non_block failure");
            co_return false;
        }

        WsConn conn(std::move(sock), WsRingBuffer(4096), true);

        std::vector<std::string> payloads;
        // First batch delivers the 3 small frames and stops before streaming the >4KB oversized frame
        {
            auto op = conn.get_reader().get_frames([&](const WsFrameView& view) {
                payloads.emplace_back(view.payload);
            });
            auto first_res = co_await std::move(op);
            if (!first_res || *first_res != 3) {
                (void)co_await conn.close();
                co_return false;
            }
        }
        // Second operation created from a temporary WsReader (destroyed before co_await!) streams the 12KB frame safely
        {
            auto op = conn.get_reader().get_frames([&](const WsFrameView& view) {
                payloads.emplace_back(view.payload);
            });
            auto second_res = co_await std::move(op);
            if (!second_res || *second_res != 1) {
                (void)co_await conn.close();
                co_return false;
            }
        }
        auto closed = co_await conn.close();
        co_return closed.has_value() &&
                  payloads.size() == 4 &&
                  payloads[0] == "socket-a" &&
                  payloads[1] == "socket-b" &&
                  payloads[2] == "socket-c" &&
                  payloads[3] == big_payload;
    };

    auto join = runtime.spawn_io(read_fn());
    check(join.has_value(), "spawn_io failed");
    auto joined = join->join();
    peer.join();
    runtime.stop();
    ::close(fds[1]);

    check(peer_ok, "peer write failed");
    check(joined.has_value() && *joined, "socket end-to-end batch view read failed");
}

void test_writer_view_and_batch_zero_copy_and_move()
{
    int fds[2]{-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair for writer layout failed");
    AsyncTcpSocket dummy_sock(::GHandle{.fd = fds[0]});
    check(dummy_sock.option().handle_non_block().has_value(), "non_block failed");

    // 1. 单帧 string_view 零拷贝借用 + 移动安全
    {
        WsWriter writer(WsWriterSetting::by_server(), dummy_sock);
        std::optional<WsWriter> moved_writer;
        static constexpr std::string_view kBorrowed = "borrowed-zero-copy-payload";
        auto op = writer.send_text(kBorrowed);
        check(writer.get_iovecs_count() == 2, "unmasked view send must build 2 iovecs");
        check(writer.get_iovecs_data()[1].iov_base == kBorrowed.data() &&
                  writer.get_iovecs_data()[1].iov_len == kBorrowed.size(),
              "unmasked view send must borrow caller string_view directly");

        writer.update_remaining_writev(1);
        moved_writer.emplace(std::move(writer));
        check(moved_writer->get_iovecs_count() == 2, "moved view writer must keep 2 iovecs");
        check(moved_writer->get_iovecs_data()[1].iov_base == kBorrowed.data(),
              "moved view writer must preserve external borrowed pointer");
    }

    // 2. 批量 send_frames：小帧聚合 + 大帧零拷贝借用 + 半途移动安全
    {
        WsWriter writer(WsWriterSetting::by_server(), dummy_sock);
        std::optional<WsWriter> moved_writer;
        const std::string small1 = "small-1";
        const std::string small2 = "small-2";
        const std::string large_zero_copy(2048, 'Z');
        const std::string small3 = "small-3";
        std::array<WsFrameView, 4> batch{{
            {WsOpcode::Text, true, small1},
            {WsOpcode::Text, true, small2},
            {WsOpcode::Binary, true, large_zero_copy},
            {WsOpcode::Ping, true, small3},
        }};

        auto op = writer.send_frames(std::span<const WsFrameView>(batch));
        // [small1+small2+large_hdr], [large_zero_copy borrowed], [small3_hdr+small3] => 3 iovecs!
        check(writer.get_iovecs_count() == 3, "mixed batch must coalesce small frames and split around large view");
        check(writer.get_iovecs_data()[1].iov_base == large_zero_copy.data() &&
                  writer.get_iovecs_data()[1].iov_len == large_zero_copy.size(),
              "large frame in batch must borrow caller payload without copying");

        // Advance partway into iov[0], then move-construct writer and verify remaining bytes
        const size_t total_wire = writer.get_remaining_bytes();
        writer.update_remaining_writev(5);
        moved_writer.emplace(std::move(writer));
        check(moved_writer->get_remaining_bytes() == total_wire - 5,
              "moved batch writer must preserve remaining byte count");
        check(moved_writer->get_iovecs_data()[1].iov_base == large_zero_copy.data(),
              "moved batch writer must keep large borrowed iovec intact");
    }

    // 3. 非法控制帧在批量入口立即拒绝
    {
        WsWriter writer(WsWriterSetting::by_server(), dummy_sock);
        std::array<WsFrameView, 2> bad_batch{{
            {WsOpcode::Text, true, "ok"},
            {WsOpcode::Ping, false, "fragmented-ping"},
        }};
        auto bad_op = writer.send_frames(std::span<const WsFrameView>(bad_batch));
        check(bad_op.await_ready(), "invalid batch frame must fail synchronously");
    }

    ::close(fds[1]);
}

void test_socket_batch_send_and_view_roundtrip()
{
    int fds[2]{-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair for batch send failed");

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
                                         .io_scheduler_count(1)
                                         .parallel_scheduler_count(0)
                                         .build();
    check(runtime.start().has_value(), "runtime start failed");

    const std::string large_payload(2048, 'B');

    auto client_task = [fd = fds[0], &large_payload]() -> galay::kernel::Task<bool> {
        AsyncTcpSocket sock(::GHandle{.fd = fd});
        if (!sock.option().handle_non_block()) {
            (void)co_await sock.close();
            co_return false;
        }
        WsConn client_conn(std::move(sock), WsRingBuffer(8192), false);
        auto writer = client_conn.get_writer(WsWriterSetting::by_client());
        auto reader = client_conn.get_reader();

        std::array<WsFrameView, 3> out_batch{{
            {WsOpcode::Text, true, "cli-batch-1"},
            {WsOpcode::Binary, true, large_payload},
            {WsOpcode::Ping, true, "hb"},
        }};
        auto s1 = co_await writer.send_frames(std::span<const WsFrameView>(out_batch));
        if (!s1 || !*s1) {
            (void)co_await client_conn.close();
            co_return false;
        }
        auto s2 = co_await writer.send_text(std::string_view("cli-single-view"));
        auto s3 = co_await writer.send_close(WsCloseCode::Normal, std::string_view("bye"));
        if (!s2 || !*s2 || !s3 || !*s3) {
            (void)co_await client_conn.close();
            co_return false;
        }

        std::vector<std::string> server_replies;
        while (server_replies.size() < 3) {
            auto r = co_await reader.get_frames([&](const WsFrameView& view) {
                server_replies.emplace_back(view.payload);
            });
            if (!r) {
                (void)co_await client_conn.close();
                co_return false;
            }
        }
        auto closed = co_await client_conn.close();
        co_return closed.has_value() &&
                  server_replies.size() == 3 &&
                  server_replies[0] == "srv-1" &&
                  server_replies[1] == large_payload &&
                  server_replies[2] == "srv-3";
    };

    auto server_task = [fd = fds[1], &large_payload]() -> galay::kernel::Task<bool> {
        AsyncTcpSocket sock(::GHandle{.fd = fd});
        if (!sock.option().handle_non_block()) {
            (void)co_await sock.close();
            co_return false;
        }
        WsConn server_conn(std::move(sock), WsRingBuffer(8192), true);
        auto reader = server_conn.get_reader();
        auto writer = server_conn.get_writer(WsWriterSetting::by_server());

        std::vector<std::pair<WsOpcode, std::string>> received;
        while (received.size() < 5) {
            auto r = co_await reader.get_frames([&](const WsFrameView& view) {
                received.emplace_back(view.opcode, std::string(view.payload));
            });
            if (!r) {
                (void)co_await server_conn.close();
                co_return false;
            }
        }

        std::array<WsFrameView, 3> reply_batch{{
            {WsOpcode::Text, true, "srv-1"},
            {WsOpcode::Binary, true, large_payload},
            {WsOpcode::Text, true, "srv-3"},
        }};
        auto sent = co_await writer.send_frames(std::span<const WsFrameView>(reply_batch));
        auto closed = co_await server_conn.close();
        co_return sent.has_value() && *sent &&
                  closed.has_value() &&
                  received.size() == 5 &&
                  received[0].first == WsOpcode::Text && received[0].second == "cli-batch-1" &&
                  received[1].first == WsOpcode::Binary && received[1].second == large_payload &&
                  received[2].first == WsOpcode::Ping && received[2].second == "hb" &&
                  received[3].first == WsOpcode::Text && received[3].second == "cli-single-view" &&
                  received[4].first == WsOpcode::Close && received[4].second.size() == 5 &&
                  received[4].second.substr(2) == "bye";
    };

    auto j1 = runtime.spawn_io(client_task());
    auto j2 = runtime.spawn_io(server_task());
    check(j1.has_value() && j2.has_value(), "spawn_io failed");
    auto r1 = j1->join();
    auto r2 = j2->join();
    runtime.stop();

    check(r1.has_value() && *r1 && r2.has_value() && *r2,
          "socket batch send_frames + view roundtrip failed");
}

} // namespace

int main()
{
    test_batch_contiguous_frames();
    test_frame_across_physical_wrap_stays_contiguous();
    test_oversized_frame_streamed_into_scratch();
    test_visitor_early_stop();
    test_partial_frame_needs_more();
    test_control_and_fragment_frames();
    test_protocol_errors();
    test_ws_conn_from_http_conn_preserves_buffered_frames();
    test_socket_end_to_end();
    test_writer_view_and_batch_zero_copy_and_move();
    test_socket_batch_send_and_view_roundtrip();

    std::cout << "T12-WsFramesView PASS\n";
    return 0;
}
