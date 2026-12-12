/**
 * @file t32_ring_buffer_scanner.cc
 * @brief 验证 galay-utils 环形缓冲区批量零拷贝帧扫描器（快路径、边界衔接、跨段线性化与错误边界）。
 */

#include <galay/cpp/galay-utils/galay_utils.hpp>

#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

using namespace galay::utils;

namespace {

enum class TestParseError : uint8_t {
    kBadMagic,
};

// 简易测试帧格式：1字节魔数 '@' + 1字节长度 L + L字节负载
template <typename Visitor>
auto make_frame_step(Visitor& visitor) {
    return [&visitor](const char* data, size_t len) -> RingScanStep<TestParseError> {
        if (len < 2) {
            return RingScanStep<TestParseError>::need_more();
        }
        if (data[0] != '@') {
            return RingScanStep<TestParseError>::fail(TestParseError::kBadMagic);
        }
        const size_t payload_len = static_cast<uint8_t>(data[1]);
        if (len < 2 + payload_len) {
            return RingScanStep<TestParseError>::need_more();
        }
        const std::string_view payload(data + 2, payload_len);
        const bool keep_going = invoke_batch_visitor(visitor, payload);
        return RingScanStep<TestParseError>::advance(2 + payload_len, keep_going);
    };
}

std::string encode_frame(std::string_view payload) {
    std::string out;
    out.reserve(2 + payload.size());
    out.push_back('@');
    out.push_back(static_cast<char>(payload.size()));
    out.append(payload);
    return out;
}

bool test_contiguous_and_early_stop() {
    RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(128);
    const std::string wire = encode_frame("alpha") + encode_frame("beta") + encode_frame("gamma");
    if (rb.try_write_batch(wire) != wire.size()) {
        return false;
    }

    std::string scratch;
    std::vector<std::string> got;
    auto stop_after_two = [&](std::string_view view) -> bool {
        got.emplace_back(view);
        return got.size() < 2;
    };
    auto out1 = scan_ring_buffer_frames<TestParseError>(rb, scratch, make_frame_step(stop_after_two));
    if (out1.delivered != 2 || !out1.stopped || out1.error.has_value() || !scratch.empty()) {
        std::cerr << "[t32] early stop scan failed\n";
        return false;
    }
    if (got.size() != 2 || got[0] != "alpha" || got[1] != "beta") {
        std::cerr << "[t32] early stop payloads mismatch\n";
        return false;
    }

    auto take_all = [&](std::string_view view) {
        got.emplace_back(view);
    };
    auto out2 = scan_ring_buffer_frames<TestParseError>(rb, scratch, make_frame_step(take_all));
    if (out2.delivered != 1 || out2.stopped || out2.error.has_value() || !rb.empty()) {
        std::cerr << "[t32] remaining frame scan failed\n";
        return false;
    }
    return got.size() == 3 && got[2] == "gamma";
}

bool test_wraparound_exact_boundary_zero_copy_and_straddle() {
    // 容量 16：先推进读写指针到 offset 10，使第一帧 6 字节恰好填满尾段 [10..16)，第二帧落入首段 [0..6)
    RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(16);
    const std::string pad(10, 'x');
    if (rb.try_write_batch(pad) != pad.size()) {
        return false;
    }
    rb.consume(pad.size());

    const std::string f1 = encode_frame("1234"); // 6B -> 恰好填满 [10..16)
    const std::string f2 = encode_frame("abcd"); // 6B -> 环绕落入 [0..6)
    if (rb.try_write_batch(f1) != f1.size() || rb.try_write_batch(f2) != f2.size()) {
        return false;
    }

    std::string scratch;
    std::vector<std::string> got;
    auto collect = [&](std::string_view view) { got.emplace_back(view); };
    auto out_exact = scan_ring_buffer_frames<TestParseError>(rb, scratch, make_frame_step(collect));
    if (out_exact.delivered != 2 || !scratch.empty() || !rb.empty()) {
        std::cerr << "[t32] exact boundary wraparound should stay zero-copy without touching scratch\n";
        return false;
    }
    if (got.size() != 2 || got[0] != "1234" || got[1] != "abcd") {
        std::cerr << "[t32] exact boundary payloads mismatch\n";
        return false;
    }

    // 再推进读写指针到 offset 13，写入两帧（共 12 字节）制造物理跨段帧
    RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> rb2(16);
    const std::string pad2(13, 'y');
    if (rb2.try_write_batch(pad2) != pad2.size()) {
        return false;
    }
    rb2.consume(pad2.size());

    const std::string s1 = encode_frame("wrap"); // 6B -> 3B 在尾段 + 3B 在首段
    const std::string s2 = encode_frame("next"); // 6B -> 全在首段
    if (rb2.try_write_batch(s1) != s1.size() || rb2.try_write_batch(s2) != s2.size()) {
        return false;
    }

    got.clear();
    std::vector<char> vec_scratch;
    auto out_straddle = scan_ring_buffer_frames<TestParseError>(rb2, vec_scratch, make_frame_step(collect));
    if (out_straddle.delivered != 2 || out_straddle.error.has_value() || !rb2.empty()) {
        std::cerr << "[t32] straddling wraparound scan failed\n";
        return false;
    }
    return got.size() == 2 && got[0] == "wrap" && got[1] == "next";
}

bool test_split_header_probe() {
    using Step = RingScanStep<TestParseError>;
    RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> ring(512);
    const std::string padding(511, 'x');
    if (ring.try_write_batch(padding) != padding.size()) return false;
    ring.consume(padding.size());
    const auto bytes = encode_frame("first") + encode_frame(std::string(200, 'b'));
    if (ring.try_write_batch(bytes) != bytes.size()) return false;
    std::string scratch;
    size_t visits = 0;
    auto step = [&](const char* data, size_t length) {
        if (length < 2) return Step::need_more(2);
        const size_t required = 2 + static_cast<unsigned char>(data[1]);
        if (length < required) return Step::need_more(required);
        ++visits;
        return Step::advance(required, visits != 1);
    };
    auto first = scan_ring_buffer_frames<TestParseError>(ring, scratch, step);
    if (!first.stopped || first.delivered != 1 || visits != 1 || ring.readable() != 202 ||
        scratch.size() > 128) return false;
    auto second = scan_ring_buffer_frames<TestParseError>(ring, scratch, step);
    return !second.stopped && second.delivered == 1 && visits == 2 && ring.empty();
}

bool test_partial_batch_error_boundary() {
    RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(128);
    std::string wire = encode_frame("ok1") + encode_frame("ok2") + "!corrupt";
    if (rb.try_write_batch(wire) != wire.size()) {
        return false;
    }

    std::string scratch;
    std::vector<std::string> got;
    auto collect = [&](std::string_view view) { got.emplace_back(view); };

    // 第一轮必须先成功交付前 2 个合法帧，不吞帧、不立即报错
    auto out1 = scan_ring_buffer_frames<TestParseError>(rb, scratch, make_frame_step(collect));
    if (out1.delivered != 2 || out1.error.has_value() || got.size() != 2) {
        std::cerr << "[t32] partial batch before corrupt frame should succeed first\n";
        return false;
    }

    // 第二轮在 delivered == 0 时立即暴露该损坏帧错误
    auto out2 = scan_ring_buffer_frames<TestParseError>(rb, scratch, make_frame_step(collect));
    if (out2.delivered != 0 || !out2.error.has_value() || *out2.error != TestParseError::kBadMagic) {
        std::cerr << "[t32] second scan should report bad magic error\n";
        return false;
    }
    return true;
}

bool test_p2_deferred_error_across_wrap_and_toml_escapes() {
    // P2-08: When seg[0] delivers >=1 frame and then hits kError while seg[1] wraps around,
    // scan_ring_buffer_frames must NOT linearize and invoke step_fn a second time on the corrupt frame!
    RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> rb2(12);
    (void)rb2.try_write_batch("12345");
    rb2.consume(5);
    // Free contiguous at end = 7 bytes ([5..12)): "@\x02ok!AB" (4B valid + 3B corrupt), plus 2B wrapped "CD" at [0..2)
    const std::string burst("@\x02ok!ABCD", 9);
    if (rb2.try_write_batch(burst) != 9) {
        return false;
    }

    size_t error_calls = 0;
    std::vector<std::string> got;
    std::string scratch;
    auto step = [&](const char* data, size_t len) -> RingScanStep<TestParseError> {
        if (len < 2) {
            return RingScanStep<TestParseError>::need_more();
        }
        if (data[0] != '@') {
            ++error_calls;
            return RingScanStep<TestParseError>::fail(TestParseError::kBadMagic);
        }
        const size_t plen = static_cast<uint8_t>(data[1]);
        if (len < 2 + plen) {
            return RingScanStep<TestParseError>::need_more();
        }
        got.emplace_back(data + 2, plen);
        return RingScanStep<TestParseError>::advance(2 + plen, true);
    };
    auto out = scan_ring_buffer_frames<TestParseError>(rb2, scratch, step);
    if (out.delivered != 1 || out.error.has_value() || error_calls != 1 || !scratch.empty()) {
        std::cerr << "[t32] P2-08 expected single deferred error without linear_scratch copy, got error_calls="
                  << error_calls << " scratch=" << scratch.size() << "\n";
        return false;
    }

    // P2-09: TomlParser \b, \f, \uXXXX, \UXXXXXXXX decoding & UTF-16 surrogate rejection
    TomlParser toml;
    const std::string valid_toml =
        "esc = \"a\\bb\\fc\\u0041\\u4E2D\\U0001F600\"\n";
    if (!toml.parse_string(valid_toml)) {
        std::cerr << "[t32] P2-09 valid TOML unicode escape rejected\n";
        return false;
    }
    const auto val = toml.get_value("esc");
    const std::string expected = std::string("a\bb\fcA") + "\xE4\xB8\xAD" + "\xF0\x9F\x98\x80";
    if (!val.has_value() || *val != expected) {
        std::cerr << "[t32] P2-09 TOML escape decoded mismatch\n";
        return false;
    }

    TomlParser bad_surrogate;
    if (bad_surrogate.parse_string("bad = \"\\uD800\"\n") ||
        bad_surrogate.parse_string("bad = \"\\U00110000\"\n")) {
        std::cerr << "[t32] P2-09 invalid Unicode scalar accepted by TomlParser\n";
        return false;
    }

    // PERF-H21: Straddling incomplete large frame with need_more(min_required_bytes) skips linear_scratch full copy
    {
        RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> rb_large(4096);
        const std::string pad(4000, 'x');
        if (rb_large.try_write_batch(pad) != pad.size()) {
            return false;
        }
        rb_large.consume(4000); // write pointer at 4000 (96B before wrap!)

        // Frame header: 4-byte magic+uint16_t length = 2000B payload (total 2004B), straddling wrap with only 600B arrived!
        std::string partial(600, 'A');
        partial[0] = '#';
        partial[1] = '#';
        partial[2] = static_cast<char>((2000 >> 8) & 0xFF);
        partial[3] = static_cast<char>(2000 & 0xFF);
        if (rb_large.try_write_batch(partial) != partial.size()) { // 96B in seg0, 504B in seg1
            return false;
        }

        std::string probe_scratch;
        size_t delivered_large = 0;
        auto large_step = [&](const char* d, size_t l) -> RingScanStep<TestParseError> {
            if (l < 4) {
                return RingScanStep<TestParseError>::need_more(4);
            }
            const size_t body = (static_cast<size_t>(static_cast<uint8_t>(d[2])) << 8) |
                                static_cast<size_t>(static_cast<uint8_t>(d[3]));
            if (l < 4 + body) {
                return RingScanStep<TestParseError>::need_more(4 + body);
            }
            ++delivered_large;
            return RingScanStep<TestParseError>::advance(4 + body, true);
        };
        auto out_inc = scan_ring_buffer_frames<TestParseError>(rb_large, probe_scratch, large_step);
        if (out_inc.delivered != 0 || !probe_scratch.empty()) {
            std::cerr << "[t32] PERF-H21 expected 0B linear_scratch copy on incomplete straddling frame, got "
                      << probe_scratch.size() << "\n";
            return false;
        }
        // Append remaining 1404B -> now complete 2004B straddling frame delivers cleanly!
        const std::string tail(1404, 'B');
        if (rb_large.try_write_batch(tail) != tail.size()) {
            return false;
        }
        auto out_done = scan_ring_buffer_frames<TestParseError>(rb_large, probe_scratch, large_step);
        if (out_done.delivered != 1 || delivered_large != 1 || !rb_large.empty()) {
            std::cerr << "[t32] PERF-H21 straddling frame failed after completion\n";
            return false;
        }
    }
    return true;
}

} // namespace

int main() {
    if (!test_contiguous_and_early_stop()) {
        return 1;
    }
    if (!test_wraparound_exact_boundary_zero_copy_and_straddle()) {
        return 1;
    }
    if (!test_split_header_probe() || !test_partial_batch_error_boundary()) {
        return 1;
    }
    if (!test_p2_deferred_error_across_wrap_and_toml_escapes()) {
        return 1;
    }
    std::cout << "t32_ring_buffer_scanner PASS\n";
    return 0;
}
