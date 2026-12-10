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

} // namespace

int main() {
    if (!test_contiguous_and_early_stop()) {
        return 1;
    }
    if (!test_wraparound_exact_boundary_zero_copy_and_straddle()) {
        return 1;
    }
    if (!test_partial_batch_error_boundary()) {
        return 1;
    }
    std::cout << "t32_ring_buffer_scanner PASS\n";
    return 0;
}
