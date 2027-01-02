#include "check.h"
#include "tcp_fixture.h"
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include <galay/cpp/galay-dpdk/tcp/endpoint.h>
#include "examples/cpp/dpdk/ring_fixture.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <vector>
#include <rte_dev.h>
#include <rte_ethdev.h>

namespace net = galay::net;
namespace arp = galay::arp;
namespace dpdk = galay::dpdk;
namespace stack = dpdk::stack;
namespace tcp = galay::tcp;
namespace fixture = tcp::test;

namespace {

struct Bundle {
    dpdk::Mempool rx_pool;
    dpdk::Mempool tx_hdr_pool;
    dpdk::example::RingPair rings;
    dpdk::Port local_port;
    dpdk::Port peer_port;
    dpdk::QueueContext local_ctx;
    dpdk::QueueContext peer_ctx;
};

// 验证工厂函数按值移动返回 (Mempool, Port, QueueContext) 后无悬垂指针（ASan 下严测 UAF）。
std::expected<Bundle, dpdk::DpdkError> create_bundle() {
    auto rx_pool = dpdk::Mempool::create({.name = "t24_rx", .capacity = 255});
    if (!rx_pool) { return std::unexpected(rx_pool.error()); }
    auto tx_hdr_pool = dpdk::Mempool::create({.name = "t24_tx_hdr", .capacity = 127, .data_room_size = 512});
    if (!tx_hdr_pool) { return std::unexpected(tx_hdr_pool.error()); }
    auto rings = dpdk::example::RingPair::create(64);
    if (!rings) { return std::unexpected(rings.error()); }
    auto local_port = dpdk::Port::start({.port_id = rings->local()}, *rx_pool);
    if (!local_port) { return std::unexpected(local_port.error()); }
    auto peer_port = dpdk::Port::start({.port_id = rings->peer()}, *rx_pool);
    if (!peer_port) { return std::unexpected(peer_port.error()); }
    auto local_ctx = dpdk::QueueContext::create(*local_port, 0, *tx_hdr_pool, 32);
    if (!local_ctx) { return std::unexpected(local_ctx.error()); }
    auto peer_ctx = dpdk::QueueContext::create(*peer_port, 0, *tx_hdr_pool, 32);
    if (!peer_ctx) { return std::unexpected(peer_ctx.error()); }
    return Bundle{
        std::move(*rx_pool), std::move(*tx_hdr_pool), std::move(*rings),
        std::move(*local_port), std::move(*peer_port),
        std::move(*local_ctx), std::move(*peer_ctx),
    };
}

struct EchoApp {
    std::optional<tcp::ConnectionId> id;
    size_t received = 0;
    size_t errors = 0;

    void on_tcp_event(tcp::TcpStack& socket, tcp::TcpEvent event) {
        if (event.type == tcp::TcpEventType::kConnected) {
            id = event.connection;
        } else if (event.type == tcp::TcpEventType::kData) {
            received += event.data.size();
            if (!socket.consume(event.connection, event.data.size())) { ++errors; }
        } else if (event.type == tcp::TcpEventType::kError) {
            ++errors;
        }
    }
};

} // namespace

int main() {
    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    CHECK(eal);
    auto bundle = create_bundle();
    CHECK(bundle);

    // 1. 验证移动后池与队列句柄完好，且隔离 TX 头池在 RX 池耗尽时仍可正常分配控制帧。
    CHECK(bundle->local_port.hardware_stats().has_value());
    CHECK(bundle->local_port.link_status().has_value());
    {
        std::vector<dpdk::Mbuf> drained;
        while (auto p = bundle->local_ctx.allocate(0, 64)) {
            drained.push_back(std::move(*p));
        }
        CHECK(bundle->rx_pool.available() == 0);
        // RX 池完全枯竭时，独立 TX 头池仍可正常分配控制帧！
        auto hdr = bundle->local_ctx.allocate_header(0, 64);
        CHECK(hdr && hdr->data().size() == 64);
    }
    CHECK(bundle->rx_pool.available() == 255 && bundle->tx_hdr_pool.available() == 127);

    // 2. 验证多段 Mbuf::chain、QueueContext::allocate_chain 批量分配与 Mbuf::retain 引用计数无泄漏。
    {
        auto head = bundle->local_ctx.allocate_header(0, 54);
        auto tail = bundle->local_ctx.allocate(0, 100);
        CHECK(head && tail && !head->rx_timestamp().has_value() && head->chain(std::move(*tail)));
        CHECK(head->segment_count() == 2 && head->packet_length() == 154);
        auto clone = head->retain();
        CHECK(clone.packet_length() == 154);

        std::vector<std::byte> payload(4000);
        for (size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<std::byte>(i & 0xff);
        }
        auto chain = bundle->local_ctx.allocate_chain(54, payload);
        CHECK(chain && chain->segment_count() == 4 && chain->packet_length() == 54 + payload.size());
        size_t verified = 0;
        bool first_seg = true;
        bool content_ok = true;
        chain->for_each_segment([&](std::span<const std::byte> seg) {
            if (first_seg) {
                first_seg = false;
                content_ok &= seg.size() == 54;
                return;
            }
            for (const auto b : seg) {
                if (verified >= payload.size() || b != payload[verified]) {
                    content_ok = false;
                    return;
                }
                ++verified;
            }
        });
        CHECK(content_ok && verified == payload.size());
        const std::array<std::span<const std::byte>, 3> parts{
            std::span{payload}.first(701), std::span<const std::byte>{}, std::span{payload}.subspan(701)};
        for (const auto declared : {size_t{0}, payload.size() - 1, payload.size() + 1}) {
            auto invalid = bundle->local_ctx.allocate_chain(54, parts, declared);
            CHECK(!invalid && invalid.error().code() == dpdk::DpdkErrorCode::kParamInvalid);
        }
        auto scattered = bundle->local_ctx.allocate_chain(54, parts, payload.size());
        CHECK(scattered && scattered->packet_length() == 54 + payload.size());
        size_t offset = 0;
        scattered->for_each_segment([&](std::span<const std::byte> segment) {
            if (offset >= 54) {
                content_ok &= std::ranges::equal(segment, std::span{payload}.subspan(offset - 54, segment.size()));
            }
            offset += segment.size();
        });
        CHECK(content_ok && offset == 54 + payload.size());
    }
    CHECK(bundle->rx_pool.available() == 255 && bundle->tx_hdr_pool.available() == 127);

    // 3. 验证跨网段默认网关选路与 ARP 250ms 重传机制。
    constexpr net::MacAddress local_mac{2, 0, 0, 0, 0, 11};
    constexpr net::MacAddress peer_mac{2, 0, 0, 0, 0, 22};
    constexpr net::Ipv4Address local_ip{192, 0, 2, 10};
    constexpr net::Ipv4Address gw_ip{192, 0, 2, 1};
    constexpr net::Ipv4Address remote_ip{198, 51, 100, 99};
    const uint64_t hz = 1000; // 模拟 1000 ticks/sec，便于确定性推进 250ms
    stack::ArpResolver resolver{local_ip, local_mac, hz, nullptr,
                                {.netmask = {255, 255, 255, 0}, .gateway = gw_ip}};
    CHECK(resolver.resolve_next_hop(remote_ip) == gw_ip);
    CHECK(resolver.resolve_next_hop({192, 0, 2, 55}) == net::Ipv4Address{192, 0, 2, 55});
    bundle->local_ctx.set_now_tsc(1000);
    auto frame = bundle->local_ctx.allocate(0, 60);
    CHECK(frame);
    stack::ArpResolver direct{local_ip, local_mac, hz};
    const auto* raw = frame->raw();
    const auto unreachable = direct.transmit(bundle->local_ctx, remote_ip, std::move(*frame));
    CHECK(!unreachable && unreachable.error().code() == dpdk::DpdkErrorCode::kNetworkUnreachable &&
          unreachable.error().rte_errno_value() == ENETUNREACH);
    CHECK(direct.resolve_next_hop(remote_ip) == net::Ipv4Address{});
    CHECK(frame->raw() == raw && !direct.has_pending() && bundle->local_ctx.flush().sent == 0);
    CHECK(resolver.transmit(bundle->local_ctx, remote_ip, std::move(*frame)) && !*frame);
    CHECK(bundle->local_ctx.flush().sent == 1); // 发出首个针对 gw_ip 的 ARP 请求
    {
        std::array<dpdk::Mbuf, 1> req{};
        CHECK(bundle->peer_ctx.receive(req) == 1);
        const auto parsed = arp::parse_arp(req[0].data().subspan(14));
        CHECK(parsed && parsed->target_ip == gw_ip);
    }
    // 丢弃首个 ARP 请求后，前进 250ms 应自动重传 ARP 请求！
    bundle->local_ctx.set_now_tsc(1260);
    resolver.on_tick(bundle->local_ctx);
    CHECK(bundle->local_ctx.flush().sent == 1);
    {
        std::array<dpdk::Mbuf, 1> retry{};
        CHECK(bundle->peer_ctx.receive(retry) == 1);
        const auto parsed = arp::parse_arp(retry[0].data().subspan(14));
        CHECK(parsed && parsed->target_ip == gw_ip);
    }
    // 学习网关 MAC 后，原待发报文应成功发往 gw_mac。
    CHECK(resolver.learn(bundle->local_ctx, gw_ip, peer_mac));
    resolver.on_tick(bundle->local_ctx);
    CHECK(bundle->local_ctx.flush().sent == 1);
    {
        std::array<dpdk::Mbuf, 1> delivered{};
        CHECK(bundle->peer_ctx.receive(delivered) == 1);
        CHECK(net::read_octets<6>(delivered[0].data(), 0) == peer_mac);
    }

    // 4. 验证 SourcePortPool O(1) 分配、无 TSO 端口自动钳位 max_tso_size=0 与拉模式大流零 ENOBUFS 丢段。
    auto client_cfg = fixture::tcp_config(fixture::kClientIp);
    client_cfg.max_tso_size = 32768;
    auto server_cfg = fixture::tcp_config(fixture::kServerIp);
    auto client_stack = tcp::TcpStack::create(client_cfg);
    auto server_stack = tcp::TcpStack::create(server_cfg);
    CHECK(client_stack && server_stack && server_stack->listen({.port = fixture::kServerPort}));
    CHECK(client_stack->config().max_tso_size == 32768);
    auto port_pool = dpdk::tcp::SourcePortPool::create(bundle->local_port, 0, fixture::kClientIp,
                                                 fixture::kServerIp, fixture::kServerPort, {50000, 50015});
    CHECK(port_pool && port_pool->capacity() == 16);

    EchoApp client_app;
    EchoApp server_app;
    const uint64_t real_hz = rte_get_tsc_hz();
    auto client_ep = dpdk::tcp::TcpEndpoint<EchoApp>::create(bundle->local_ctx, *client_stack, local_mac, client_app, real_hz, 0, &bundle->local_port);
    auto server_ep = dpdk::tcp::TcpEndpoint<EchoApp>::create(bundle->peer_ctx, *server_stack, peer_mac, server_app, real_hz, 0, &bundle->peer_port);
    CHECK(client_ep && server_ep);
    CHECK(client_stack->config().max_tso_size == 0);

    // 验证 attach_payload_chain 清除源 mbuf 遗留卸载标志且正确挂载切片
    {
        auto direct_src = bundle->local_ctx.allocate(0, 128);
        CHECK(direct_src);
        direct_src->raw()->ol_flags |= RTE_MBUF_F_RX_L4_CKSUM_GOOD | RTE_MBUF_F_TX_IPV4 | RTE_MBUF_F_TX_TCP_SEG;
        direct_src->raw()->tx_offload = 0x123456;
        auto attached = bundle->local_ctx.attach_payload_chain(54, direct_src->raw(), direct_src->data().subspan(16, 64));
        CHECK(attached && attached->segment_count() == 2 && attached->packet_length() == 54 + 64);
        const rte_mbuf* indirect_seg = attached->raw()->next;
        CHECK(indirect_seg != nullptr);
        CHECK((indirect_seg->ol_flags & ~(RTE_MBUF_F_INDIRECT | RTE_MBUF_F_EXTERNAL)) == 0);
        CHECK(indirect_seg->tx_offload == 0);
    }
    stack::Ipv4Router client_router{*client_ep};
    stack::Ipv4Router server_router{*server_ep};
    dpdk::PollLoop client_loop{client_router, bundle->local_ctx};
    dpdk::PollLoop server_loop{server_router, bundle->peer_ctx};

    // DPDK-R1-07: SourcePortPool::acquire & TcpEndpoint::connect_with_pool parameter consistency checks.
    {
        const auto check_invalid_pool_connect = [](const std::expected<tcp::ConnectionId, dpdk::tcp::TcpConnectError>& res) {
            if (res) {
                return false;
            }
            const auto* err = std::get_if<dpdk::DpdkError>(&res.error());
            return err != nullptr && err->code() == dpdk::DpdkErrorCode::kParamInvalid &&
                   err->rte_errno_value() == EINVAL;
        };

        // 1) SourcePortPool::acquire rejects stack with mismatched local_ip and does NOT advance cursor.
        const auto wrong_stack_port = port_pool->acquire(*server_stack);
        CHECK(!wrong_stack_port && wrong_stack_port.error().code() == dpdk::DpdkErrorCode::kParamInvalid &&
              wrong_stack_port.error().rte_errno_value() == EINVAL);

        // 2) connect_with_pool rejects mismatched remote IP or remote_port without advancing cursor.
        CHECK(check_invalid_pool_connect(
            client_ep->connect_with_pool(net::Ipv4Address{198, 51, 100, 77}, fixture::kServerPort, *port_pool)));
        CHECK(check_invalid_pool_connect(
            client_ep->connect_with_pool(fixture::kServerIp, fixture::kServerPort + 1, *port_pool)));

        // 3) connect_with_pool rejects pool created for a different local_ip or different port_id.
        auto wrong_local_pool = dpdk::tcp::SourcePortPool::create(
            bundle->local_port, 0, net::Ipv4Address{192, 0, 2, 123},
            fixture::kServerIp, fixture::kServerPort, {50000, 50015});
        auto wrong_port_pool = dpdk::tcp::SourcePortPool::create(
            bundle->peer_port, 0, fixture::kClientIp,
            fixture::kServerIp, fixture::kServerPort, {50000, 50015});
        CHECK(wrong_local_pool && wrong_port_pool);
        CHECK(check_invalid_pool_connect(
            client_ep->connect_with_pool(fixture::kServerIp, fixture::kServerPort, *wrong_local_pool)));
        CHECK(check_invalid_pool_connect(
            client_ep->connect_with_pool(fixture::kServerIp, fixture::kServerPort, *wrong_port_pool)));

        // 4) connect_with_pool rejects endpoint constructed with non-null m_port whose id() != m_context.port_id().
        auto mismatched_port_stack = tcp::TcpStack::create(fixture::tcp_config(fixture::kClientIp));
        CHECK(mismatched_port_stack);
        EchoApp dummy_app;
        auto mismatched_port_ep = dpdk::tcp::TcpEndpoint<EchoApp>::create(
            bundle->local_ctx, *mismatched_port_stack, local_mac, dummy_app, real_hz, 0, &bundle->peer_port);
        CHECK(mismatched_port_ep);
        CHECK(check_invalid_pool_connect(
            mismatched_port_ep->connect_with_pool(fixture::kServerIp, fixture::kServerPort, *port_pool)));

        // 5) queue_id mismatch check (queue 0 pool vs queue 1) rejected by pool_matches_connect.
        CHECK(dpdk::tcp::detail::pool_matches_connect(
            *port_pool, bundle->local_ctx.port_id(), 0, fixture::kClientIp, fixture::kServerIp, fixture::kServerPort));
        CHECK(!dpdk::tcp::detail::pool_matches_connect(
            *port_pool, bundle->local_ctx.port_id(), 1, fixture::kClientIp, fixture::kServerIp, fixture::kServerPort));
        CHECK(client_stack->connection_count() == 0);
    }

    const auto cid = client_ep->connect_with_pool(fixture::kServerIp, fixture::kServerPort, *port_pool);
    CHECK(cid && client_stack->connection_flow(*cid)->local_port == 50000);
    CHECK(cid);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((!client_app.id || !server_app.id) && std::chrono::steady_clock::now() < deadline) {
        CHECK(client_loop.poll_once().tx.pending <= 32);
        CHECK(server_loop.poll_once().tx.pending <= 32);
    }
    CHECK(client_app.id && server_app.id);

    std::vector<std::byte> bulk(65536, std::byte{0x3c});
    CHECK(client_stack->send(*cid, bulk) == bulk.size());
    while (server_app.received < bulk.size() && std::chrono::steady_clock::now() < deadline) {
        CHECK(client_loop.poll_once().tx.pending <= 32);
        CHECK(server_loop.poll_once().tx.pending <= 32);
    }
    CHECK(server_app.received == bulk.size());
    CHECK(client_ep->stats().tx_errors == 0 && server_ep->stats().tx_errors == 0);
    CHECK(client_app.errors == 0 && server_app.errors == 0);
    return 0;
}
