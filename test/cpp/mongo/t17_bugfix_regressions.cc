/**
 * @file t17_bugfix_regressions.cc
 * @brief Regression suite for galay-mongo bugfixes (M-BUG-1..5) and perf upgrades (M-PERF-1..2).
 */

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-mongo/async/client.h>
#include <galay/cpp/galay-mongo/async/conn_pool.h>
#include <galay/cpp/galay-mongo/base/mongo_uri.h>
#include <galay/cpp/galay-mongo/base/mongo_value.h>
#include <galay/cpp/galay-mongo/protoc/bson.h>
#include <galay/cpp/galay-mongo/protoc/crc32c.h>
#include <galay/cpp/galay-mongo/protoc/mongo_protocol.h>
#include <galay/cpp/galay-mongo/protoc/scram_sha256.h>
#include <galay/cpp/galay-mongo/sync/mongo_client.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace galay::mongo;
using namespace galay::mongo::protocol;

namespace
{

bool fail_check(std::string_view msg)
{
    std::cerr << "[FAIL] " << msg << "\n";
    return false;
}

void append_int32_le(std::string& out, int32_t value)
{
    const auto u = static_cast<uint32_t>(value);
    out.push_back(static_cast<char>(u & 0xFFu));
    out.push_back(static_cast<char>((u >> 8) & 0xFFu));
    out.push_back(static_cast<char>((u >> 16) & 0xFFu));
    out.push_back(static_cast<char>((u >> 24) & 0xFFu));
}

void write_int32_le_at(std::string& out, size_t offset, int32_t value)
{
    const auto u = static_cast<uint32_t>(value);
    out[offset + 0] = static_cast<char>(u & 0xFFu);
    out[offset + 1] = static_cast<char>((u >> 8) & 0xFFu);
    out[offset + 2] = static_cast<char>((u >> 16) & 0xFFu);
    out[offset + 3] = static_cast<char>((u >> 24) & 0xFFu);
}

bool test_ipv6_uri_parsing()
{
    auto parsed_port = parse_mongo_uri("mongodb://[::1]:27018/appdb");
    if (!parsed_port.has_value() ||
        parsed_port->host != "::1" ||
        parsed_port->port != 27018 ||
        parsed_port->database != "appdb") {
        return fail_check("mongodb://[::1]:27018/appdb parse mismatch");
    }

    auto parsed_default = parse_mongo_uri("mongodb://[2001:db8::1]/testdb");
    if (!parsed_default.has_value() ||
        parsed_default->host != "2001:db8::1" ||
        parsed_default->port != 27017 ||
        parsed_default->database != "testdb") {
        return fail_check("mongodb://[2001:db8::1]/testdb default port mismatch");
    }

    auto parsed_multi = parse_mongo_uri("mongodb://user:pass@[::1]:27017,[2001:db8::2]/rsdb?replicaSet=rs0");
    if (!parsed_multi.has_value() ||
        parsed_multi->seeds.size() != 2 ||
        parsed_multi->seeds[0].host != "::1" ||
        parsed_multi->seeds[0].port != 27017 ||
        parsed_multi->seeds[1].host != "2001:db8::2" ||
        parsed_multi->seeds[1].port != 27017) {
        return fail_check("multi-seed IPv6 URI parse mismatch");
    }

    if (parse_mongo_uri("mongodb://::1:27017/admin").has_value()) {
        return fail_check("unbracketed IPv6 must be rejected");
    }
    if (parse_mongo_uri("mongodb://[::1/admin").has_value()) {
        return fail_check("unclosed IPv6 bracket must be rejected");
    }
    if (parse_mongo_uri("mongodb://[]/admin").has_value()) {
        return fail_check("empty IPv6 bracket must be rejected");
    }
    return true;
}

bool test_mongo_value_tag_invariants_and_bson_types()
{
    MongoValue v_i64(int64_t{9876543210LL});
    if (!v_i64.is_int64() || v_i64.is_date_time() || v_i64.is_timestamp() ||
        v_i64.to_int64() != 9876543210LL) {
        return fail_check("MongoValue(int64_t) must report is_int64() == true");
    }

    MongoValue v_dt = MongoValue::from_date_time(1700000000000LL);
    if (!v_dt.is_date_time() || v_dt.is_int64()) {
        return fail_check("DateTime MongoValue must not masquerade as Int64");
    }

    MongoValue v_ts = MongoValue::from_timestamp(42);
    if (!v_ts.is_timestamp() || v_ts.is_int64()) {
        return fail_check("Timestamp MongoValue must not masquerade as Int64");
    }

    MongoValue mutated_doc;
    mutated_doc.as_document().append("k", int32_t{7});
    if (!mutated_doc.is_document() || mutated_doc.type() != MongoValueType::Document ||
        mutated_doc.to_document().get_int32("k") != 7) {
        return fail_check("mutating as_document() must update m_type_tag to Document");
    }

    MongoValue mutated_arr(int32_t{1});
    mutated_arr.as_array().append("elem");
    if (!mutated_arr.is_array() || mutated_arr.type() != MongoValueType::Array ||
        mutated_arr.to_array().size() != 1) {
        return fail_check("mutating as_array() must update m_type_tag to Array");
    }

    // Heterogeneous string_view lookup check
    const std::string full_key_buf = "prefix_target_key_suffix";
    const std::string_view key_slice(full_key_buf.data() + 7, 10); // "target_key"
    MongoDocument sv_doc;
    sv_doc.append("target_key", int64_t{12345});
    if (!sv_doc.contains(key_slice) || sv_doc.get_int64(key_slice) != 12345) {
        return fail_check("MongoDocument string_view lookup failed");
    }

    // Binary subtypes (0x04 UUID, 0x02 legacy binary) + extended BSON types round-trip
    MongoDocument rich;
    MongoValue::Binary uuid_bytes(16, uint8_t{0xAB});
    rich.append("uuid", MongoValue::from_binary(uuid_bytes, MongoBinary::kSubtypeUuid));
    MongoValue::Binary legacy_bytes{0x10, 0x20, 0x30, 0x40, 0x50};
    rich.append("legacy_bin", MongoValue::from_binary(legacy_bytes, MongoBinary::kSubtypeBinaryLegacy));

    std::array<uint8_t, 16> dec_bytes{};
    for (size_t i = 0; i < dec_bytes.size(); ++i) {
        dec_bytes[i] = static_cast<uint8_t>(i + 1);
    }
    rich.append("dec", MongoValue::from_decimal128(dec_bytes));
    rich.append("rx", MongoValue::from_regex("^galay_[0-9]+$", "im"));
    rich.append("min_k", MongoValue::from_min_key());
    rich.append("max_k", MongoValue::from_max_key());
    rich.append("undef_v", MongoValue::from_undefined());
    rich.append("js", MongoValue::from_javascript("function() { return 42; }"));

    MongoDocument cloned_rich = rich.clone();
    auto encoded = BsonCodec::encode_document(cloned_rich);
    if (!encoded.has_value()) {
        return fail_check("BsonCodec::encode_document(rich) failed: " + encoded.error());
    }

    auto decoded = BsonCodec::decode_document(encoded->data(), encoded->size());
    if (!decoded.has_value()) {
        return fail_check("BsonCodec::decode_document(rich) failed: " + decoded.error());
    }

    const MongoValue* uuid_v = decoded->find("uuid");
    if (uuid_v == nullptr || !uuid_v->is_binary() ||
        uuid_v->binary_subtype() != MongoBinary::kSubtypeUuid ||
        uuid_v->to_binary() != uuid_bytes) {
        return fail_check("UUID binary subtype 0x04 round-trip failed");
    }

    const MongoValue* legacy_v = decoded->find("legacy_bin");
    if (legacy_v == nullptr || !legacy_v->is_binary() ||
        legacy_v->binary_subtype() != MongoBinary::kSubtypeBinaryLegacy ||
        legacy_v->to_binary() != legacy_bytes) {
        return fail_check("Legacy binary subtype 0x02 round-trip failed");
    }

    const MongoValue* dec_v = decoded->find("dec");
    if (dec_v == nullptr || !dec_v->is_decimal128() ||
        dec_v->to_decimal128().bytes != dec_bytes) {
        return fail_check("Decimal128 round-trip failed");
    }

    const MongoValue* rx_v = decoded->find("rx");
    if (rx_v == nullptr || !rx_v->is_regex() ||
        rx_v->to_regex().pattern != "^galay_[0-9]+$" ||
        rx_v->to_regex().options != "im") {
        return fail_check("Regex round-trip failed");
    }

    if (const auto* mk = decoded->find("min_k"); mk == nullptr || !mk->is_min_key()) {
        return fail_check("MinKey round-trip failed");
    }
    if (const auto* xk = decoded->find("max_k"); xk == nullptr || !xk->is_max_key()) {
        return fail_check("MaxKey round-trip failed");
    }
    if (const auto* uv = decoded->find("undef_v"); uv == nullptr || !uv->is_undefined()) {
        return fail_check("Undefined round-trip failed");
    }
    if (const auto* jv = decoded->find("js");
        jv == nullptr || !jv->is_javascript() ||
        jv->to_string() != "function() { return 42; }") {
        return fail_check("JavaScript round-trip failed");
    }
    return true;
}

bool test_op_msg_section_kind1_flags_and_checksum()
{
    MongoDocument body_doc;
    body_doc.append("insert", "items");
    body_doc.append("$db", "shop");
    auto body_bson = BsonCodec::encode_document(body_doc);
    if (!body_bson.has_value()) {
        return fail_check("encode body_doc failed");
    }

    MongoDocument item1;
    item1.append("_id", int32_t{1});
    item1.append("name", "apple");
    MongoDocument item2;
    item2.append("_id", int32_t{2});
    item2.append("name", "orange");
    auto b1 = BsonCodec::encode_document(item1);
    auto b2 = BsonCodec::encode_document(item2);
    if (!b1 || !b2) {
        return fail_check("encode sequence docs failed");
    }

    std::string seq_section;
    const std::string seq_id = "documents";
    const int32_t seq_size = static_cast<int32_t>(4 + seq_id.size() + 1 + b1->size() + b2->size());
    seq_section.push_back(static_cast<char>(1)); // Section Kind 1
    append_int32_le(seq_section, seq_size);
    seq_section.append(seq_id);
    seq_section.push_back('\0');
    seq_section.append(*b1);
    seq_section.append(*b2);

    std::string frame;
    append_int32_le(frame, 0); // placeholder messageLength
    append_int32_le(frame, 55); // requestID
    append_int32_le(frame, 0);  // responseTo
    append_int32_le(frame, kMongoOpMsg);
    append_int32_le(frame, static_cast<int32_t>(kOpMsgFlagChecksumPresent | kOpMsgFlagMoreToCome));
    frame.push_back(static_cast<char>(0)); // Section Kind 0
    frame.append(*body_bson);
    frame.append(seq_section);
    write_int32_le_at(frame, 0, static_cast<int32_t>(frame.size() + 4));
    const uint32_t crc = galay::mongo::protocol::detail::crc32c(frame.data(), frame.size());
    append_int32_le(frame, static_cast<int32_t>(crc));

    auto decoded = MongoProtocol::decode_message(frame.data(), frame.size());
    if (!decoded.has_value()) {
        return fail_check("decode OP_MSG with Kind 1 + CRC32C + moreToCome failed: " +
                          decoded.error().message());
    }
    if (!decoded->checksum_present() || !decoded->more_to_come()) {
        return fail_check("decoded OP_MSG flags mismatch");
    }
    const MongoValue* docs_val = decoded->body.find("documents");
    if (docs_val == nullptr || !docs_val->is_array() || docs_val->to_array().size() != 2) {
        return fail_check("Section Kind 1 documents were not merged into body as MongoArray");
    }
    if (docs_val->to_array()[0].to_document().get_string("name") != "apple" ||
        docs_val->to_array()[1].to_document().get_string("name") != "orange") {
        return fail_check("Section Kind 1 decoded document contents mismatch");
    }

    // Unknown required flag bit (e.g. bit 2 = 0x0004) must be rejected on encode & decode
    if (MongoProtocol::encode_op_msg(1, body_doc, 0x0004u).has_value()) {
        return fail_check("encode_op_msg must reject unknown required flag bit 0x0004");
    }

    std::string bad_flags_frame;
    auto valid_plain = MongoProtocol::encode_op_msg(2, body_doc, kOpMsgFlagMoreToCome);
    if (!valid_plain.has_value()) {
        return fail_check("encode_op_msg(moreToCome) should succeed");
    }
    bad_flags_frame = *valid_plain;
    write_int32_le_at(bad_flags_frame, 16, 0x0008); // unknown required bit 3
    if (MongoProtocol::decode_message(bad_flags_frame.data(), bad_flags_frame.size()).has_value()) {
        return fail_check("decode_message must reject unknown required flag bit 0x0008");
    }

    return true;
}

bool test_scram_bounds_nonce_and_hashed_cache()
{
    namespace mdetail = galay::mongo::detail;
    if (mdetail::parse_and_validate_scram_iterations("4095").has_value() ||
        mdetail::parse_and_validate_scram_iterations("100001").has_value() ||
        mdetail::parse_and_validate_scram_iterations("4096xyz").has_value() ||
        mdetail::parse_and_validate_scram_iterations("-5000").has_value()) {
        return fail_check("SCRAM out-of-bounds or malformed iterations must be rejected");
    }
    auto ok_min = mdetail::parse_and_validate_scram_iterations("4096");
    auto ok_max = mdetail::parse_and_validate_scram_iterations("100000");
    if (!ok_min || *ok_min != 4096 || !ok_max || *ok_max != 100000) {
        return fail_check("SCRAM valid iteration boundary check failed");
    }

    if (mdetail::validate_scram_server_nonce("clientNonce123", "clientNonce123").has_value() ||
        mdetail::validate_scram_server_nonce("clientNonce123", "otherPrefix123456").has_value() ||
        !mdetail::validate_scram_server_nonce("clientNonce123", "clientNonce123ServerPart").has_value()) {
        return fail_check("SCRAM server nonce validation failed");
    }

    if (!mdetail::constant_time_equals("sig_abc_123", "sig_abc_123") ||
        mdetail::constant_time_equals("sig_abc_123", "sig_abc_124") ||
        mdetail::constant_time_equals("sig_abc_123", "sig_abc_12")) {
        return fail_check("constant_time_equals failed");
    }

    const std::string secret = "SuperSecretPassword!998877";
    const std::vector<uint8_t> salt{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    auto d1 = mdetail::derive_or_lookup_mongo_scram_keys_sync(secret, salt, 4096);
    auto d2 = mdetail::derive_or_lookup_mongo_scram_keys_sync(secret, salt, 4096);
    if (!d1.has_value() || !d2.has_value() ||
        d1->client_key != d2->client_key ||
        d1->server_key != d2->server_key) {
        return fail_check("SCRAM key derivation / cache hit mismatch");
    }

    const auto& cache = mdetail::thread_local_scram_key_cache();
    const std::string_view raw_cache_bytes(
        reinterpret_cast<const char*>(cache.entries().data()),
        sizeof(cache.entries()));
    if (raw_cache_bytes.find(secret) != std::string_view::npos) {
        return fail_check("SCRAM cache must never retain plaintext password");
    }
    return true;
}

bool test_crc32c_hw_sw_equivalence()
{
    std::vector<uint8_t> buf(4120);
    for (size_t i = 0; i < buf.size(); ++i) {
        buf[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xFFu);
    }

    for (size_t offset = 0; offset < 8; ++offset) {
        for (size_t len : {size_t{0}, size_t{1}, size_t{3}, size_t{7}, size_t{8},
                           size_t{15}, size_t{16}, size_t{31}, size_t{63},
                           size_t{64}, size_t{255}, size_t{1024}, size_t{4097}}) {
            const char* ptr = reinterpret_cast<const char*>(buf.data() + offset);
            const uint32_t hw = galay::mongo::protocol::detail::crc32c(ptr, len);
            const uint32_t sw = galay::mongo::protocol::detail::crc32c_software(ptr, len);
            if (hw != sw) {
                return fail_check("CRC32C hardware/software mismatch at len=" + std::to_string(len));
            }
        }
    }
    return true;
}

bool recv_exact_fd(int fd, char* dst, size_t len)
{
    size_t got = 0;
    while (got < len) {
        const ssize_t n = ::recv(fd, dst + got, len - got, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

bool send_all_fd(int fd, std::string_view data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool serve_one_op_msg(int fd)
{
    char len_bytes[4]{};
    if (!recv_exact_fd(fd, len_bytes, 4)) {
        return false;
    }
    const int32_t msg_len =
        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[0]))      ) |
        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[1])) <<  8) |
        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[2])) << 16) |
        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[3])) << 24);
    if (msg_len < 16 || msg_len > 1024 * 1024) {
        return false;
    }
    std::string raw(static_cast<size_t>(msg_len), '\0');
    std::memcpy(raw.data(), len_bytes, 4);
    if (!recv_exact_fd(fd, raw.data() + 4, static_cast<size_t>(msg_len - 4))) {
        return false;
    }
    auto req = MongoProtocol::decode_message(raw.data(), raw.size());
    if (!req.has_value()) {
        return false;
    }

    MongoDocument reply_doc;
    reply_doc.append("ok", 1.0);
    if (const auto* marker = req->body.find("marker"); marker != nullptr && marker->is_int32()) {
        reply_doc.append("echo_marker", marker->to_int32());
    }

    std::string wire;
    auto enc = MongoProtocol::append_op_msg(wire, 900, reply_doc);
    if (!enc.has_value()) {
        return false;
    }
    write_int32_le_at(wire, 8, req->header.request_id);
    return send_all_fd(fd, wire);
}

bool test_async_mutex_pool_timeouts_and_off_scheduler_close()
{
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) {
        return fail_check("socket() failed");
    }
    int reuse = 1;
    (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd, 16) != 0) {
        ::close(listen_fd);
        return fail_check("bind/listen failed");
    }
    socklen_t addr_len = sizeof(addr);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        ::close(listen_fd);
        return fail_check("getsockname failed");
    }
    const uint16_t port = ntohs(addr.sin_port);

    std::atomic<bool> stop_server{false};
    std::atomic<int> accepted_connections{0};
    std::thread server([&] {
        std::vector<std::thread> handlers;
        while (!stop_server.load(std::memory_order_acquire)) {
            pollfd pfd{};
            pfd.fd = listen_fd;
            pfd.events = POLLIN;
            const int pr = ::poll(&pfd, 1, 10);
            if (pr <= 0 || (pfd.revents & POLLIN) == 0) {
                continue;
            }
            const int cfd = ::accept(listen_fd, nullptr, nullptr);
            if (cfd < 0) {
                continue;
            }
            accepted_connections.fetch_add(1, std::memory_order_acq_rel);
            handlers.emplace_back([cfd, &stop_server] {
                while (!stop_server.load(std::memory_order_acquire)) {
                    pollfd cp{};
                    cp.fd = cfd;
                    cp.events = POLLIN;
                    const int r = ::poll(&cp, 1, 15);
                    if (r < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    if (r == 0) {
                        continue;
                    }
                    if (!serve_one_op_msg(cfd)) {
                        break;
                    }
                }
                ::close(cfd);
            });
        }
        for (auto& t : handlers) {
            if (t.joinable()) {
                t.join();
            }
        }
    });

    auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
    if (!rt.start().has_value()) {
        stop_server.store(true, std::memory_order_release);
        ::close(listen_fd);
        server.join();
        return fail_check("Runtime start failed");
    }

    auto* sched0 = rt.get_io_scheduler(0);
    auto* sched1 = rt.get_io_scheduler(1);

    // 1. Concurrent commands on a single AsyncMongoClient (guarded by AsyncMutex) + localhost DNS
    AsyncMongoClient shared_client = AsyncMongoClientBuilder().scheduler(sched0).build();
    std::atomic<bool> connect_done{false};
    std::atomic<bool> connect_ok{false};
    auto connect_task = [](AsyncMongoClient* cli,
                           uint16_t target_port,
                           std::atomic<bool>* ok_flag,
                           std::atomic<bool>* done_flag) -> Task<void> {
        auto conn = co_await cli->connect("localhost", target_port, "admin");
        ok_flag->store(conn.has_value() && conn->has_value() && conn->value(),
                       std::memory_order_release);
        done_flag->store(true, std::memory_order_release);
        co_return;
    };
    if (!galay::kernel::schedule_task(
            sched0, connect_task(&shared_client, port, &connect_ok, &connect_done))) {
        stop_server.store(true, std::memory_order_release);
        rt.stop();
        ::close(listen_fd);
        server.join();
        return fail_check("AsyncMongoClient localhost connect schedule failed");
    }
    for (int i = 0; i < 400 && !connect_done.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!connect_done.load(std::memory_order_acquire) || !connect_ok.load(std::memory_order_acquire)) {
        stop_server.store(true, std::memory_order_release);
        rt.stop();
        ::close(listen_fd);
        server.join();
        return fail_check("AsyncMongoClient localhost connect failed");
    }

    constexpr int kConcurrentCallers = 6;
    std::atomic<int> callers_finished{0};
    std::atomic<int> callers_passed{0};
    bool concurrent_ok = true;
    for (int i = 0; i < kConcurrentCallers; ++i) {
        auto caller = [](AsyncMongoClient* cli,
                         int id,
                         std::atomic<int>* passed,
                         std::atomic<int>* finished) -> Task<void> {
            bool ok = true;
            for (int round = 0; round < 5; ++round) {
                MongoDocument cmd;
                const int32_t expected_marker = id * 100 + round;
                cmd.append("ping", int32_t{1});
                cmd.append("marker", expected_marker);
                auto res = co_await cli->command("admin", std::move(cmd));
                if (!res.has_value() || !res->has_value() ||
                    (*res)->document().get_int32("echo_marker", -1) != expected_marker) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                passed->fetch_add(1, std::memory_order_acq_rel);
            }
            finished->fetch_add(1, std::memory_order_acq_rel);
            co_return;
        };
        if (!galay::kernel::schedule_task(
                sched0, caller(&shared_client, i, &callers_passed, &callers_finished))) {
            concurrent_ok = false;
        }
    }

    for (int i = 0; i < 400 && callers_finished.load(std::memory_order_acquire) < kConcurrentCallers; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (callers_finished.load(std::memory_order_acquire) != kConcurrentCallers ||
        callers_passed.load(std::memory_order_acquire) != kConcurrentCallers) {
        concurrent_ok = false;
    }

    // Off-scheduler close: await shared_client.close() from sched1 while client belongs to sched0!
    std::atomic<bool> off_sched_close_done{false};
    std::atomic<bool> off_sched_close_ok{false};
    auto off_close_coro = [](AsyncMongoClient* cli,
                             std::atomic<bool>* ok_flag,
                             std::atomic<bool>* done_flag) -> Task<void> {
        auto cl = co_await cli->close();
        ok_flag->store(cl.has_value() && cli->is_closed(), std::memory_order_release);
        done_flag->store(true, std::memory_order_release);
        co_return;
    };
    if (!galay::kernel::schedule_task(
            sched1, off_close_coro(&shared_client, &off_sched_close_ok, &off_sched_close_done))) {
        concurrent_ok = false;
    }
    for (int i = 0; i < 200 && !off_sched_close_done.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // 2. MongoConnectionPool wait_queue_timeout + max_idle_time eviction + off-thread lease drop
    MongoConnectionPoolConfig pool_cfg;
    pool_cfg.max_connections = 1;
    pool_cfg.mongo.host = "127.0.0.1";
    pool_cfg.mongo.port = port;
    pool_cfg.mongo.pool.wait_queue_timeout = std::chrono::milliseconds(40);
    pool_cfg.mongo.pool.max_idle_time = std::chrono::milliseconds(35);

    MongoConnectionPool pool(sched0, pool_cfg);
    bool pool_ok = true;
    auto pool_test_coro = [&]() -> Task<bool> {
        auto first_lease_res = co_await pool.acquire();
        if (!first_lease_res.has_value() || !first_lease_res->has_value()) {
            co_return false;
        }
        auto held_lease = std::move(**first_lease_res);

        // Second acquire while sole permit is held must time out with kTimeout
        auto timed_out_res = co_await pool.acquire();
        if (!timed_out_res.has_value() ||
            timed_out_res->has_value() ||
            timed_out_res->error().type() != MongoErrorType::kTimeout) {
            co_return false;
        }

        const int conns_before = accepted_connections.load(std::memory_order_acquire);
        held_lease.release();
        if (pool.available_permits() != 1 || pool.idle_count() != 1) {
            co_return false;
        }

        // Wait past max_idle_time (35ms), then acquire again -> stale idle conn must be evicted!
        std::this_thread::sleep_for(std::chrono::milliseconds(55));
        auto fresh_lease_res = co_await pool.acquire();
        if (!fresh_lease_res.has_value() || !fresh_lease_res->has_value()) {
            co_return false;
        }
        const int conns_after = accepted_connections.load(std::memory_order_acquire);
        if (conns_after <= conns_before) {
            co_return false;
        }

        // Mark broken and drop lease on foreign thread check
        fresh_lease_res->value().mark_broken();
        fresh_lease_res->value().release();
        (void)co_await pool.close();
        co_return true;
    };

    std::atomic<bool> pool_coro_done{false};
    auto run_pool_on_sched0 = [&]() -> Task<void> {
        auto r = co_await pool_test_coro();
        pool_ok = r.has_value() && *r;
        pool_coro_done.store(true, std::memory_order_release);
        co_return;
    };
    if (!galay::kernel::schedule_task(sched0, run_pool_on_sched0())) {
        pool_ok = false;
    }
    for (int i = 0; i < 400 && !pool_coro_done.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    stop_server.store(true, std::memory_order_release);
    rt.stop();
    ::close(listen_fd);
    server.join();

    if (!concurrent_ok) {
        return fail_check("AsyncMutex concurrent command serialization failed");
    }
    if (!off_sched_close_done.load() || !off_sched_close_ok.load()) {
        return fail_check("Off-scheduler AsyncMongoClient::close() failed");
    }
    if (!pool_coro_done.load() || !pool_ok) {
        return fail_check("MongoConnectionPool wait_queue_timeout / max_idle_time test failed");
    }
    return true;
}

} // namespace

int main()
{
    if (!test_ipv6_uri_parsing()) return 1;
    if (!test_mongo_value_tag_invariants_and_bson_types()) return 2;
    if (!test_op_msg_section_kind1_flags_and_checksum()) return 3;
    if (!test_scram_bounds_nonce_and_hashed_cache()) return 4;
    if (!test_crc32c_hw_sw_equivalence()) return 5;
    if (!test_async_mutex_pool_timeouts_and_off_scheduler_close()) return 6;

    std::cout << "T17-MongoBugfixRegressions PASS\n";
    return 0;
}
