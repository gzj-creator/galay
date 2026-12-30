#include "check.h"
#include "tcp_fixture.h"
#include <galay/cpp/galay-net/common/checksum.h>
#include <galay/cpp/galay-net/protocol/ipv4.h>
#include <galay/cpp/galay-tcp/protocol/tcp.h>

#include <algorithm>
#include <atomic>
#include <vector>

namespace net = galay::net;
namespace tcp = galay::tcp;
namespace fixture = tcp::test;

namespace {

int test_checksum_and_split_headers() {
    std::array<std::byte, 97> payload{};
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::byte>((i * 37 + 11) & 0xff);
    }
    const uint16_t whole = net::internet_checksum(payload);
    net::ChecksumAccumulator acc;
    // 故意在奇数偏移切分（1, 3, 17, 76）验证跨段奇偶对齐累加器。
    acc.add(std::span{payload}.subspan(0, 1));
    acc.add(std::span{payload}.subspan(1, 3));
    acc.add(std::span{payload}.subspan(4, 17));
    acc.add(std::span{payload}.subspan(21));
    CHECK(acc.finish() == whole);

    constexpr net::Ipv4Address src{10, 1, 2, 3};
    constexpr net::Ipv4Address dst{10, 4, 5, 6};
    std::array<std::byte, 20> ip_hdr{};
    CHECK(net::write_ipv4_header(ip_hdr, static_cast<uint16_t>(20 + 20 + payload.size()),
                                  {.source = src, .destination = dst, .protocol = net::kIpProtocolTcp, .dont_fragment = true},
                                  false) == 20);
    CHECK(net::internet_checksum(ip_hdr) == 0);

    std::array<std::byte, 20 + 97> contiguous{};
    std::ranges::copy(payload, contiguous.begin() + 20);
    const tcp::TcpSpec spec{.source_port = 12345, .destination_port = 80, .sequence = 1000,
                             .acknowledgement = 2000, .flags = {.psh = true, .ack = true}, .window = 4096};
    CHECK(tcp::write_tcp(contiguous, spec, src, dst, false) == contiguous.size());
    std::array<std::byte, 20> split_tcp_hdr{};
    const uint32_t payload_sum = net::internet_checksum_sum(payload);
    CHECK(tcp::write_tcp_header(split_tcp_hdr, spec, payload.size(), payload_sum, src, dst,
                                 tcp::TcpChecksumMode::kSoftware) == 20);
    CHECK(std::ranges::equal(split_tcp_hdr, std::span{contiguous}.first(20)));

    std::array<std::byte, 20> tso_hdr{};
    CHECK(tcp::write_tcp_header(tso_hdr, spec, 4096, 0, src, dst, tcp::TcpChecksumMode::kHardwareTso) == 20);
    const uint16_t expected_tso_cksum = net::internet_checksum_fold(
        net::tso_pseudo_header_sum(std::as_bytes(std::span{src}), std::as_bytes(std::span{dst}), net::kIpProtocolTcp));
    CHECK(net::read_be16(tso_hdr, 16) == expected_tso_cksum);
    return 0;
}

int test_sack_pipe_multi_loss_and_rto_skip() {
    auto server_cfg = fixture::tcp_config();
    auto client_cfg = fixture::tcp_config(fixture::kClientIp);
    server_cfg.timestamps = client_cfg.timestamps = false;
    server_cfg.delayed_ack_ms = 0;
    auto server = tcp::TcpStack::create(server_cfg, 100);
    auto client = tcp::TcpStack::create(client_cfg, 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    constexpr size_t mss = 536;
    constexpr size_t total_segs = 10;
    std::vector<std::byte> data(mss * total_segs);
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>(i % 251);
    }
    CHECK(client->send(link.client_id, data) == data.size());
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == total_segs);
    const auto originals = std::exchange(link.from_client.segments, {});

    // 丢弃 seg 0, 1, 2, 3，仅送达 seg 4..9，验证 RFC 6675 SACK Pipe 在单个 RTT 内批量补发多段！
    for (size_t i = 4; i < total_segs; ++i) {
        server->input(fixture::flip(originals[i]));
        server->drain(link.from_server);
        fixture::transfer(link.from_server, *client);
    }
    client->drain(link.from_client);
    // 一次性应补发超过 1 个丢失段（修复原每 RTT 仅补发 1 段的缺陷）
    CHECK(link.from_client.segments.size() >= 2);
    for (const auto& seg : link.from_client.segments) {
        CHECK(seg.sequence < originals[4].sequence);
    }

    // 接着验证 RTO 后跳过已被 SACK 确认的段：把全部补发段送达，再模拟一次 RTO 场景。
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    fixture::transfer(link.from_server, *client);
    client->drain(link.from_client);
    if (!link.from_client.segments.empty()) {
        fixture::transfer(link.from_client, *server);
        server->drain(link.from_server);
        fixture::transfer(link.from_server, *client);
    }
    CHECK(client->connection_info(link.client_id)->send_buffered == 0);
    CHECK(server->consume(link.server_id, data.size()));
    return 0;
}

int test_sack_obeys_receive_window() {
    constexpr uint16_t initial_window = 2 * 536;
    auto server_cfg = fixture::tcp_config();
    auto client_cfg = fixture::tcp_config(fixture::kClientIp);
    server_cfg.timestamps = client_cfg.timestamps = false;
    server_cfg.receive_capacity = initial_window;
    auto server = tcp::TcpStack::create(server_cfg, 100);
    auto client = tcp::TcpStack::create(client_cfg, 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());
    std::array<std::byte, initial_window + 4> data{};
    CHECK(client->send(link.client_id, data) == data.size());
    CHECK(client->shutdown_write(link.client_id));
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 2);
    server->input(fixture::flip(link.from_client.segments.back()));
    server->drain(link.from_server);
    CHECK(link.from_server.segments.size() == 1 && link.from_server.segments[0].sack_count == 1);
    auto ack = fixture::flip(link.from_server.segments[0]);
    link.clear();

    // 乱序到达的第二段仍占用接收窗口，只有右边界新增的字节可用于新数据和 FIN。
    ack.window = initial_window + 3;
    client->input(ack);
    CHECK(client->drain_segments(1, link.from_client) == 1);
    CHECK(link.from_client.segments[0].payload.size() == 3 && !client->has_pending_tx());
    client->input(ack);
    CHECK(!client->has_pending_tx());
    ack.window = initial_window + 4;
    client->input(ack);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 2 && link.from_client.segments[1].payload.size() == 1);
    CHECK(!client->has_pending_tx());
    ack.window = initial_window + 5;
    client->input(ack);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 3 && link.from_client.segments[2].flags.fin);
    CHECK(link.from_client.segments[2].sequence == link.client_next + data.size());
    return 0;
}

int test_rto_skips_sacked_segments() {
    auto server_cfg = fixture::tcp_config();
    auto client_cfg = fixture::tcp_config(fixture::kClientIp);
    server_cfg.timestamps = client_cfg.timestamps = false;
    server_cfg.delayed_ack_ms = 0;
    auto server = tcp::TcpStack::create(server_cfg, 100);
    auto client = tcp::TcpStack::create(client_cfg, 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    constexpr size_t mss = 536;
    // 发 6 段，丢 seg 0、seg 1，送达 seg 2..5，模拟 dupACK 也丢失以强制进入 RTO；
    // RTO 重发 seg 0 被 ACK 且携带 SACK [2..6) 后，只应重发 seg 1，绝不重发已 SACK 的 seg 2..5！
    std::vector<std::byte> batch2(mss * 6, std::byte{0x5a});
    CHECK(client->send(link.client_id, batch2) == batch2.size());
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 6);
    const auto b2 = std::exchange(link.from_client.segments, {});
    for (size_t i = 2; i < 6; ++i) {
        server->input(fixture::flip(b2[i]));
    }
    server->drain(link.from_server);
    link.from_server.segments.clear();

    client->advance(130);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].sequence == b2[0].sequence);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    fixture::transfer(link.from_server, *client);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].sequence == b2[1].sequence);
    return 0;
}

int test_tlp_tail_loss_probe() {
    auto server_cfg = fixture::tcp_config();
    auto client_cfg = fixture::tcp_config(fixture::kClientIp);
    client_cfg.initial_rto_ms = 200;
    client_cfg.min_rto_ms = 200;
    client_cfg.tlp = true;
    auto server = tcp::TcpStack::create(server_cfg, 100);
    auto client = tcp::TcpStack::create(client_cfg, 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    const std::array<std::byte, 64> msg{};
    CHECK(client->send(link.client_id, msg) == msg.size());
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1);
    const uint32_t expected_seq = link.from_client.segments[0].sequence;
    link.from_client.segments.clear(); // 尾包丢失！

    // 远早于 200ms RTO（t=300），在 t=120 内 TLP 应主动探测重发该尾包。
    client->advance(120);
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 && link.from_client.segments[0].sequence == expected_seq);
    CHECK(client->connection_info(link.client_id)->retransmission_timeout_ms == 200);
    return 0;
}

int test_pull_backpressure_and_small_packet_truesize() {
    auto server = tcp::TcpStack::create(fixture::tcp_config(), 100);
    auto client = tcp::TcpStack::create(fixture::tcp_config(fixture::kClientIp), 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    // 1. 拉模式背压：限制 sink 最多接收 1 段，确认其余段绝不丢弃且后续可完整拉出（带时间戳时 MSS = 524）。
    std::array<std::byte, 524 * 4> data{};
    CHECK(client->send(link.client_id, data) == data.size());
    link.from_client.accept_limit = 1;
    CHECK(client->drain(link.from_client) == 1);
    CHECK(link.from_client.segments.size() == 1 && client->has_pending_tx());
    link.from_client.accept_limit = std::numeric_limits<size_t>::max();
    CHECK(client->drain(link.from_client) == 3);
    CHECK(link.from_client.segments.size() == 4 && !client->has_pending_tx());
    link.clear();

    // 2. 小包 truesize 防内存池枯竭：1 字节外部大缓冲（truesize=2048）入栈后应立即紧凑拷贝并释放外部引用！
    std::atomic<int> live_external{0};
    struct Tracked {
        std::byte b;
        int refs;
        std::atomic<int>* counter;
    };
    // 投递 100 个 1 字节乱序小包，检查外部大缓冲指针均已被立即替换释放（不钉死 Mempool）且扣减窗口。
    const uint32_t win_before = server->connection_info(link.server_id)->receive_window;
    for (uint32_t i = 0; i < 100; ++i) {
        auto* tracked = new Tracked{static_cast<std::byte>(i), 1, &live_external};
        live_external.fetch_add(1, std::memory_order_relaxed);
        auto payload = tcp::TcpPayload::adopt(
            std::span<const std::byte>{&tracked->b, 1}, tracked,
            [](void* p) noexcept { ++static_cast<Tracked*>(p)->refs; },
            [](void* p) noexcept {
                auto* t = static_cast<Tracked*>(p);
                if (--t->refs == 0) {
                    t->counter->fetch_sub(1, std::memory_order_relaxed);
                    delete t;
                }
            },
            2048);
        tcp::TcpSegment ooo{
            .flow = link.server_flow,
            .sequence = link.client_next + 10 + i * 2,
            .acknowledgement = link.server_next,
            .window = 4096,
            .flags = {.ack = true},
            .timestamp = {{100, 100}},
            .payload = std::move(payload),
        };
        server->input(std::move(ooo));
    }
    CHECK(live_external.load(std::memory_order_relaxed) == 0);
    CHECK(server->connection_info(link.server_id)->receive_window < win_before);
    return 0;
}

int test_syn_cookie_and_time_wait_reuse() {
    auto cfg = fixture::tcp_config();
    cfg.max_connections = 4;
    cfg.syn_cookies = true;
    auto server = tcp::TcpStack::create(cfg, 1000);
    CHECK(server && server->listen({.port = fixture::kServerPort, .backlog = 1}));

    // 用 1 个半开连接占满 backlog=1，后续合法 SYN 应由无状态 SYN Cookie 响应（不增加 connection_count）。
    tcp::TcpSegment flood_syn{.flow = {fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, 40001},
                              .sequence = 1000, .window = 4096, .flags = {.syn = true}};
    server->input(flood_syn);
    CHECK(server->connection_count() == 1);
    fixture::Sink sink;
    server->drain(sink);
    sink.segments.clear();

    tcp::TcpSegment legit_syn{.flow = {fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, 40002},
                              .sequence = 5000, .window = 8192, .flags = {.syn = true},
                              .maximum_segment_size = 1460};
    server->input(legit_syn);
    CHECK(server->connection_count() == 1); // 无状态，不分配控制块！
    server->drain(sink);
    CHECK(sink.segments.size() == 1 && sink.segments[0].flags.syn && sink.segments[0].flags.ack);
    const uint32_t cookie_seq = sink.segments[0].sequence;
    sink.segments.clear();

    // 发回合法第三次握手 ACK，连接应立即建立并触发 kConnected！
    tcp::TcpSegment legit_ack{.flow = legit_syn.flow, .sequence = 5001, .acknowledgement = cookie_seq + 1,
                              .window = 8192, .flags = {.ack = true}};
    server->input(legit_ack);
    server->drain(sink);
    CHECK(server->connection_count() == 2);
    CHECK(sink.events.size() == 1 && sink.events[0].type == tcp::TcpEventType::kConnected);
    const auto established_id = sink.events[0].connection;
    sink.events.clear();

    // 主动关闭进入 TIME_WAIT 后，同四元组收到递增序号的新 SYN 应立刻回收旧 TIME_WAIT 并建连。
    CHECK(server->shutdown_write(established_id));
    server->drain(sink);
    CHECK(sink.segments.size() == 1 && sink.segments[0].flags.fin);
    const uint32_t fin_seq = sink.segments[0].sequence;
    sink.segments.clear();
    tcp::TcpSegment peer_fin_ack{.flow = legit_syn.flow, .sequence = 5001, .acknowledgement = fin_seq + 1,
                                 .window = 8192, .flags = {.fin = true, .ack = true}};
    server->input(peer_fin_ack);
    server->drain(sink);
    CHECK(server->connection_info(established_id)->state == tcp::TcpState::kTimeWait);
    sink.segments.clear();
    sink.events.clear();

    // 复用同一四元组发新 SYN（序号递增）
    tcp::TcpSegment reuse_syn{.flow = legit_syn.flow, .sequence = 9000, .window = 8192, .flags = {.syn = true}};
    server->input(reuse_syn);
    server->drain(sink);
    CHECK(std::ranges::any_of(sink.segments, [](const auto& s) { return s.flags.syn && s.flags.ack; }));
    return 0;
}

int test_tso_partial_sack_and_single_mss_retransmit() {
    auto server_cfg = fixture::tcp_config();
    auto client_cfg = fixture::tcp_config(fixture::kClientIp);
    server_cfg.timestamps = client_cfg.timestamps = false;
    server_cfg.delayed_ack_ms = 0;
    client_cfg.max_tso_size = 8192;
    auto server = tcp::TcpStack::create(server_cfg, 100);
    auto client = tcp::TcpStack::create(client_cfg, 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    constexpr size_t mss = 536;
    std::vector<std::byte> data(mss * 6);
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>((i * 7) & 0xff);
    }
    CHECK(client->send(link.client_id, data) == data.size());
    client->drain(link.from_client);
    // 首次发送合成为单个 TSO 超大段（gso_mss == 536，载荷 6 * 536）
    CHECK(link.from_client.segments.size() == 1);
    const auto tso_seg = link.from_client.segments[0];
    CHECK(tso_seg.gso_mss == mss && tso_seg.payload.size() == data.size());
    link.from_client.segments.clear();

    // 模拟网卡 TSO 切分为 6 个 MSS 包后，第 0 包丢失、第 1..5 包到达对端触发 SACK
    for (size_t idx = 1; idx < 6; ++idx) {
        tcp::TcpSegment wire_seg = tso_seg;
        wire_seg.gso_mss = 0;
        wire_seg.sequence = tso_seg.sequence + static_cast<uint32_t>(idx * mss);
        wire_seg.payload = tso_seg.payload.slice(idx * mss, mss);
        wire_seg.flags.psh = (idx == 5);
        server->input(fixture::flip(wire_seg));
        server->drain(link.from_server);
        fixture::transfer(link.from_server, *client);
    }

    // 客户端应识别部分 SACK 并精准重传丢失的第 0 个 MSS 段（而非忽略 SACK 或重传整块 6*MSS）
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1);
    CHECK(link.from_client.segments[0].sequence == tso_seg.sequence);
    CHECK(link.from_client.segments[0].payload.size() == mss);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    fixture::transfer(link.from_server, *client);
    CHECK(client->connection_info(link.client_id)->send_buffered == 0);
    CHECK(server->consume(link.server_id, data.size()));
    return 0;
}

int test_cubic_congestion_control() {
    auto server_cfg = fixture::tcp_config();
    auto client_cfg = fixture::tcp_config(fixture::kClientIp);
    client_cfg.congestion = tcp::CongestionAlgorithm::kCubic;
    server_cfg.delayed_ack_ms = 0;
    server_cfg.receive_capacity = 262144;
    client_cfg.send_capacity = 262144;
    auto server = tcp::TcpStack::create(server_cfg, 100);
    auto client = tcp::TcpStack::create(client_cfg, 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    // 1. 验证整数立方根与 RFC 9438 0.7x 降窗及凹凸增长特性
    tcp::detail::CongestionControl cubic;
    cubic.reset(1000, tcp::CongestionAlgorithm::kCubic);
    CHECK(cubic.algorithm() == tcp::CongestionAlgorithm::kCubic);
    CHECK(tcp::detail::integer_cbrt64(0) == 0);
    CHECK(tcp::detail::integer_cbrt64(1000000000ULL) == 1000);
    CHECK(tcp::detail::integer_cbrt64(27000000ULL) == 300);

    // 慢启动推高 cwnd 至 40 MSS
    uint32_t ack = 10000;
    for (int i = 0; i < 30; ++i) {
        ack += 1000;
        CHECK(!cubic.acknowledge(1000, ack, 40000, true, 100 + static_cast<uint64_t>(i * 10), 20));
    }
    const uint32_t peak_cwnd = cubic.window();
    CHECK(peak_cwnd >= 35000);

    // 触发 SACK 快速恢复：CUBIC 应按 ~0.7x 缩窗（远高于 NewReno 的 0.5x）
    CHECK(cubic.enter_sack_recovery(peak_cwnd, ack + peak_cwnd));
    CHECK(cubic.threshold() >= (peak_cwnd * 69u) / 100u);
    CHECK(cubic.window() == cubic.threshold());
    // 退出恢复（仍有在途流量，cwnd 停留在 ssthresh = ~0.7 * peak_cwnd）
    ack += peak_cwnd;
    CHECK(!cubic.acknowledge(peak_cwnd, ack, cubic.threshold(), true, 500, 20));
    CHECK(!cubic.in_recovery());
    const uint32_t post_recovery_cwnd = cubic.window();
    CHECK(post_recovery_cwnd == cubic.threshold());

    // 随时间推进跨过 K 进入凸区，cwnd 必须超越原峰值 peak_cwnd
    uint64_t now = 600;
    for (int round = 0; round < 40; ++round) {
        now += 150;
        const uint32_t bytes = cubic.window();
        ack += bytes;
        CHECK(!cubic.acknowledge(bytes, ack, bytes, true, now, 20));
    }
    CHECK(cubic.window() > peak_cwnd && cubic.window() > post_recovery_cwnd);

    // 2. 端到端 CUBIC TcpStack 收发校验
    std::vector<std::byte> payload(4096, std::byte{0x5a});
    CHECK(client->send(link.client_id, payload) == payload.size());
    client->drain(link.from_client);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    fixture::transfer(link.from_server, *client);
    CHECK(client->connection_info(link.client_id)->send_buffered == 0);
    CHECK(server->consume(link.server_id, payload.size()));
    return 0;
}

int test_cubic_high_bdp_west_and_tso_software_cksum() {
    // 1. 验证 reset(0) 钳位最小 MSS >= 1，绝不触发除零
    tcp::detail::CongestionControl guard_cc;
    guard_cc.reset(0, tcp::CongestionAlgorithm::kCubic);
    CHECK(guard_cc.window() >= 2);
    CHECK(!guard_cc.acknowledge(100, 200, 100, true, 10, 5));

    // 2. 验证 cwnd > 2 MiB 时单 MSS (1460B) ACK 下 W_est 积分累加持续增长（修复原整除截断为 0 的缺陷）
    constexpr uint16_t kMss = 1460;
    tcp::detail::CongestionControl cubic;
    cubic.reset(kMss, tcp::CongestionAlgorithm::kCubic);
    uint32_t ack = 1000;
    for (int i = 0; i < 2300; ++i) {
        ack += kMss;
        CHECK(!cubic.acknowledge(kMss, ack, cubic.window(), true, 100, 1));
    }
    const uint32_t high_peak = cubic.window();
    CHECK(high_peak > (3u << 20));
    CHECK(cubic.enter_sack_recovery(high_peak, ack + high_peak));
    ack += high_peak;
    CHECK(!cubic.acknowledge(high_peak, ack, cubic.threshold(), true, 200, 1));
    CHECK(!cubic.in_recovery());
    CHECK(cubic.window() > (2u << 20));

    // 启动拥塞避免纪元（201ms）并保持极小时间推进（使凹区 w_cubic 仍低于 W_est），完全依赖单 MSS ACK 推动 W_est
    ack += kMss;
    CHECK(!cubic.acknowledge(kMss, ack, cubic.window(), true, 201, 1));
    const uint32_t initial_w_est = cubic.cubic_w_est();
    const uint32_t initial_cwnd = cubic.window();
    CHECK(initial_w_est > (2u << 20));

    // 投喂约 4 个 RTT 的单 MSS ACK（6500 * 1460B ~= 9.5 MiB），W_est 与 cwnd 均必须显著增长
    for (int i = 0; i < 6500; ++i) {
        ack += kMss;
        CHECK(!cubic.acknowledge(kMss, ack, cubic.window(), true, 202, 1));
    }
    CHECK(cubic.cubic_w_est() >= initial_w_est + 2u * kMss);
    CHECK(cubic.window() > initial_cwnd);

    // 3. 验证 encode_segment 在 skip_checksum=false 且 gso_mss>0 时仍生成合法软件校验和而非半成品 TSO 伪首部
    std::array<std::byte, 1200> payload_bytes{};
    for (size_t i = 0; i < payload_bytes.size(); ++i) {
        payload_bytes[i] = static_cast<std::byte>((i * 13 + 7) & 0xff);
    }
    tcp::TcpSegment gso_seg{
        .flow = {fixture::kClientIp, fixture::kServerIp, 50000, 8080},
        .sequence = 42000,
        .acknowledgement = 9000,
        .window = 8192,
        .flags = {.psh = true, .ack = true},
        .gso_mss = 536,
        .payload = tcp::TcpPayload::borrow(payload_bytes),
    };
    std::vector<std::byte> wire(tcp::segment_header_length(gso_seg) + payload_bytes.size());
    CHECK(tcp::encode_segment(wire, gso_seg, false) == wire.size());
    const auto parsed = tcp::parse_tcp(wire, gso_seg.flow.local_address, gso_seg.flow.remote_address, false);
    CHECK(parsed && parsed->payload().size() == payload_bytes.size());
    return 0;
}

int test_rto_dupack_sack_guard_and_pending_coalesce() {
    constexpr size_t mss = 536;
    // 1. 验证 RTO 恢复期间（retries > 0）到达的 SACK dupACK 不会再次触发 enter_sack_recovery 减半 ssthresh 或把 cwnd 抬回 ssthresh
    for (const auto algo : {tcp::CongestionAlgorithm::kNewReno, tcp::CongestionAlgorithm::kCubic}) {
        auto server_cfg = fixture::tcp_config();
        auto client_cfg = fixture::tcp_config(fixture::kClientIp);
        server_cfg.timestamps = client_cfg.timestamps = false;
        server_cfg.delayed_ack_ms = 0;
        client_cfg.congestion = algo;
        auto server = tcp::TcpStack::create(server_cfg, 100);
        auto client = tcp::TcpStack::create(client_cfg, 100);
        CHECK(server && client);
        fixture::Connection link{*client, *server};
        CHECK(link.open());

        std::vector<std::byte> batch(mss * 8, std::byte{0x42});
        CHECK(client->send(link.client_id, batch) == batch.size());
        client->drain(link.from_client);
        CHECK(link.from_client.segments.size() == 8);
        const auto originals = std::exchange(link.from_client.segments, {});

        // 触发 RTO：ssthresh 按初始在途降窗一次（NewReno: 4*MSS=2144；CUBIC: ~0.7*8*MSS=3001），cwnd 降至 1*MSS
        client->advance(130);
        client->drain(link.from_client);
        CHECK(link.from_client.segments.size() == 1 &&
              link.from_client.segments[0].sequence == originals[0].sequence);
        CHECK(client->connection_info(link.client_id)->congestion_window == mss);
        const auto rto_seg0 = std::exchange(link.from_client.segments, {});

        // 在重传的 seg[0] 被累计确认之前，先让对端收到 seg[6..7] 并回传 2 个携带 SACK 的 dupACK（此时 lost_bytes > 0）
        for (size_t idx = 6; idx < 8; ++idx) {
            server->input(fixture::flip(originals[idx]));
            server->drain(link.from_server);
            fixture::transfer(link.from_server, *client);
        }
        // RTO 期间收到 SACK dupACK 后，cwnd 必须严格维持 1*MSS，绝不能被抬回 ssthresh！
        CHECK(client->connection_info(link.client_id)->congestion_window == mss);
        client->drain(link.from_client);
        CHECK(link.from_client.segments.empty());

        // 送达 RTO 重传的 seg[0]，收到推进累计序号的 ACK 后退出 retries，按慢启动增长至 2*MSS
        server->input(fixture::flip(rto_seg0[0]));
        server->drain(link.from_server);
        fixture::transfer(link.from_server, *client);
        CHECK(client->connection_info(link.client_id)->congestion_window == 2 * mss);

        // 继续补发剩余未 SACK 的 seg[1..5]，同时验证 ssthresh 未被二次缩减（CUBIC 慢启动可增长至 >= 5*MSS > 二次缩减后的 2550B）
        client->drain(link.from_client);
        CHECK(link.from_client.segments.size() == 2 &&
              link.from_client.segments[0].sequence == originals[1].sequence &&
              link.from_client.segments[1].sequence == originals[2].sequence);
        for (auto& seg : std::exchange(link.from_client.segments, {})) {
            server->input(fixture::flip(std::move(seg)));
            server->drain(link.from_server);
            fixture::transfer(link.from_server, *client);
        }
        CHECK(client->connection_info(link.client_id)->congestion_window == 4 * mss);

        client->drain(link.from_client);
        CHECK(link.from_client.segments.size() == 3 &&
              link.from_client.segments[0].sequence == originals[3].sequence &&
              link.from_client.segments[1].sequence == originals[4].sequence &&
              link.from_client.segments[2].sequence == originals[5].sequence);
        for (auto& seg : std::exchange(link.from_client.segments, {})) {
            server->input(fixture::flip(std::move(seg)));
            server->drain(link.from_server);
            fixture::transfer(link.from_server, *client);
        }
        if (algo == tcp::CongestionAlgorithm::kCubic) {
            CHECK(client->connection_info(link.client_id)->congestion_window >= 5 * mss);
        }
        CHECK(client->connection_info(link.client_id)->send_buffered == 0);
        CHECK(server->consume(link.server_id, batch.size()));
    }

    // 2. 验证 TcpPayload::from_vector 零拷贝接管原 vector 缓冲区及小块 pending 发送单次合并
    CHECK(tcp::TcpPayload::from_vector({}).empty());
    std::vector<std::byte> raw_buf{std::byte{0x10}, std::byte{0x20}, std::byte{0x30}, std::byte{0x40}};
    const std::byte* original_data_ptr = raw_buf.data();
    auto moved_payload = tcp::TcpPayload::from_vector(std::move(raw_buf));
    CHECK(moved_payload.owns_bytes() && moved_payload.size() == 4 &&
          moved_payload.bytes().data() == original_data_ptr);
    const auto sliced_payload = moved_payload.slice(1, 2);
    CHECK(sliced_payload.size() == 2 && sliced_payload.bytes().data() == original_data_ptr + 1);

    auto server = tcp::TcpStack::create(fixture::tcp_config(), 100);
    auto client = tcp::TcpStack::create(fixture::tcp_config(fixture::kClientIp), 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    std::vector<std::byte> expected;
    for (uint8_t chunk_idx = 0; chunk_idx < 5; ++chunk_idx) {
        std::array<std::byte, 37> small_chunk{};
        for (size_t i = 0; i < small_chunk.size(); ++i) {
            small_chunk[i] = static_cast<std::byte>((chunk_idx * 41 + i) & 0xff);
        }
        expected.insert(expected.end(), small_chunk.begin(), small_chunk.end());
        CHECK(client->send(link.client_id, small_chunk) == small_chunk.size());
    }
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 &&
          link.from_client.segments[0].payload.size() == expected.size());
    CHECK(std::ranges::equal(link.from_client.segments[0].payload.bytes(), expected));
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    CHECK(link.from_server.events.size() == 1 &&
          link.from_server.events[0].type == tcp::TcpEventType::kData &&
          std::ranges::equal(link.from_server.events[0].data.bytes(), expected));
    return 0;
}

} // namespace

int main() {
    return test_checksum_and_split_headers() ||
           test_sack_pipe_multi_loss_and_rto_skip() ||
           test_sack_obeys_receive_window() ||
           test_rto_skips_sacked_segments() ||
           test_tlp_tail_loss_probe() ||
           test_pull_backpressure_and_small_packet_truesize() ||
           test_syn_cookie_and_time_wait_reuse() ||
           test_tso_partial_sack_and_single_mss_retransmit() ||
           test_cubic_congestion_control() ||
           test_cubic_high_bdp_west_and_tso_software_cksum() ||
           test_rto_dupack_sack_guard_and_pending_coalesce();
}
