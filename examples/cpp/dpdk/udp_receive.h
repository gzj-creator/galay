#ifndef GALAY_DPDK_EXAMPLE_UDP_RECEIVE_H
#define GALAY_DPDK_EXAMPLE_UDP_RECEIVE_H

namespace galay::dpdk::example {

class MarketDataHandler {
public:
    MarketDataHandler(std::stop_source& stop, uint64_t count, uint64_t& last_sequence) noexcept
        : m_stop(stop), m_remaining(count), m_last_sequence(last_sequence) {}

    // 示例报文以前八个网络序字节携带序号。
    void on_udp(const stack::UdpDatagram& datagram) {
        const auto payload = datagram.udp.payload();
        if (payload.size() < sizeof(uint64_t) || m_remaining == 0) {
            return;
        }
        uint64_t sequence = 0;
        for (const auto byte : payload.first<sizeof(uint64_t)>()) {
            sequence = (sequence << 8) | std::to_integer<uint8_t>(byte);
        }
        m_last_sequence = sequence;
        if (--m_remaining == 0) {
            // 只通知退出，已收到的停止请求同样满足这个条件。
            static_cast<void>(m_stop.request_stop());
        }
    }

private:
    std::stop_source& m_stop;
    uint64_t m_remaining;
    uint64_t& m_last_sequence;
};

template <std::integral Number>
bool parse_number(std::string_view text, Number& value) {
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

inline int run_udp_receiver(int argc, char** argv) {
    if (argc < 8) {
        return std::fprintf(stderr,
                            "usage: %s CPU PORT_ID LOCAL_IPV4 DEST_IPV4 UDP_PORT COUNT exact|preconfigured [EAL_ARGS...]\n",
                            argv[0]) < 0 ? 2 : 1;
    }
    AppConfig config;
    net::Ipv4Address local{};
    stack::UdpSubscription subscription{.source = std::nullopt};
    uint64_t count = 0;
    const std::string_view mode = argv[7];
    if (!parse_number(argv[1], config.cpu) || !parse_number(argv[2], config.port.port_id) ||
        inet_pton(AF_INET, argv[3], local.data()) != 1 ||
        inet_pton(AF_INET, argv[4], subscription.destination.data()) != 1 ||
        !parse_number(argv[5], subscription.port) || subscription.port == 0 ||
        !parse_number(argv[6], count) || count == 0 || (mode != "exact" && mode != "preconfigured")) {
        return std::fputs("invalid CPU, port, IPv4 address, UDP port, count, or receive mode\n", stderr) < 0 ? 2 : 1;
    }
    config.eal.arguments.assign(argv + 8, argv + argc);
    const stack::UdpReceiverConfig receiver{
        .local_address = local,
        .subscriptions = std::span{&subscription, 1},
        .multicast_mode = mode == "exact" ? stack::UdpMulticastMode::kExactMacFilter
                                         : stack::UdpMulticastMode::kPreconfigured,
    };
    std::stop_source stop;
    uint64_t last_sequence = 0;
    MarketDataHandler handler{stop, count, last_sequence};
    const auto result = run_app<stack::UdpReceiver<MarketDataHandler>>(config, stop.get_token(), receiver, handler);
    if (!result) {
        return std::fprintf(stderr, "%s\n", result.error().message().c_str()) < 0 ? 2 : 1;
    }
    return std::printf("received=%" PRIu64 " last_sequence=%" PRIu64 "\n", count, last_sequence) < 0 ? 1 : 0;
}

} // namespace galay::dpdk::example

#endif
