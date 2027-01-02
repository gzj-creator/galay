#include "check.h"
#include "tcp_fixture.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <new>
#include <thread>
#include <vector>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define GALAY_TEST_HAS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define GALAY_TEST_HAS_SANITIZER 1
#endif
#endif

#ifndef GALAY_TEST_HAS_SANITIZER
namespace {

thread_local int g_t27_fail_after_allocs = -1;

struct ScopedAllocFailure {
    explicit ScopedAllocFailure(int fail_after = 0) noexcept { g_t27_fail_after_allocs = fail_after; }
    ~ScopedAllocFailure() { g_t27_fail_after_allocs = -1; }
};

bool should_inject_t27_alloc_failure() noexcept {
    if (g_t27_fail_after_allocs < 0) {
        return false;
    }
    if (g_t27_fail_after_allocs == 0) {
        g_t27_fail_after_allocs = -1;
        return true;
    }
    --g_t27_fail_after_allocs;
    return false;
}

} // namespace

void* operator new(std::size_t size) {
    if (should_inject_t27_alloc_failure()) {
        throw std::bad_alloc{};
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    throw std::bad_alloc{};
}

void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }

void* operator new(std::size_t size, std::align_val_t alignment) {
    if (should_inject_t27_alloc_failure()) {
        throw std::bad_alloc{};
    }
    const std::size_t align = std::max<std::size_t>(static_cast<std::size_t>(alignment), sizeof(void*));
    const std::size_t rounded = ((size == 0 ? 1 : size) + align - 1) & ~(align - 1);
    void* ptr = nullptr;
    if (::posix_memalign(&ptr, align, rounded) == 0 && ptr != nullptr) {
        return ptr;
    }
    throw std::bad_alloc{};
}

void* operator new[](std::size_t size, std::align_val_t alignment) { return ::operator new(size, alignment); }
void operator delete(void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
#endif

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

// DPDK-R1-02 & DPDK-R1-09: Reject 127.0.0.0/8 in TcpStack::create/connect/input, and clamp TSO payload to 65535 - 80.
int test_loopback_rejection_and_tso_clamp() {
    constexpr net::Ipv4Address kLoopback{127, 0, 0, 1};
    auto lo_cfg = fixture::tcp_config(kLoopback);
    const auto bad_stack = tcp::TcpStack::create(lo_cfg, 100);
    CHECK(!bad_stack && bad_stack.error() == tcp::TcpErrorCode::kInvalidConfig);

    auto srv_cfg = fixture::tcp_config();
    auto srv = tcp::TcpStack::create(srv_cfg, 100);
    CHECK(srv && srv->listen({.port = fixture::kServerPort}));
    const auto bad_conn = srv->connect(kLoopback, fixture::kServerPort, fixture::kClientPort);
    CHECK(!bad_conn && bad_conn.error() == tcp::TcpErrorCode::kInvalidAddress);

    fixture::Sink sink;
    // Loopback inbound SYN to listening port and stray ACK to closed port must both be ignored without SYN+ACK or RST!
    srv->input(tcp::TcpSegment{
        .flow = {fixture::kServerIp, kLoopback, fixture::kServerPort, fixture::kClientPort},
        .sequence = 100,
        .window = 32768,
        .flags = {.syn = true},
    });
    srv->input(tcp::TcpSegment{
        .flow = {fixture::kServerIp, kLoopback, static_cast<uint16_t>(fixture::kServerPort + 1), fixture::kClientPort},
        .sequence = 101,
        .acknowledgement = 500,
        .window = 32768,
        .flags = {.ack = true},
    });
    srv->drain(sink);
    CHECK(srv->connection_count() == 0 && sink.segments.empty() && sink.events.empty());

    // TSO payload size clamp: max_tso_size = 65535 with timestamps enabled must never exceed 65535 - 80 = 65455!
    auto tso_cli_cfg = fixture::tcp_config(fixture::kClientIp);
    auto tso_srv_cfg = fixture::tcp_config();
    tso_cli_cfg.mtu = tso_srv_cfg.mtu = 1500;
    tso_cli_cfg.timestamps = tso_srv_cfg.timestamps = true;
    tso_cli_cfg.receive_capacity = tso_srv_cfg.receive_capacity = 262144;
    tso_cli_cfg.send_capacity = tso_srv_cfg.send_capacity = 262144;
    tso_cli_cfg.max_tso_size = 65535;
    auto tso_cli = tcp::TcpStack::create(tso_cli_cfg, 100);
    auto tso_srv = tcp::TcpStack::create(tso_srv_cfg, 100);
    CHECK(tso_cli && tso_srv);
    fixture::Connection tso_conn{*tso_cli, *tso_srv};
    CHECK(tso_conn.open());

    // Grow congestion window past 65535 so new_send_credit > 65535 (slow-start grows by at most 1 MSS per ACK).
    std::vector<std::byte> warmup(1448, std::byte{0x11});
    uint64_t now_ms = 110;
    for (int round = 0;
         round < 64 && tso_cli->connection_info(tso_conn.client_id)->congestion_window <= 70000;
         ++round) {
        CHECK(tso_cli->send(tso_conn.client_id, warmup) == warmup.size());
        tso_cli->drain(tso_conn.from_client);
        fixture::transfer(tso_conn.from_client, *tso_srv);
        tso_srv->drain(tso_conn.from_server);
        for (const auto& ev : tso_conn.from_server.events) {
            if (ev.type == tcp::TcpEventType::kData) {
                CHECK(tso_srv->consume(tso_conn.server_id, ev.data.size()));
            }
        }
        now_ms += 50;
        tso_srv->advance(now_ms);
        tso_srv->drain(tso_conn.from_server);
        fixture::transfer(tso_conn.from_server, *tso_cli);
        tso_cli->advance(now_ms);
        tso_cli->drain(tso_conn.from_client);
        tso_conn.clear();
    }
    CHECK(tso_cli->connection_info(tso_conn.client_id)->congestion_window > 70000);

    std::vector<std::byte> huge(100000, std::byte{0x55});
    CHECK(tso_cli->send(tso_conn.client_id, huge) == huge.size());
    CHECK(tso_cli->drain_segments(1, tso_conn.from_client) == 1);
    CHECK(tso_conn.from_client.segments.size() == 1);
    const auto& super_seg = tso_conn.from_client.segments[0];
    CHECK(super_seg.payload.size() == 65535u - 80u);
    CHECK(20u + tcp::segment_header_length(super_seg) + super_seg.payload.size() <= 65535u);
    return 0;
}

// DPDK-R1-01, DPDK-R1-06 & DPDK-R1-RED-02: Zero-exception boundaries on TcpStack create/listen/send/reset/connect
// and zero SlabPool slot leak when event() throws inside TcpStack::remove.
int test_tcp_stack_oom_boundaries_and_slot_release() {
    auto cubic_cfg = fixture::tcp_config();
    cubic_cfg.congestion = tcp::CongestionAlgorithm::kCubic;
    auto cubic_stack = tcp::TcpStack::create(cubic_cfg, 100);
    CHECK(cubic_stack.has_value());

#ifndef GALAY_TEST_HAS_SANITIZER
    // 1) TcpStack::create OOM -> kCapacity
    {
        ScopedAllocFailure fail_create{0};
        const auto oom_stack = tcp::TcpStack::create(fixture::tcp_config(), 100);
        CHECK(!oom_stack && oom_stack.error() == tcp::TcpErrorCode::kCapacity);
    }

    // 2) TcpStack::listen OOM -> kCapacity
    {
        auto st = tcp::TcpStack::create(fixture::tcp_config(), 100);
        CHECK(st);
        ScopedAllocFailure fail_listen{0};
        const auto oom_listen = st->listen({.port = 8080});
        CHECK(!oom_listen && oom_listen.error() == tcp::TcpErrorCode::kCapacity);
    }

    // 3) TcpStack::send OOM -> kCapacity (NEVER kWouldBlock!) and send_buffered remains 0.
    {
        auto srv = tcp::TcpStack::create(fixture::tcp_config(), 100);
        auto cli = tcp::TcpStack::create(fixture::tcp_config(fixture::kClientIp), 100);
        CHECK(srv && cli);
        fixture::Connection conn{*cli, *srv};
        CHECK(conn.open());
        std::vector<std::byte> payload(1024, std::byte{0x42}); // >256B forces heap OwnedBytes allocation
        {
            ScopedAllocFailure fail_send{0};
            const auto oom_send = cli->send(conn.client_id, payload);
            CHECK(!oom_send && oom_send.error() == tcp::TcpErrorCode::kCapacity);
        }
        CHECK(cli->connection_info(conn.client_id)->send_buffered == 0);
        CHECK(cli->send(conn.client_id, payload) == payload.size());

        // 4) TcpStack::reset succeeds with zero heap allocations when m_events has spare capacity
        // (StatelessTxRing is pre-allocated at construction).
        {
            ScopedAllocFailure no_alloc_reset{0};
            CHECK(cli->reset(conn.client_id).has_value());
        }
        CHECK(cli->connection_count() == 0);
    }

    // 5) TcpStack::remove SlabPool slot release guarantee when event() reallocation throws std::bad_alloc
    // during active TIME_WAIT reuse in TcpStack::connect and during TcpStack::reset!
    {
        auto srv_cfg = fixture::tcp_config();
        srv_cfg.time_wait_ms = 60000;
        auto cli_cfg = fixture::tcp_config(fixture::kClientIp);
        cli_cfg.max_connections = 1;
        cli_cfg.time_wait_ms = 60000;
        auto srv = tcp::TcpStack::create(srv_cfg, 100);
        auto cli = tcp::TcpStack::create(cli_cfg, 100);
        CHECK(srv && cli);

        // Drive connection into TIME_WAIT on client, draining events normally first.
        fixture::Connection conn{*cli, *srv};
        CHECK(conn.open());
        CHECK(cli->shutdown_write(conn.client_id));
        cli->drain(conn.from_client);
        fixture::transfer(conn.from_client, *srv);
        srv->drain(conn.from_server);
        fixture::transfer(conn.from_server, *cli);
        CHECK(srv->shutdown_write(conn.server_id));
        srv->drain(conn.from_server);
        fixture::transfer(conn.from_server, *cli);
        cli->drain(conn.from_client);
        fixture::transfer(conn.from_client, *srv);
        CHECK(cli->connection_info(conn.client_id)->state == tcp::TcpState::kTimeWait);
        CHECK(cli->connection_count() == 1);

        // Now establish & close a second active flow repeatedly WITHOUT calling cli->drain_events(...)
        // until cli's internal m_events vector (initial reserve 64) is right at a reallocation boundary,
        // or test across allocation steps so m_events.emplace_back inside remove() throws!
        // Since m_events initially reserved 64, pushing 64 events fills capacity to 64/64!
        auto helper_cfg = fixture::tcp_config(fixture::kClientIp);
        helper_cfg.max_connections = 128;
        helper_cfg.time_wait_ms = 60000;
        auto cli_ev = tcp::TcpStack::create(helper_cfg, 100);
        auto srv_ev_cfg = fixture::tcp_config();
        srv_ev_cfg.max_connections = 128;
        auto srv_ev = tcp::TcpStack::create(srv_ev_cfg, 100);
        CHECK(cli_ev && srv_ev && srv_ev->listen({.port = fixture::kServerPort}));

        std::vector<tcp::ConnectionId> established_ids;
        fixture::Sink seg_only_cli, srv_sink;
        for (uint16_t idx = 0; idx < 64; ++idx) {
            const uint16_t lport = static_cast<uint16_t>(40000 + idx);
            auto cid = cli_ev->connect(fixture::kServerIp, fixture::kServerPort, lport);
            CHECK(cid.has_value());
            cli_ev->drain_segments(16, seg_only_cli);
            fixture::transfer(seg_only_cli, *srv_ev);
            srv_ev->drain(srv_sink);
            fixture::transfer(srv_sink, *cli_ev);
            cli_ev->drain_segments(16, seg_only_cli);
            fixture::transfer(seg_only_cli, *srv_ev);
            srv_ev->drain(srv_sink);
            srv_sink.events.clear();
            established_ids.push_back(*cid);
        }
        // Pre-warm m_stateless_tx on cli_ev by resetting 1 connection (consumes capacity 64->128 on m_events if drained? No:
        // m_events currently has 64 kConnected events == initial capacity 64! Let's pre-warm m_stateless_tx via stray packet first!)
        cli_ev->input(tcp::TcpSegment{
            .flow = {fixture::kClientIp, fixture::kServerIp, 39999, fixture::kServerPort},
            .sequence = 1,
            .acknowledgement = 1,
            .window = 4096,
            .flags = {.ack = true},
        });
        CHECK(cli_ev->connection_count() == 64);

        // Drive connection #0 into aged TIME_WAIT without draining cli_ev's m_events!
        // Note: receive_fin emits kPeerClosed (that would be event #65), so first test reset() on connection #0
        // right at event #65 (capacity 64 == size 64 -> m_events.emplace_back reallocates and throws!).
        {
            ScopedAllocFailure fail_remove_event{0};
            const auto oom_reset = cli_ev->reset(established_ids[0]);
            CHECK(!oom_reset && oom_reset.error() == tcp::TcpErrorCode::kCapacity);
        }
        // Slot MUST have been released back to SlabPool despite event() throwing!
        CHECK(cli_ev->connection_count() == 63);
        CHECK(!cli_ev->connection_info(established_ids[0]).has_value());

        // Also verify connect() reclaiming aged TIME_WAIT when remove() -> event() throws:
        // Drain events, drive connection #1 into aged TIME_WAIT, then fill m_events to exact capacity again!
        fixture::Sink drain_all;
        cli_ev->drain_events(drain_all);
        CHECK(cli_ev->shutdown_write(established_ids[1]));
        cli_ev->drain_segments(16, seg_only_cli);
        fixture::transfer(seg_only_cli, *srv_ev);
        srv_ev->drain(srv_sink);
        const auto srv_id_1 = [&]() {
            for (uint32_t s = 0; s < srv_ev->slot_capacity(); ++s) {
                for (uint32_t g = 1; g <= 4; ++g) {
                    const tcp::ConnectionId cand{s, g};
                    if (const auto fl = srv_ev->connection_flow(cand); fl && fl->remote_port == 40001) {
                        return cand;
                    }
                }
            }
            return tcp::ConnectionId{};
        }();
        CHECK(srv_id_1.valid());
        fixture::transfer(srv_sink, *cli_ev);
        CHECK(srv_ev->shutdown_write(srv_id_1));
        srv_ev->drain(srv_sink);
        fixture::transfer(srv_sink, *cli_ev);
        cli_ev->drain_segments(16, seg_only_cli);
        fixture::transfer(seg_only_cli, *srv_ev);
        cli_ev->drain_events(drain_all);
        CHECK(cli_ev->connection_info(established_ids[1])->state == tcp::TcpState::kTimeWait);

        // Push synthetic data/reset events until m_events reaches exact capacity (128), then advance >= 1000ms.
        // Every reset of an established connection emits 1 kError event; open & reset until an allocation happens,
        // or test ScopedAllocFailure{0} on connect() when m_events is at 128!
        for (size_t k = 0; k < 128; ++k) {
            const uint16_t lp = static_cast<uint16_t>(41000 + k);
            auto tmp = cli_ev->connect(fixture::kServerIp, fixture::kServerPort, lp);
            CHECK(tmp.has_value());
            CHECK(cli_ev->reset(*tmp).has_value()); // emits 1 kError event into m_events (total 128 events == cap 128!)
        }
        cli_ev->advance(1500);
        srv_ev->advance(1500);
        CHECK(cli_ev->port_reusable_time_wait(fixture::kServerIp, fixture::kServerPort, 40001));
        const size_t before_tw_reclaim = cli_ev->connection_count();
        {
            ScopedAllocFailure fail_tw_event{0};
            const auto oom_conn = cli_ev->connect(fixture::kServerIp, fixture::kServerPort, 40001);
            CHECK(!oom_conn && oom_conn.error() == tcp::TcpErrorCode::kCapacity);
        }
        // Old TIME_WAIT connection slot MUST be released (before_tw_reclaim - 1), zero leaked slot!
        CHECK(cli_ev->connection_count() == before_tw_reclaim - 1);
        CHECK(cli_ev->port_available(fixture::kServerIp, fixture::kServerPort, 40001));
    }
#endif
    return 0;
}

// DPDK-R2-02: Zero-alloc StatelessTxRing saturation (2048), >64 connection RX/timer bursts (m_rx_dirty_slots/m_due),
// and same-RX-burst dirty-slot swap-and-pop removal with slot reuse.
int test_tcp_hot_path_zero_alloc_bursts_and_stateless_ring_saturation() {
    struct CountingSegmentSink {
        size_t total = 0;
        size_t rsts = 0;
        size_t acks = 0;
        bool on_segment(const tcp::TcpSegment& seg) noexcept {
            ++total;
            if (seg.flags.rst) {
                ++rsts;
            } else if (seg.flags.ack && !seg.flags.syn && !seg.flags.fin) {
                ++acks;
            }
            return true;
        }
    };

    struct SingleSegmentSink {
        bool captured = false;
        tcp::TcpSegment segment{};
        bool on_segment(const tcp::TcpSegment& seg) noexcept {
            captured = true;
            segment = seg;
            return true;
        }
    };

    // (a) StatelessTxRing pre-allocated at construction: 2048 + 64 stray ACKs perform zero hot-path allocations
    // and saturate cleanly at kMaxCapacity = 2048.
    {
        auto st = tcp::TcpStack::create(fixture::tcp_config(), 100);
        CHECK(st.has_value());
        CountingSegmentSink sink;
        {
#ifndef GALAY_TEST_HAS_SANITIZER
            ScopedAllocFailure no_alloc{0};
#endif
            for (size_t i = 0; i < 2048 + 64; ++i) {
                st->input(tcp::TcpSegment{
                    .flow = {fixture::kServerIp, fixture::kClientIp,
                             static_cast<uint16_t>(10000 + (i % 50000)),
                             static_cast<uint16_t>(20000 + (i / 50000))},
                    .sequence = static_cast<uint32_t>(100 + i),
                    .acknowledgement = static_cast<uint32_t>(200 + i),
                    .window = 4096,
                    .flags = {.ack = true},
                });
            }
            CHECK(st->drain_segments(4096, sink) == 2048);
        }
        CHECK(sink.total == 2048 && sink.rsts == 2048);
        CHECK(!st->has_pending_tx());
    }

    // (b) & (c) 80 (>64) connections: RX burst into m_rx_dirty_slots and simultaneous keepalive timer expiry into m_due
    // both perform zero heap allocations.
    {
        auto srv_cfg = fixture::tcp_config();
        srv_cfg.max_connections = 128;
        srv_cfg.keepalive_idle_ms = 50;
        srv_cfg.keepalive_interval_ms = 50;
        srv_cfg.keepalive_probes = 3;
        auto cli_cfg = fixture::tcp_config(fixture::kClientIp);
        cli_cfg.max_connections = 128;

        auto srv = tcp::TcpStack::create(srv_cfg, 100);
        auto cli = tcp::TcpStack::create(cli_cfg, 100);
        CHECK(srv && cli && srv->listen({.port = fixture::kServerPort}));

        std::vector<tcp::TcpSegment> valid_acks;
        valid_acks.reserve(80);
        fixture::Sink cli_sink, srv_sink;
        for (uint16_t i = 0; i < 80; ++i) {
            const uint16_t lport = static_cast<uint16_t>(42000 + i);
            auto cid = cli->connect(fixture::kServerIp, fixture::kServerPort, lport);
            CHECK(cid.has_value());
            cli->drain(cli_sink);
            fixture::transfer(cli_sink, *srv);
            srv->drain(srv_sink);
            fixture::transfer(srv_sink, *cli);
            cli->drain(cli_sink);
            CHECK(cli_sink.segments.size() == 1);
            tcp::TcpSegment srv_ack = cli_sink.segments[0];
            srv_ack.flow = {fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, lport};
            valid_acks.push_back(srv_ack);
            fixture::transfer(cli_sink, *srv);
            srv->drain(srv_sink);
            cli_sink.events.clear();
            srv_sink.events.clear();
        }
        CHECK(srv->connection_count() == 80);

        // (b) 80 valid in-window pure ACKs in one RX burst -> zero reallocations on m_rx_dirty_slots.
        {
#ifndef GALAY_TEST_HAS_SANITIZER
            ScopedAllocFailure no_alloc_rx{0};
#endif
            srv->begin_rx_burst();
            for (const auto& ack_seg : valid_acks) {
                srv->input(ack_seg);
            }
            srv->finish_rx_burst();
        }

        // (c) Advance 50ms -> all 80 keepalive timers expire simultaneously into m_due with zero allocations.
        CountingSegmentSink ka_sink;
        {
#ifndef GALAY_TEST_HAS_SANITIZER
            ScopedAllocFailure no_alloc_timer{0};
#endif
            srv->advance(150);
            CHECK(srv->drain_segments(256, ka_sink) == 80);
        }
        CHECK(ka_sink.total == 80 && ka_sink.acks == 80);
        CHECK(!srv->has_pending_tx());
    }

    // (d) Same-RX-burst dirty-slot removal and slot-reuse regression on max_connections = 1 (m_pool.capacity() == 2).
    {
        auto srv_cfg = fixture::tcp_config();
        srv_cfg.max_connections = 1;
        srv_cfg.timestamps = false;
        srv_cfg.sack = false;
        srv_cfg.window_scale = false;
        srv_cfg.receive_capacity = 32768;
        auto srv = tcp::TcpStack::create(srv_cfg, 100);
        CHECK(srv && srv->slot_capacity() == 2 && srv->listen({.port = fixture::kServerPort}));

        uint16_t cur_port = 45000;
        uint32_t cli_seq = 10000;
        uint32_t srv_seq = 0;

        // Establish initial connection #0 before entering the zero-alloc burst.
        srv->input(tcp::TcpSegment{
            .flow = {fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, cur_port},
            .sequence = cli_seq,
            .window = 32768,
            .flags = {.syn = true},
        });
        SingleSegmentSink syn_ack_sink;
        CHECK(srv->drain_segments(4, syn_ack_sink) == 1 && syn_ack_sink.captured &&
              syn_ack_sink.segment.flags.syn && syn_ack_sink.segment.flags.ack);
        cli_seq += 1;
        srv_seq = syn_ack_sink.segment.sequence + 1;
        srv->input(tcp::TcpSegment{
            .flow = {fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, cur_port},
            .sequence = cli_seq,
            .acknowledgement = srv_seq,
            .window = 32768,
            .flags = {.ack = true},
        });
        fixture::Sink clear_events;
        srv->drain_events(clear_events);
        CHECK(srv->connection_count() == 1);

        // Repeat 4 (> m_pool.capacity() == 2) cycles of dirty -> RST remove() -> reuse slot & dirty
        // inside a SINGLE begin_rx_burst() / finish_rx_burst() with zero heap allocations on RX burst paths!
        srv->begin_rx_burst();
        for (uint16_t cycle = 0; cycle < 4; ++cycle) {
            {
#ifndef GALAY_TEST_HAS_SANITIZER
                ScopedAllocFailure no_alloc_rx{0};
#endif
                // 1) Valid in-window ACK marks active slot dirty.
                srv->input(tcp::TcpSegment{
                    .flow = {fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, cur_port},
                    .sequence = cli_seq,
                    .acknowledgement = srv_seq,
                    .window = 32768,
                    .flags = {.ack = true},
                });
                // 2) Valid RST removes connection and swap-and-pops the dirty slot out of m_rx_dirty_slots.
                srv->input(tcp::TcpSegment{
                    .flow = {fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, cur_port},
                    .sequence = cli_seq,
                    .flags = {.rst = true},
                });
                CHECK(srv->connection_count() == 0);
                // 3) New connection reuses the freed SlabPool slot in the same burst.
                cur_port = static_cast<uint16_t>(45001 + cycle);
                cli_seq = static_cast<uint32_t>(20000 + cycle * 100);
                srv->input(tcp::TcpSegment{
                    .flow = {fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, cur_port},
                    .sequence = cli_seq,
                    .window = 32768,
                    .flags = {.syn = true},
                });
            }
            syn_ack_sink = SingleSegmentSink{};
            CHECK(srv->drain_segments(4, syn_ack_sink) == 1 && syn_ack_sink.captured &&
                  syn_ack_sink.segment.flags.syn && syn_ack_sink.segment.flags.ack);
            cli_seq += 1;
            srv_seq = syn_ack_sink.segment.sequence + 1;
            {
#ifndef GALAY_TEST_HAS_SANITIZER
                ScopedAllocFailure no_alloc_ack{0};
#endif
                srv->input(tcp::TcpSegment{
                    .flow = {fixture::kServerIp, fixture::kClientIp, fixture::kServerPort, cur_port},
                    .sequence = cli_seq,
                    .acknowledgement = srv_seq,
                    .window = 32768,
                    .flags = {.ack = true},
                });
                CHECK(srv->connection_count() == 1);
            }
        }
        {
#ifndef GALAY_TEST_HAS_SANITIZER
            ScopedAllocFailure no_alloc_finish{0};
#endif
            srv->finish_rx_burst();
        }
        CHECK(srv->connection_count() == 1);
    }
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
           test_perf_tso_scatter_gather_and_backpressure_commit() ||
           test_loopback_rejection_and_tso_clamp() ||
           test_tcp_stack_oom_boundaries_and_slot_release() ||
           test_tcp_hot_path_zero_alloc_bursts_and_stateless_ring_saturation();
}
