#include "check.h"
#include <galay/cpp/galay-net/common/binary.h>
#include <galay/cpp/galay-tcp/protocol/tcp.h>


namespace net = galay::net;
namespace tcp = galay::tcp;

int main() {
    const net::Ipv4Address address{};
    std::array<std::byte, 60> packet{};
    const std::array<uint8_t, 20> syn{2, 4, 5, 180, 1, 3, 3, 7, 4, 2, 8, 10,
                                      0, 0, 0, 9, 0, 0, 0, 10};
    tcp::TcpSpec spec{.options = std::as_bytes(std::span{syn})};
    CHECK(tcp::write_tcp(std::span{packet}.first(40), spec, address, address, false) == 40);
    const auto parsed = tcp::parse_tcp(std::span{packet}.first(40), address, address, false);
    CHECK(parsed && parsed->maximum_segment_size() == 1460 && parsed->window_scale() == 7);
    CHECK(parsed->sack_permitted() && parsed->timestamp() == std::pair<uint32_t, uint32_t>{9, 10});
    std::array<std::pair<uint32_t, uint32_t>, 4> blocks{};
    CHECK(parsed->sack_blocks(blocks) == 0);
    for (const size_t count : {1, 4}) {
        std::array<std::byte, 36> sack{};
        sack[0] = std::byte{5};
        sack[1] = static_cast<std::byte>(2 + count * 8);
        for (size_t index = 0; index < count; ++index) {
            net::write_be32(sack, 2 + index * 8, 101 + index * 2);
            net::write_be32(sack, 6 + index * 8, 102 + index * 2);
        }
        spec.options = std::span{sack}.first(4 + count * 8);
        auto segment = std::span{packet}.first(20 + spec.options.size());
        CHECK(tcp::write_tcp(segment, spec, address, address, true) == segment.size());
        const auto sample = tcp::parse_tcp(segment, address, address, true);
        CHECK(sample && sample->sack_blocks(blocks) == count);
        CHECK(blocks[count - 1].second == 100 + count * 2);
    }
    const std::array<uint8_t, 12> timestamp{1, 1, 8, 10, 0, 0, 0, 5, 0, 0, 0, 6};
    spec.options = std::as_bytes(std::span{timestamp});
    CHECK(tcp::write_tcp(std::span{packet}.first(32), spec, address, address, true));
    CHECK(tcp::parse_tcp(std::span{packet}.first(32), address, address, true)->timestamp() ==
          std::pair<uint32_t, uint32_t>{5, 6});
    const std::array<uint8_t, 12> timestamp_with_eol{8, 10, 0, 0, 0, 5, 0, 0, 0, 6, 0, 0};
    spec.options = std::as_bytes(std::span{timestamp_with_eol});
    CHECK(tcp::write_tcp(std::span{packet}.first(32), spec, address, address, true));
    CHECK(tcp::parse_tcp(std::span{packet}.first(32), address, address, true)->timestamp() ==
          std::pair<uint32_t, uint32_t>{5, 6});
    const std::array<uint8_t, 8> unknown{76, 3, 0, 1, 0, 8, 0, 0};
    spec.options = std::as_bytes(std::span{unknown});
    CHECK(tcp::write_tcp(std::span{packet}.first(28), spec, address, address, true));
    auto cursor = tcp::parse_tcp(std::span{packet}.first(28), address, address, true)->options().begin();
    CHECK(static_cast<uint8_t>((*cursor).kind) == 76 && (*cursor).data.size() == 1);
    ++cursor;
    CHECK((*cursor).kind == tcp::TcpOptionKind::kNoOperation);
    for (const auto invalid : {std::byte{0}, std::byte{9}}) {
        packet[21] = invalid;
        const auto bad = tcp::parse_tcp(std::span{packet}.first(28), address, address, true);
        CHECK(!bad && bad.error().code() == net::ParseErrorCode::kBadOptionLength);
    }
    return 0;
}
