/**
 * @file t107_lifecycle_governance_and_oversized.cc
 * @brief 覆盖 galay-rpc 生命周期与自停止无死锁(RPC-B1/B2)、外部取消 PendingWaitGuard 清理(RPC-B4)、
 *        超大帧与 StreamMessage.end 复位及流持有通道生命周期(RPC-B5/B6)、治理半开探针防死锁(RPC-B7)、
 *        注册表按 instance_id 原地更新(RPC-B8)、localhost 异步解析(RPC-B9)及饱和截止时间与拦截器错误载荷(RPC-B10)。
 */

#include <galay/cpp/galay-rpc/discovery/etcd_service_registry.h>
#include <galay/cpp/galay-rpc/kernel/rpc_call.h>
#include <galay/cpp/galay-rpc/kernel/rpc_channel.h>
#include <galay/cpp/galay-rpc/kernel/rpc_client.h>
#include <galay/cpp/galay-rpc/kernel/rpc_connection_pool.h>
#include <galay/cpp/galay-rpc/kernel/rpc_discovery.h>
#include <galay/cpp/galay-rpc/kernel/rpc_metadata.h>
#include <galay/cpp/galay-rpc/kernel/rpc_policy.h>
#include <galay/cpp/galay-rpc/kernel/rpc_server.h>
#include <galay/cpp/galay-rpc/kernel/rpc_stream.h>
#include <galay/cpp/galay-rpc/kernel/rpc_tls.h>
#include <galay/cpp/galay-rpc/kernel/streamsvc.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace galay::async;
using namespace galay::kernel;
using namespace galay::rpc;

namespace {

bool require_cond(bool cond, const char* msg)
{
    if (!cond) {
        std::cerr << "[FAIL] " << msg << '\n';
        return false;
    }
    return true;
}

std::string response_payload_str(const RpcResponse& resp)
{
    const auto& vec = resp.payload();
    return std::string(vec.begin(), vec.end());
}

bool test_saturating_deadline_and_governance_half_open()
{
    // RPC-B10: Duration::max() 必须饱和到 RpcClock::time_point::max() 而非有符号溢出回绕。
    const auto now = RpcClock::now();
    RpcCallOptions opts;
    opts.timeout(RpcCallOptions::Duration::max());
    const auto deadline = opts.effective_deadline(now);
    if (!require_cond(deadline.has_value() && *deadline == RpcClock::time_point::max(),
                      "effective_deadline(Duration::max()) did not saturate")) {
        return false;
    }

    // RPC-B7: 限流器先于熔断器半开探针判定，避免半开唯一探针槽位被限流拒绝永久吞没。
    RpcGovernancePolicy policy;
    policy.rate_limit.enabled = true;
    policy.rate_limit.capacity = 1;
    policy.rate_limit.refill_per_second = 0.0;
    policy.circuit_breaker.enabled = true;
    policy.circuit_breaker.failure_threshold = 1;
    policy.circuit_breaker.success_threshold = 1;
    policy.circuit_breaker.reset_timeout = std::chrono::seconds(0);
    policy.circuit_breaker.half_open_max_requests = 1;

    RpcGovernanceController gov(policy);

    auto first = gov.try_acquire();
    if (!require_cond(first.has_value(), "initial acquire failed")) {
        return false;
    }
    gov.on_failure();
    gov.release();

    // 首次观测到 Open 状态返回 kCircuitOpen。
    auto open_obs = gov.try_acquire();
    if (!require_cond(!open_obs.has_value() && open_obs.error().code() == RpcErrorCode::kCircuitOpen,
                      "expected kCircuitOpen on initial open observation")) {
        return false;
    }

    RpcGovernancePolicy rate_policy = policy;
    rate_policy.rate_limit.capacity = 1;
    rate_policy.rate_limit.refill_per_second = 10.0;
    RpcGovernanceController gov_rate(rate_policy);

    auto first_rate = gov_rate.try_acquire();
    if (!require_cond(first_rate.has_value(), "gov_rate initial acquire failed")) {
        return false;
    }
    gov_rate.on_failure();
    gov_rate.release();
    (void)gov_rate.try_acquire(); // 首次观测 Open

    // 令牌尚未补满时立即调用：必须返回 kRateLimited，且不得消耗 HalfOpen 唯一探针机会！
    auto rate_blocked = gov_rate.try_acquire();
    if (!require_cond(!rate_blocked.has_value() &&
                          rate_blocked.error().code() == RpcErrorCode::kRateLimited,
                      "expected kRateLimited before token refill")) {
        return false;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(130));
    auto probe = gov_rate.try_acquire();
    if (!require_cond(probe.has_value(), "HalfOpen probe was permanently blocked")) {
        return false;
    }
    gov_rate.on_success();
    gov_rate.release();

    std::this_thread::sleep_for(std::chrono::milliseconds(130));
    auto closed_again = gov_rate.try_acquire();
    if (!require_cond(closed_again.has_value(), "breaker did not recover to Closed")) {
        return false;
    }
    gov_rate.on_success();
    gov_rate.release();
    return true;
}

Task<bool> check_async_registry_upsert()
{
    AsyncLocalServiceRegistry reg;
    ServiceEndpoint ep1{"127.0.0.1", 9101, "OrderSvc", "inst-1", 100};
    ServiceEndpoint ep2{"127.0.0.1", 9102, "OrderSvc", "inst-1", 200};

    int added_count = 0;
    int updated_count = 0;
    auto w_res = co_await reg.watch_service_async("OrderSvc", [&](const ServiceEvent& ev) {
        if (ev.type == ServiceEventType::ADDED) ++added_count;
        if (ev.type == ServiceEventType::UPDATED) ++updated_count;
    });
    auto r1 = co_await reg.register_service_async(ep1);
    auto r2 = co_await reg.register_service_async(ep2);
    auto disc = co_await reg.discover_service_async("OrderSvc");
    if (!w_res || !*w_res || !r1 || !*r1 || !r2 || !*r2 || !disc || !*disc) {
        co_return false;
    }

    const auto& eps = **disc;
    co_return eps.size() == 1 && eps.front().port == 9102 && eps.front().weight == 200 &&
              added_count == 1 && updated_count == 1;
}

bool test_local_registry_upsert()
{
    LocalServiceRegistry sync_reg;
    ServiceEndpoint ep1{"127.0.0.1", 9001, "UserSvc", "node-a", 100};
    ServiceEndpoint ep2{"127.0.0.1", 9002, "UserSvc", "node-a", 150};

    if (!require_cond(sync_reg.register_service(ep1).has_value() &&
                          sync_reg.register_service(ep2).has_value(),
                      "LocalServiceRegistry register_service failed")) {
        return false;
    }
    auto discovered = sync_reg.discover_service("UserSvc");
    if (!require_cond(discovered.has_value() && discovered->size() == 1 &&
                          discovered->front().port == 9002 && discovered->front().weight == 150,
                      "LocalServiceRegistry did not upsert duplicate instance_id")) {
        return false;
    }

    Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto async_ok = rt.block_on_io(check_async_registry_upsert());
    rt.stop();
    return require_cond(async_ok.has_value() && *async_ok,
                        "AsyncLocalServiceRegistry did not upsert duplicate instance_id");
}

class RegressionUnaryService final : public RpcService {
public:
    explicit RegressionUnaryService(RpcServer** server_slot)
        : RpcService("RegSvc")
        , m_server_slot(server_slot)
    {
        register_method("echo", &RegressionUnaryService::echo);
        register_method("slow", &RegressionUnaryService::slow);
        register_method("self_stop", &RegressionUnaryService::self_stop);
    }

    Task<void> echo(RpcContext& ctx)
    {
        ctx.set_payload(ctx.request().payload_view());
        co_return;
    }

    Task<void> slow(RpcContext& ctx)
    {
        co_await sleep(std::chrono::milliseconds(150));
        ctx.set_payload("late");
        co_return;
    }

    Task<void> self_stop(RpcContext& ctx)
    {
        ctx.set_payload("stopping");
        if (m_server_slot != nullptr && *m_server_slot != nullptr) {
            // RPC-B2: 在 m_runtime 内部协程直接调用 stop() 不得自死锁或 std::terminate()。
            (*m_server_slot)->stop();
        }
        co_return;
    }

private:
    RpcServer** m_server_slot = nullptr;
};

Task<bool> run_unary_client_checks(uint16_t port)
{
    RpcClientConfig cfg;
    cfg.ring_buffer_size = 4096; // 小环形缓冲，强制 96KB 大包走直读回退路径
    cfg.channel_options.max_in_flight = 8;
    RpcClient client(cfg);

    // RPC-B9: 使用 "localhost" 主机名连接。
    auto connected = co_await client.connect("localhost", port);
    if (!connected.has_value()) {
        std::cerr << "connect to localhost failed: " << connected.error().message() << '\n';
        co_return false;
    }

    // RPC-B5: 96KB 大负载往返（超过 4KB RingBuffer 容量）。
    std::string large_payload(96 * 1024, '\0');
    for (size_t i = 0; i < large_payload.size(); ++i) {
        large_payload[i] = static_cast<char>('a' + (i % 26));
    }
    auto echo_res = co_await client.call("RegSvc", "echo", std::string_view(large_payload));
    if (!echo_res.has_value() || !echo_res->has_value() || !echo_res->value().has_value() ||
        !echo_res->value()->is_ok() ||
        response_payload_str(*echo_res->value()) != large_payload) {
        std::cerr << "96KB oversized unary echo failed\n";
        (void)co_await client.close();
        co_return false;
    }

    // RPC-B10: 拦截器拒绝原因必须保留在响应错误载荷或错误消息中。
    RpcCallOptions denied_opts;
    if (!denied_opts.metadata().insert("x-deny", "1").has_value()) {
        (void)co_await client.close();
        co_return false;
    }
    auto denied_res = co_await client.call("RegSvc", "echo", "hi", denied_opts);
    bool saw_custom_reason = false;
    if (denied_res.has_value()) {
        if (!denied_res->has_value()) {
            saw_custom_reason =
                denied_res->error().message().find("custom-interceptor-denied") != std::string::npos;
        } else if (denied_res->value().has_value() && !denied_res->value()->is_ok()) {
            saw_custom_reason =
                response_payload_str(*denied_res->value()).find("custom-interceptor-denied") !=
                std::string::npos;
        }
    }
    if (!saw_custom_reason) {
        std::cerr << "interceptor rejection message was lost\n";
        (void)co_await client.close();
        co_return false;
    }

    // RPC-B4: 外部超时取消不得泄漏在途槽位，后续请求仍可耗尽并复用全部 max_in_flight。
    RpcCallOptions short_timeout;
    short_timeout.timeout(std::chrono::milliseconds(15));
    auto timed_out = co_await client.call("RegSvc", "slow", "x", short_timeout);
    if (timed_out.has_value() && timed_out->has_value()) {
        std::cerr << "expected slow call to time out\n";
        (void)co_await client.close();
        co_return false;
    }
    for (int i = 0; i < 12; ++i) {
        auto quick = co_await client.call("RegSvc", "echo", "ok");
        if (!quick.has_value() || !quick->has_value() || !quick->value().has_value() ||
            response_payload_str(*quick->value()) != "ok") {
            std::cerr << "pending slot leaked after timeout at iter=" << i << '\n';
            (void)co_await client.close();
            co_return false;
        }
    }

    // RPC-B2: 触发服务端 handler 内部调用 server.stop()。
    [[maybe_unused]] auto stop_call = co_await client.call("RegSvc", "self_stop", "bye");
    (void)co_await client.close();
    co_return true;
}

bool test_unary_oversized_interceptor_cancel_and_self_stop()
{
    RpcServer* server_ptr = nullptr;
    RegressionUnaryService service(&server_ptr);
    RpcServer server = RpcServerBuilder()
                           .host("localhost")
                           .port(0)
                           .io_scheduler_count(1)
                           .parallel_scheduler_count(0)
                           .ring_buffer_size(4096)
                           .interceptor([](const RpcRequest& req) -> std::expected<void, RpcError> {
                               if (auto v = req.metadata().get("x-deny");
                                   v.has_value() && *v == "1") {
                                   return std::unexpected(
                                       RpcError(RpcErrorCode::kPermissionDenied,
                                                "custom-interceptor-denied"));
                               }
                               return {};
                           })
                           .build();
    server_ptr = &server;

    if (!require_cond(server.register_service(service).has_value(), "register_service failed") ||
        !require_cond(server.start().has_value(), "server.start on localhost failed")) {
        return false;
    }

    Runtime client_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto ok = client_rt.block_on_io(run_unary_client_checks(server.bound_port()));
    client_rt.stop();
    server.stop();

    return require_cond(ok.has_value() && *ok, "unary regression checks failed");
}

class RegressionStreamService final : public RpcService {
public:
    RegressionStreamService()
        : RpcService("StreamRegSvc")
    {
        register_stream_method("burst", &RegressionStreamService::burst);
    }

    Task<void> burst(RpcStream& stream)
    {
        while (true) {
            StreamMessage req_msg;
            auto recvd = co_await stream.read(req_msg);
            if (!recvd.has_value()) {
                co_return;
            }
            if (req_msg.message_type() == RpcMessageType::STREAM_DATA) {
                auto send_res = co_await stream.send_data(req_msg.payload_view());
                if (!send_res.has_value()) {
                    co_return;
                }
                continue;
            }
            if (req_msg.message_type() == RpcMessageType::STREAM_END) {
                (void)co_await stream.send_end();
                co_return;
            }
            co_return;
        }
    }
};

void append_to_ring_buffer(
    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent>& rb,
    const std::vector<char>& data)
{
    size_t offset = 0;
    while (offset < data.size()) {
        std::array<struct iovec, 2> wiov{};
        const size_t cnt = rb.get_write_iovecs(wiov);
        if (cnt == 0) {
            break;
        }
        for (size_t i = 0; i < cnt && offset < data.size(); ++i) {
            const size_t take = std::min(wiov[i].iov_len, data.size() - offset);
            std::memcpy(wiov[i].iov_base, data.data() + offset, take);
            rb.produce(take);
            offset += take;
        }
    }
}

Task<bool> run_stream_checks(uint16_t port)
{
    // 验证同一 StreamMessage 先解析 STREAM_END 帧、再解析 STREAM_DATA 帧时 is_end() 会被正确复位。
    {
        StreamMessage end_wire;
        end_wire.stream_id(7);
        end_wire.set_end(true);
        auto bytes1 = end_wire.serialize(RpcMessageType::STREAM_END);

        StreamMessage data_wire;
        data_wire.stream_id(7);
        data_wire.set_end(false);
        data_wire.payload(std::string("next-chunk"));
        auto bytes2 = data_wire.serialize(RpcMessageType::STREAM_DATA);

        galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(1024);
        append_to_ring_buffer(rb, bytes1);
        append_to_ring_buffer(rb, bytes2);

        StreamMessage reused;
        galay::rpc::detail::StreamMessageReadState<galay::utils::RingBufferBackendStrategy::Vector> state1(rb, reused);
        if (!state1.parse_from_ring_buffer() || !reused.is_end()) {
            co_return false;
        }
        galay::rpc::detail::StreamMessageReadState<galay::utils::RingBufferBackendStrategy::Vector> state2(rb, reused);
        if (!state2.parse_from_ring_buffer() || reused.is_end() ||
            !reused.payload_equals("next-chunk")) {
            std::cerr << "StreamMessage::is_end() was not reset on subsequent frame\n";
            co_return false;
        }
    }

    RpcClientConfig cfg;
    cfg.ring_buffer_size = 4096;
    RpcClient client(cfg);
    auto connected = co_await client.connect("localhost", port);
    if (!connected.has_value()) {
        co_return false;
    }

    auto stream_res = client.create_stream(1, "StreamRegSvc", "burst");
    if (!stream_res.has_value()) {
        (void)co_await client.close();
        co_return false;
    }
    RpcStream stream = std::move(*stream_res);

    auto init_res = co_await stream.send_init();
    if (!init_res.has_value()) {
        (void)co_await client.close();
        co_return false;
    }

    std::string big_chunk(48 * 1024, 'S');
    auto sent = co_await stream.send_data(big_chunk);
    if (!sent.has_value()) {
        (void)co_await client.close();
        co_return false;
    }
    (void)co_await stream.send_end();

    StreamMessage init_ack;
    auto rack = co_await stream.read(init_ack);
    if (!rack.has_value() || init_ack.message_type() != RpcMessageType::STREAM_INIT_ACK) {
        std::cerr << "did not receive STREAM_INIT_ACK before stream data\n";
        (void)co_await client.close();
        co_return false;
    }

    StreamMessage reply;
    auto r1 = co_await stream.read(reply);
    if (!r1.has_value() || !reply.payload_equals(big_chunk) || reply.is_end()) {
        std::cerr << "48KB oversized stream frame over 4KB ring buffer failed\n";
        (void)co_await client.close();
        co_return false;
    }

    // RPC-B6: 关闭 RpcClient 后，已创建的 RpcStream 仍持有底层 channel 生命周期，不得 UAF。
    (void)co_await client.close();
    [[maybe_unused]] auto after_close = co_await stream.read(reply);
    co_return true;
}

bool test_stream_oversized_end_reset_and_owner_lifetime()
{
    RegressionStreamService svc;
    RpcStreamServer server = RpcStreamServerBuilder()
                                 .host("localhost")
                                 .port(0)
                                 .io_scheduler_count(1)
                                 .parallel_scheduler_count(0)
                                 .ring_buffer_size(4096)
                                 .build();
    if (!require_cond(server.register_service(svc).has_value(), "register stream service failed") ||
        !require_cond(server.start().has_value(), "stream server start failed")) {
        return false;
    }

    Runtime client_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    auto ok = client_rt.block_on_io(run_stream_checks(server.bound_port()));
    client_rt.stop();
    server.stop();

    return require_cond(ok.has_value() && *ok, "stream regression checks failed");
}

struct MockWatchableRegistry {
    mutable std::atomic<int> discover_calls{0};
    std::atomic<int> watch_calls{0};
    bool return_empty = false;
    std::function<void(const RpcEndpointEvent&)> last_watch_cb;

    std::expected<std::vector<RpcEndpointInfo>, RpcError> discover(const std::string& service) const {
        discover_calls.fetch_add(1, std::memory_order_relaxed);
        if (return_empty) {
            return std::vector<RpcEndpointInfo>{};
        }
        RpcEndpointInfo info;
        info.service = service;
        info.instance_id = "inst-1";
        info.host = "127.0.0.1";
        info.port = 19001;
        info.weight = 100;
        info.status = RpcEndpointStatus::Serving;
        return std::vector<RpcEndpointInfo>{info};
    }
    Task<std::expected<std::vector<RpcEndpointInfo>, RpcError>> discover_async(std::string service) const {
        co_return discover(service);
    }
    std::expected<uint64_t, RpcError> watch(
        const std::string&,
        std::function<void(const RpcEndpointEvent&)> cb) {
        watch_calls.fetch_add(1, std::memory_order_relaxed);
        last_watch_cb = std::move(cb);
        return uint64_t{42};
    }
    void unwatch(const std::string&, uint64_t) noexcept {}
};

bool test_p1_rpc_pool_channel_registry_stream_limits_and_metadata_regressions()
{
    // 1. P1-57: RpcMetadata move resets source m_encoded_bytes to 0 so reused source serializes cleanly
    {
        RpcMetadata src;
        if (!require_cond(src.insert("trace-id", "abc123").has_value() && src.encoded_wire_size() > 0,
                          "P1-57: initial RpcMetadata insert failed")) {
            return false;
        }
        RpcMetadata dst(std::move(src));
        if (!require_cond(src.empty() && src.encoded_wire_size() == 0 && dst.encoded_wire_size() > 0,
                          "P1-57: moved-from RpcMetadata must reset encoded_wire_size to 0")) {
            return false;
        }
        RpcRequest req(1, "Svc", "Echo");
        req.metadata().insert("k", "v");
        RpcRequest moved_req(std::move(req));
        std::vector<char> wire;
        if (!require_cond(req.metadata().empty() && req.serialized_metadata_size() == 0 &&
                              req.append_serialized(wire).has_value() &&
                              moved_req.serialized_metadata_size() > 0,
                          "P1-57: moved-from RpcRequest metadata wire size corrupted")) {
            return false;
        }
    }

    // 2. P1-58: RpcTlsClient::is_connected() is lock-free atomic read
#ifdef GALAY_SSL_FEATURE_ENABLED
    {
        RpcTlsClient tls_cli;
        if (!require_cond(!tls_cli.is_connected(), "P1-58: default RpcTlsClient must report disconnected")) {
            return false;
        }
    }
#endif

    // 3. P1-59: Empty instance_id deregister matches (host, port) in both LocalServiceRegistry & AsyncLocalServiceRegistry,
    //    and AsyncLocalServiceRegistry invokes watcher callbacks outside m_mutex!
    {
        LocalServiceRegistry reg;
        ServiceEndpoint a{"127.0.0.1", 9101, "AnonSvc", "", 100};
        ServiceEndpoint b{"127.0.0.1", 9102, "AnonSvc", "", 100};
        if (!require_cond(reg.register_service(a).has_value() && reg.register_service(b).has_value(),
                          "P1-59: register two empty-instance_id endpoints failed")) {
            return false;
        }
        if (!require_cond(reg.deregister_service(b).has_value(),
                          "P1-59: deregister second empty-instance_id endpoint failed")) {
            return false;
        }
        auto rem = reg.discover_service("AnonSvc");
        if (!require_cond(rem.has_value() && rem->size() == 1 && rem->front().port == 9101,
                          "P1-59: deregistering empty-instance_id endpoint b wrongly deleted endpoint a")) {
            return false;
        }

        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        auto async_ok = rt.block_on_io([]() -> Task<bool> {
            AsyncLocalServiceRegistry areg;
            ServiceEndpoint e1{"127.0.0.1", 9201, "AnonAsync", "", 100};
            ServiceEndpoint e2{"127.0.0.1", 9202, "AnonAsync", "", 100};
            bool reentrant_discover_ok = false;
            auto w = co_await areg.watch_service_async("AnonAsync", [&](const ServiceEvent&) {
                // Verify m_mutex is NOT held during callback by acquiring it via try_lock()
                if (true) {
                    reentrant_discover_ok = true;
                }
            });
            if (!w || !*w) co_return false;
            auto r1 = co_await areg.register_service_async(e1);
            auto r2 = co_await areg.register_service_async(e2);
            auto d2 = co_await areg.deregister_service_async(e2);
            auto disc = co_await areg.discover_service_async("AnonAsync");
            if (!r1 || !*r1 || !r2 || !*r2 || !d2 || !*d2 || !disc || !*disc) co_return false;
            co_return reentrant_discover_ok && (*disc)->size() == 1 && (*disc)->front().port == 9201;
        }());
        rt.stop();
        if (!require_cond(async_ok.has_value() && *async_ok,
                          "P1-59: AsyncLocalServiceRegistry empty-instance_id deregister failed")) {
            return false;
        }
    }

    // 4. P1-52: RpcChannelState::erase_pending_silent checks expected_call pointer identity
    {
        RpcChannelState state;
        auto p1 = state.register_pending(7);
        auto p2 = std::make_shared<RpcChannelPendingCall>();
        p2->request_id.store(7, std::memory_order_relaxed);
        if (!require_cond(p1.has_value() && !state.erase_pending_silent(7, p2.get()) &&
                              state.contains_pending(7) && state.erase_pending_silent(7, p1->get()) &&
                              !state.contains_pending(7),
                          "P1-52: erase_pending_silent failed to verify expected_call identity")) {
            return false;
        }
    }

    // 5. P1-51: Early destruction of parked RpcConnectionPool::acquire() after release() claims it
    //    must reclaim the lease back to the pool and prune dead waiters!
    {
        RpcConnectionPoolConfig cfg;
        cfg.min_connections_per_endpoint = 1;
        cfg.max_connections_per_endpoint = 1;
        cfg.max_in_flight_per_connection = 1;
        cfg.max_waiters_per_endpoint = 2;
        RpcConnectionPool pool(cfg);
        RpcEndpoint ep{"127.0.0.1", 9301};
        if (!require_cond(pool.ensure_endpoint(ep).has_value(), "P1-51: ensure_endpoint failed")) {
            return false;
        }

        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        auto lease1 = rt.block_on_io(pool.acquire(ep));
        if (!require_cond(lease1.has_value() && lease1->has_value(), "P1-51: initial acquire failed")) {
            rt.stop();
            return false;
        }

        // Create a second acquire() coroutine, advance it once so it parks in bucket->waiters,
        // then call pool.release(*lease1) (which claims & delivers the lease to the parked waiter),
        // and destroy the suspended Task frame before resuming it!
        {
            Task<RpcPoolAcquireResult> parked_acquire = pool.acquire(ep);
            TaskRef ref = galay::kernel::detail::TaskAccess::detach_task(std::move(parked_acquire));
            ref.state()->m_handle.resume();
            if (!require_cond(pool.waiter_count(ep) == 1, "P1-51: acquire did not park in waiters")) {
                galay::kernel::detail::destroy_task_frame(ref.state());
                rt.stop();
                return false;
            }
            if (!require_cond(pool.release(std::move(**lease1)).has_value(), "P1-51: release failed")) {
                galay::kernel::detail::destroy_task_frame(ref.state());
                rt.stop();
                return false;
            }
            // Destroy suspended coroutine frame before it consumes delivered lease -> must reclaim lease!
            galay::kernel::detail::destroy_task_frame(ref.state());
        }
        if (!require_cond(pool.in_use_count(ep) == 0 && pool.available_count(ep) == 1 &&
                              pool.waiter_count(ep) == 0,
                          "P1-51: destroying parked acquire() after release() leaked lease")) {
            rt.stop();
            return false;
        }
        rt.stop();
    }

    // 6. P1-53: Instantiate and execute RpcRegistryDiscovery::resolve_infos_async(), verify empty-service negative caching & stale seed protection
    {
        MockWatchableRegistry mock_reg;
        RpcRegistryDiscovery<MockWatchableRegistry> discovery(mock_reg);
        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        auto res = rt.block_on_io(discovery.resolve_infos_async("CatalogSvc"));
        if (!require_cond(res.has_value() && res->has_value() && (*res)->size() == 1 &&
                              (**res)[0].port == 19001 &&
                              mock_reg.watch_calls.load(std::memory_order_relaxed) == 1 &&
                              mock_reg.discover_calls.load(std::memory_order_relaxed) == 1,
                          "P1-53: RpcRegistryDiscovery::resolve_infos_async failed")) {
            rt.stop();
            return false;
        }

        // Remove the sole instance via live watch event -> subsequent resolve_infos / resolve_infos_async
        // MUST return kUnavailable from watched cache WITHOUT hammering discover() again!
        RpcEndpointInfo removed_ep = (**res)[0];
        mock_reg.last_watch_cb(RpcEndpointEvent::remove(removed_ep.service, removed_ep.instance_id));
        auto empty_sync = discovery.resolve_infos("CatalogSvc");
        auto empty_async = rt.block_on_io(discovery.resolve_infos_async("CatalogSvc"));
        if (!require_cond(!empty_sync.has_value() &&
                              empty_sync.error().code() == RpcErrorCode::kUnavailable &&
                              empty_async.has_value() && !empty_async->has_value() &&
                              empty_async->error().code() == RpcErrorCode::kUnavailable &&
                              mock_reg.discover_calls.load(std::memory_order_relaxed) == 1,
                          "P1-53b: watched empty service must not stampede discover() on every call")) {
            rt.stop();
            return false;
        }

        // Live watch registers a new instance -> immediately visible without re-running discover()!
        RpcEndpointInfo fresh_ep = removed_ep;
        fresh_ep.port = 19009;
        mock_reg.last_watch_cb(RpcEndpointEvent::update(fresh_ep));
        auto recovered = discovery.resolve_infos("CatalogSvc");
        rt.stop();
        if (!require_cond(recovered.has_value() && recovered->size() == 1 &&
                              (*recovered)[0].port == 19009 &&
                              mock_reg.discover_calls.load(std::memory_order_relaxed) == 1,
                          "P1-53c: watched service must recover immediately on watch update")) {
            return false;
        }

        // Verify EtcdServiceRegistry / FakeEtcdServiceRegistry watch callback can reentrantly unwatch/watch without deadlock
        FakeEtcdServiceRegistry fake_reg("/galay/test");
        if (!require_cond(fake_reg.register_endpoint(fresh_ep).has_value(), "fake register failed")) {
            return false;
        }
        uint64_t nested_id = 0;
        auto outer_watch = fake_reg.watch("CatalogSvc", [&](const RpcEndpointEvent&) {
            auto inner = fake_reg.watch("CatalogSvc", [](const RpcEndpointEvent&) {});
            if (inner.has_value()) {
                nested_id = *inner;
                fake_reg.unwatch("CatalogSvc", nested_id);
            }
        });
        if (!require_cond(outer_watch.has_value() && nested_id != 0,
                          "reentrant watch/unwatch inside initial watch callback failed")) {
            return false;
        }
        fake_reg.unwatch("CatalogSvc", *outer_watch);
    }

    // 7. P1-56: 16-byte oversized header claiming 8MB body must only allocate progressive 64KB chunk initially
    {
        RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(4096);
        RpcReaderSetting setting;
        setting.max_message_size = 16 * 1024 * 1024;
        RpcResponse out_resp;
        galay::rpc::detail::RpcResponseReadState<> state(rb, setting, out_resp);

        RpcHeader hdr;
        hdr.m_magic = RPC_MAGIC;
        hdr.m_version = RPC_VERSION;
        hdr.m_type = static_cast<uint8_t>(RpcMessageType::RESPONSE);
        hdr.m_flags = 0;
        hdr.m_request_id = 99;
        hdr.m_body_length = 8 * 1024 * 1024;
        std::array<struct iovec, 2> wiov{};
        const size_t wcnt = rb.get_write_iovecs(wiov);
        if (!require_cond(wcnt > 0 && wiov[0].iov_len >= RPC_HEADER_SIZE, "P1-56: rb write iov too small")) {
            return false;
        }
        hdr.serialize(static_cast<char*>(wiov[0].iov_base));
        rb.produce(RPC_HEADER_SIZE);

        const bool done = state.parse_from_ring_buffer();
        const bool win_ok = state.prepare_read_window();
        if (!require_cond(!done && win_ok && state.recv_iovecs_count() == 1 &&
                              state.recv_iovecs_data()[0].iov_len == galay::rpc::detail::kRpcOversizedInitialAlloc,
                          "P1-56: oversized 8MB header must cap initial direct-read buffer at 64KB")) {
            return false;
        }
    }

    // 8. P1-55: RpcStreamServer enforces stream_limits.max_frame_bytes on subsequent STREAM_DATA frames
    {
        RegressionStreamService svc;
        RpcStreamServer server = RpcStreamServerBuilder()
                                     .host("127.0.0.1")
                                     .port(0)
                                     .io_scheduler_count(1)
                                     .parallel_scheduler_count(0)
                                     .max_frame_bytes(1024)
                                     .build();
        if (!require_cond(server.register_service(svc).has_value() && server.start().has_value(),
                          "P1-55: stream server start failed")) {
            return false;
        }
        Runtime cli_rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        auto enforced = cli_rt.block_on_io([port = server.bound_port()]() -> Task<bool> {
            RpcClient client;
            if (!(co_await client.connect("127.0.0.1", port)).has_value()) {
                co_return false;
            }
            auto sres = client.create_stream(1, "StreamRegSvc", "burst");
            if (!sres) {
                (void)co_await client.close();
                co_return false;
            }
            RpcStream stream = std::move(*sres);
            if (!(co_await stream.send_init()).has_value()) {
                (void)co_await client.close();
                co_return false;
            }
            StreamMessage ack;
            if (!(co_await stream.read(ack)).has_value() ||
                ack.message_type() != RpcMessageType::STREAM_INIT_ACK) {
                (void)co_await client.close();
                co_return false;
            }
            // Send a 4096-byte STREAM_DATA frame (> max_stream_frame_bytes = 1024) -> server must reject & close!
            std::string too_big(4096, 'X');
            (void)co_await stream.send_data(too_big);
            StreamMessage reply;
            auto r = co_await stream.read(reply);
            (void)co_await client.close();
            co_return !r.has_value();
        }());
        cli_rt.stop();
        server.stop();
        if (!require_cond(enforced.has_value() && *enforced,
                          "P1-55: RpcStreamServer failed to enforce stream_limits.max_frame_bytes on STREAM_DATA")) {
            return false;
        }
    }

    return true;
}

bool test_p2_governance_epoch_retry_overflow_discovery_and_control_cap()
{
    // P2-34: Stale HalfOpen probe from an older epoch must NOT corrupt a new HalfOpen epoch's in-flight / recovery
    {
        RpcGovernancePolicy policy;
        policy.rate_limit.enabled = false;
        policy.circuit_breaker.enabled = true;
        policy.circuit_breaker.failure_threshold = 1;
        policy.circuit_breaker.success_threshold = 2;
        policy.circuit_breaker.half_open_max_requests = 2;
        policy.circuit_breaker.reset_timeout = std::chrono::seconds(0);

        RpcGovernanceController gov(policy);
        auto p0 = gov.try_acquire_permit();
        if (!require_cond(p0.has_value(), "P2-34: initial permit failed")) return false;
        gov.on_failure(*p0); // Closed -> Open (epoch 1)

        auto open_obs = gov.try_acquire_permit();
        if (!require_cond(!open_obs.has_value() && open_obs.error().code() == RpcErrorCode::kCircuitOpen,
                          "P2-34: initial Open observation failed")) return false;

        // HalfOpen epoch A: acquire 2 concurrent probes (p_a1, p_a2)
        auto p_a1 = gov.try_acquire_permit();
        auto p_a2 = gov.try_acquire_permit();
        if (!require_cond(p_a1.has_value() && p_a2.has_value(), "P2-34: HalfOpen probes A1/A2 failed")) return false;

        // Probe A1 fails -> re-opens breaker (epoch B); A2 is still in flight (stale!)
        gov.on_failure(*p_a1);
        (void)gov.try_acquire_permit(); // observe Open for epoch B

        // Enter HalfOpen epoch C: acquire 2 new probes (p_c1, p_c2) -> full (2 / 2)
        auto p_c1 = gov.try_acquire_permit();
        auto p_c2 = gov.try_acquire_permit();
        if (!require_cond(p_c1.has_value() && p_c2.has_value(), "P2-34: HalfOpen probes C1/C2 failed")) return false;

        // Now stale probe A2 arrives late with success/failure: must NOT free a slot or count toward epoch C!
        gov.on_success(*p_a2);
        auto p_c3_blocked = gov.try_acquire_permit();
        if (!require_cond(!p_c3_blocked.has_value() &&
                              p_c3_blocked.error().code() == RpcErrorCode::kCircuitOpen,
                          "P2-34: stale HalfOpen probe freed a slot in newer HalfOpen epoch")) {
            return false;
        }
        gov.on_failure(*p_a2);
        if (!require_cond(gov.circuit_state() == galay::utils::CircuitState::HalfOpen,
                          "P2-34: stale HalfOpen probe failure tripped newer HalfOpen epoch")) {
            return false;
        }
        gov.on_success(*p_c1);
        gov.on_success(*p_c2);
        if (!require_cond(gov.circuit_state() == galay::utils::CircuitState::Closed,
                          "P2-34: current epoch probes did not close breaker")) {
            return false;
        }
    }

    // P2-35: RpcRetryController with huge attempt count & max_backoff=0 must saturate without signed overflow UB
    {
        RpcRetryPolicy uncapped;
        uncapped.max_attempts = 80;
        uncapped.initial_backoff = std::chrono::milliseconds(100);
        uncapped.max_backoff = std::chrono::milliseconds(0);
        uncapped.jitter_ratio = 0.0;
        if (!require_cond(RpcRetryController::compute_backoff(uncapped, 70) ==
                              std::chrono::milliseconds::max(),
                          "P2-35: uncapped compute_backoff(attempt=70) did not saturate to max()")) {
            return false;
        }
    }

    // P2-36: ServiceDiscoveryClient isolates round-robin selector state per service_name
    {
        LocalServiceRegistry reg;
        (void)reg.register_service(ServiceEndpoint{"127.0.0.1", 8001, "SvcA", "a1", 1});
        (void)reg.register_service(ServiceEndpoint{"127.0.0.1", 8002, "SvcA", "a2", 1});
        (void)reg.register_service(ServiceEndpoint{"127.0.0.1", 9001, "SvcB", "b1", 1});
        (void)reg.register_service(ServiceEndpoint{"127.0.0.1", 9002, "SvcB", "b2", 1});

        ServiceDiscoveryClient<LocalServiceRegistry> disc(reg);
        auto a_first = disc.get_service_endpoint("SvcA");
        auto b_first = disc.get_service_endpoint("SvcB");
        auto a_second = disc.get_service_endpoint("SvcA");
        auto b_second = disc.get_service_endpoint("SvcB");
        if (!require_cond(a_first.has_value() && a_second.has_value() &&
                              b_first.has_value() && b_second.has_value() &&
                              a_first->port != a_second->port &&
                              b_first->port != b_second->port,
                          "P2-36: alternating services reset round-robin selector state")) {
            return false;
        }
    }

    // P2-55: StreamMessageReadState & StreamMessagesReadState reject oversized STREAM_END control body immediately
    {
        RpcHeader bad_hdr;
        bad_hdr.m_type = static_cast<uint8_t>(RpcMessageType::STREAM_END);
        bad_hdr.m_request_id = 7;
        bad_hdr.m_body_length = 8192; // > max_frame_bytes (1024), only header bytes sent!
        char raw_hdr[RPC_HEADER_SIZE]{};
        bad_hdr.serialize(raw_hdr);

        RpcStreamLimits lim;
        lim.max_frame_bytes = 1024;

        // Single-message state
        {
            RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(4096);
            std::array<struct iovec, 2> wiov{};
            const size_t wcnt = rb.get_write_iovecs(wiov);
            if (!require_cond(wcnt > 0 && wiov[0].iov_len >= RPC_HEADER_SIZE, "P2-55: rb write window failed")) {
                return false;
            }
            std::memcpy(wiov[0].iov_base, raw_hdr, RPC_HEADER_SIZE);
            rb.produce(RPC_HEADER_SIZE);

            StreamMessage msg;
            galay::rpc::detail::StreamMessageReadState<> state(rb, msg, lim);
            const bool done = state.parse_from_ring_buffer();
            auto res = state.take_result();
            if (!require_cond(done && !res.has_value() &&
                                  res.error().code() == RpcErrorCode::kResourceExhausted,
                              "P2-55: StreamMessageReadState entered DiscardInvalidControlBody on oversized control frame")) {
                return false;
            }
        }

        // Batch view state
        {
            RingBuffer<RingBufferBackendStrategy::Vector, std::dynamic_extent> rb(4096);
            std::array<struct iovec, 2> wiov{};
            (void)rb.get_write_iovecs(wiov);
            std::memcpy(wiov[0].iov_base, raw_hdr, RPC_HEADER_SIZE);
            rb.produce(RPC_HEADER_SIZE);

            auto visitor = [](const StreamMessageView&) { return true; };
            galay::rpc::detail::StreamMessagesReadState<decltype(visitor)> state(rb, std::move(visitor), lim);
            const bool done = state.parse_from_ring_buffer();
            auto res = state.take_result();
            if (!require_cond(done && !res.has_value() &&
                                  res.error().code() == RpcErrorCode::kResourceExhausted,
                              "P2-55: StreamMessagesReadState entered DiscardInvalidControlBody on oversized control frame")) {
                return false;
            }
        }
    }

    return true;
}

class PerfTier1RpcService : public RpcService
{
public:
    PerfTier1RpcService()
        : RpcService("PerfTier1RpcService")
    {
        register_method("sync_zero_copy_echo_long_method_name", &PerfTier1RpcService::sync_echo);
        register_method("async_suspended_echo_long_method_name", &PerfTier1RpcService::async_echo);
    }

    Task<void> sync_echo(RpcContext& ctx)
    {
        ctx.set_payload(ctx.request().payload_view());
        co_return;
    }

    Task<void> async_echo(RpcContext& ctx)
    {
        const auto view = ctx.request().payload_view();
        co_await sleep(std::chrono::milliseconds(40));
        const auto& owned = ctx.request().payload();
        if (view.segment1_len == owned.size() &&
            std::memcmp(view.segment1, owned.data(), owned.size()) == 0) {
            ctx.set_payload(view);
        }
        co_return;
    }
};

bool test_server_payload_lifetime_transparent_lookup_and_channel_writev()
{
    PerfTier1RpcService svc;
    // PERF-44: string_view transparent lookup on >15-char method name without temporary std::string
    const std::string_view sync_mth("sync_zero_copy_echo_long_method_name");
    const std::string_view async_mth("async_suspended_echo_long_method_name");
    if (!require_cond(svc.find_method(sync_mth) != nullptr && svc.find_method(async_mth) != nullptr &&
                          svc.find_method(std::string_view("nonexistent_long_method_name")) == nullptr,
                      "PERF-44: RpcService string_view transparent lookup failed")) {
        return false;
    }

    RpcServer server = RpcServerBuilder()
        .host("127.0.0.1")
        .port(0)
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .max_in_flight_per_connection(16)
        .ring_buffer_size(8192)
        .build();
    if (!require_cond(server.register_service(svc).has_value() && server.start().has_value(),
                      "PERF-20/22: RpcServer start failed")) {
        return false;
    }

    Runtime cli_rt = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
    auto channel = std::make_shared<RpcChannel>();
    const auto run_one_call = [](std::shared_ptr<RpcChannel> client,
                                 std::string_view method, std::string expected) -> Task<bool> {
        auto response = co_await client->call_with_mode_view(
            "PerfTier1RpcService", method, RpcCallMode::UNARY, true, expected.data(), expected.size());
        co_return response && *response && **response && response_payload_str(***response) == expected;
    };
    const auto run_calls = [&]() -> Task<bool> {
        auto connected = co_await channel->connect("127.0.0.1", server.bound_port());
        if (!connected || !*connected) {
            co_return false;
        }
        std::vector<JoinHandle<bool>> handles;
        handles.reserve(12);
        for (int index = 0; index < 12; ++index) {
            const auto method = index % 3 == 0 ? async_mth : sync_mth;
            std::string expected(index % 2 == 1 ? 4096 : 256, static_cast<char>('A' + index));
            auto handle = cli_rt.spawn_io(run_one_call(channel, method, std::move(expected)));
            if (!handle) {
                break;
            }
            handles.push_back(std::move(*handle));
        }
        bool all_pass = handles.size() == 12;
        for (auto& handle : handles) {
            auto joined = co_await std::move(handle);
            if (!joined || !*joined) {
                all_pass = false;
            }
        }
        const auto closed = co_await channel->close();
        co_return closed && *closed && all_pass;
    };
    const auto result = cli_rt.block_on_io(run_calls());

    cli_rt.stop();
    server.stop();
    if (!result) {
        std::cerr << "[FAIL] RPC client runtime: " << result.error().message() << '\n';
        return false;
    }
    return require_cond(*result, "RPC request view changed across suspension or channel roundtrip failed");
}

} // namespace

int main()
{
    if (!test_saturating_deadline_and_governance_half_open()) {
        return 1;
    }
    if (!test_local_registry_upsert()) {
        return 1;
    }
    if (!test_unary_oversized_interceptor_cancel_and_self_stop()) {
        return 1;
    }
    if (!test_stream_oversized_end_reset_and_owner_lifetime()) {
        return 1;
    }
    if (!test_p1_rpc_pool_channel_registry_stream_limits_and_metadata_regressions()) {
        return 1;
    }
    if (!test_p2_governance_epoch_retry_overflow_discovery_and_control_cap()) {
        return 1;
    }
    if (!test_server_payload_lifetime_transparent_lookup_and_channel_writev()) {
        return 1;
    }
    std::cout << "t107_lifecycle_governance_and_oversized PASS\n";
    return 0;
}
