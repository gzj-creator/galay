#include "check.h"
#include "tcp_fixture.h"

#include <algorithm>
#include <atomic>
#include <thread>
#include <vector>

namespace net = galay::net;
namespace tcp = galay::tcp;
namespace fixture = tcp::test;

namespace {

// B2 + P2: Concurrent TcpPayload retain/slice/release across worker threads for both <=256B pooled and >256B OwnedBytes.
int test_payload_atomic_refcount_and_small_pool() {
    std::array<std::byte, 128> small_src{};
    for (size_t i = 0; i < small_src.size(); ++i) {
        small_src[i] = static_cast<std::byte>((i * 7 + 3) & 0xff);
    }
    std::vector<std::byte> large_src(1024);
    for (size_t i = 0; i < large_src.size(); ++i) {
        large_src[i] = static_cast<std::byte>((i * 13 + 9) & 0xff);
    }

    auto shared_small = tcp::TcpPayload::copy(small_src);
    auto shared_large = tcp::TcpPayload::copy(large_src);
    std::vector<std::thread> workers;
    std::atomic<bool> failed{false};
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&]() {
            for (int iter = 0; iter < 2000; ++iter) {
                auto s1 = shared_small;
                auto s2 = s1.slice(16, 64);
                auto l1 = shared_large;
                auto l2 = l1.slice(100, 512);
                auto local_small = tcp::TcpPayload::copy(std::span<const std::byte>{small_src}.first(64 + (iter % 64)));
                if (s2.size() != 64 || s2.bytes()[0] != small_src[16] ||
                    l2.size() != 512 || l2.bytes()[0] != large_src[100] ||
                    local_small.bytes()[0] != small_src[0]) {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    CHECK(!failed.load(std::memory_order_relaxed));
    CHECK(std::ranges::equal(shared_small.bytes(), small_src));
    CHECK(std::ranges::equal(shared_large.bytes(), large_src));
    return 0;
}

// B3: Remote <SYN, MSS=1> CVE-2019-11479 DoS clamped to RFC 1122 minimum MSS = 536.
int test_syn_mss_floor_clamping() {
    auto srv_cfg = fixture::tcp_config();
    srv_cfg.mtu = 1500;
    srv_cfg.timestamps = false;
    auto server = tcp::TcpStack::create(srv_cfg, 100);
    CHECK(server && server->listen({.port = fixture::kServerPort}));

    fixture::Sink sink;
    tcp::TcpSegment attack_syn{
        .flow = {fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, fixture::kClientPort},
        .sequence = 1000,
        .window = 65535,
        .flags = {.syn = true},
        .maximum_segment_size = 1,
    };
    server->input(attack_syn);
    server->drain(sink);
    CHECK(sink.segments.size() == 1 && sink.segments[0].flags.syn && sink.segments[0].flags.ack);
    const uint32_t srv_isn = sink.segments[0].sequence;
    sink.segments.clear();

    tcp::TcpSegment ack{
        .flow = attack_syn.flow,
        .sequence = 1001,
        .acknowledgement = srv_isn + 1,
        .window = 65535,
        .flags = {.ack = true},
    };
    server->input(ack);
    server->drain(sink);
    CHECK(sink.events.size() == 1 && sink.events[0].type == tcp::TcpEventType::kConnected);
    const auto srv_id = sink.events[0].connection;
    sink.events.clear();

    std::vector<std::byte> payload(2048, std::byte{0xab});
    CHECK(server->send(srv_id, payload) == payload.size());
    server->drain(sink);
    // Clamped to 536B -> 4 segments (536 * 3 + 440), NEVER 2048 1-byte segments!
    CHECK(sink.segments.size() == 4);
    CHECK(sink.segments[0].payload.size() == 536);
    return 0;
}

// B4: Zero-window persist timeout on dead peer + close_at bound on orphaned shutdown_write connection.
int test_zero_window_persist_limits() {
    // 1) Dead peer advertising window=0 must time out after retransmission_limit persist probes.
    auto srv_cfg = fixture::tcp_config();
    srv_cfg.receive_capacity = 64;
    auto cli_cfg = fixture::tcp_config(fixture::kClientIp);
    cli_cfg.retransmission_limit = 3;
    auto server = tcp::TcpStack::create(srv_cfg, 100);
    auto client = tcp::TcpStack::create(cli_cfg, 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    std::array<std::byte, 128> data{};
    CHECK(client->send(link.client_id, data) == data.size());
    client->drain(link.from_client);
    fixture::transfer(link.from_client, *server);
    server->drain(link.from_server);
    fixture::transfer(link.from_server, *client);
    CHECK(client->connection_info(link.client_id)->send_window == 0);
    link.clear();

    uint64_t now = 100;
    for (int step = 0; step < 10 && client->connection_count() > 0; ++step) {
        now += 200;
        client->advance(now);
        client->drain(link.from_client);
        link.from_client.segments.clear(); // Peer vanished (drops all ZWP probes)
    }
    CHECK(client->connection_count() == 0);
    CHECK(!link.from_client.events.empty() &&
          link.from_client.events.back().type == tcp::TcpEventType::kError &&
          link.from_client.events.back().error == tcp::TcpErrorCode::kTimedOut);

    // 2) Orphaned shutdown_write connection where malicious peer keeps replying <ACK, win=0> is bounded by fin_wait_ms.
    auto server2 = tcp::TcpStack::create(srv_cfg, 100);
    auto cli_cfg2 = fixture::tcp_config(fixture::kClientIp);
    cli_cfg2.fin_wait_ms = 90;
    cli_cfg2.retransmission_limit = 8;
    auto client2 = tcp::TcpStack::create(cli_cfg2, 100);
    CHECK(server2 && client2);
    fixture::Connection link2{*client2, *server2};
    CHECK(link2.open());

    CHECK(client2->send(link2.client_id, data) == data.size());
    client2->drain(link2.from_client);
    fixture::transfer(link2.from_client, *server2);
    server2->drain(link2.from_server);
    fixture::transfer(link2.from_server, *client2);
    CHECK(client2->shutdown_write(link2.client_id));
    link2.clear();

    for (uint64_t t = 120; t <= 200; t += 20) {
        client2->advance(t);
        server2->advance(t);
        client2->drain(link2.from_client);
        fixture::transfer(link2.from_client, *server2);
        server2->drain(link2.from_server);
        fixture::transfer(link2.from_server, *client2);
    }
    CHECK(client2->connection_count() == 0);
    return 0;
}

// B5: SACK scoreboard retransmit storm prevention & cwnd enforcement.
int test_sack_no_retransmit_storm() {
    auto srv_cfg = fixture::tcp_config();
    auto cli_cfg = fixture::tcp_config(fixture::kClientIp);
    srv_cfg.timestamps = cli_cfg.timestamps = false;
    srv_cfg.delayed_ack_ms = 0;
    auto server = tcp::TcpStack::create(srv_cfg, 100);
    auto client = tcp::TcpStack::create(cli_cfg, 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    constexpr size_t mss = 536;
    std::vector<std::byte> batch(mss * 10, std::byte{0x33});
    CHECK(client->send(link.client_id, batch) == batch.size());
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 10);
    const auto originals = std::exchange(link.from_client.segments, {});

    // Deliver segs 1, 2, 3 -> triggers 1 fast retransmit of seg 0.
    for (size_t i = 1; i <= 3; ++i) {
        server->input(fixture::flip(originals[i]));
        server->drain(link.from_server);
        fixture::transfer(link.from_server, *client);
    }
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 &&
          link.from_client.segments[0].sequence == originals[0].sequence);
    const auto rexmit_seg0 = link.from_client.segments[0];
    link.from_client.segments.clear();

    // Deliver segs 4..9 (all sent BEFORE seg 0 was retransmitted): must emit 0 duplicate retransmissions of seg 0!
    for (size_t i = 4; i < 10; ++i) {
        server->input(fixture::flip(originals[i]));
        server->drain(link.from_server);
        fixture::transfer(link.from_server, *client);
        client->drain(link.from_client);
        CHECK(link.from_client.segments.empty());
    }

    // Suppose rexmit_seg0 was ALSO lost, and 3 NEW segments [10, 11, 12] are sent and SACKed:
    // now >= 3 segments sent at/after retransmitted_seq ARE SACKed, so seg 0 is legitimately re-detected lost!
    std::vector<std::byte> extra(mss * 3, std::byte{0x44});
    CHECK(client->send(link.client_id, extra) == extra.size());
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 3);
    const auto new_segs = std::exchange(link.from_client.segments, {});
    for (const auto& ns : new_segs) {
        server->input(fixture::flip(ns));
        server->drain(link.from_server);
        fixture::transfer(link.from_server, *client);
    }
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1 &&
          link.from_client.segments[0].sequence == rexmit_seg0.sequence);
    return 0;
}

// B6: Out-of-order full-MSS external buffer (>256B) is immediately detached on input().
int test_ooo_large_external_buffer_detach() {
    auto srv_cfg = fixture::tcp_config();
    srv_cfg.mtu = 1500;
    auto cli_cfg = fixture::tcp_config(fixture::kClientIp);
    cli_cfg.mtu = 1500;
    auto server = tcp::TcpStack::create(srv_cfg, 100);
    auto client = tcp::TcpStack::create(cli_cfg, 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    std::atomic<int> live_mbufs{0};
    struct FakeMbuf {
        std::array<std::byte, 1200> data{};
        int refs = 1;
        std::atomic<int>* live = nullptr;
    };

    auto* ext = new FakeMbuf{.refs = 1, .live = &live_mbufs};
    live_mbufs.fetch_add(1, std::memory_order_relaxed);
    auto payload = tcp::TcpPayload::adopt(
        ext->data, ext,
        [](void* p) noexcept { ++static_cast<FakeMbuf*>(p)->refs; },
        [](void* p) noexcept {
            auto* m = static_cast<FakeMbuf*>(p);
            if (--m->refs == 0) {
                m->live->fetch_sub(1, std::memory_order_relaxed);
                delete m;
            }
        },
        2176);

    tcp::TcpSegment ooo{
        .flow = link.server_flow,
        .sequence = link.client_next + 1448,
        .acknowledgement = link.server_next,
        .window = 32768,
        .flags = {.ack = true},
        .timestamp = {{100, 100}},
        .payload = std::move(payload),
    };
    server->input(std::move(ooo));
    // External mbuf MUST already be released in the same poll tick despite size 1200 > 256!
    CHECK(live_mbufs.load(std::memory_order_relaxed) == 0);
    return 0;
}

// B7 + B8: Partial retransmit flight split preserves suffix/FIN + ZWP reopen on cumulative ACK recovers flight.
int test_partial_retransmit_split_and_zwp_cumulative_reopen() {
    // Part A: Partial prefix retransmission split preserves unsent suffix + FIN.
    auto srv_cfg = fixture::tcp_config();
    auto cli_cfg = fixture::tcp_config(fixture::kClientIp);
    srv_cfg.timestamps = cli_cfg.timestamps = false;
    srv_cfg.window_scale = cli_cfg.window_scale = false;
    srv_cfg.receive_capacity = cli_cfg.receive_capacity = 4096;
    auto server = tcp::TcpStack::create(srv_cfg, 100);
    auto client = tcp::TcpStack::create(cli_cfg, 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    std::array<std::byte, 500> data{};
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>(i & 0xff);
    }
    CHECK(client->send(link.client_id, data) == data.size());
    CHECK(client->shutdown_write(link.client_id));
    client->drain(link.from_client);
    // Drop initial data + FIN segments; inject peer window shrink to 200 bytes.
    link.from_client.segments.clear();
    client->input({
        .flow = {fixture::kClientIp, fixture::kServerIp, fixture::kClientPort, fixture::kServerPort},
        .sequence = link.server_next,
        .acknowledgement = link.client_next,
        .window = 200,
        .flags = {.ack = true},
    });
    client->advance(125); // Trigger RTO with send_window == 200 < 500
    client->drain(link.from_client);
    CHECK(link.from_client.segments.size() == 1);
    CHECK(link.from_client.segments[0].payload.size() == 200 && !link.from_client.segments[0].flags.fin);
    link.from_client.segments.clear();

    // Peer cumulatively ACKs the 200-byte prefix and reopens window to 4096:
    // remaining 300 bytes + FIN must be emitted IMMEDIATELY without waiting for another RTO!
    client->input({
        .flow = {fixture::kClientIp, fixture::kServerIp, fixture::kClientPort, fixture::kServerPort},
        .sequence = link.server_next,
        .acknowledgement = link.client_next + 200,
        .window = 4096,
        .flags = {.ack = true},
    });
    client->drain(link.from_client);
    size_t suffix_bytes = 0;
    bool saw_fin = false;
    for (const auto& seg : link.from_client.segments) {
        suffix_bytes += seg.payload.size();
        saw_fin |= seg.flags.fin;
    }
    CHECK(suffix_bytes == 300 && saw_fin);

    // Part B: ZWP reopen via cumulative ACK marks unacknowledged flight segments for immediate recovery.
    auto server2 = tcp::TcpStack::create(srv_cfg, 100);
    auto client2 = tcp::TcpStack::create(cli_cfg, 100);
    CHECK(server2 && client2);
    fixture::Connection link2{*client2, *server2};
    CHECK(link2.open());

    std::array<std::byte, 800> payload2{};
    CHECK(client2->send(link2.client_id, payload2) == payload2.size());
    client2->drain(link2.from_client);
    CHECK(link2.from_client.segments.size() == 2); // 536 + 264
    link2.from_client.segments.clear(); // Dropped when peer hit zero window

    client2->input({
        .flow = {fixture::kClientIp, fixture::kServerIp, fixture::kClientPort, fixture::kServerPort},
        .sequence = link2.server_next,
        .acknowledgement = link2.client_next,
        .window = 0,
        .flags = {.ack = true},
    });
    client2->advance(125); // Persist probe (1 byte)
    client2->drain(link2.from_client);
    CHECK(link2.from_client.segments.size() == 1 && link2.from_client.segments[0].payload.size() == 1);
    link2.from_client.segments.clear();

    // Peer cumulatively ACKs the 1-byte probe AND reopens window to 4096 in the same segment!
    client2->input({
        .flow = {fixture::kClientIp, fixture::kServerIp, fixture::kClientPort, fixture::kServerPort},
        .sequence = link2.server_next,
        .acknowledgement = link2.client_next + 1,
        .window = 4096,
        .flags = {.ack = true},
    });
    client2->drain(link2.from_client);
    size_t recovered = 0;
    for (const auto& seg : link2.from_client.segments) {
        recovered += seg.payload.size();
    }
    CHECK(recovered == 799);
    return 0;
}

// B9 + B13 + B14 + B16 + B17a: StatelessTxRing cap, SACK before data, SWS, active TIME_WAIT reuse, simultaneous open.
int test_ring_bound_sack_piggyback_sws_tw_reuse_sim_open() {
    // 1) B9: StatelessTxRing strictly bounded to 2048 under flood without draining.
    auto flood_stack = tcp::TcpStack::create(fixture::tcp_config(), 100);
    CHECK(flood_stack);
    for (uint16_t p = 10000; p < 15000; ++p) {
        flood_stack->input({
            .flow = {fixture::kServerIp, fixture::kClientIp, 9999, p},
            .sequence = p,
            .window = 4096,
            .flags = {.syn = true},
        });
    }
    fixture::Sink flood_sink;
    const size_t emitted_rsts = flood_stack->drain_segments(10000, flood_sink);
    CHECK(emitted_rsts == 2048);

    // 2) B13: Outbound data does not swallow pending SACK ACK when out_of_order is non-empty.
    auto srv_cfg = fixture::tcp_config();
    auto cli_cfg = fixture::tcp_config(fixture::kClientIp);
    srv_cfg.timestamps = cli_cfg.timestamps = false;
    auto server = tcp::TcpStack::create(srv_cfg, 100);
    auto client = tcp::TcpStack::create(cli_cfg, 100);
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());

    const std::array<std::byte, 64> ooo_bytes{std::byte{1}};
    server->input({
        .flow = link.server_flow,
        .sequence = link.client_next + 100,
        .acknowledgement = link.server_next,
        .window = 32768,
        .flags = {.ack = true},
        .payload = tcp::TcpPayload::borrow(ooo_bytes),
    });
    const std::array<std::byte, 536> reply_bytes{std::byte{2}};
    const auto reply = tcp::TcpPayload::copy(reply_bytes);
    CHECK(server->send(link.server_id, reply) == reply_bytes.size());
    server->drain(link.from_server);
    CHECK(link.from_server.segments.size() == 2);
    CHECK(link.from_server.segments[0].payload.empty() && link.from_server.segments[0].sack_count == 1);
    CHECK(link.from_server.segments[1].payload.size() == reply_bytes.size());
    const auto& data_segment = link.from_server.segments[1];
    CHECK(data_segment.sack_count == 0);
    CHECK(20 + tcp::segment_header_length(data_segment) + data_segment.payload.size() == srv_cfg.mtu);
    CHECK(data_segment.payload.owner() == reply.owner());

    // 3) B14: Receiver Silly Window Syndrome avoidance on 1-byte consume after zero window.
    auto sws_cfg = fixture::tcp_config();
    sws_cfg.timestamps = false;
    sws_cfg.window_scale = false;
    sws_cfg.receive_capacity = 2000;
    auto sws_srv = tcp::TcpStack::create(sws_cfg, 100);
    auto sws_cli_cfg = fixture::tcp_config(fixture::kClientIp);
    sws_cli_cfg.timestamps = false;
    sws_cli_cfg.window_scale = false;
    sws_cli_cfg.receive_capacity = 4096;
    auto sws_cli = tcp::TcpStack::create(sws_cli_cfg, 100);
    CHECK(sws_srv && sws_cli);
    fixture::Connection sws_link{*sws_cli, *sws_srv};
    CHECK(sws_link.open());

    std::vector<std::byte> fill_win(2000, std::byte{0x77});
    CHECK(sws_cli->send(sws_link.client_id, fill_win) == fill_win.size());
    sws_cli->drain(sws_link.from_client);
    fixture::transfer(sws_link.from_client, *sws_srv);
    sws_srv->drain(sws_link.from_server);
    CHECK(!sws_link.from_server.segments.empty() && sws_link.from_server.segments.back().window == 0);
    sws_link.clear();

    // Consuming 1 byte (< min(536, 1000) = 536) MUST NOT emit a silly 1-byte window update!
    CHECK(sws_srv->consume(sws_link.server_id, 1));
    sws_srv->drain(sws_link.from_server);
    CHECK(sws_link.from_server.segments.empty());
    // Even if peer sends a ZWP probe, build_segment must still clamp advertised window to 0!
    sws_srv->input({
        .flow = sws_link.server_flow,
        .sequence = sws_link.client_next + 2000 - 1,
        .acknowledgement = sws_link.server_next,
        .window = 4096,
        .flags = {.ack = true},
    });
    sws_srv->drain(sws_link.from_server);
    CHECK(sws_link.from_server.segments.size() == 1 && sws_link.from_server.segments[0].window == 0);
    sws_link.clear();

    // Consuming another 535 bytes (total 536 >= 536) opens window and schedules window update!
    CHECK(sws_srv->consume(sws_link.server_id, 535));
    sws_srv->drain(sws_link.from_server);
    CHECK(sws_link.from_server.segments.size() == 1 && sws_link.from_server.segments[0].window == 536);

    // 4) B16: Active TIME_WAIT port reuse after >= 1000ms.
    auto tw_srv_cfg = fixture::tcp_config();
    tw_srv_cfg.time_wait_ms = 60000;
    auto tw_cli_cfg = fixture::tcp_config(fixture::kClientIp);
    tw_cli_cfg.time_wait_ms = 60000;
    auto tw_srv = tcp::TcpStack::create(tw_srv_cfg, 100);
    auto tw_cli = tcp::TcpStack::create(tw_cli_cfg, 100);
    CHECK(tw_srv && tw_cli);
    fixture::Connection tw_link{*tw_cli, *tw_srv};
    CHECK(tw_link.open());
    CHECK(tw_cli->shutdown_write(tw_link.client_id));
    tw_cli->drain(tw_link.from_client);
    fixture::transfer(tw_link.from_client, *tw_srv);
    tw_srv->drain(tw_link.from_server);
    fixture::transfer(tw_link.from_server, *tw_cli);
    CHECK(tw_srv->shutdown_write(tw_link.server_id));
    tw_srv->drain(tw_link.from_server);
    fixture::transfer(tw_link.from_server, *tw_cli);
    tw_cli->drain(tw_link.from_client);
    fixture::transfer(tw_link.from_client, *tw_srv);
    CHECK(tw_cli->connection_info(tw_link.client_id)->state == tcp::TcpState::kTimeWait);

    tw_cli->advance(600); // Only 500ms in TIME_WAIT -> not yet reusable!
    CHECK(!tw_cli->port_reusable_time_wait(fixture::kServerIp, fixture::kServerPort, fixture::kClientPort));
    CHECK(!tw_cli->connect(fixture::kServerIp, fixture::kServerPort, fixture::kClientPort));

    tw_cli->advance(1100); // 1000ms in TIME_WAIT -> reusable!
    tw_srv->advance(1100);
    CHECK(tw_cli->port_reusable_time_wait(fixture::kServerIp, fixture::kServerPort, fixture::kClientPort));
    const auto reused = tw_cli->connect(fixture::kServerIp, fixture::kServerPort, fixture::kClientPort);
    CHECK(reused.has_value());

    // 5) B17a: Simultaneous open preserves unscaled <SYN+ACK> window (RFC 7323 §2.2).
    auto peer_a_cfg = fixture::tcp_config(fixture::kClientIp);
    auto peer_b_cfg = fixture::tcp_config(fixture::kServerIp);
    peer_a_cfg.receive_capacity = 262144; // receive_scale = 2
    peer_b_cfg.receive_capacity = 262144; // receive_scale = 2
    auto peer_a = tcp::TcpStack::create(peer_a_cfg, 100);
    auto peer_b = tcp::TcpStack::create(peer_b_cfg, 100);
    CHECK(peer_a && peer_b);
    const auto id_a = peer_a->connect(fixture::kServerIp, 9001, 9000);
    const auto id_b = peer_b->connect(fixture::kClientIp, 9000, 9001);
    CHECK(id_a && id_b);
    fixture::Sink sa, sb;
    peer_a->drain(sa);
    peer_b->drain(sb);
    CHECK(sa.segments.size() == 1 && sb.segments.size() == 1);
    // Cross SYNs in flight -> both enter SYN_RECEIVED and emit <SYN+ACK, unscaled window=65535>.
    fixture::transfer(sa, *peer_b);
    fixture::transfer(sb, *peer_a);
    peer_a->drain(sa);
    peer_b->drain(sb);
    CHECK(sa.segments.size() == 1 && sa.segments[0].flags.syn && sa.segments[0].flags.ack);
    const uint16_t synack_win = sa.segments[0].window;
    fixture::transfer(sa, *peer_b);
    fixture::transfer(sb, *peer_a);
    const auto info_b = peer_b->connection_info(*id_b);
    CHECK(info_b && info_b->state == tcp::TcpState::kEstablished);
    // Must equal unscaled synack_win (65535), NOT (65535 << 2) = 262140!
    CHECK(info_b->send_window == synack_win);
    return 0;
}

// P1-77: Premature ACK == ISN arriving before pending_syn / pending_syn_ack is emitted must be rejected!
int test_p1_unemitted_syn_rejects_premature_isn_ack() {
    // 1) Active kSynSent: connect() sets pending_syn = true, send_next = ISN before drain().
    auto cli_cfg = fixture::tcp_config(fixture::kClientIp);
    cli_cfg.timestamps = false;
    auto probe_cli = tcp::TcpStack::create(cli_cfg, 100);
    auto real_cli = tcp::TcpStack::create(cli_cfg, 100);
    CHECK(probe_cli && real_cli);

    const auto probe_id = probe_cli->connect(fixture::kServerIp, fixture::kServerPort, fixture::kClientPort);
    CHECK(probe_id.has_value());
    fixture::Sink probe_sink;
    probe_cli->drain(probe_sink);
    CHECK(probe_sink.segments.size() == 1 && probe_sink.segments[0].flags.syn);
    const uint32_t cli_isn = probe_sink.segments[0].sequence;

    const auto real_id = real_cli->connect(fixture::kServerIp, fixture::kServerPort, fixture::kClientPort);
    CHECK(real_id.has_value());
    // Inject spoofed <SYN+ACK, ack = cli_isn> BEFORE real_cli->drain() emits its SYN!
    real_cli->input(tcp::TcpSegment{
        .flow = {fixture::kClientIp, fixture::kServerIp, fixture::kClientPort, fixture::kServerPort},
        .sequence = 7000,
        .acknowledgement = cli_isn,
        .window = 32768,
        .flags = {.syn = true, .ack = true},
    });
    const auto info_after_spoof = real_cli->connection_info(*real_id);
    CHECK(info_after_spoof && info_after_spoof->state == tcp::TcpState::kSynSent);

    fixture::Sink cli_sink;
    real_cli->drain(cli_sink);
    // Must emit stateless RST for the bogus ACK + the real initial SYN, and zero kConnected events!
    bool saw_rst = false;
    bool saw_syn = false;
    for (const auto& seg : cli_sink.segments) {
        if (seg.flags.rst) saw_rst = true;
        if (seg.flags.syn && !seg.flags.ack && seg.sequence == cli_isn) saw_syn = true;
    }
    CHECK(saw_rst && saw_syn && cli_sink.events.empty());
    cli_sink = {};

    // Now complete valid handshake with ack = cli_isn + 1 and ensure send + shutdown_write has no underflow!
    real_cli->input(tcp::TcpSegment{
        .flow = {fixture::kClientIp, fixture::kServerIp, fixture::kClientPort, fixture::kServerPort},
        .sequence = 7000,
        .acknowledgement = cli_isn + 1,
        .window = 32768,
        .flags = {.syn = true, .ack = true},
    });
    real_cli->drain(cli_sink);
    CHECK(cli_sink.events.size() == 1 && cli_sink.events[0].type == tcp::TcpEventType::kConnected);
    cli_sink = {};

    const std::array<std::byte, 16> msg{std::byte{0x5a}};
    CHECK(real_cli->send(*real_id, msg) == msg.size());
    CHECK(real_cli->shutdown_write(*real_id));
    real_cli->drain(cli_sink);
    size_t sent_payload = 0;
    bool sent_fin = false;
    for (const auto& seg : cli_sink.segments) {
        sent_payload += seg.payload.size();
        sent_fin |= seg.flags.fin;
    }
    CHECK(sent_payload == msg.size() && sent_fin);

    // 2) Passive kSynReceived: input(SYN) sets pending_syn_ack = true, send_next = srv_isn before drain().
    auto srv_cfg = fixture::tcp_config();
    srv_cfg.timestamps = false;
    auto probe_srv = tcp::TcpStack::create(srv_cfg, 100);
    auto real_srv = tcp::TcpStack::create(srv_cfg, 100);
    CHECK(probe_srv && real_srv);
    CHECK(probe_srv->listen({.port = fixture::kServerPort}) &&
          real_srv->listen({.port = fixture::kServerPort}));

    const tcp::TcpSegment client_syn{
        .flow = {fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, fixture::kClientPort},
        .sequence = 2000,
        .window = 32768,
        .flags = {.syn = true},
    };
    probe_srv->input(client_syn);
    probe_sink = {};
    probe_srv->drain(probe_sink);
    CHECK(probe_sink.segments.size() == 1 && probe_sink.segments[0].flags.syn && probe_sink.segments[0].flags.ack);
    const uint32_t srv_isn = probe_sink.segments[0].sequence;

    // Deliver SYN + premature <ACK, ack = srv_isn> in the SAME RX burst before real_srv->drain()!
    real_srv->input(client_syn);
    real_srv->input(tcp::TcpSegment{
        .flow = client_syn.flow,
        .sequence = 2001,
        .acknowledgement = srv_isn,
        .window = 32768,
        .flags = {.ack = true},
    });
    fixture::Sink srv_sink;
    real_srv->drain(srv_sink);
    // Must NOT emit kConnected yet; must emit stateless RST + real SYN+ACK!
    CHECK(srv_sink.events.empty());
    bool saw_srv_rst = false;
    bool saw_synack = false;
    for (const auto& seg : srv_sink.segments) {
        if (seg.flags.rst) saw_srv_rst = true;
        if (seg.flags.syn && seg.flags.ack && seg.sequence == srv_isn) saw_synack = true;
    }
    CHECK(saw_srv_rst && saw_synack);
    srv_sink = {};

    // Valid <ACK, ack = srv_isn + 1> now transitions to kEstablished cleanly.
    real_srv->input(tcp::TcpSegment{
        .flow = client_syn.flow,
        .sequence = 2001,
        .acknowledgement = srv_isn + 1,
        .window = 32768,
        .flags = {.ack = true},
    });
    real_srv->drain(srv_sink);
    CHECK(srv_sink.events.size() == 1 && srv_sink.events[0].type == tcp::TcpEventType::kConnected);
    return 0;
}

int test_p2_time_wait_passive_reopen_and_rx_burst_fin_timer() {
    auto cfg = fixture::tcp_config();
    cfg.timestamps = false;
    cfg.time_wait_ms = 500;
    auto srv = tcp::TcpStack::create(cfg, 100);
    CHECK(srv && srv->listen({.port = fixture::kServerPort}));

    const tcp::TcpFlow flow{fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, fixture::kClientPort};
    fixture::Sink sink;

    // 1) Establish connection 1 and drive server into TIME_WAIT via begin_rx_burst/finish_rx_burst!
    srv->input(tcp::TcpSegment{.flow = flow, .sequence = 1000, .window = 32768, .flags = {.syn = true}});
    srv->drain(sink);
    CHECK(sink.segments.size() == 1 && sink.segments[0].flags.syn && sink.segments[0].flags.ack);
    const uint32_t isn1 = sink.segments[0].sequence;
    sink = {};

    srv->input(tcp::TcpSegment{
        .flow = flow, .sequence = 1001, .acknowledgement = isn1 + 1, .window = 32768, .flags = {.ack = true}});
    srv->drain(sink);
    CHECK(sink.events.size() == 1 && sink.events[0].type == tcp::TcpEventType::kConnected);
    const auto cid1 = sink.events[0].connection;
    sink = {};

    // Server initiates close (FIN_WAIT_1 -> FIN_WAIT_2)
    CHECK(srv->shutdown_write(cid1));
    srv->drain(sink);
    CHECK(sink.segments.size() == 1 && sink.segments[0].flags.fin);
    const uint32_t old_send_next = sink.segments[0].sequence + 1;
    sink = {};

    srv->input(tcp::TcpSegment{
        .flow = flow, .sequence = 1001, .acknowledgement = old_send_next, .window = 32768, .flags = {.ack = true}});
    srv->drain(sink);
    sink = {};

    // P2-52: Peer sends pure FIN inside an RX burst -> finish_rx_burst MUST refresh TIME_WAIT timer!
    srv->begin_rx_burst();
    srv->input(tcp::TcpSegment{
        .flow = flow, .sequence = 1001, .acknowledgement = old_send_next, .window = 32768, .flags = {.fin = true, .ack = true}});
    srv->finish_rx_burst();
    srv->drain(sink);
    auto info_tw = srv->connection_info(cid1);
    CHECK(info_tw && info_tw->state == tcp::TcpState::kTimeWait);
    sink = {};

    // P2-51a: SYN+FIN in TIME_WAIT must be rejected (connection remains in TIME_WAIT)
    srv->input(tcp::TcpSegment{
        .flow = flow, .sequence = 5000, .window = 32768, .flags = {.fin = true, .syn = true}});
    srv->drain(sink);
    CHECK(srv->connection_info(cid1) && srv->connection_info(cid1)->state == tcp::TcpState::kTimeWait);
    sink = {};

    // P2-51b: Valid pure SYN in TIME_WAIT at identical m_now=100 must advance new ISN past old_send_next + 65536!
    srv->input(tcp::TcpSegment{
        .flow = flow, .sequence = 5000, .window = 32768, .flags = {.syn = true}});
    srv->drain(sink);
    CHECK(sink.segments.size() == 1 && sink.segments[0].flags.syn && sink.segments[0].flags.ack);
    const uint32_t isn2 = sink.segments[0].sequence;
    CHECK(static_cast<int32_t>(isn2 - old_send_next) > 65536);

    // P2-52 verification on a second connection: verify TIME_WAIT reaps after advance(100 + time_wait_ms)!
    auto srv2 = tcp::TcpStack::create(cfg, 100);
    CHECK(srv2 && srv2->listen({.port = fixture::kServerPort}));
    sink = {};
    srv2->input(tcp::TcpSegment{.flow = flow, .sequence = 1000, .window = 32768, .flags = {.syn = true}});
    srv2->drain(sink);
    const uint32_t s2_isn = sink.segments[0].sequence;
    sink = {};
    srv2->input(tcp::TcpSegment{
        .flow = flow, .sequence = 1001, .acknowledgement = s2_isn + 1, .window = 32768, .flags = {.ack = true}});
    srv2->drain(sink);
    const auto s2_cid = sink.events[0].connection;
    sink = {};
    CHECK(srv2->shutdown_write(s2_cid));
    srv2->drain(sink);
    sink = {};
    srv2->begin_rx_burst();
    srv2->input(tcp::TcpSegment{
        .flow = flow, .sequence = 1001, .acknowledgement = s2_isn + 2, .window = 32768, .flags = {.fin = true, .ack = true}});
    srv2->finish_rx_burst();
    srv2->drain(sink);
    CHECK(srv2->connection_count() == 1);
    srv2->advance(100 + cfg.time_wait_ms + 1);
    srv2->drain(sink);
    CHECK(srv2->connection_count() == 0);
    return 0;
}

int test_scattered_payload_slice_and_send() {
    std::array<std::byte, 7> data{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
                                  std::byte{5}, std::byte{6}, std::byte{7}};
    const auto expected = data;
    const std::array<std::span<const std::byte>, 2> parts{
        std::span{data}.first(3), std::span{data}.subspan(3)};
    const auto single = tcp::TcpPayload::borrow_spans(std::span{parts}.first(1));
    const auto saved = single;
    CHECK(saved.owns_bytes());
    const auto payload = tcp::TcpPayload::borrow_spans(parts);
    CHECK(payload.size() == data.size());
    CHECK(std::ranges::equal(payload.slice(0).bytes(), data));
    CHECK(std::ranges::equal(payload.slice(2, 3).bytes(), std::span{data}.subspan(2, 3)));
    CHECK(payload.slice(data.size()).empty());
    auto server = tcp::TcpStack::create(fixture::tcp_config());
    auto client = tcp::TcpStack::create(fixture::tcp_config(fixture::kClientIp));
    CHECK(server && client);
    fixture::Connection link{*client, *server};
    CHECK(link.open());
    CHECK(client->send(link.client_id, payload) == expected.size());
    data.fill(std::byte{});
    CHECK(std::ranges::equal(saved.bytes(), std::span{expected}.first(3)));
    CHECK(client->drain_segments(1, link.from_client) == 1);
    CHECK(std::ranges::equal(link.from_client.segments.front().payload.bytes(), expected));
    return 0;
}

int test_perf_tso_scatter_gather_and_backpressure_commit() {
    auto cli_cfg = fixture::tcp_config(fixture::kClientIp);
    auto srv_cfg = fixture::tcp_config();
    cli_cfg.mtu = 1500;
    srv_cfg.mtu = 1500;
    cli_cfg.max_tso_size = 16384;
    auto cli = tcp::TcpStack::create(cli_cfg, 100);
    auto srv = tcp::TcpStack::create(srv_cfg, 100);
    CHECK(cli && srv);

    fixture::Connection conn{*cli, *srv};
    CHECK(conn.open());

    // Queue 5 variable-sized chunks (including odd lengths to exercise ChecksumAccumulator odd alignment!)
    // totaling 5000 bytes (> 1448 MSS -> TSO super-segment).
    const std::array<size_t, 5> chunk_sizes{701, 1203, 997, 1501, 598};
    std::vector<std::byte> expected;
    expected.reserve(5000);
    for (size_t idx = 0; idx < chunk_sizes.size(); ++idx) {
        std::vector<std::byte> chunk(chunk_sizes[idx], static_cast<std::byte>(0x21 + idx));
        expected.insert(expected.end(), chunk.begin(), chunk.end());
        auto sent = cli->send(conn.client_id, chunk);
        CHECK(sent && *sent == chunk.size());
    }

    // 1) Non-copying sink checks that outbound TSO segment uses scattered view without heap coalescing,
    // and first returns false to exercise backpressure retry!
    struct ZeroCopyInspectSink {
        bool reject_first = true;
        bool saw_scattered = false;
        size_t scattered_span_count = 0;
        std::vector<std::byte> wire_encoded;

        bool on_segment(const tcp::TcpSegment& seg) {
            if (reject_first) {
                reject_first = false;
                return false;
            }
            saw_scattered = seg.payload.is_scattered();
            scattered_span_count = seg.payload.scatter_spans().size();
            const size_t hdr_len = tcp::segment_header_length(seg);
            wire_encoded.resize(hdr_len + seg.payload.size());
            auto enc = tcp::encode_segment(wire_encoded, seg, false);
            return enc.has_value();
        }
        void on_event(tcp::TcpEvent) {}
    } zc_sink;

    // Backpressure attempt: returns 0 emitted and preserves pending intact
    CHECK(cli->drain_segments(4, zc_sink) == 0);
    // Second drain succeeds with 5-span scattered TSO view and valid software checksum!
    CHECK(cli->drain_segments(4, zc_sink) == 1);
    CHECK(zc_sink.saw_scattered && zc_sink.scattered_span_count == 5);

    auto parsed_wire = tcp::parse_tcp(zc_sink.wire_encoded, fixture::kClientIp, fixture::kServerIp, true);
    CHECK(parsed_wire.has_value());
    CHECK(parsed_wire->payload().size() == expected.size());
    CHECK(std::memcmp(parsed_wire->payload().data(), expected.data(), expected.size()) == 0);

    // 2) Deliver the 5000-byte segment to peer stack via fixture Sink (exercising copy-materialization of borrow_spans)
    // and verify cumulative ACK clears sliced flight cleanly!
    auto srv_check = tcp::TcpStack::create(srv_cfg, 100);
    auto cli_check = tcp::TcpStack::create(cli_cfg, 100);
    CHECK(srv_check && cli_check);
    fixture::Connection conn2{*cli_check, *srv_check};
    CHECK(conn2.open());
    for (size_t idx = 0; idx < chunk_sizes.size(); ++idx) {
        std::vector<std::byte> chunk(chunk_sizes[idx], static_cast<std::byte>(0x21 + idx));
        CHECK(cli_check->send(conn2.client_id, chunk).value_or(0) == chunk.size());
    }
    // Fixture Sink copies TcpSegment -> exercises TcpPayload copy-materialization of borrow_spans!
    cli_check->drain(conn2.from_client);
    CHECK(conn2.from_client.segments.size() == 1);
    CHECK(!conn2.from_client.segments[0].payload.is_scattered());
    CHECK(conn2.from_client.segments[0].payload.size() == expected.size());
    fixture::transfer(conn2.from_client, *srv_check);
    srv_check->drain(conn2.from_server);

    std::vector<std::byte> delivered;
    for (const auto& ev : conn2.from_server.events) {
        if (ev.type == tcp::TcpEventType::kData) {
            const auto b = ev.data.bytes();
            delivered.insert(delivered.end(), b.begin(), b.end());
        }
    }
    CHECK(delivered == expected);
    srv_check->advance(105); // trigger 4ms delayed ACK timer for single TSO super-segment
    srv_check->drain(conn2.from_server);
    fixture::transfer(conn2.from_server, *cli_check);
    cli_check->drain(conn2.from_client);
    CHECK(cli_check->connection_info(conn2.client_id)->send_buffered == 0);
    return 0;
}

} // namespace

int main() {
    return test_payload_atomic_refcount_and_small_pool() ||
           test_syn_mss_floor_clamping() ||
           test_zero_window_persist_limits() ||
           test_sack_no_retransmit_storm() ||
           test_ooo_large_external_buffer_detach() ||
           test_partial_retransmit_split_and_zwp_cumulative_reopen() ||
           test_ring_bound_sack_piggyback_sws_tw_reuse_sim_open() ||
           test_p1_unemitted_syn_rejects_premature_isn_ack() ||
           test_p2_time_wait_passive_reopen_and_rx_burst_fin_timer() ||
           test_scattered_payload_slice_and_send() ||
           test_perf_tso_scatter_gather_and_backpressure_commit();
}
