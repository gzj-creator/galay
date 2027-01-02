#include <galay/cpp/galay-redis/protoc/redis_protocol.h>
#include <galay/cpp/galay-redis/protoc/builder.h>
#include <galay/cpp/galay-redis/base/redis_value.h>
#include <galay/cpp/galay-redis/async/client.h>
#include <galay/cpp/galay-redis/async/topology_client.h>
#include <galay/cpp/galay-kernel/core/runtime.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>

using namespace galay::redis::protocol;

namespace
{

bool expect_parse_error(std::string_view input, ParseError expected, const char* label)
{
    RespParser parser;
    auto parsed = parser.parse(input.data(), input.size());
    if (parsed) {
        std::cerr << label << " parsed unexpectedly\n";
        return false;
    }
    if (parsed.error() != expected) {
        std::cerr << label << " expected error " << static_cast<int>(expected)
                  << " got " << static_cast<int>(parsed.error()) << "\n";
        return false;
    }
    return true;
}

bool expect_fast_parse_error(std::string_view input, ParseError expected, const char* label)
{
    RespParser parser;
    RedisReply reply;
    auto parsed = parser.parse_fast(input.data(), input.size(), &reply);
    if (parsed) {
        std::cerr << label << " parsed unexpectedly\n";
        return false;
    }
    if (parsed.error() != expected) {
        std::cerr << label << " expected error " << static_cast<int>(expected)
                  << " got " << static_cast<int>(parsed.error()) << "\n";
        return false;
    }
    return true;
}

bool expect_owned_string_reply(std::string input,
                            RespType expected_type,
                            const std::string& expected,
                            const char* label)
{
    RespParser parser;
    RedisReply reply;
    auto parsed = parser.parse_fast(input.data(), input.size(), &reply);
    if (!parsed) {
        std::cerr << label << " parse failed with " << static_cast<int>(parsed.error()) << "\n";
        return false;
    }
    if (parsed.value() != input.size()) {
        std::cerr << label << " consumed " << parsed.value() << " of " << input.size() << "\n";
        return false;
    }
    if (reply.get_type() != expected_type) {
        std::cerr << label << " returned unexpected type\n";
        return false;
    }

    std::fill(input.begin(), input.end(), '?');
    const std::string value = reply.as_string();
    if (value != expected) {
        std::cerr << label << " did not preserve owned string payload\n";
        return false;
    }
    return true;
}

std::optional<std::string> read_file(const std::filesystem::path& path)
{
    std::ifstream input(path);
    if (!input) {
        std::cerr << "failed to open " << path << "\n";
        return std::nullopt;
    }

    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

std::filesystem::path repo_root()
{
    std::filesystem::path file = __FILE__;
    return file.parent_path().parent_path().parent_path().parent_path();
}

std::optional<std::string> body_after(const std::string& text, const std::string& signature)
{
    const auto signature_pos = text.find(signature);
    if (signature_pos == std::string::npos) {
        std::cerr << "missing source boundary signature: " << signature << "\n";
        return std::nullopt;
    }

    const auto open_pos = text.find('{', signature_pos);
    if (open_pos == std::string::npos) {
        std::cerr << "missing source boundary body: " << signature << "\n";
        return std::nullopt;
    }

    size_t depth = 0;
    for (size_t i = open_pos; i < text.size(); ++i) {
        if (text[i] == '{') {
            ++depth;
        } else if (text[i] == '}') {
            --depth;
            if (depth == 0) {
                return text.substr(open_pos, i - open_pos + 1);
            }
        }
    }

    std::cerr << "unterminated source boundary body: " << signature << "\n";
    return std::nullopt;
}

bool contains(const std::string& text, const std::string& needle)
{
    return text.find(needle) != std::string::npos;
}

bool test_string_reply_ownership()
{
    const std::string simple_payload(64, 's');
    const std::string simple_input = std::string("+") + simple_payload + "\r\n";
    if (!expect_owned_string_reply(simple_input,
                                RespType::SimpleString,
                                simple_payload,
                                "simple string ownership")) {
        return false;
    }

    const char bulk_raw[] = {
        '$', '6', '\r', '\n', 'f', 'o', '\0', 'b', 'a', 'r', '\r', '\n'
    };
    const std::string bulk_input(bulk_raw, sizeof(bulk_raw));
    const std::string bulk_payload(bulk_raw + 4, 6);
    if (!expect_owned_string_reply(bulk_input,
                                RespType::BulkString,
                                bulk_payload,
                                "bulk string ownership")) {
        return false;
    }

    return true;
}

bool test_string_parse_errors()
{
    if (!expect_fast_parse_error("+QUEUED", ParseError::kIncomplete, "simple string missing crlf")) {
        return false;
    }
    if (!expect_fast_parse_error("$3\r\nab\r\n", ParseError::kIncomplete, "bulk string truncated payload")) {
        return false;
    }
    if (!expect_fast_parse_error("$3\r\nabcxx", ParseError::kInvalidFormat, "bulk string invalid trailer")) {
        return false;
    }
    if (!expect_fast_parse_error("$-2\r\n", ParseError::kInvalidLength, "bulk string invalid negative length")) {
        return false;
    }
    {
        RespParser empty_parser;
        RedisReply empty_reply;
        auto empty_fast = empty_parser.parse_fast("+\r\n\r\n", 5, &empty_reply);
        if (!empty_fast || *empty_fast != 3 ||
            empty_reply.get_type() != RespType::SimpleString ||
            !empty_reply.as_string().empty()) {
            std::cerr << "5-byte simple string empty +\\r\\n\\r\\n must consume 3 bytes instead of 5\n";
            return false;
        }
    }
    if (!expect_fast_parse_error("+\ra\r\n", ParseError::kInvalidFormat, "5-byte simple string embedded cr fast path") ||
        !expect_parse_error("+\ra\r\n", ParseError::kInvalidFormat, "5-byte simple string embedded cr slow path") ||
        !expect_fast_parse_error("+a\rb\r\n", ParseError::kInvalidFormat, "simple string bare CR") ||
        !expect_fast_parse_error("-ERR\nbad\r\n", ParseError::kInvalidFormat, "error bare LF")) {
        return false;
    }

    RespParser parser;
    auto parsed = parser.parse_fast("+OK\r\n", 5, nullptr);
    if (parsed) {
        std::cerr << "parseFast null output parsed unexpectedly\n";
        return false;
    }
    if (parsed.error() != ParseError::kInvalidFormat) {
        std::cerr << "parseFast null output returned unexpected error\n";
        return false;
    }

    RedisReply null_data_reply;
    auto null_nonzero = parser.parse_fast(nullptr, 5, &null_data_reply);
    if (null_nonzero || null_nonzero.error() != ParseError::kInvalidFormat) {
        std::cerr << "parse_fast(nullptr, 5, &reply) must return kInvalidFormat\n";
        return false;
    }
    auto null_zero = parser.parse_fast(nullptr, 0, &null_data_reply);
    if (null_zero || null_zero.error() != ParseError::kIncomplete) {
        std::cerr << "parse_fast(nullptr, 0, &reply) must return kIncomplete\n";
        return false;
    }

    return true;
}

bool test_bulk_length_boundaries()
{
    if (!expect_parse_error("$5\r\nabc\r\n", ParseError::kIncomplete, "bulk len greater than remaining")) {
        return false;
    }
    if (!expect_parse_error("$9223372036854775807\r\nx\r\n",
                          ParseError::kInvalidLength,
                          "bulk len far above upper bound")) {
        return false;
    }
    if (!expect_parse_error("$536870913\r\n", ParseError::kInvalidLength, "bulk len upper bound")) {
        return false;
    }
    return true;
}

bool test_aggregate_length_boundaries()
{
    if (!expect_parse_error("*536870913\r\n", ParseError::kInvalidLength, "array len upper bound")) {
        return false;
    }
    if (!expect_parse_error("%268435457\r\n", ParseError::kInvalidLength, "map len upper bound")) {
        return false;
    }
    if (!expect_parse_error("~536870913\r\n", ParseError::kInvalidLength, "set len upper bound")) {
        return false;
    }
    if (!expect_parse_error("*2\r\n:1\r\n", ParseError::kIncomplete, "array len greater than remaining")) {
        return false;
    }
    if (!expect_parse_error("%1\r\n+key\r\n", ParseError::kIncomplete, "map value missing")) {
        return false;
    }
    if (!expect_parse_error("~2\r\n+a\r\n", ParseError::kIncomplete, "set len greater than remaining")) {
        return false;
    }
    // Huge valid aggregate counts with no elements must return kIncomplete without 34 GB reserve OOM
    if (!expect_fast_parse_error("*536870912\r\n", ParseError::kIncomplete, "huge array reserve cap fast") ||
        !expect_parse_error("*536870912\r\n", ParseError::kIncomplete, "huge array reserve cap slow") ||
        !expect_fast_parse_error("%268435456\r\n", ParseError::kIncomplete, "huge map reserve cap fast") ||
        !expect_fast_parse_error("|268435456\r\n", ParseError::kIncomplete, "huge attr reserve cap fast")) {
        return false;
    }

    std::string deep_resp;
    for (size_t i = 0; i <= RespParser::kMaxRespDepth; ++i) {
        deep_resp.append("*1\r\n");
    }
    deep_resp.append(":1\r\n");
    if (!expect_fast_parse_error(deep_resp, ParseError::kInvalidFormat, "excessive RESP nesting fast") ||
        !expect_parse_error(deep_resp, ParseError::kInvalidFormat, "excessive RESP nesting slow")) {
        return false;
    }
    return true;
}

bool test_double_parse_boundaries()
{
    RespParser parser;
    RedisReply reply;
    const std::string input = ",1.25\r\n";
    auto parsed = parser.parse_fast(input.data(), input.size(), &reply);
    if (!parsed) {
        std::cerr << "double parse failed with " << static_cast<int>(parsed.error()) << "\n";
        return false;
    }
    if (reply.get_type() != RespType::Double || reply.as_double() != 1.25) {
        std::cerr << "double parse returned wrong value\n";
        return false;
    }
    if (!expect_fast_parse_error(",1.2x\r\n", ParseError::kInvalidFormat, "double trailing garbage")) {
        return false;
    }
    if (!expect_fast_parse_error(",1e999999\r\n", ParseError::kInvalidFormat, "double out of range")) {
        return false;
    }

    const auto protocol_source = read_file(repo_root() / "src/cpp/galay-redis/protoc/redis_protocol.cc");
    if (!protocol_source) {
        return false;
    }
    const auto double_body = body_after(*protocol_source, "RespParser::parse_double_fast");
    if (!double_body) {
        return false;
    }
    for (const auto* forbidden : {"std::stod", "try", "catch", "std::string str"}) {
        if (contains(*double_body, forbidden)) {
            std::cerr << "RESP double parser hot path must use explicit parse errors, not "
                      << forbidden << "\n";
            return false;
        }
    }
    return true;
}

bool test_resp3_wire_types()
{
    RespParser parser;
    auto parse_value = [&](std::string_view wire) -> std::optional<galay::redis::RedisValue> {
        RedisReply reply;
        auto res = parser.parse_fast(wire.data(), wire.size(), &reply);
        if (!res || *res != wire.size()) {
            return std::nullopt;
        }
        return galay::redis::RedisValue(std::move(reply));
    };

    // RESP3 Null: _\r\n
    auto null_val = parse_value("_\r\n");
    if (!null_val || !null_val->is_null()) {
        std::cerr << "RESP3 null failed\n";
        return false;
    }
    if (!expect_fast_parse_error("_x\r\n", ParseError::kInvalidFormat, "RESP3 null invalid trailer") ||
        !expect_fast_parse_error("_\r", ParseError::kIncomplete, "RESP3 null truncated")) {
        return false;
    }

    // RESP3 BlobError: !<len>\r\n<msg>\r\n
    auto blob_err = parse_value("!11\r\nSYNTAX fail\r\n");
    if (!blob_err || !blob_err->is_error() || !blob_err->get_reply().is_blob_error() ||
        blob_err->to_error() != "SYNTAX fail") {
        std::cerr << "RESP3 blob error failed\n";
        return false;
    }
    if (!expect_fast_parse_error("!-1\r\n", ParseError::kInvalidLength, "RESP3 blob error negative length")) {
        return false;
    }

    // RESP3 Push: ><len>\r\n...
    auto push_val = parse_value(">2\r\n+pubsub\r\n$5\r\nhello\r\n");
    if (!push_val || !push_val->is_push() || push_val->is_array()) {
        std::cerr << "RESP3 push type classification failed\n";
        return false;
    }
    auto push_items = std::move(*push_val).to_push();
    if (push_items.size() != 2 || push_items[0].to_status() != "pubsub" ||
        push_items[1].to_string() != "hello") {
        std::cerr << "RESP3 push elements failed\n";
        return false;
    }
    if (!expect_fast_parse_error(">-1\r\n", ParseError::kInvalidLength, "RESP3 push negative length")) {
        return false;
    }

    // RESP3 VerbatimString: =<len>\r\ntxt:payload\r\n
    auto verb_val = parse_value("=11\r\ntxt:payload\r\n");
    if (!verb_val || !verb_val->is_verb() || verb_val->is_string() ||
        verb_val->to_verb() != "txt:payload") {
        std::cerr << "RESP3 verbatim string failed\n";
        return false;
    }

    // RESP3 BigNumber: (<digits>\r\n
    auto big_val = parse_value("(3492890328409238509324850943850943825024385\r\n");
    if (!big_val || !big_val->is_big_number() || big_val->is_status() ||
        big_val->to_big_number() != "3492890328409238509324850943850943825024385") {
        std::cerr << "RESP3 big number failed\n";
        return false;
    }

    // RESP3 Attribute: |<pairs>\r\n... attached to following reply value
    {
        std::vector<std::pair<RedisReply, RedisReply>> raw_attr_entries;
        raw_attr_entries.emplace_back(
            RedisReply(RespType::SimpleString, std::string("key-popularity")),
            RedisReply(RespType::Double, 0.75));
        galay::redis::RedisValue direct_attr(
            RedisReply(RespType::Attribute, std::move(raw_attr_entries)));
        if (!direct_attr.is_attr() || direct_attr.is_map()) {
            std::cerr << "RESP3 attribute classification failed\n";
            return false;
        }
        auto attr_map = direct_attr.to_map();
        if (attr_map.size() != 1 || attr_map.at("key-popularity").to_double() != 0.75) {
            std::cerr << "RESP3 attribute map extraction failed\n";
            return false;
        }
    }
    if (!expect_fast_parse_error("|1\r\n+key-popularity\r\n,0.75\r\n",
                                 ParseError::kIncomplete,
                                 "RESP3 attribute without attached value")) {
        return false;
    }
    auto attr_attached = parse_value("|1\r\n+key-popularity\r\n,0.75\r\n+OK\r\n");
    if (!attr_attached || !attr_attached->is_status() || attr_attached->to_status() != "OK") {
        std::cerr << "RESP3 attribute attached simple string failed\n";
        return false;
    }

    // Nested RESP3 Attributes inside Array, Map, Set, and Push must not consume aggregate slots
    auto nested_arr = parse_value(
        "*2\r\n|1\r\n+ttl\r\n:100\r\n$3\r\nfoo\r\n|1\r\n+hot\r\n#t\r\n$3\r\nbar\r\n");
    if (!nested_arr || !nested_arr->is_array()) {
        std::cerr << "RESP3 nested attribute inside array failed\n";
        return false;
    }
    auto nested_arr_items = nested_arr->to_array();
    if (nested_arr_items.size() != 2 ||
        nested_arr_items[0].to_string() != "foo" ||
        nested_arr_items[1].to_string() != "bar") {
        std::cerr << "RESP3 nested attribute array elements desynchronized\n";
        return false;
    }

    auto nested_map = parse_value(
        "%1\r\n|1\r\n+km\r\n:1\r\n+alpha\r\n|1\r\n+vm\r\n:2\r\n:99\r\n");
    if (!nested_map || !nested_map->is_map()) {
        std::cerr << "RESP3 nested attribute inside map failed\n";
        return false;
    }
    auto nested_map_items = nested_map->to_map();
    if (nested_map_items.size() != 1 || nested_map_items.at("alpha").to_integer() != 99) {
        std::cerr << "RESP3 nested attribute map entries desynchronized\n";
        return false;
    }

    auto nested_set = parse_value("~2\r\n|1\r\n+sm\r\n:1\r\n+s1\r\n+s2\r\n");
    if (!nested_set || !nested_set->is_set() || nested_set->to_set().size() != 2 ||
        nested_set->to_set()[0].to_status() != "s1" ||
        nested_set->to_set()[1].to_status() != "s2") {
        std::cerr << "RESP3 nested attribute inside set failed\n";
        return false;
    }

    auto multi_attr = parse_value("|0\r\n|0\r\n:7\r\n");
    if (!multi_attr || !multi_attr->is_integer() || multi_attr->to_integer() != 7) {
        std::cerr << "RESP3 consecutive attributes within bound failed\n";
        return false;
    }
    std::string excessive_attrs;
    for (int i = 0; i < 17; ++i) {
        excessive_attrs.append("|0\r\n");
    }
    excessive_attrs.append(":7\r\n");
    if (!expect_fast_parse_error(excessive_attrs,
                                 ParseError::kInvalidFormat,
                                 "RESP3 excessive consecutive attributes")) {
        return false;
    }
    if (!expect_fast_parse_error("|-1\r\n", ParseError::kInvalidLength, "RESP3 attribute negative length")) {
        return false;
    }
    if (!expect_fast_parse_error("(\r\n", ParseError::kInvalidFormat, "RESP3 big number empty") ||
        !expect_fast_parse_error("(+\r\n", ParseError::kInvalidFormat, "RESP3 big number sign only") ||
        !expect_fast_parse_error("(-12a\r\n", ParseError::kInvalidFormat, "RESP3 big number non-digit") ||
        !expect_parse_error("(-12a\r\n", ParseError::kInvalidFormat, "RESP3 big number non-digit slow")) {
        return false;
    }
    auto neg_big = parse_value("(-98765432109876543210\r\n");
    if (!neg_big || !neg_big->is_big_number() || neg_big->to_big_number() != "-98765432109876543210") {
        std::cerr << "RESP3 signed big number failed\n";
        return false;
    }
    if (!expect_fast_parse_error("=3\r\ntxt\r\n", ParseError::kInvalidFormat, "RESP3 verbatim short") ||
        !expect_fast_parse_error("=4\r\ntxtX\r\n", ParseError::kInvalidFormat, "RESP3 verbatim missing colon") ||
        !expect_parse_error("=4\r\ntxtX\r\n", ParseError::kInvalidFormat, "RESP3 verbatim missing colon slow")) {
        return false;
    }

    return true;
}

galay::kernel::Task<bool> run_async_hello3_connect_task(
    galay::kernel::IOScheduler* scheduler,
    uint16_t port)
{
    galay::redis::RedisClient client(scheduler);
    galay::redis::RedisConnectOptions opts;
    opts.username = "alice";
    opts.password = "secret";
    opts.db_index = 2;
    opts.version = 3;
    auto connected = co_await client.connect("127.0.0.1", port, std::move(opts));
    auto closed = co_await client.close();
    co_return connected.has_value() && (closed.has_value() || client.is_closed());
}

galay::kernel::Task<bool> run_async_resp3_attr_push_task(
    galay::kernel::IOScheduler* scheduler,
    uint16_t port)
{
    // 1) Attribute + unsolicited Push skipped during pipeline reply pairing
    galay::redis::RedisClient client(scheduler);
    int push_count = 0;
    client.set_push_handler([&](galay::redis::RedisValue val) {
        if (val.is_push()) {
            ++push_count;
        }
    });
    auto conn = co_await client.connect("127.0.0.1", port);
    if (!conn.has_value()) {
        if (auto closed = co_await client.close(); !closed && !client.is_closed()) {
            co_return false;
        }
        co_return false;
    }
    galay::redis::RedisCommandBuilder builder;
    builder.append("PING").append("GET", std::array<std::string_view, 1>{"k1"});
    auto pipe_res = co_await client.batch(builder.commands());
    if (auto closed = co_await client.close(); !closed && !client.is_closed()) {
        co_return false;
    }
    if (!pipe_res || !pipe_res->has_value() || pipe_res->value().size() != 2 ||
        pipe_res->value()[0].to_status() != "PONG" ||
        pipe_res->value()[1].to_string() != "v1" ||
        push_count != 1) {
        co_return false;
    }

    // 2) ReplicaOnly with 0 replicas in batch(..., true) returns kConnection error (no null deref)
    auto replica_only_ms = galay::redis::RedisMasterSlaveClientBuilder()
        .scheduler(scheduler)
        .read_policy(galay::redis::RedisReadPolicy::ReplicaOnly)
        .build();
    auto empty_replica_batch = co_await replica_only_ms.batch(builder.commands(), true);
    if (!empty_replica_batch || empty_replica_batch->has_value() ||
        empty_replica_batch->error().type() != galay::redis::RedisErrorType::kConnection) {
        co_return false;
    }

    // 3) connect_master marks master connected so first execute() does not double-connect
    auto ms = galay::redis::RedisMasterSlaveClientBuilder()
        .scheduler(scheduler)
        .build();
    galay::redis::RedisNodeAddress master_addr;
    master_addr.host = "127.0.0.1";
    master_addr.port = port;
    auto mconn = co_await ms.connect_master(master_addr);
    if (!mconn.has_value()) {
        co_return false;
    }
    auto exec_res = co_await ms.execute("PING", {}, false, false);
    auto master_closed = co_await ms.master().close();
    co_return (master_closed.has_value() || ms.master().is_closed()) &&
              exec_res.has_value() &&
              exec_res->has_value() &&
              exec_res->value().size() == 1 &&
              exec_res->value()[0].to_status() == "PONG";
}

galay::kernel::Task<bool> run_nested_attr_taint_reconnect_task(
    galay::kernel::IOScheduler* scheduler,
    uint16_t port)
{
    galay::redis::RedisClient client(scheduler);
    galay::redis::RedisCommandBuilder builder;
    const std::string raw_ping = "*1\r\n$4\r\nPING\r\n";
    galay::redis::RedisBorrowedCommand borrowed_ping(raw_ping, 1);

    std::vector<galay::redis::RedisValue> reusable_out;
    reusable_out.reserve(4);
    reusable_out.emplace_back();
    const galay::redis::RedisValue* const initial_out_ptr = reusable_out.data();

    // Unconnected client must reject all exchange entry points with kConnectionClosed
    auto pre_cmd = co_await client.command(builder.ping());
    auto pre_borrowed = co_await client.command(borrowed_ping);
    auto pre_borrowed_out = co_await client.command(borrowed_ping, reusable_out);
    const bool cleared_on_pre_cmd = reusable_out.empty() && reusable_out.data() == initial_out_ptr;
    auto pre_recv = co_await client.receive(1);
    builder.clear();
    builder.append("PING");
    auto pre_batch = co_await client.batch(builder.commands());
    auto pre_batch_borrowed = co_await client.batch(raw_ping, 1);
    reusable_out.emplace_back();
    auto pre_batch_borrowed_out = co_await client.batch(raw_ping, 1, reusable_out);
    const bool cleared_on_pre_batch = reusable_out.empty() && reusable_out.data() == initial_out_ptr;
    if (!cleared_on_pre_cmd || !cleared_on_pre_batch ||
        pre_cmd || pre_cmd.error().type() != galay::redis::RedisErrorType::kConnectionClosed ||
        pre_borrowed || pre_borrowed.error().type() != galay::redis::RedisErrorType::kConnectionClosed ||
        pre_borrowed_out || pre_borrowed_out.error().type() != galay::redis::RedisErrorType::kConnectionClosed ||
        pre_recv || pre_recv.error().type() != galay::redis::RedisErrorType::kConnectionClosed ||
        pre_batch || pre_batch.error().type() != galay::redis::RedisErrorType::kConnectionClosed ||
        pre_batch_borrowed || pre_batch_borrowed.error().type() != galay::redis::RedisErrorType::kConnectionClosed ||
        pre_batch_borrowed_out || pre_batch_borrowed_out.error().type() != galay::redis::RedisErrorType::kConnectionClosed) {
        co_return false;
    }

    auto conn1 = co_await client.connect("127.0.0.1", port);
    if (!conn1) {
        co_return false;
    }

    builder.clear();
    builder.append("LRANGE", std::array<std::string_view, 3>{"list", "0", "-1"});
    builder.append("PING");
    auto nested_pipe = co_await client.batch(builder.commands());
    if (!nested_pipe || !nested_pipe->has_value() || nested_pipe->value().size() != 2) {
        co_return false;
    }
    const auto elems = nested_pipe->value()[0].to_array();
    if (elems.size() != 2 || elems[0].to_string() != "foo" || elems[1].to_string() != "bar" ||
        nested_pipe->value()[1].to_status() != "PONG") {
        co_return false;
    }

    // Trigger parse error -> socket must be tainted closed and reject subsequent commands
    auto bad_res = co_await client.command(builder.ping());
    if (bad_res || bad_res.error().type() != galay::redis::RedisErrorType::kParse || !client.is_closed()) {
        co_return false;
    }
    auto after_taint = co_await client.command(builder.ping());
    if (after_taint || after_taint.error().type() != galay::redis::RedisErrorType::kConnectionClosed) {
        co_return false;
    }

    // Reconnect after taint (Conn 2) and then reconnect while already connected (Conn 3),
    // verifying zero-reallocation buffer reuse across command(..., out) and batch(..., out).
    auto conn2 = co_await client.connect("127.0.0.1", port);
    if (!conn2) {
        co_return false;
    }
    auto ping2 = co_await client.command(borrowed_ping, reusable_out);
    if (!ping2 || *ping2 != 1 || reusable_out.size() != 1 ||
        reusable_out.data() != initial_out_ptr || reusable_out[0].to_status() != "PONG") {
        co_return false;
    }
    auto conn3 = co_await client.connect("127.0.0.1", port);
    if (!conn3) {
        co_return false;
    }
    auto ping3 = co_await client.batch(raw_ping, 1, reusable_out);
    auto closed = co_await client.close();
    if (!ping3 || *ping3 != 1 || reusable_out.size() != 1 ||
        reusable_out.data() != initial_out_ptr || reusable_out[0].to_status() != "PONG" ||
        (!closed && !client.is_closed())) {
        co_return false;
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    // Moved-from RedissClient::close() must guard !m_impl without null dereference
    galay::redis::RedissClient tls_src(scheduler);
    galay::redis::RedissClient tls_dst(std::move(tls_src));
    auto moved_close = co_await tls_src.close();
    auto live_close = co_await tls_dst.close();
    if (moved_close.has_value() || (!live_close.has_value() && !tls_dst.is_closed())) {
        co_return false;
    }
#endif
    co_return true;
}

galay::kernel::Task<bool> run_topology_sentinel_and_cluster_task(
    galay::kernel::IOScheduler* scheduler,
    uint16_t closed_port,
    uint16_t sentinel_bad_port,
    uint16_t sentinel_good_port,
    uint16_t cluster1_port)
{
    // Part A: Dead sentinel + dead master must unwrap inner RedisError and NOT retry in vain
    {
        auto dead_ms = galay::redis::RedisMasterSlaveClientBuilder()
            .scheduler(scheduler)
            .retry_config({3})
            .build();
        galay::redis::RedisNodeAddress dead_addr;
        dead_addr.host = "127.0.0.1";
        dead_addr.port = closed_port;
        auto dead_sconn = co_await dead_ms.add_sentinel(dead_addr);
        auto dead_mconn = co_await dead_ms.connect_master(dead_addr);
        if (dead_sconn.has_value() || dead_mconn.has_value()) {
            co_return false;
        }
        auto dead_exec = co_await dead_ms.execute("PING", {}, false, true);
        if (!dead_exec.has_value() || dead_exec->has_value()) {
            co_return false;
        }
    }

    // Part B: Multi-sentinel iteration (closed sentinel -> $-1 sentinel -> valid sentinel)
    {
        auto ms = galay::redis::RedisMasterSlaveClientBuilder()
            .scheduler(scheduler)
            .build();
        galay::redis::RedisNodeAddress s0{"127.0.0.1", "", "", closed_port, 0, 2};
        galay::redis::RedisNodeAddress s1{"127.0.0.1", "", "", sentinel_bad_port, 0, 2};
        galay::redis::RedisNodeAddress s2{"127.0.0.1", "", "", sentinel_good_port, 0, 2};
        auto c0 = co_await ms.add_sentinel(s0);
        auto c1 = co_await ms.add_sentinel(s1);
        auto c2 = co_await ms.add_sentinel(s2);
        if (c0.has_value() || !c1.has_value() || !c2.has_value()) {
            co_return false;
        }
        auto refreshed = co_await ms.refresh_from_sentinel();
        if (!refreshed.has_value() || !refreshed->has_value()) {
            co_return false;
        }
        auto ping_res = co_await ms.execute("PING", {}, false, false);
        auto mclosed = co_await ms.master().close();
        if (!ping_res.has_value() || !ping_res->has_value() ||
            ping_res->value()[0].to_status() != "PONG" ||
            (!mclosed.has_value() && !ms.master().is_closed())) {
            co_return false;
        }
    }

    // Part C: Cluster multi-seed fallback, empty CLUSTER SLOTS guard, inherited RESP3/auth,
    //         and chained ASK -> MOVED slot_owner assignment
    {
        auto cluster = galay::redis::RedisClusterClientBuilder()
            .scheduler(scheduler)
            .refresh_config({std::chrono::milliseconds(60000)})
            .build();

        galay::redis::RedisClusterNodeAddress seed_dead;
        seed_dead.host = "127.0.0.1";
        seed_dead.port = closed_port;
        seed_dead.username = "u@1";
        seed_dead.password = "p:a/s?s#1";
        seed_dead.version = 3;
        seed_dead.slot_start = 16383;
        seed_dead.slot_end = 0;

        galay::redis::RedisClusterNodeAddress seed_live = seed_dead;
        seed_live.port = cluster1_port;
        seed_live.slot_start = 0;
        seed_live.slot_end = 16383;

        auto cd = co_await cluster.add_node(seed_dead);
        auto cl = co_await cluster.add_node(seed_live);
        if (cd.has_value() || !cl.has_value()) {
            co_return false;
        }

        // Should skip dead seed 0 and succeed via live seed 1
        auto slots1 = co_await cluster.refresh_slots();
        if (!slots1.has_value() || !slots1->has_value()) {
            co_return false;
        }

        // Empty *0\r\n CLUSTER SLOTS must return error and NOT wipe slot_owner
        auto slots_empty = co_await cluster.refresh_slots();
        if (!slots_empty.has_value() || slots_empty->has_value()) {
            co_return false;
        }

        // Execute GET foo with auto_retry=true, auto_refresh won't fire (60s interval);
        // wait: MOVED triggers refresh if allow_auto_refresh=true, which is best-effort and ignored on failure
        auto get1 = co_await cluster.execute("GET", {"foo"}, "foo", true);
        if (!get1.has_value() || !get1->has_value() || get1->value()[0].to_string() != "ok") {
            co_return false;
        }

        // Second GET foo with auto_retry=false must route directly to node 3!
        auto get2 = co_await cluster.execute("GET", {"foo"}, "foo", false);
        if (!get2.has_value() || !get2->has_value() || get2->value()[0].to_string() != "ok") {
            co_return false;
        }

        for (size_t i = 0; i < cluster.node_count(); ++i) {
            if (auto n = cluster.node(i); n.has_value()) {
                if (auto nc = co_await n->get().close(); !nc && !n->get().is_closed()) {
                    co_return false;
                }
            }
        }
    }

    co_return true;
}

bool test_resp3_set_and_error_merged_fastpath()
{
    RespParser parser;
    RedisReply reply;

    const std::string fixed_set = "~2\r\n+alpha\r\n:7\r\n";
    auto r1 = parser.parse_fast(fixed_set.data(), fixed_set.size(), &reply);
    if (!r1 || *r1 != fixed_set.size() || !reply.is_set() || reply.as_array().size() != 2 ||
        reply.as_array()[0].as_string() != "alpha" || reply.as_array()[1].as_integer() != 7) {
        std::cerr << "fixed set parse_fast mismatch\n";
        return false;
    }

    const std::string streamed_set = "~?\r\n+one\r\n$3\r\ntwo\r\n.\r\n";
    auto r2 = parser.parse(streamed_set.data(), streamed_set.size());
    if (!r2 || r2->first != streamed_set.size() || !r2->second.is_set() ||
        r2->second.as_array().size() != 2 || r2->second.as_array()[1].as_string() != "two") {
        std::cerr << "streamed set parse mismatch\n";
        return false;
    }

    const std::string neg_set = "~-1\r\n";
    auto r3 = parser.parse_fast(neg_set.data(), neg_set.size(), &reply);
    if (r3 || r3.error() != ParseError::kInvalidLength) {
        std::cerr << "~-1 must return kInvalidLength, not Null\n";
        return false;
    }

    const std::string streamed_push = ">?\r\n.\r\n";
    auto r4 = parser.parse_fast(streamed_push.data(), streamed_push.size(), &reply);
    if (r4 || r4.error() != ParseError::kInvalidFormat) {
        std::cerr << ">? must return kInvalidFormat\n";
        return false;
    }

    const std::string bare_cr_err = "-ERR bad\rline\r\n";
    auto r5 = parser.parse_fast(bare_cr_err.data(), bare_cr_err.size(), &reply);
    if (r5 || r5.error() != ParseError::kInvalidFormat) {
        std::cerr << "-ERR with bare CR must return kInvalidFormat\n";
        return false;
    }

    const std::string bare_lf_err = "-ERR bad\nline\r\n";
    auto r6 = parser.parse_fast(bare_lf_err.data(), bare_lf_err.size(), &reply);
    if (r6 || r6.error() != ParseError::kInvalidFormat) {
        std::cerr << "-ERR with bare LF must return kInvalidFormat\n";
        return false;
    }

    return true;
}

bool test_async_hello3_negotiation()
{
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        return false;
    }
    int one = 1;
    if (::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0) {
        ::close(listen_fd);
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1 ||
        ::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd, 4) != 0) {
        ::close(listen_fd);
        return false;
    }
    socklen_t addr_len = sizeof(addr);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        ::close(listen_fd);
        return false;
    }
    const uint16_t port = ntohs(addr.sin_port);

    std::string received_hello;
    std::string received_select;
    bool server_ok = true;
    std::thread server_thread([&] {
        const int conn_fd = ::accept(listen_fd, nullptr, nullptr);
        if (conn_fd < 0) {
            server_ok = false;
            return;
        }
        char buf[512];
        const ssize_t n1 = ::recv(conn_fd, buf, sizeof(buf), 0);
        if (n1 > 0) {
            received_hello.assign(buf, static_cast<size_t>(n1));
            const char hello_resp[] = "%1\r\n$5\r\nproto\r\n:3\r\n";
            if (::send(conn_fd, hello_resp, sizeof(hello_resp) - 1, 0) !=
                static_cast<ssize_t>(sizeof(hello_resp) - 1)) {
                server_ok = false;
            }
        }
        const ssize_t n2 = ::recv(conn_fd, buf, sizeof(buf), 0);
        if (n2 > 0) {
            received_select.assign(buf, static_cast<size_t>(n2));
            const char ok_resp[] = "+OK\r\n";
            if (::send(conn_fd, ok_resp, sizeof(ok_resp) - 1, 0) !=
                static_cast<ssize_t>(sizeof(ok_resp) - 1)) {
                server_ok = false;
            }
        }
        ::close(conn_fd);
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    auto started = runtime.start();
    if (!started) {
        ::close(listen_fd);
        server_thread.join();
        return false;
    }

    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(run_async_hello3_connect_task(scheduler, port));
    bool connected_ok = false;
    if (join) {
        auto joined = join->join();
        connected_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    ::close(listen_fd);
    server_thread.join();

    if (!connected_ok || !server_ok) {
        std::cerr << "async HELLO 3 connect failed\n";
        return false;
    }
    if (received_hello.find("HELLO\r\n$1\r\n3\r\n$4\r\nAUTH\r\n$5\r\nalice\r\n$6\r\nsecret\r\n") == std::string::npos) {
        std::cerr << "async HELLO 3 wire command mismatch: " << received_hello << "\n";
        return false;
    }
    if (received_select.find("SELECT\r\n$1\r\n2\r\n") == std::string::npos) {
        std::cerr << "async SELECT after HELLO 3 mismatch: " << received_select << "\n";
        return false;
    }
    return true;
}

bool test_async_resp3_attr_push_and_topology()
{
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        return false;
    }
    int one = 1;
    if (::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0) {
        ::close(listen_fd);
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1 ||
        ::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd, 4) != 0) {
        ::close(listen_fd);
        return false;
    }
    socklen_t addr_len = sizeof(addr);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        ::close(listen_fd);
        return false;
    }
    const uint16_t port = ntohs(addr.sin_port);

    int accepted_master_conns = 0;
    bool server_ok = true;
    std::thread server_thread([&] {
        // Conn 1: standalone RedisClient pipeline with interleaved RESP3 Attribute (|) and Push (>)
        const int fd1 = ::accept(listen_fd, nullptr, nullptr);
        if (fd1 >= 0) {
            char buf[512];
            if (::recv(fd1, buf, sizeof(buf), 0) > 0) {
                const char interleaved[] =
                    "|1\r\n+ttl\r\n:100\r\n"
                    "+PONG\r\n"
                    ">2\r\n+invalidate\r\n*1\r\n$2\r\nk1\r\n"
                    "$2\r\nv1\r\n";
                if (::send(fd1, interleaved, sizeof(interleaved) - 1, 0) !=
                    static_cast<ssize_t>(sizeof(interleaved) - 1)) {
                    server_ok = false;
                }
            }
            ::close(fd1);
        }

        // Conn 2: RedisMasterSlaveClient::connect_master + execute must reuse single connection!
        const int fd2 = ::accept(listen_fd, nullptr, nullptr);
        if (fd2 >= 0) {
            ++accepted_master_conns;
            char buf[512];
            if (::recv(fd2, buf, sizeof(buf), 0) > 0) {
                const char pong[] = "+PONG\r\n";
                if (::send(fd2, pong, sizeof(pong) - 1, 0) !=
                    static_cast<ssize_t>(sizeof(pong) - 1)) {
                    server_ok = false;
                }
            }
            ::close(fd2);
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    if (!runtime.start()) {
        ::close(listen_fd);
        server_thread.join();
        return false;
    }

    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(run_async_resp3_attr_push_task(scheduler, port));

    bool ok = false;
    if (join) {
        auto joined = join->join();
        ok = joined.has_value() && *joined;
    }
    runtime.stop();
    ::close(listen_fd);
    server_thread.join();

    if (!ok || !server_ok || accepted_master_conns != 1) {
        std::cerr << "async RESP3 attr/push or topology test failed\n";
        return false;
    }
    return true;
}

std::pair<int, uint16_t> create_loopback_listener()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return {-1, 0};
    }
    int one = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0) {
        ::close(fd);
        return {-1, 0};
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1 ||
        ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd, 8) != 0) {
        ::close(fd);
        return {-1, 0};
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return {-1, 0};
    }
    return {fd, ntohs(addr.sin_port)};
}

bool test_nested_attr_pipeline_closed_rejection_and_reconnect()
{
    auto [listen_fd, port] = create_loopback_listener();
    if (listen_fd < 0) {
        return false;
    }

    bool server_ok = true;
    std::thread server_thread([&] {
        // Conn 1: pipelined LRANGE (with nested | attributes) + PING, then malformed reply to taint socket
        const int fd1 = ::accept(listen_fd, nullptr, nullptr);
        if (fd1 >= 0) {
            char buf[512];
            if (::recv(fd1, buf, sizeof(buf), 0) > 0) {
                const char resp[] =
                    "*2\r\n|1\r\n+ttl\r\n:50\r\n$3\r\nfoo\r\n|1\r\n+hot\r\n#t\r\n$3\r\nbar\r\n"
                    "+PONG\r\n";
                if (::send(fd1, resp, sizeof(resp) - 1, 0) != static_cast<ssize_t>(sizeof(resp) - 1)) {
                    server_ok = false;
                }
            }
            if (::recv(fd1, buf, sizeof(buf), 0) > 0) {
                const char bad[] = "@invalid\r\n";
                if (::send(fd1, bad, sizeof(bad) - 1, 0) != static_cast<ssize_t>(sizeof(bad) - 1)) {
                    server_ok = false;
                }
            }
            ::close(fd1);
        }

        // Conn 2: reconnect after parse-error taint
        const int fd2 = ::accept(listen_fd, nullptr, nullptr);
        if (fd2 >= 0) {
            char buf[512];
            if (::recv(fd2, buf, sizeof(buf), 0) > 0) {
                const char pong[] = "+PONG\r\n";
                if (::send(fd2, pong, sizeof(pong) - 1, 0) != static_cast<ssize_t>(sizeof(pong) - 1)) {
                    server_ok = false;
                }
            }
            ::close(fd2);
        }

        // Conn 3: reconnect while already connected (must recreate socket instead of EISCONN)
        const int fd3 = ::accept(listen_fd, nullptr, nullptr);
        if (fd3 >= 0) {
            char buf[512];
            if (::recv(fd3, buf, sizeof(buf), 0) > 0) {
                const char pong[] = "+PONG\r\n";
                if (::send(fd3, pong, sizeof(pong) - 1, 0) != static_cast<ssize_t>(sizeof(pong) - 1)) {
                    server_ok = false;
                }
            }
            ::close(fd3);
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    if (!runtime.start()) {
        ::close(listen_fd);
        server_thread.join();
        return false;
    }

    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(run_nested_attr_taint_reconnect_task(scheduler, port));

    bool ok = false;
    if (join) {
        auto joined = join->join();
        ok = joined.has_value() && *joined;
    }
    runtime.stop();
    ::close(listen_fd);
    server_thread.join();

    if (!ok || !server_ok) {
        std::cerr << "nested attr pipeline / closed rejection / reconnect test failed\n";
        return false;
    }
    return true;
}

bool test_topology_sentinel_and_cluster_regressions()
{
    auto [sentinel_bad_fd, sentinel_bad_port] = create_loopback_listener();
    auto [sentinel_good_fd, sentinel_good_port] = create_loopback_listener();
    auto [master_fd, master_port] = create_loopback_listener();
    auto [cluster1_fd, cluster1_port] = create_loopback_listener();
    auto [cluster2_fd, cluster2_port] = create_loopback_listener();
    auto [cluster3_fd, cluster3_port] = create_loopback_listener();
    if (sentinel_bad_fd < 0 || sentinel_good_fd < 0 || master_fd < 0 ||
        cluster1_fd < 0 || cluster2_fd < 0 || cluster3_fd < 0) {
        if (sentinel_bad_fd >= 0) ::close(sentinel_bad_fd);
        if (sentinel_good_fd >= 0) ::close(sentinel_good_fd);
        if (master_fd >= 0) ::close(master_fd);
        if (cluster1_fd >= 0) ::close(cluster1_fd);
        if (cluster2_fd >= 0) ::close(cluster2_fd);
        if (cluster3_fd >= 0) ::close(cluster3_fd);
        return false;
    }

    // Reserve a guaranteed-closed port for dead sentinel / dead seed tests
    auto [closed_fd, closed_port] = create_loopback_listener();
    if (closed_fd < 0) {
        ::close(sentinel_bad_fd);
        ::close(sentinel_good_fd);
        ::close(master_fd);
        ::close(cluster1_fd);
        ::close(cluster2_fd);
        ::close(cluster3_fd);
        return false;
    }
    ::close(closed_fd);

    std::string node2_hello;
    int node2_requests = 0;
    int node3_requests = 0;
    bool server_ok = true;

    std::thread server_thread([&] {
        // 1) Bad sentinel accepts then returns $-1\r\n (unknown master) so refresh must iterate to good sentinel
        const int sbad = ::accept(sentinel_bad_fd, nullptr, nullptr);
        if (sbad >= 0) {
            char buf[512];
            if (::recv(sbad, buf, sizeof(buf), 0) > 0) {
                const char null_resp[] = "$-1\r\n";
                if (::send(sbad, null_resp, sizeof(null_resp) - 1, 0) !=
                    static_cast<ssize_t>(sizeof(null_resp) - 1)) {
                    server_ok = false;
                }
            }
            ::close(sbad);
        }

        // 2) Good sentinel returns [127.0.0.1, master_port] + empty replicas *0\r\n
        const int sgood = ::accept(sentinel_good_fd, nullptr, nullptr);
        if (sgood >= 0) {
            char buf[512];
            if (::recv(sgood, buf, sizeof(buf), 0) > 0) {
                const std::string port_s = std::to_string(master_port);
                const std::string addr_resp =
                    "*2\r\n$9\r\n127.0.0.1\r\n$" + std::to_string(port_s.size()) + "\r\n" + port_s + "\r\n";
                if (::send(sgood, addr_resp.data(), addr_resp.size(), 0) !=
                    static_cast<ssize_t>(addr_resp.size())) {
                    server_ok = false;
                }
            }
            if (::recv(sgood, buf, sizeof(buf), 0) > 0) {
                const char empty_arr[] = "*0\r\n";
                if (::send(sgood, empty_arr, sizeof(empty_arr) - 1, 0) !=
                    static_cast<ssize_t>(sizeof(empty_arr) - 1)) {
                    server_ok = false;
                }
            }
            ::close(sgood);
        }

        // 3) Discovered master serves PING
        const int mconn = ::accept(master_fd, nullptr, nullptr);
        if (mconn >= 0) {
            char buf[512];
            if (::recv(mconn, buf, sizeof(buf), 0) > 0) {
                const char pong[] = "+PONG\r\n";
                if (::send(mconn, pong, sizeof(pong) - 1, 0) != static_cast<ssize_t>(sizeof(pong) - 1)) {
                    server_ok = false;
                }
            }
            ::close(mconn);
        }

        auto send_str = [&](int fd, std::string_view data) {
            if (::send(fd, data.data(), data.size(), 0) != static_cast<ssize_t>(data.size())) {
                server_ok = false;
            }
        };

        // 4) Cluster seed 1 (with HELLO 3 AUTH):
        //    - Conn A: add_node connect -> HELLO 3, then CLUSTER SLOTS (valid), then CLUSTER SLOTS (empty *0\r\n),
        //      then GET foo -> -ASK <slot> 127.0.0.1:<cluster2_port>
        const int c1 = ::accept(cluster1_fd, nullptr, nullptr);
        if (c1 >= 0) {
            char buf[1024];
            if (::recv(c1, buf, sizeof(buf), 0) > 0) {
                send_str(c1, "%1\r\n$5\r\nproto\r\n:3\r\n");
            }
            if (::recv(c1, buf, sizeof(buf), 0) > 0) {
                const std::string p1 = std::to_string(cluster1_port);
                const std::string slots_resp =
                    "*1\r\n*3\r\n:0\r\n:16383\r\n*2\r\n$11\r\n[127.0.0.1]\r\n$" +
                    std::to_string(p1.size()) + "\r\n" + p1 + "\r\n";
                send_str(c1, slots_resp);
            }
            if (::recv(c1, buf, sizeof(buf), 0) > 0) {
                send_str(c1, "*0\r\n");
            }
            if (::recv(c1, buf, sizeof(buf), 0) > 0) {
                const std::string ask =
                    "-ASK 12182 127.0.0.1:" + std::to_string(cluster2_port) + "\r\n";
                send_str(c1, ask);
            }
            ::close(c1);
        }

        // 5) Cluster node 2 (dynamically discovered via ASK): must inherit HELLO 3 AUTH,
        //    then reply +OK and -MOVED 12182 127.0.0.1:<cluster3_port> (chained ASK -> MOVED!)
        const int c2 = ::accept(cluster2_fd, nullptr, nullptr);
        if (c2 >= 0) {
            char buf[1024];
            const ssize_t nh = ::recv(c2, buf, sizeof(buf), 0);
            if (nh > 0) {
                node2_hello.assign(buf, static_cast<size_t>(nh));
                send_str(c2, "%1\r\n$5\r\nproto\r\n:3\r\n");
            }
            if (::recv(c2, buf, sizeof(buf), 0) > 0) {
                ++node2_requests;
                const std::string chained_moved =
                    "+OK\r\n-MOVED 12182 127.0.0.1:" + std::to_string(cluster3_port) + "\r\n";
                send_str(c2, chained_moved);
            }
            ::close(c2);
        }

        // 6) Cluster node 3 (dynamically discovered via chained MOVED): must receive BOTH
        //    the retried GET foo AND the subsequent GET foo directly (proving slot_owner[12182] == node3!)
        const int c3 = ::accept(cluster3_fd, nullptr, nullptr);
        if (c3 >= 0) {
            char buf[1024];
            if (::recv(c3, buf, sizeof(buf), 0) > 0) {
                send_str(c3, "%1\r\n$5\r\nproto\r\n:3\r\n");
            }
            while (true) {
                const ssize_t nr = ::recv(c3, buf, sizeof(buf), 0);
                if (nr <= 0) {
                    break;
                }
                const std::string_view req(buf, static_cast<size_t>(nr));
                if (req.find("SLOTS") != std::string_view::npos) {
                    send_str(c3, "*0\r\n");
                } else {
                    ++node3_requests;
                    send_str(c3, "$2\r\nok\r\n");
                }
            }
            ::close(c3);
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    if (!runtime.start()) {
        ::close(sentinel_bad_fd);
        ::close(sentinel_good_fd);
        ::close(master_fd);
        ::close(cluster1_fd);
        ::close(cluster2_fd);
        ::close(cluster3_fd);
        server_thread.join();
        return false;
    }

    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(run_topology_sentinel_and_cluster_task(
        scheduler, closed_port, sentinel_bad_port, sentinel_good_port, cluster1_port));

    bool ok = false;
    if (join) {
        auto joined = join->join();
        ok = joined.has_value() && *joined;
    }
    runtime.stop();
    ::close(sentinel_bad_fd);
    ::close(sentinel_good_fd);
    ::close(master_fd);
    ::close(cluster1_fd);
    ::close(cluster2_fd);
    ::close(cluster3_fd);
    server_thread.join();

    if (!ok || !server_ok ||
        node2_hello.find("HELLO\r\n$1\r\n3\r\n$4\r\nAUTH\r\n$3\r\nu@1\r\n$9\r\np:a/s?s#1\r\n") == std::string::npos ||
        node2_requests != 1 || node3_requests != 2) {
        std::cerr << "topology sentinel/cluster regressions failed (node2_req=" << node2_requests
                  << " node3_req=" << node3_requests << ")\n";
        return false;
    }
    return true;
}

} // namespace

int main()
{
    if (!test_string_reply_ownership()) {
        return 1;
    }
    if (!test_string_parse_errors()) {
        return 1;
    }
    if (!test_bulk_length_boundaries()) {
        return 1;
    }
    if (!test_aggregate_length_boundaries()) {
        return 1;
    }
    if (!test_double_parse_boundaries()) {
        return 1;
    }
    if (!test_resp3_wire_types()) {
        return 1;
    }
    if (!test_resp3_set_and_error_merged_fastpath()) {
        return 1;
    }
    if (!test_async_hello3_negotiation()) {
        return 1;
    }
    if (!test_async_resp3_attr_push_and_topology()) {
        return 1;
    }
    if (!test_nested_attr_pipeline_closed_rejection_and_reconnect()) {
        return 1;
    }
    if (!test_topology_sentinel_and_cluster_regressions()) {
        return 1;
    }
    std::cout << "T21-RedisRespBoundaries PASS\n";
    return 0;
}
