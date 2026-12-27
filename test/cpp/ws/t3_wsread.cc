#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <sstream>

#define private public
#include <galay/cpp/galay-ws/kernel/ws_reader.h>
#undef private

#include <galay/cpp/galay-ws/protoc/ws_frame.h>
#include <galay/cpp/galay-utils/buffer/ring_buffer.hpp>

using galay::utils::RingBuffer;
using namespace galay::websocket;

namespace {

std::string encode_masked_frame(WsOpcode opcode, std::string payload, bool fin = true) {
    WsFrame frame(opcode, std::move(payload), fin);
    std::string encoded;
    WsFrameParser::encode_into(encoded, frame, true);
    return encoded;
}

void write_all(WsRingBuffer& ring, std::string_view bytes) {
    const size_t written = ring.try_write_batch(bytes.data(), bytes.size());
    if (written != bytes.size()) {
        throw std::runtime_error("ring buffer write truncated");
    }
}

bool expect_success(galay::websocket::detail::WsMessageReadState<>& state, const char* label) {
    const bool completed = state.parse_from_buffer();
    if (!completed) {
        std::cerr << "[T60] " << label << ": parse did not complete\n";
        return false;
    }
    const auto result = state.take_result();
    if (!result.has_value()) {
        std::cerr << "[T60] " << label << ": unexpected error " << result.error().message() << "\n";
        return false;
    }
    if (!result.value()) {
        std::cerr << "[T60] " << label << ": success result was false\n";
        return false;
    }
    return true;
}

bool expect_error(galay::websocket::detail::WsMessageReadState<>& state, WsErrorCode code, const char* label) {
    const bool completed = state.parse_from_buffer();
    if (!completed) {
        std::cerr << "[T60] " << label << ": parse did not complete\n";
        return false;
    }
    const auto result = state.take_result();
    if (result.has_value()) {
        std::cerr << "[T60] " << label << ": expected error but got success\n";
        return false;
    }
    if (result.error().code() != code) {
        std::cerr << "[T60] " << label << ": expected error code " << code
                  << " but got " << result.error().code() << "\n";
        return false;
    }
    return true;
}

} // namespace

int main() {
#define CHECK(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "[T60] " << msg << "\n"; \
            return 1; \
        } \
    } while (false)

    WsReaderSetting setting;
    setting.max_frame_size = 1 << 20;
    setting.max_message_size = 1 << 20;

    {
        WsRingBuffer ring(1024);
        const std::string payload = "hello websocket";
        write_all(ring, encode_masked_frame(WsOpcode::Text, payload));

        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, message, opcode, true);

        CHECK(expect_success(state, "single masked text"), "single masked text parse should succeed");
        CHECK(message == payload, "single masked text payload mismatch");
        CHECK(opcode == WsOpcode::Text, "single masked text opcode mismatch");
        CHECK(ring.readable() == 0, "single masked text should consume full frame");
        CHECK(state.m_fast_path_frames > 0, "single masked text frame should hit reader fast path");
    }

    {
        WsRingBuffer ring(1024);
        const std::string payload("\x01\x02\x03\x04", 4);
        write_all(ring, encode_masked_frame(WsOpcode::Binary, payload));

        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, message, opcode, true);

        CHECK(expect_success(state, "single masked binary"), "single masked binary parse should succeed");
        CHECK(message == payload, "single masked binary payload mismatch");
        CHECK(opcode == WsOpcode::Binary, "single masked binary opcode mismatch");
        CHECK(ring.readable() == 0, "single masked binary should consume full frame");
        CHECK(state.m_fast_path_frames > 0, "single masked binary frame should hit reader fast path");
    }

    {
        WsRingBuffer ring(1024);
        std::string buffered;
        buffered += encode_masked_frame(WsOpcode::Text, "frag-", false);
        buffered += encode_masked_frame(WsOpcode::Continuation, "done", true);
        write_all(ring, buffered);

        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, message, opcode, true);

        CHECK(expect_success(state, "fragmented message"), "fragmented message parse should succeed");
        CHECK(message == "frag-done", "fragmented message payload mismatch");
        CHECK(opcode == WsOpcode::Text, "fragmented message opcode mismatch");
        CHECK(ring.readable() == 0, "fragmented message should consume buffered frames");
        CHECK(state.m_fast_path_frames >= 2, "buffered fragmented message should batch-consume multiple frames");
    }

    {
        WsRingBuffer ring(1024);
        std::string buffered;
        buffered += encode_masked_frame(WsOpcode::Text, "part-", false);
        const auto trailing = encode_masked_frame(WsOpcode::Continuation, "tail", true);
        buffered += encode_masked_frame(WsOpcode::Ping, "mid-ping", true);
        buffered += trailing;
        write_all(ring, buffered);

        auto progress = std::make_shared<galay::websocket::detail::WsFragmentProgress>();
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        std::string control_payload;
        WsOpcode control_opcode = WsOpcode::Close;
        bool is_control = false;
        galay::websocket::detail::WsMessageReadState state(
            ring,
            setting,
            message,
            opcode,
            true,
            true,
            progress,
            &control_payload,
            &control_opcode,
            &is_control);

        CHECK(expect_success(state, "control interleave"), "control interleave parse should succeed");
        CHECK(is_control, "control interleave should flag control frame output");
        CHECK(control_opcode == WsOpcode::Ping, "control interleave control_opcode mismatch");
        CHECK(control_payload == "mid-ping", "control interleave control_payload mismatch");
        CHECK(ring.readable() == trailing.size(), "control interleave should leave trailing continuation buffered");
        CHECK(state.m_fast_path_frames >= 1, "reader should fast-path leading data frame before control fallback");

        galay::websocket::detail::WsMessageReadState resume_state(
            ring, setting, message, opcode, true, true, progress);
        CHECK(expect_success(resume_state, "control interleave resume"), "resumed continuation parse should succeed");
        CHECK(message == "part-tail", "resumed fragmented message payload mismatch");
        CHECK(opcode == WsOpcode::Text, "resumed fragmented message opcode mismatch");
        CHECK(ring.readable() == 0, "resumed fragmented message should drain trailing continuation");
    }

    {
        WsRingBuffer ring(1024);
        const std::string invalid_utf8("\xFF\xFF", 2);
        const auto encoded = encode_masked_frame(WsOpcode::Text, invalid_utf8);
        write_all(ring, encoded);

        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsMessageReadState state(
            ring, setting, message, opcode, true);

        CHECK(expect_error(state, kWsInvalidUtf8, "invalid utf8"), "invalid utf8 should report parser error");
        CHECK(message.empty(), "invalid utf8 should not populate message");
        CHECK(opcode == WsOpcode::Close, "invalid utf8 should preserve initial opcode");
        CHECK(ring.readable() == encoded.size(), "invalid UTF-8 should preserve current non-consume error behavior");
    }

    std::cout << "T60-WsReaderFastPath PASS\n";
    return 0;
}
