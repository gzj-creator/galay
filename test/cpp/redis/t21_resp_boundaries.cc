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

    // RESP3 Attribute: |<pairs>\r\n...
    auto attr_val = parse_value("|1\r\n+key-popularity\r\n,0.75\r\n");
    if (!attr_val || !attr_val->is_attr() || attr_val->is_map()) {
        std::cerr << "RESP3 attribute classification failed\n";
        return false;
    }
    auto attr_map = attr_val->to_map();
    if (attr_map.size() != 1 || attr_map.at("key-popularity").to_double() != 0.75) {
        std::cerr << "RESP3 attribute map extraction failed\n";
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
    auto join = runtime.spawn_io([&]() -> galay::kernel::Task<bool> {
        galay::redis::RedisClient<> client(scheduler);
        galay::redis::RedisConnectOptions opts;
        opts.username = "alice";
        opts.password = "secret";
        opts.db_index = 2;
        opts.version = 3;
        auto connected = co_await client.connect("127.0.0.1", port, std::move(opts));
        auto closed = co_await client.close();
        co_return connected.has_value() && (closed.has_value() || client.is_closed());
    }());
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
    auto join = runtime.spawn_io([&]() -> galay::kernel::Task<bool> {
        // 1) Attribute + unsolicited Push skipped during pipeline reply pairing
        galay::redis::RedisClient<> client(scheduler);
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
        if (empty_replica_batch.has_value() ||
            empty_replica_batch.error().type() != galay::redis::RedisErrorType::kConnection) {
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
    }());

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
    if (!test_async_hello3_negotiation()) {
        return 1;
    }
    if (!test_async_resp3_attr_push_and_topology()) {
        return 1;
    }
    std::cout << "T21-RedisRespBoundaries PASS\n";
    return 0;
}
