#include <galay/cpp/galay-redis/async/conn_pool.h>
#include <galay/cpp/galay-redis/async/topology_client.h>
#include <galay/cpp/galay-redis/base/redis_config.h>
#include <galay/cpp/galay-redis/base/redis_error.h>
#include <galay/cpp/galay-redis/base/redis_value.h>
#include <galay/cpp/galay-redis/protoc/builder.h>
#include <galay/cpp/galay-redis/protoc/connection.h>
#include <galay/cpp/galay-redis/protoc/redis_protocol.h>
#include <galay/cpp/galay-redis/sync/redis_session.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <future>
#ifdef GALAY_SSL_FEATURE_ENABLED
#include <galay/cpp/galay-ssl/common/error.h>
#endif

#include <array>
#include <iostream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace galay::redis;
using namespace galay::redis::protocol;

namespace
{

template <typename T>
concept ExplicitClone = requires(const T& value) {
    { value.clone() } -> std::same_as<T>;
};

template <typename T>
constexpr bool move_only_v =
    !std::is_copy_constructible_v<T> &&
    !std::is_copy_assignable_v<T> &&
    std::is_move_constructible_v<T> &&
    std::is_move_assignable_v<T>;

static_assert(move_only_v<Connection>);
static_assert(move_only_v<RedisReply>);
static_assert(ExplicitClone<RedisReply>);
static_assert(move_only_v<RedisValue>);
static_assert(ExplicitClone<RedisValue>);
static_assert(move_only_v<RedisEncodedCommand>);
static_assert(ExplicitClone<RedisEncodedCommand>);
static_assert(move_only_v<RedisCommandBuilder>);
static_assert(ExplicitClone<RedisCommandBuilder>);
static_assert(move_only_v<PooledConnection>);
static_assert(move_only_v<RedisSession>);

#ifdef GALAY_SSL_FEATURE_ENABLED
static_assert(move_only_v<PooledRedissConnection>);
#endif

static_assert(std::is_copy_constructible_v<RedisSessionConfig>);
static_assert(std::is_copy_assignable_v<RedisSessionConfig>);
static_assert(std::is_copy_constructible_v<AsyncRedisConfig>);
static_assert(std::is_copy_assignable_v<AsyncRedisConfig>);
static_assert(std::is_copy_constructible_v<ConnectionPoolConfig>);
static_assert(std::is_copy_assignable_v<ConnectionPoolConfig>);
static_assert(std::is_copy_constructible_v<RedisConnectOptions>);
static_assert(std::is_copy_assignable_v<RedisConnectOptions>);
static_assert(std::is_copy_constructible_v<RedissClientConfig>);
static_assert(std::is_copy_assignable_v<RedissClientConfig>);
static_assert(std::is_copy_constructible_v<RedisTopologyRetryConfig>);
static_assert(std::is_copy_assignable_v<RedisTopologyRetryConfig>);
static_assert(std::is_copy_constructible_v<RedisTopologyRefreshConfig>);
static_assert(std::is_copy_assignable_v<RedisTopologyRefreshConfig>);
static_assert(std::is_copy_constructible_v<RedisTopologyStats>);
static_assert(std::is_copy_assignable_v<RedisTopologyStats>);
static_assert(std::is_copy_constructible_v<RedisNodeAddress>);
static_assert(std::is_copy_assignable_v<RedisNodeAddress>);
static_assert(std::is_copy_constructible_v<RedisClusterNodeAddress>);
static_assert(std::is_copy_assignable_v<RedisClusterNodeAddress>);
static_assert(std::is_copy_constructible_v<RedisCommandView>);
static_assert(std::is_copy_assignable_v<RedisCommandView>);
static_assert(std::is_copy_constructible_v<RedisBorrowedCommand>);
static_assert(std::is_copy_assignable_v<RedisBorrowedCommand>);
static_assert(std::is_copy_constructible_v<RespParser>);
static_assert(std::is_copy_assignable_v<RespParser>);
static_assert(std::is_copy_constructible_v<RespEncoder>);
static_assert(std::is_copy_assignable_v<RespEncoder>);
static_assert(std::is_copy_constructible_v<RedisError>);
static_assert(std::is_copy_assignable_v<RedisError>);
#ifdef GALAY_SSL_FEATURE_ENABLED
static_assert(std::is_constructible_v<RedisError, const galay::ssl::SslError&>);
#endif
static_assert(!std::is_copy_constructible_v<RedisConnectionPool>);
static_assert(!std::is_move_constructible_v<RedisConnectionPool>);

#ifdef GALAY_SSL_FEATURE_ENABLED
static_assert(std::is_copy_constructible_v<RedissConnectionPoolConfig>);
static_assert(std::is_copy_assignable_v<RedissConnectionPoolConfig>);
static_assert(!std::is_copy_constructible_v<RedissConnectionPool>);
static_assert(!std::is_move_constructible_v<RedissConnectionPool>);
#endif

RedisReply make_nested_reply()
{
    std::vector<RedisReply> inner;
    inner.emplace_back(RespType::BulkString, std::string("leaf"));

    std::vector<std::pair<RedisReply, RedisReply>> map_entries;
    map_entries.emplace_back(RedisReply(RespType::SimpleString, std::string("key")),
                             RedisReply(RespType::Array, std::move(inner)));

    std::vector<RedisReply> outer;
    outer.emplace_back(RespType::Map, std::move(map_entries));
    outer.emplace_back(RespType::Integer, int64_t{42});

    return RedisReply(RespType::Array, std::move(outer));
}

bool expect(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << "\n";
        return false;
    }
    return true;
}

bool test_redis_reply_clone()
{
    RedisReply original = make_nested_reply();
    RedisReply cloned = original.clone();
    RedisReply moved_original = std::move(original);
    if (!expect(original.is_null() && original.get_type() == RespType::Null,
                "moved-from RedisReply must be reset to RespType::Null")) {
        return false;
    }
    RedisReply move_assigned(RespType::Integer, int64_t{7});
    move_assigned = std::move(moved_original);
    if (!expect(moved_original.is_null() && moved_original.get_type() == RespType::Null,
                "move-assigned-from RedisReply must be reset to RespType::Null")) {
        return false;
    }
    moved_original = std::move(move_assigned);

    const auto& cloned_array = cloned.as_array();
    if (!expect(cloned_array.size() == 2, "cloned reply array size mismatch")) {
        return false;
    }
    if (!expect(cloned_array[1].as_integer() == 42, "cloned reply integer mismatch")) {
        return false;
    }

    const auto& cloned_map = cloned_array[0].as_map();
    if (!expect(cloned_map.size() == 1, "cloned reply map size mismatch")) {
        return false;
    }
    if (!expect(cloned_map[0].first.as_string() == "key", "cloned reply map key mismatch")) {
        return false;
    }
    if (!expect(cloned_map[0].second.as_array()[0].as_string() == "leaf",
                "cloned reply nested payload mismatch")) {
        return false;
    }
    return expect(moved_original.as_array().size() == 2, "moved reply lost payload");
}

bool test_redis_value_clone_and_conversions()
{
    RedisValue value(make_nested_reply());
    RedisValue cloned = value.clone();
    RedisValue moved = std::move(cloned);
    if (!expect(cloned.is_null(), "moved-from RedisValue must be reset to null")) {
        return false;
    }

    const std::vector<RedisValue> array = moved.to_array();
    if (!expect(array.size() == 2, "RedisValue clone array size mismatch")) {
        return false;
    }
    if (!expect(array[1].to_integer() == 42, "RedisValue clone integer mismatch")) {
        return false;
    }

    const std::map<std::string, RedisValue> map = array[0].to_map();
    auto it = map.find("key");
    if (!expect(it != map.end(), "RedisValue clone map key missing")) {
        return false;
    }
    const std::vector<RedisValue> nested = it->second.to_array();
    if (!expect(nested.size() == 1, "RedisValue clone nested array size mismatch")) {
        return false;
    }
    if (!expect(nested[0].to_string() == "leaf", "RedisValue clone nested payload mismatch")) {
        return false;
    }

    std::vector<RedisReply> set_items;
    set_items.emplace_back(RespType::BulkString, std::string("member"));
    RedisValue set_value(RedisReply(RespType::Set, std::move(set_items)));
    if (!expect(set_value.to_set()[0].to_string() == "member", "RedisValue set conversion mismatch")) {
        return false;
    }

    std::vector<RedisReply> push_items;
    push_items.emplace_back(RespType::SimpleString, std::string("message"));
    RedisValue push_value(RedisReply(RespType::Push, std::move(push_items)));
    if (!expect(push_value.to_push()[0].to_status() == "message", "RedisValue push conversion mismatch")) {
        return false;
    }

    return true;
}

bool test_redis_encoded_command_clone()
{
    RedisEncodedCommand command;
    command.encoded = "*1\r\n$4\r\nPING\r\n";
    command.expected_replies = 3;

    RedisEncodedCommand cloned = command.clone();
    command.encoded = "changed";
    command.expected_replies = 1;

    if (!expect(cloned.encoded == "*1\r\n$4\r\nPING\r\n", "encoded command clone payload mismatch")) {
        return false;
    }
    if (!expect(cloned.expected_replies == 3, "encoded command clone reply count mismatch")) {
        return false;
    }

    RedisEncodedCommand moved = std::move(cloned);
    return expect(moved.expected_replies == 3, "encoded command move reply count mismatch");
}

bool test_redis_command_builder_clone_and_move_rebuild_views()
{
    RedisCommandBuilder builder;
    const std::array<std::string_view, 2> args{"alpha-key", "alpha-value"};
    builder.append("SET", args);
    const auto cached_before_clone = builder.commands();
    if (!expect(cached_before_clone.size() == 1, "builder cached command count mismatch")) {
        return false;
    }

    RedisCommandBuilder cloned = builder.clone();
    builder.clear();

    const auto cloned_views = cloned.commands();
    if (!expect(cloned_views.size() == 1, "builder clone command count mismatch")) {
        return false;
    }
    if (!expect(cloned_views[0].command == "SET", "builder clone command mismatch")) {
        return false;
    }
    if (!expect(cloned_views[0].args.size() == 2, "builder clone arg count mismatch")) {
        return false;
    }
    if (!expect(cloned_views[0].args[0] == "alpha-key", "builder clone first arg mismatch")) {
        return false;
    }
    if (!expect(cloned_views[0].encoded == cloned.encoded(), "builder clone encoded view mismatch")) {
        return false;
    }

    RedisCommandBuilder moved = std::move(cloned);
    const auto moved_views = moved.commands();
    if (!expect(moved_views.size() == 1, "builder move command count mismatch")) {
        return false;
    }
    if (!expect(moved_views[0].args[1] == "alpha-value", "builder move second arg mismatch")) {
        return false;
    }
    return expect(moved_views[0].encoded == moved.encoded(), "builder move encoded view mismatch");
}

bool test_resp_parser_copy_and_move_state()
{
    // REDIS-R1-07: copy preserves m_max_aggregate_elements
    RespParser configured;
    configured.set_max_aggregate_elements(2);

    RespParser copied_ctor(configured);
    RespParser copied_assign;
    copied_assign = configured;

    const std::string three_elems = "*3\r\n:1\r\n:2\r\n:3\r\n";
    auto r1 = copied_ctor.parse(three_elems.data(), three_elems.size());
    auto r2 = copied_assign.parse(three_elems.data(), three_elems.size());
    if (!expect(!r1 && r1.error() == ParseError::kInvalidLength,
                "RespParser copy ctor lost m_max_aggregate_elements")) {
        return false;
    }
    if (!expect(!r2 && r2.error() == ParseError::kInvalidLength,
                "RespParser copy assign lost m_max_aggregate_elements")) {
        return false;
    }

    // Move-ctor & move-assign reset pending incremental state on moved-from parser
    const std::array<std::pair<std::string_view, std::string_view>, 4> split_frames{{
        {"$5\r\nhe", "llo\r\n"},
        {"$?\r\n;2\r\nhi\r\n", ";0\r\n"},
        {"*2\r\n:1\r\n", ":2\r\n"},
        {"|1\r\n+a\r\n:1\r\n", "+OK\r\n"},
    }};
    for (const auto& [part1, part2] : split_frames) {
        RespParser p1;
        RedisReply reply;
        auto inc1 = p1.parse_incremental(part1.data(), part1.size(), &reply);
        if (part1[0] == '|') {
            // Attribute frame completes immediately; test incomplete attribute instead
            const std::string_view attr_part1 = "|1\r\n+a\r\n";
            const std::string_view attr_part2 = ":1\r\n+OK\r\n";
            p1.reset();
            inc1 = p1.parse_incremental(attr_part1.data(), attr_part1.size(), &reply);
            if (!expect(inc1.state == IncrementalParseState::kIncomplete && p1.has_pending_state(),
                        "expected pending state for split attribute")) {
                return false;
            }
            RespParser moved_ctor(std::move(p1));
            if (!expect(!p1.has_pending_state(), "moved-from parser still has_pending_state (attr)")) {
                return false;
            }
            auto inc2 = moved_ctor.parse_incremental(attr_part2.data(), attr_part2.size(), &reply);
            if (!expect(inc2.state == IncrementalParseState::kComplete,
                        "moved-to parser failed to finish split attribute")) {
                return false;
            }
            continue;
        }
        if (!expect(inc1.state == IncrementalParseState::kIncomplete && p1.has_pending_state(),
                    "expected pending state before move")) {
            return false;
        }

        RespParser moved_ctor(std::move(p1));
        if (!expect(!p1.has_pending_state(), "moved-from parser still has_pending_state after move ctor")) {
            return false;
        }
        RedisReply fresh_reply;
        auto fresh = p1.parse_incremental("+OK\r\n", 5, &fresh_reply);
        if (!expect(fresh.state == IncrementalParseState::kComplete && fresh_reply.as_string() == "OK",
                    "moved-from parser failed to parse fresh frame")) {
            return false;
        }

        RespParser moved_assign;
        moved_assign = std::move(moved_ctor);
        if (!expect(!moved_ctor.has_pending_state(),
                    "moved-from parser still has_pending_state after move assign")) {
            return false;
        }
        auto inc2 = moved_assign.parse_incremental(part2.data(), part2.size(), &reply);
        if (!expect(inc2.state == IncrementalParseState::kComplete,
                    "moved-to parser failed to finish split frame")) {
            return false;
        }
    }

    return true;
}

galay::kernel::Task<void> run_moved_from_async_contract(
    galay::kernel::IOScheduler* scheduler,
    std::promise<bool>* result_promise)
{
    bool ok = true;

    // REDIS-R1-05: RedisClient move resets dirty state & m_socket_used on moved-from object
    {
        RedisClient src(scheduler);
        src.set_push_handler([](RedisValue) {});
        src.state_tracker().in_transaction = true;
        src.state_tracker().watched = true;
        src.state_tracker().subscribed_channels.insert("ch1");
        (void)src.ring_buffer().try_write_batch("partial");
        RedisReply tmp_reply;
        (void)src.parser().parse_incremental("$5\r\nhe", 6, &tmp_reply);
        if (!src.is_dirty()) {
            std::cerr << "expected src RedisClient to be dirty before move\n";
            ok = false;
        }

        RedisClient dst(std::move(src));
        if (!src.is_closed() || src.is_connected() || src.is_dirty() ||
            src.has_active_socket() || static_cast<bool>(src.push_handler())) {
            std::cerr << "moved-from RedisClient (ctor) did not reset state\n";
            ok = false;
        }

        RedisClient dst2(scheduler);
        dst2 = std::move(dst);
        if (!dst.is_closed() || dst.is_connected() || dst.is_dirty() ||
            dst.has_active_socket() || static_cast<bool>(dst.push_handler())) {
            std::cerr << "moved-from RedisClient (assign) did not reset state\n";
            ok = false;
        }
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    // REDIS-R1-05: moved-from RedissClient async_config() & tls_config() null-safe
    {
        RedissClient src(scheduler);
        RedissClient dst(std::move(src));
        (void)dst;
        const auto& cfg = src.async_config();
        const auto& tls = src.tls_config();
        if (cfg.buffer_size == 0 || tls.verify_depth < 0) {
            std::cerr << "moved-from RedissClient returned invalid default config\n";
            ok = false;
        }
    }
#endif

    // REDIS-R1-06: moved-from RedisMasterSlaveClient & RedisClusterClient null-safety
    {
        RedisMasterSlaveClient ms_src(scheduler);
        RedisMasterSlaveClient ms_dst(std::move(ms_src));
        (void)ms_dst;

        if (ms_src.replica_count() != 0 || ms_src.replica(0).has_value()) {
            std::cerr << "moved-from MasterSlaveClient replica query failed\n";
            ok = false;
        }
        (void)ms_src.get_stats();
        ms_src.set_auto_retry_attempts(3);
        ms_src.set_sentinel_master_name("mymaster");

        RedisNodeAddress addr;
        addr.host = "127.0.0.1";
        addr.port = 6379;
        auto c1 = co_await ms_src.connect_master(addr);
        auto c2 = co_await ms_src.add_replica(addr);
        auto c3 = co_await ms_src.add_sentinel(addr);
        auto e1 = co_await ms_src.execute("PING", std::initializer_list<std::string_view>{});
        const std::array<RedisCommandView, 1> batch_cmds{
            RedisCommandView{"PING", {}, "*1\r\n$4\r\nPING\r\n"}
        };
        auto b1 = co_await ms_src.batch(batch_cmds);
        auto r1 = co_await ms_src.refresh_from_sentinel();
        if (c1 || c1.error().type() != RedisErrorType::kInternal ||
            c2 || c2.error().type() != RedisErrorType::kInternal ||
            c3 || c3.error().type() != RedisErrorType::kInternal ||
            !e1 || e1->has_value() || e1->error().type() != RedisErrorType::kInternal ||
            !b1 || b1->has_value() || b1->error().type() != RedisErrorType::kInternal ||
            !r1 || r1->has_value() || r1->error().type() != RedisErrorType::kInternal) {
            std::cerr << "moved-from MasterSlaveClient operations did not return kInternal\n";
            ok = false;
        }
        // master() lazily restores m_state
        auto& restored_master = ms_src.master();
        if (restored_master.is_connected()) {
            std::cerr << "restored master should not be connected\n";
            ok = false;
        }
    }

    {
        RedisClusterClient cl_src(scheduler);
        RedisClusterClient cl_dst(std::move(cl_src));
        (void)cl_dst;

        if (cl_src.node_count() != 0 || cl_src.node(0).has_value()) {
            std::cerr << "moved-from ClusterClient node query failed\n";
            ok = false;
        }
        (void)cl_src.get_stats();
        cl_src.set_slot_range(0, 0, 100);
        cl_src.set_auto_refresh_interval(std::chrono::milliseconds(1000));
        cl_src.set_auto_retry_attempts(3);

        RedisClusterNodeAddress addr;
        addr.host = "127.0.0.1";
        addr.port = 7000;
        auto a1 = co_await cl_src.add_node(addr);
        auto e1 = co_await cl_src.execute("GET", std::initializer_list<std::string_view>{"k"});
        const std::array<RedisCommandView, 1> batch_cmds{
            RedisCommandView{"PING", {}, "*1\r\n$4\r\nPING\r\n"}
        };
        auto b1 = co_await cl_src.batch(batch_cmds, "k");
        auto r1 = co_await cl_src.refresh_slots();
        if (a1 || a1.error().type() != RedisErrorType::kInternal ||
            !e1 || e1->has_value() || e1->error().type() != RedisErrorType::kInternal ||
            !b1 || b1->has_value() || b1->error().type() != RedisErrorType::kInternal ||
            !r1 || r1->has_value() || r1->error().type() != RedisErrorType::kInternal) {
            std::cerr << "moved-from ClusterClient operations did not return kInternal\n";
            ok = false;
        }
    }

    result_promise->set_value(ok);
    co_return;
}

bool test_moved_from_clients_and_topologies()
{
    using namespace galay::kernel;
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!runtime.start()) {
        std::cerr << "failed to start runtime in t27\n";
        return false;
    }
    auto* scheduler = runtime.get_next_io_scheduler();
    std::promise<bool> promise;
    auto future = promise.get_future();
    const bool scheduled = schedule_task(scheduler, run_moved_from_async_contract(scheduler, &promise));
    bool ok = false;
    if (scheduled && future.wait_for(std::chrono::seconds(5)) == std::future_status::ready) {
        ok = future.get();
    }
    runtime.stop();
    return ok;
}

} // namespace

int main()
{
    if (!test_redis_reply_clone()) {
        return 1;
    }
    if (!test_redis_value_clone_and_conversions()) {
        return 1;
    }
    if (!test_redis_encoded_command_clone()) {
        return 1;
    }
    if (!test_redis_command_builder_clone_and_move_rebuild_views()) {
        return 1;
    }
    if (!test_resp_parser_copy_and_move_state()) {
        return 1;
    }
    if (!test_moved_from_clients_and_topologies()) {
        return 1;
    }

    std::cout << "T27-MoveCloneContract PASS\n";
    return 0;
}
