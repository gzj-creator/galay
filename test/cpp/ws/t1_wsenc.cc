#include <galay/cpp/galay-ws/protoc/ws_frame.h>
#include <array>
#include <cassert>
#include <cstring>
#include <iostream>

using namespace galay::websocket;

int main() {
    static_assert(requires(std::string& out, const WsFrame& frame) {
        WsFrameParser::encode_into(out, frame, false);
    }, "WsFrameParser must expose encodeInto(out, frame, use_mask)");

    {
        WsFrame frame = WsFrameParser::create_text_frame("hello websocket");
        std::string expected = WsFrameParser::to_bytes(frame, false);

        std::string reused = "stale-prefix";
        reused.reserve(256);
        const auto* original_ptr = reused.data();

        WsFrameParser::encode_into(reused, frame, false);

        assert(reused == expected);
        assert(reused.data() == original_ptr && "encodeInto should reuse caller-owned capacity when possible");
    }

    {
        std::string payload(1024, 'A');
        WsFrame frame = WsFrameParser::create_binary_frame(payload);
        std::string expected = WsFrameParser::to_bytes(frame, false);

        std::string reused(8, 'x');
        reused.reserve(expected.size() + 64);
        const auto* original_ptr = reused.data();

        WsFrameParser::encode_into(reused, frame, false);
        assert(reused == expected);
        assert(reused.data() == original_ptr && "encodeInto should avoid reallocating when capacity is already sufficient");

        reused = "trailing-garbage-that-must-disappear";
        reused.reserve(expected.size() + 64);
        WsFrameParser::encode_into(reused, frame, false);
        assert(reused == expected && "encodeInto must overwrite previous contents, not append to them");
    }

    {
        std::string payload(300, 'Z');
        WsFrame frame = WsFrameParser::create_text_frame(payload);

        std::string encoded;
        WsFrameParser::encode_into(encoded, frame, true);

        std::array<iovec, 1> iovecs{{
            {
                .iov_base = encoded.data(),
                .iov_len = encoded.size(),
            }
        }};

        WsFrame parsed;
        auto parsed_result = WsFrameParser::from_io_vec(iovecs.data(), iovecs.size(), parsed, true);
        assert(parsed_result.has_value());
        assert(parsed.payload == payload);
        assert(parsed.header.opcode == WsOpcode::Text);
    }

    // WS-BUG-06: Self-referential / overlapping payload views into out buffer
    {
        auto verify_roundtrip = [](const std::string& wire, WsOpcode expected_op,
                                   std::string_view expected_payload, bool masked) {
            iovec iov{const_cast<char*>(wire.data()), wire.size()};
            WsFrame parsed;
            auto res = WsFrameParser::from_io_vec(&iov, 1, parsed, masked);
            if (!res.has_value() || parsed.header.opcode != expected_op || parsed.payload != expected_payload) {
                std::cerr << "[T47] verify_roundtrip FAILED: masked=" << masked
                          << " has_value=" << res.has_value()
                          << " wire_len=" << wire.size()
                          << " exp_len=" << expected_payload.size()
                          << " got_len=" << parsed.payload.size()
                          << " exp_prefix='" << expected_payload.substr(0, 16)
                          << "' got_prefix='" << std::string_view(parsed.payload).substr(0, 16) << "'\n";
            }
            assert(res.has_value());
            assert(parsed.header.opcode == expected_op);
            assert(parsed.payload == expected_payload);
        };

        for (bool masked : {false, true}) {
            // 1a. Tail slice: offset = 10 >= total_len
            {
                std::string out = "0123456789hello_world_padding_extra";
                out.reserve(128);
                const char* orig = out.data();
                std::string_view slice(out.data() + 10, 5);
                WsFrameParser::encode_message_into(out, WsOpcode::Text, slice, true, masked);
                assert(out.data() == orig);
                verify_roundtrip(out, WsOpcode::Text, "hello", masked);
            }
            // 1b. Boundary-crossing slice: offset = 5, len = 5 ("56789")
            {
                std::string out = "0123456789abcdefghij";
                out.reserve(128);
                const char* orig = out.data();
                std::string_view slice(out.data() + 5, 5);
                WsFrameParser::encode_message_into(out, WsOpcode::Text, slice, true, masked);
                assert(out.data() == orig);
                verify_roundtrip(out, WsOpcode::Text, "56789", masked);
            }
            // 1c. Head slice: offset = 1 < header_len
            {
                std::string out = "0123456789abcdefghij";
                out.reserve(128);
                const char* orig = out.data();
                std::string_view slice(out.data() + 1, 5);
                WsFrameParser::encode_message_into(out, WsOpcode::Binary, slice, true, masked);
                assert(out.data() == orig);
                verify_roundtrip(out, WsOpcode::Binary, "12345", masked);
            }
            // 1d. 4B extended length header (payload_len = 200)
            {
                std::string expected(200, '\0');
                for (size_t i = 0; i < expected.size(); ++i) {
                    expected[i] = static_cast<char>('a' + (i % 26));
                }
                std::string out = "HEADER_PREFIX" + expected + "TAIL_PADDING";
                out.reserve(out.size() + 64);
                const char* orig = out.data();
                std::string_view slice(out.data() + 13, expected.size());
                WsFrameParser::encode_message_into(out, WsOpcode::Binary, slice, true, masked);
                assert(out.data() == orig);
                verify_roundtrip(out, WsOpcode::Binary, expected, masked);
            }
            // 1e. 10B extended length header (payload_len = 70000)
            {
                std::string expected(70000, '\0');
                for (size_t i = 0; i < expected.size(); ++i) {
                    expected[i] = static_cast<char>('A' + (i % 26));
                }
                std::string out = "PREFIX1234" + expected + "SUFFIX";
                out.reserve(out.size() + 64);
                const char* orig = out.data();
                std::string_view slice(out.data() + 10, expected.size());
                WsFrameParser::encode_message_into(out, WsOpcode::Binary, slice, true, masked);
                assert(out.data() == orig);
                verify_roundtrip(out, WsOpcode::Binary, expected, masked);
            }
        }

        // 2. Insufficient capacity triggering reallocation with self-referential view
        for (bool masked : {false, true}) {
            std::string out(64, 'M');
            out.shrink_to_fit();
            std::string expected = out;
            std::string_view whole_view(out.data(), out.size());
            WsFrameParser::encode_message_into(out, WsOpcode::Text, whole_view, true, masked);
            verify_roundtrip(out, WsOpcode::Text, expected, masked);
        }

        // 3. WsFrameParser::encode_into(frame.payload, frame, true/false) self-alias
        for (bool masked : {false, true}) {
            std::string expected = "self-alias-frame-payload-1234567890";
            WsFrame frame = WsFrameParser::create_text_frame(expected);
            WsFrameParser::encode_into(frame.payload, frame, masked);
            verify_roundtrip(frame.payload, WsOpcode::Text, expected, masked);
        }
    }

    std::cout << "T47-WsEncodeInto PASS\n";
    return 0;
}
