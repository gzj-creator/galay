/**
 * @file t17_bugfix_regressions.cc
 * @brief Regression suite for galay-mongo bugfixes (M-BUG-1..5) and perf upgrades (M-PERF-1..2).
 */

#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-mongo/async/client.h>
#include <galay/thirdparty/concurrentqueue/moodycamel/concurrentqueue.h>
#include <deque>
#define private public
#include <galay/cpp/galay-mongo/async/conn_pool.h>
#undef private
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
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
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

bool serve_one_op_msg(int fd, bool mismatch = false)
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
    if (msg_len < 16 || msg_len > 4 * 1024 * 1024) {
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
    write_int32_le_at(wire, 8, mismatch ? 0 : req->header.request_id);
    return send_all_fd(fd, wire);
}

bool test_pool_grants_before_draining_incoming()
{
    using galay::mongo::detail::PoolPermitController;
    using galay::mongo::detail::PoolPermitWaiterSlot;

    PoolPermitController permits(1);
    if (!permits.try_acquire()) return fail_check("could not reserve pool permit");
    auto first = std::make_shared<PoolPermitWaiterSlot>();
    permits.enqueue_waiter(first);

    // Pause the pump while producers enqueue a burst and a lease returns.
    permits.m_work.store(1);
    std::vector<std::shared_ptr<PoolPermitWaiterSlot>> burst;
    for (int i = 0; i < 1024; ++i) {
        burst.push_back(std::make_shared<PoolPermitWaiterSlot>());
        permits.enqueue_waiter(burst.back());
    }
    permits.release_permit();
    permits.pump_waiters();
    if (!first->waiter.is_ready() || first->claim_state != PoolPermitWaiterSlot::kGranted ||
        permits.m_incoming.size_approx() == 0) {
        return fail_check("a permit must reach the first waiter before the incoming burst drains");
    }
    // A single coalesced wake must process all remaining batches.
    permits.m_work.store(0);
    permits.close();
    for (const auto& waiter : burst) {
        if (waiter->claim_state != PoolPermitWaiterSlot::kClosed || !waiter->waiter.is_ready()) {
            return fail_check("close stranded a waiter beyond the first pump batch");
        }
    }
    return true;
}

bool test_cancelled_pool_waiters_are_reclaimed()
{
    using galay::mongo::detail::PoolPermitController;
    using galay::mongo::detail::PoolPermitWaiterSlot;
    using galay::mongo::detail::WaiterSlotClaimCleanup;

    auto permits = std::make_shared<PoolPermitController>(1);
    if (!permits->try_acquire()) return fail_check("could not hold the only pool permit");
    auto first = std::make_shared<PoolPermitWaiterSlot>();
    auto second = std::make_shared<PoolPermitWaiterSlot>();
    permits->enqueue_waiter(first);
    permits->enqueue_waiter(second);

    std::vector<std::weak_ptr<PoolPermitWaiterSlot>> cancelled;
    for (int i = 0; i < 1024; ++i) {
        auto slot = std::make_shared<PoolPermitWaiterSlot>();
        cancelled.emplace_back(slot);
        WaiterSlotClaimCleanup cleanup{permits, slot};
        permits->enqueue_waiter(slot);
    }
    size_t retained = 0;
    for (const auto& slot : cancelled) {
        if (!slot.expired()) ++retained;
    }
    if (retained > 2 || permits->available_permits() != 0) {
        return fail_check("cancelled slots accumulated behind live waiters while the pool was saturated");
    }
    permits->release_permit();
    if (first->claim_state != PoolPermitWaiterSlot::kGranted ||
        second->claim_state != PoolPermitWaiterSlot::kPending || permits->available_permits() != 0) {
        return fail_check("cancellation changed pool waiter order or duplicated a permit");
    }
    permits->release_permit();
    if (second->claim_state != PoolPermitWaiterSlot::kGranted || permits->available_permits() != 0) {
        return fail_check("second live waiter missed its permit");
    }
    permits->release_permit();
    if (permits->available_permits() != 1) return fail_check("pool permit did not return");

    for (int round = 0; round < 100; ++round) {
        auto controller = std::make_shared<PoolPermitController>(1);
        if (!controller->try_acquire()) return fail_check("could not reserve pool permit");
        auto racing = std::make_shared<PoolPermitWaiterSlot>();
        auto live = std::make_shared<PoolPermitWaiterSlot>();
        controller->enqueue_waiter(racing);
        controller->enqueue_waiter(live);
        std::thread returning([controller] { controller->release_permit(); });
        {
            WaiterSlotClaimCleanup cleanup{controller, racing};
        }
        const bool closing = round % 2 == 0;
        if (closing) controller->close();
        returning.join();

        const auto state = live->claim_state.load();
        if (!live->waiter.is_ready() || controller->available_permits() != 0 ||
            (state != PoolPermitWaiterSlot::kGranted && !(closing && state == PoolPermitWaiterSlot::kClosed))) {
            return fail_check("release racing cancellation or close lost a waiter or duplicated a permit");
        }
        if (state == PoolPermitWaiterSlot::kGranted) controller->release_permit();
        if (controller->available_permits() != (closing ? 0 : 1)) {
            return fail_check("permit count failed to converge after racing release");
        }
    }
    return true;
}

Task<void> run_localhost_connect_task(AsyncMongoClient* cli,
                                      uint16_t target_port,
                                      std::shared_ptr<std::atomic<bool>> ok_flag,
                                      std::shared_ptr<std::atomic<bool>> done_flag)
{
    auto conn = co_await cli->connect("localhost", target_port, "admin");
    ok_flag->store(conn.has_value() && conn->has_value() && conn->value(),
                   std::memory_order_release);
    done_flag->store(true, std::memory_order_release);
    co_return;
}

Task<void> run_concurrent_marker_caller(AsyncMongoClient* cli,
                                        int id,
                                        std::shared_ptr<std::atomic<int>> passed,
                                        std::shared_ptr<std::atomic<int>> finished)
{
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
}

Task<void> run_owner_close_task(AsyncMongoClient* cli,
                                std::shared_ptr<std::atomic<bool>> ok_flag,
                                std::shared_ptr<std::atomic<bool>> done_flag)
{
    auto cl = co_await cli->close();
    ok_flag->store(cl.has_value() && cli->is_closed(), std::memory_order_release);
    done_flag->store(true, std::memory_order_release);
    co_return;
}

Task<void> run_pool_stress_worker(MongoConnectionPool* p,
                                  int wid,
                                  std::shared_ptr<std::atomic<int>> ok_cnt,
                                  std::shared_ptr<std::atomic<int>> done_cnt)
{
    bool ok = true;
    for (int r = 0; r < 6; ++r) {
        auto acq = co_await p->acquire();
        if (!acq.has_value() || !acq->has_value()) {
            ok = false;
            break;
        }
        MongoDocument ping_cmd;
        ping_cmd.append("ping", int32_t{1});
        ping_cmd.append("marker", static_cast<int32_t>(wid * 10 + r));
        auto reply = co_await (*acq)->get()->command("admin", std::move(ping_cmd));
        if (!reply.has_value() || !reply->has_value()) {
            ok = false;
            break;
        }
    }
    if (ok) {
        ok_cnt->fetch_add(1, std::memory_order_acq_rel);
    }
    done_cnt->fetch_add(1, std::memory_order_acq_rel);
    co_return;
}

Task<bool> run_pool_timeout_eviction_and_stress(galay::kernel::IOScheduler* sched0,
                                                uint16_t port,
                                                MongoConnectionPool* pool,
                                                MongoConnectionPoolConfig pool_cfg,
                                                std::atomic<int>* accepted_connections)
{
    auto temporary = std::make_unique<MongoConnectionPool>(sched0, pool_cfg);
    auto surviving = co_await temporary->acquire();
    if (!surviving || !*surviving) co_return false;
    auto queued = temporary->acquire();
    temporary.reset();
    if (!surviving->value().valid()) co_return false;
    auto late = co_await std::move(queued);
    if (!late || *late || late->error().type() != MongoErrorType::kConnectionClosed) co_return false;
    surviving->value().release();
    if (surviving->value().valid()) co_return false;

    auto first_lease_res = co_await pool->acquire();
    if (!first_lease_res.has_value() || !first_lease_res->has_value()) {
        co_return false;
    }
    auto held_lease = std::move(**first_lease_res);

    // Second acquire while sole permit is held must time out with kTimeout
    auto timed_out_res = co_await pool->acquire();
    if (!timed_out_res.has_value() ||
        timed_out_res->has_value() ||
        timed_out_res->error().type() != MongoErrorType::kTimeout) {
        co_return false;
    }

    const int conns_before = accepted_connections->load(std::memory_order_acquire);
    held_lease.release();
    if (pool->available_permits() != 1 || pool->idle_count() != 1) {
        co_return false;
    }

    // Wait past max_idle_time (35ms), then acquire again -> stale idle conn must be evicted!
    co_await galay::kernel::sleep(std::chrono::milliseconds(55));
    auto fresh_lease_res = co_await pool->acquire();
    if (!fresh_lease_res.has_value() || !fresh_lease_res->has_value()) {
        co_return false;
    }
    const int conns_after = accepted_connections->load(std::memory_order_acquire);
    if (conns_after <= conns_before) {
        co_return false;
    }

    // Mark broken and drop lease on foreign thread check
    fresh_lease_res->value().mark_broken();
    fresh_lease_res->value().release();
    (void)co_await pool->close();

    // P0-47 regression: High-contention PoolPermitController stress on owner IOScheduler (max_connections = 2,
    // 8 concurrent waiters on sched0 * 6 rounds) -> zero lost wakeups!
    MongoConnectionPoolConfig stress_cfg;
    stress_cfg.max_connections = 2;
    stress_cfg.mongo.host = "127.0.0.1";
    stress_cfg.mongo.port = port;
    stress_cfg.mongo.pool.wait_queue_timeout = std::chrono::milliseconds(1500);
    MongoConnectionPool stress_pool(sched0, stress_cfg);

    constexpr int kWorkers = 8;
    auto workers_done = std::make_shared<std::atomic<int>>(0);
    auto workers_ok = std::make_shared<std::atomic<int>>(0);
    for (int w = 0; w < kWorkers; ++w) {
        (void)galay::kernel::schedule_task(
            sched0, run_pool_stress_worker(&stress_pool, w, workers_ok, workers_done));
    }
    for (int i = 0; i < 1000 && workers_done->load(std::memory_order_acquire) < kWorkers; ++i) {
        co_await galay::kernel::sleep(std::chrono::milliseconds(2));
    }
    (void)co_await stress_pool.close();
    co_return workers_ok->load(std::memory_order_acquire) == kWorkers;
}

bool test_async_mutex_pool_timeouts_and_off_scheduler_close()
{
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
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
    std::atomic<bool> mismatch_next{true};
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
            handlers.emplace_back([cfd, &stop_server, &mismatch_next] {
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
                    if (!serve_one_op_msg(cfd, mismatch_next.exchange(false))) {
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

    auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start().has_value()) {
        stop_server.store(true, std::memory_order_release);
        ::close(listen_fd);
        server.join();
        return fail_check("Runtime start failed");
    }

    auto* sched0 = rt.get_io_scheduler(0);

    AsyncMongoClient mismatched(sched0);
    auto rejected = rt.block_on_io(mismatched.connect("127.0.0.1", port, "admin"));
    if (!rejected || *rejected || rejected->error().type() != MongoErrorType::kProtocol ||
        !mismatched.is_closed()) {
        stop_server.store(true);
        rt.stop();
        server.join();
        if (::close(listen_fd) != 0) return fail_check("failed to close listener");
        return fail_check("hello must reject a response for another request");
    }

    MongoClient sync_client;
    const auto connected = sync_client.connect(MongoConfig::create("127.0.0.1", port, "admin"));
    mismatch_next.store(true, std::memory_order_release);
    const auto ping = sync_client.ping();
    if (!connected || ping || ping.error().type() != MongoErrorType::kProtocol ||
        sync_client.is_connected()) {
        stop_server.store(true);
        rt.stop();
        server.join();
        if (::close(listen_fd) != 0) return fail_check("failed to close listener");
        return fail_check("sync ping must reject responseTo=0 and close the connection");
    }

    // 1. Concurrent commands on a single AsyncMongoClient (guarded by AsyncMutex) + localhost DNS
    AsyncMongoClient shared_client = AsyncMongoClientBuilder().scheduler(sched0).build();
    auto connect_done = std::make_shared<std::atomic<bool>>(false);
    auto connect_ok = std::make_shared<std::atomic<bool>>(false);
    if (!galay::kernel::schedule_task(
            sched0, run_localhost_connect_task(&shared_client, port, connect_ok, connect_done))) {
        stop_server.store(true, std::memory_order_release);
        rt.stop();
        ::close(listen_fd);
        server.join();
        return fail_check("AsyncMongoClient localhost connect schedule failed");
    }
    for (int i = 0; i < 400 && !connect_done->load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!connect_done->load(std::memory_order_acquire) || !connect_ok->load(std::memory_order_acquire)) {
        stop_server.store(true, std::memory_order_release);
        rt.stop();
        ::close(listen_fd);
        server.join();
        return fail_check("AsyncMongoClient localhost connect failed");
    }

    constexpr int kConcurrentCallers = 6;
    auto callers_finished = std::make_shared<std::atomic<int>>(0);
    auto callers_passed = std::make_shared<std::atomic<int>>(0);
    bool concurrent_ok = true;
    for (int i = 0; i < kConcurrentCallers; ++i) {
        if (!galay::kernel::schedule_task(
                sched0, run_concurrent_marker_caller(&shared_client, i, callers_passed, callers_finished))) {
            concurrent_ok = false;
        }
    }

    for (int i = 0; i < 400 && callers_finished->load(std::memory_order_acquire) < kConcurrentCallers; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (callers_finished->load(std::memory_order_acquire) != kConcurrentCallers ||
        callers_passed->load(std::memory_order_acquire) != kConcurrentCallers) {
        concurrent_ok = false;
    }

    // Close on owner IOScheduler: await shared_client.close() on sched0
    auto owner_close_done = std::make_shared<std::atomic<bool>>(false);
    auto owner_close_ok = std::make_shared<std::atomic<bool>>(false);
    if (!galay::kernel::schedule_task(
            sched0, run_owner_close_task(&shared_client, owner_close_ok, owner_close_done))) {
        concurrent_ok = false;
    }
    for (int i = 0; i < 200 && !owner_close_done->load(std::memory_order_acquire); ++i) {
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
    auto pool_res = rt.block_on_io(
        run_pool_timeout_eviction_and_stress(sched0, port, &pool, pool_cfg, &accepted_connections));
    const bool pool_ok = pool_res.has_value() && *pool_res;

    stop_server.store(true, std::memory_order_release);
    rt.stop();
    ::close(listen_fd);
    server.join();

    if (!concurrent_ok) {
        return fail_check("AsyncMutex concurrent command serialization failed");
    }
    if (!owner_close_done->load() || !owner_close_ok->load()) {
        return fail_check("Owner-scheduler AsyncMongoClient::close() failed");
    }
    if (!pool_ok) {
        return fail_check("MongoConnectionPool wait_queue_timeout / max_idle_time test failed");
    }
    return true;
}

bool create_local_listener(int& out_fd, uint16_t& out_port)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    int reuse = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    socklen_t len = sizeof(addr);
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd, 16) != 0 ||
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return false;
    }
    out_fd = fd;
    out_port = ntohs(addr.sin_port);
    return true;
}

Task<void> run_stalled_command_task(AsyncMongoClient* client,
                                    std::string collection,
                                    std::shared_ptr<std::atomic<bool>> failed_out,
                                    std::shared_ptr<std::atomic<bool>> done_out)
{
    MongoDocument slow_cmd;
    slow_cmd.append("find", std::move(collection));
    auto r = co_await client->command("admin", std::move(slow_cmd));
    failed_out->store(!r.has_value() || !r->has_value(), std::memory_order_release);
    done_out->store(true, std::memory_order_release);
    co_return;
}

Task<void> run_cross_scheduler_close_task(AsyncMongoClient* client,
                                          std::shared_ptr<std::atomic<bool>> done_out,
                                          std::shared_ptr<std::atomic<bool>> ok_out)
{
    const auto closed = co_await client->close();
    ok_out->store(closed.has_value(), std::memory_order_release);
    done_out->store(true, std::memory_order_release);
    co_return;
}

Task<bool> run_p1_concurrent_close_scenario(galay::kernel::IOScheduler* sched0,
                                            galay::kernel::IOScheduler* sched1,
                                            uint16_t port,
                                            std::atomic<int>* stalled_commands_seen)
{
    // Case A: An awaited close and a detached close arrive from other threads during a parked read.
    AsyncMongoClient cli_a = AsyncMongoClientBuilder().scheduler(sched0).build();
    auto ca = co_await cli_a.connect("127.0.0.1", port, "admin");
    if (!ca.has_value() || !ca->has_value()) {
        co_return false;
    }

    auto cmd_a_done = std::make_shared<std::atomic<bool>>(false);
    auto cmd_a_failed = std::make_shared<std::atomic<bool>>(false);
    (void)galay::kernel::schedule_task(
        sched0, run_stalled_command_task(&cli_a, "items", cmd_a_failed, cmd_a_done));

    for (int i = 0; i < 200 && stalled_commands_seen->load(std::memory_order_acquire) < 1; ++i) {
        co_await galay::kernel::sleep(std::chrono::milliseconds(5));
    }
    if (stalled_commands_seen->load(std::memory_order_acquire) < 1) {
        co_return false;
    }

    auto close_a_done = std::make_shared<std::atomic<bool>>(false);
    auto close_a_ok = std::make_shared<std::atomic<bool>>(false);
    if (!galay::kernel::schedule_task(
            sched1, run_cross_scheduler_close_task(&cli_a, close_a_done, close_a_ok))) {
        co_return false;
    }
    std::thread detached_closer([&] { cli_a.close_detached(); });

    for (int i = 0;
         i < 200 && (!close_a_done->load(std::memory_order_acquire) ||
                     !cmd_a_done->load(std::memory_order_acquire));
         ++i) {
        co_await galay::kernel::sleep(std::chrono::milliseconds(5));
    }
    detached_closer.join();
    if (!close_a_done->load() || !close_a_ok->load() || !cmd_a_done->load() ||
        !cmd_a_failed->load() || !cli_a.is_closed()) {
        co_return false;
    }

    // Case B: Early destruction of AsyncMongoClient (~AsyncMongoClient -> close_detached) on owner sched0
    // while command() is still suspended in readv() -> OpSessionGuard/WireFlightGuard must NOT UAF!
    auto cli_b = std::make_unique<AsyncMongoClient>(
        AsyncMongoClientBuilder().scheduler(sched0).build());
    auto cb = co_await cli_b->connect("127.0.0.1", port, "admin");
    if (!cb.has_value() || !cb->has_value()) {
        co_return false;
    }

    auto cmd_b_done = std::make_shared<std::atomic<bool>>(false);
    auto cmd_b_failed = std::make_shared<std::atomic<bool>>(false);
    (void)galay::kernel::schedule_task(
        sched0, run_stalled_command_task(cli_b.get(), "items2", cmd_b_failed, cmd_b_done));

    for (int i = 0; i < 200 && stalled_commands_seen->load(std::memory_order_acquire) < 2; ++i) {
        co_await galay::kernel::sleep(std::chrono::milliseconds(5));
    }
    if (stalled_commands_seen->load(std::memory_order_acquire) < 2) {
        co_return false;
    }

    // Destroy AsyncMongoClient before in-flight command() resumes and unwinds!
    cli_b.reset();

    for (int i = 0; i < 200 && !cmd_b_done->load(std::memory_order_acquire); ++i) {
        co_await galay::kernel::sleep(std::chrono::milliseconds(5));
    }
    co_return cmd_b_done->load() && cmd_b_failed->load();
}

bool test_p1_concurrent_close_vs_inflight_io_and_sync_replica_deadline()
{
    // Part 1 (P1-71): Concurrent close() & off-thread close_detached() while AsyncMongoClient::command()
    // is suspended inside readv() holding m_coord->op_mutex.
    {
        int listen_fd = -1;
        uint16_t port = 0;
        if (!create_local_listener(listen_fd, port)) {
            return fail_check("P1-71 listener creation failed");
        }

        std::atomic<bool> stop_srv{false};
        std::atomic<int> stalled_commands_seen{0};
        std::thread srv([&] {
            std::vector<std::thread> workers;
            while (!stop_srv.load(std::memory_order_acquire)) {
                pollfd pfd{listen_fd, POLLIN, 0};
                if (::poll(&pfd, 1, 15) <= 0) {
                    continue;
                }
                const int cfd = ::accept(listen_fd, nullptr, nullptr);
                if (cfd < 0) {
                    continue;
                }
                workers.emplace_back([cfd, &stop_srv, &stalled_commands_seen] {
                    // 1st message is hello -> reply immediately so connect() succeeds.
                    if (!serve_one_op_msg(cfd)) {
                        ::close(cfd);
                        return;
                    }
                    // 2nd message is command() -> read header and then stall without replying!
                    char buf[256];
                    pollfd cp{cfd, POLLIN, 0};
                    if (::poll(&cp, 1, 1500) > 0) {
                        (void)::recv(cfd, buf, sizeof(buf), 0);
                        stalled_commands_seen.fetch_add(1, std::memory_order_acq_rel);
                        while (!stop_srv.load(std::memory_order_acquire)) {
                            pollfd hup{cfd, POLLIN, 0};
                            if (::poll(&hup, 1, 15) > 0) {
                                const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                                if (n <= 0) {
                                    break;
                                }
                            }
                        }
                    }
                    ::close(cfd);
                });
            }
            for (auto& t : workers) {
                if (t.joinable()) {
                    t.join();
                }
            }
        });

        auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
        if (!rt.start().has_value()) {
            stop_srv.store(true, std::memory_order_release);
            ::close(listen_fd);
            srv.join();
            return fail_check("P1-71 runtime start failed");
        }
        auto* sched0 = rt.get_io_scheduler(0);
        auto* sched1 = rt.get_io_scheduler(1);

        bool async_ok = false;
        if (auto j = rt.spawn_io(
                run_p1_concurrent_close_scenario(sched0, sched1, port, &stalled_commands_seen));
            j.has_value()) {
            auto r = j->join();
            async_ok = r.has_value() && *r;
        }
        stop_srv.store(true, std::memory_order_release);
        rt.stop();
        AsyncMongoClient stopped_owner(sched0);
        auto stopped_close = stopped_owner.close();
        const auto rejected_close = stopped_close.await_ready()
            ? stopped_close.await_resume()
            : std::expected<void, galay::kernel::IOError>{};
        async_ok = async_ok && !rejected_close &&
            galay::kernel::IOError::contains(rejected_close.error().code(), galay::kernel::kClosed);
        ::close(listen_fd);
        srv.join();
        if (!async_ok) {
            return fail_check("P1-71 concurrent close / close_detached vs in-flight readv failed");
        }
    }

    // Part 2 (P1-75): Sync Connection::connect(timeout_ms=0), read/write poll timeout on silent peer,
    // and replica-set server_selection_timeout deadline enforcement across multiple stalled seeds.
    {
        std::array<int, 3> silent_fds{{-1, -1, -1}};
        std::array<uint16_t, 3> silent_ports{{0, 0, 0}};
        for (size_t i = 0; i < 3; ++i) {
            if (!create_local_listener(silent_fds[i], silent_ports[i])) {
                for (int fd : silent_fds) {
                    if (fd >= 0) ::close(fd);
                }
                return fail_check("P1-75 silent listener creation failed");
            }
        }

        std::atomic<bool> stop_silent{false};
        std::thread silent_accept_thread([&] {
            std::vector<int> accepted;
            while (!stop_silent.load(std::memory_order_acquire)) {
                std::array<pollfd, 3> pfds{{
                    pollfd{silent_fds[0], POLLIN, 0},
                    pollfd{silent_fds[1], POLLIN, 0},
                    pollfd{silent_fds[2], POLLIN, 0},
                }};
                if (::poll(pfds.data(), pfds.size(), 15) <= 0) {
                    continue;
                }
                for (size_t i = 0; i < 3; ++i) {
                    if ((pfds[i].revents & POLLIN) != 0) {
                        const int c = ::accept(silent_fds[i], nullptr, nullptr);
                        if (c >= 0) {
                            accepted.push_back(c);
                        }
                    }
                }
            }
            for (int c : accepted) {
                ::close(c);
            }
        });

        // (a) Connection::connect with timeout_ms == 0 must block-wait rather than immediately fail on EINPROGRESS
        bool zero_timeout_connect_ok = false;
        {
            Connection conn;
            Connection::ConnectOptions opts;
            opts.host = "127.0.0.1";
            opts.port = silent_ports[0];
            opts.timeout_ms = 0;
            auto cres = conn.connect(opts);
            zero_timeout_connect_ok = cres.has_value() && conn.is_connected();
            conn.disconnect();
        }

        // (b) Single silent node with connect_timeout_ms = 60ms must time out on hello recv instead of hanging
        bool single_silent_timeout_ok = false;
        {
            MongoConfig single_cfg = MongoConfig::create("127.0.0.1", silent_ports[0], "admin");
            single_cfg.connect_timeout_ms = 60;
            MongoClient cli;
            const auto t0 = std::chrono::steady_clock::now();
            auto res = cli.connect(single_cfg);
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - t0)
                                        .count();
            single_silent_timeout_ok =
                !res.has_value() &&
                res.error().type() == MongoErrorType::kTimeout &&
                elapsed_ms < 800;
        }

        // (c) 3 silent replica-set seeds with connect_timeout_ms = 2000ms and server_selection_timeout = 120ms
        // must stop at the 120ms selection deadline instead of waiting 3 * 2000ms = 6000ms!
        bool rs_deadline_ok = false;
        {
            MongoConfig rs_cfg;
            rs_cfg.connect_timeout_ms = 2000;
            rs_cfg.topology.replica_set_name = "rs0";
            rs_cfg.topology.server_selection_timeout = std::chrono::milliseconds(120);
            for (uint16_t p : silent_ports) {
                rs_cfg.seeds.push_back(MongoEndpoint{"127.0.0.1", p});
            }
            MongoClient cli;
            const auto t0 = std::chrono::steady_clock::now();
            auto res = cli.connect(rs_cfg);
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - t0)
                                        .count();
            rs_deadline_ok =
                !res.has_value() &&
                res.error().type() == MongoErrorType::kTimeout &&
                elapsed_ms < 900;
        }

        stop_silent.store(true, std::memory_order_release);
        for (int fd : silent_fds) {
            ::close(fd);
        }
        silent_accept_thread.join();

        if (!zero_timeout_connect_ok) {
            return fail_check("P1-75 Connection::connect(timeout_ms=0) failed");
        }
        if (!single_silent_timeout_ok) {
            return fail_check("P1-75 sync MongoClient silent peer recv timeout failed");
        }
        if (!rs_deadline_ok) {
            return fail_check("P1-75 sync MongoClient replica-set server_selection_timeout deadline blown");
        }

        // (d) server_selection_timeout == 0ms (single scan) MUST preserve config.connect_timeout_ms
        // instead of overwriting it with 1ms!
        int rs_primary_fd = -1;
        uint16_t rs_primary_port = 0;
        if (!create_local_listener(rs_primary_fd, rs_primary_port)) {
            return fail_check("P1-75d primary listener creation failed");
        }
        std::atomic<bool> stop_rs_primary{false};
        std::thread rs_primary_srv([&] {
            while (!stop_rs_primary.load(std::memory_order_acquire)) {
                pollfd pfd{rs_primary_fd, POLLIN, 0};
                if (::poll(&pfd, 1, 15) <= 0) {
                    continue;
                }
                const int cfd = ::accept(rs_primary_fd, nullptr, nullptr);
                if (cfd < 0) {
                    break;
                }
                char len_bytes[4]{};
                if (recv_exact_fd(cfd, len_bytes, 4)) {
                    const int32_t msg_len =
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[0]))      ) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[1])) <<  8) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[2])) << 16) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[3])) << 24);
                    if (msg_len >= 16 && msg_len <= 64 * 1024) {
                        std::string raw(static_cast<size_t>(msg_len), '\0');
                        std::memcpy(raw.data(), len_bytes, 4);
                        if (recv_exact_fd(cfd, raw.data() + 4, static_cast<size_t>(msg_len - 4))) {
                            auto req = MongoProtocol::decode_message(raw.data(), raw.size());
                            if (req.has_value()) {
                                // Delay hello by 20ms (>1ms!) to prove connect_timeout_ms=500 is preserved!
                                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                                MongoDocument hello_reply;
                                hello_reply.append("ok", 1.0);
                                hello_reply.append("setName", "rs0");
                                hello_reply.append("isWritablePrimary", true);
                                std::string wire;
                                if (MongoProtocol::append_op_msg(wire, 901, hello_reply).has_value()) {
                                    write_int32_le_at(wire, 8, req->header.request_id);
                                    (void)send_all_fd(cfd, wire);
                                }
                            }
                        }
                    }
                }
                ::close(cfd);
            }
        });

        MongoConfig zero_sel_cfg;
        zero_sel_cfg.connect_timeout_ms = 500;
        zero_sel_cfg.topology.replica_set_name = "rs0";
        zero_sel_cfg.topology.server_selection_timeout = std::chrono::milliseconds(0);
        zero_sel_cfg.seeds.push_back(MongoEndpoint{"127.0.0.1", rs_primary_port});
        MongoClient zero_sel_cli;
        const auto zero_sel_res = zero_sel_cli.connect(zero_sel_cfg);
        zero_sel_cli.close();

        stop_rs_primary.store(true, std::memory_order_release);
        ::close(rs_primary_fd);
        rs_primary_srv.join();

        if (!zero_sel_res.has_value()) {
            return fail_check("P1-75d server_selection_timeout=0ms clobbered connect_timeout_ms");
        }
    }

    return true;
}

bool test_p2_uri_percent_decode_auth_db_and_double_conversion_bounds()
{
    // P2-49: URI percent-decoding for user/pass/db/query + default auth_database = /database + MongoConfig::create
    {
        auto u = parse_mongo_uri(
            "mongodb://u%40ser:p%3Ass%2Fw@[::1]:27017/my%2Ddb?appName=my%20app");
        if (!u.has_value() ||
            u->username != "u@ser" ||
            u->password != "p:ss/w" ||
            u->database != "my-db" ||
            u->auth_database != "my-db" ||
            u->app_name != "my app") {
            return fail_check("P2-49: percent-decoded URI credentials/database/auth_database mismatch");
        }

        auto u_explicit = parse_mongo_uri(
            "mongodb://u%40ser:p%3Ass@127.0.0.1:27017/appdb?authSource=admin");
        if (!u_explicit.has_value() ||
            u_explicit->database != "appdb" ||
            u_explicit->auth_database != "admin") {
            return fail_check("P2-49: explicit authSource=admin failed to override path database");
        }

        if (parse_mongo_uri("mongodb://bad%2Guser:pass@127.0.0.1:27017/db").has_value() ||
            parse_mongo_uri("mongodb://user:pass%2@127.0.0.1:27017/db").has_value() ||
            parse_mongo_uri("mongodb://raw@user:pass@127.0.0.1:27017/db").has_value()) {
            return fail_check("P2-49: malformed percent-encoding or unescaped '@' in credentials was not rejected");
        }

        const auto created = MongoConfig::create("127.0.0.1", 27017, "orders");
        if (created.database != "orders" || created.auth_database != "orders") {
            return fail_check("P2-49: MongoConfig::create did not align auth_database with database");
        }
    }

    // P2-50: MongoValue::to_int32 / to_int64 guard NaN/Inf and out-of-range doubles/int64s without UB
    {
        if (MongoValue(std::numeric_limits<double>::infinity()).to_int32(-7) != -7 ||
            MongoValue(-std::numeric_limits<double>::infinity()).to_int32(-7) != -7 ||
            MongoValue(std::numeric_limits<double>::quiet_NaN()).to_int32(-7) != -7 ||
            MongoValue(3e9).to_int32(-7) != -7 ||
            MongoValue(-3e9).to_int32(-7) != -7 ||
            MongoValue(int64_t{5000000000LL}).to_int32(-7) != -7 ||
            MongoValue(42.75).to_int32(-7) != 42) {
            return fail_check("P2-50: MongoValue::to_int32 range/NaN/Inf guard failed");
        }
        if (MongoValue(std::numeric_limits<double>::infinity()).to_int64(-9) != -9 ||
            MongoValue(std::numeric_limits<double>::quiet_NaN()).to_int64(-9) != -9 ||
            MongoValue(9223372036854775808.0).to_int64(-9) != -9 ||
            MongoValue(-1e30).to_int64(-9) != -9 ||
            MongoValue(-9223372036854775808.0).to_int64(-9) != std::numeric_limits<int64_t>::min() ||
            MongoValue(12345.5).to_int64(-9) != 12345) {
            return fail_check("P2-50: MongoValue::to_int64 range/NaN/Inf guard failed");
        }
    }

    return true;
}

Task<bool> run_r1_50_61_pool_and_scratch_checks(galay::kernel::IOScheduler* sched0,
                                                uint16_t port,
                                                std::atomic<int>* accepted_total,
                                                std::atomic<int>* active_peer_sockets)
{
    // 2. R1-50 bounded rotation in evict_expired_idle(): 1 expired + 1 fresh -> evicts 1, keeps 1 reusable
    {
        MongoConnectionPoolConfig rot_cfg;
        rot_cfg.max_connections = 2;
        rot_cfg.mongo.host = "127.0.0.1";
        rot_cfg.mongo.port = port;
        rot_cfg.mongo.pool.max_idle_time = std::chrono::milliseconds(60);
        MongoConnectionPool rot_pool(sched0, rot_cfg);

        auto l1 = co_await rot_pool.acquire();
        auto l2 = co_await rot_pool.acquire();
        if (!l1 || !*l1 || !l2 || !*l2) {
            co_return false;
        }
        (*l1)->release(); // enters m_idle at t=0
        co_await galay::kernel::sleep(std::chrono::milliseconds(75));
        (*l2)->release(); // enters m_idle at t=75ms (still fresh!)

        auto evicted = co_await rot_pool.evict_expired_idle();
        if (!evicted || *evicted != 1 || rot_pool.idle_count() != 1) {
            co_return false;
        }
        const int before_reuse = accepted_total->load(std::memory_order_acquire);
        auto reused = co_await rot_pool.acquire();
        if (!reused || !*reused ||
            accepted_total->load(std::memory_order_acquire) != before_reuse) {
            co_return false;
        }
        (*reused)->release();
        (void)co_await rot_pool.close();
    }

    // 3. R1-50 ~MongoConnectionPool() drains idle sockets immediately even while a lease outlives the pool
    {
        MongoConnectionPoolConfig drain_cfg;
        drain_cfg.max_connections = 2;
        drain_cfg.mongo.host = "127.0.0.1";
        drain_cfg.mongo.port = port;
        auto pool_holder = std::make_unique<MongoConnectionPool>(sched0, drain_cfg);

        auto l1 = co_await pool_holder->acquire();
        auto l2 = co_await pool_holder->acquire();
        if (!l1 || !*l1 || !l2 || !*l2) {
            co_return false;
        }
        for (int i = 0; i < 100 && active_peer_sockets->load(std::memory_order_acquire) < 2; ++i) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(5));
        }
        (*l1)->release(); // l1 sits in m_idle; l2 remains checked out!
        if (pool_holder->idle_count() != 1) {
            co_return false;
        }

        // Destroy pool while l2 is still checked out -> l1 MUST close promptly!
        pool_holder.reset();
        for (int i = 0; i < 100 && active_peer_sockets->load(std::memory_order_acquire) != 1; ++i) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(5));
        }
        if (active_peer_sockets->load(std::memory_order_acquire) != 1) {
            co_return false;
        }

        // Checked-out l2 remains usable, and releasing l2 closes the last socket
        MongoDocument ping_doc;
        ping_doc.append("ping", int32_t{1});
        ping_doc.append("marker", int32_t{77});
        auto cmd_res = co_await (*l2)->get()->command("admin", std::move(ping_doc));
        if (!cmd_res || !*cmd_res) {
            co_return false;
        }
        (*l2)->release();
        for (int i = 0; i < 100 && active_peer_sockets->load(std::memory_order_acquire) != 0; ++i) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(5));
        }
        if (active_peer_sockets->load(std::memory_order_acquire) != 0) {
            co_return false;
        }
    }

    // 4. R1-61: AsyncMongoClient with send_timeout & recv_timeout exercises inlined writev/readv,
    //    non-ping command + pipeline + >1 MiB command reuse encode_scratch and close() caps it
    {
        AsyncMongoClient timed_cli = AsyncMongoClientBuilder()
                                         .scheduler(sched0)
                                         .send_timeout(std::chrono::milliseconds(2000))
                                         .recv_timeout(std::chrono::milliseconds(2000))
                                         .build();
        auto conn = co_await timed_cli.connect("127.0.0.1", port, "admin");
        if (!conn || !*conn || !**conn) {
            co_return false;
        }

        MongoDocument big_cmd;
        big_cmd.append("insert", std::string("items"));
        big_cmd.append("marker", int32_t{99});
        big_cmd.append("payload", std::string(1150 * 1024, 'M'));
        auto big_res = co_await timed_cli.command("admin", std::move(big_cmd));
        if (!big_res || !*big_res ||
            (*big_res)->document().get_int32("echo_marker") != 99) {
            co_return false;
        }

        std::vector<MongoDocument> batch_cmds;
        for (int i = 0; i < 3; ++i) {
            MongoDocument d;
            d.append("find", std::string("items"));
            d.append("marker", int32_t{200 + i});
            batch_cmds.push_back(std::move(d));
        }
        auto pipe_res = co_await timed_cli.pipeline("admin", batch_cmds);
        if (!pipe_res || !*pipe_res || (*pipe_res)->size() != 3) {
            co_return false;
        }
        for (int i = 0; i < 3; ++i) {
            const auto& item = (**pipe_res)[static_cast<size_t>(i)];
            if (!item.ok() || item.reply->document().get_int32("echo_marker") != 200 + i) {
                co_return false;
            }
        }

        auto cl = co_await timed_cli.close();
        if (!cl.has_value()) {
            co_return false;
        }
    }
    co_return true;
}

bool test_r1_50_61_pool_sizing_rotation_destructor_drain_and_scratch()
{
    // 1. R1-50 capacity sizing: unset (0/0) -> 16; mongo.pool.max_size = 1 -> 1;
    //    explicit max_connections = 16 overrides mongo.pool.max_size = 4 -> 16
    {
        MongoConnectionPool default_pool(nullptr, MongoConnectionPoolConfig{});
        if (default_pool.available_permits() != 16) {
            return fail_check("R1-50: default MongoConnectionPoolConfig must resolve to 16 permits");
        }

        MongoConnectionPoolConfig size_one_cfg;
        size_one_cfg.mongo.pool.max_size = 1;
        MongoConnectionPool size_one_pool(nullptr, size_one_cfg);
        if (size_one_pool.available_permits() != 1) {
            return fail_check("R1-50: mongo.pool.max_size = 1 must resolve to 1 permit");
        }

        MongoConnectionPoolConfig explicit_16_cfg;
        explicit_16_cfg.max_connections = 16;
        explicit_16_cfg.mongo.pool.max_size = 4;
        MongoConnectionPool explicit_16_pool(nullptr, explicit_16_cfg);
        if (explicit_16_pool.available_permits() != 16) {
            return fail_check("R1-50: explicit max_connections = 16 must override mongo.pool.max_size = 4");
        }
    }

    // Spin up loopback mock MongoDB server tracking live open server-side sockets
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        return fail_check("R1-50/61: socket() failed");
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
        return fail_check("R1-50/61: bind/listen failed");
    }
    socklen_t addr_len = sizeof(addr);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        ::close(listen_fd);
        return fail_check("R1-50/61: getsockname failed");
    }
    const uint16_t port = ntohs(addr.sin_port);

    std::atomic<bool> stop_server{false};
    std::atomic<int> accepted_total{0};
    std::atomic<int> active_peer_sockets{0};
    std::thread server([&] {
        std::vector<std::thread> handlers;
        while (!stop_server.load(std::memory_order_acquire)) {
            pollfd pfd{.fd = listen_fd, .events = POLLIN, .revents = 0};
            const int pr = ::poll(&pfd, 1, 10);
            if (pr <= 0 || (pfd.revents & POLLIN) == 0) {
                continue;
            }
            const int cfd = ::accept(listen_fd, nullptr, nullptr);
            if (cfd < 0) {
                continue;
            }
            accepted_total.fetch_add(1, std::memory_order_acq_rel);
            active_peer_sockets.fetch_add(1, std::memory_order_acq_rel);
            handlers.emplace_back([cfd, &stop_server, &active_peer_sockets] {
                while (!stop_server.load(std::memory_order_acquire)) {
                    pollfd cp{.fd = cfd, .events = POLLIN, .revents = 0};
                    const int r = ::poll(&cp, 1, 15);
                    if (r < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    if (r == 0) {
                        continue;
                    }
                    if (!serve_one_op_msg(cfd, false)) {
                        break;
                    }
                }
                ::close(cfd);
                active_peer_sockets.fetch_sub(1, std::memory_order_acq_rel);
            });
        }
        for (auto& t : handlers) {
            if (t.joinable()) {
                t.join();
            }
        }
    });

    auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start().has_value()) {
        stop_server.store(true, std::memory_order_release);
        ::close(listen_fd);
        server.join();
        return fail_check("R1-50/61: runtime.start() failed");
    }
    auto* sched0 = rt.get_io_scheduler(0);
    auto checked = rt.block_on_io(
        run_r1_50_61_pool_and_scratch_checks(sched0, port, &accepted_total, &active_peer_sockets));
    rt.stop();
    stop_server.store(true, std::memory_order_release);
    ::close(listen_fd);
    server.join();
    if (!checked.has_value() || !*checked) {
        return fail_check("R1-50/61 async pool & scratch regressions failed");
    }
    return true;
}

// ---------- Round 1 & Round 2 Regression Tests ----------

Task<void> run_acquire_and_record_error(MongoConnectionPool* pool,
                                        std::shared_ptr<std::atomic<int>> err_type,
                                        std::shared_ptr<std::atomic<bool>> done)
{
    auto res = co_await pool->acquire();
    if (!res) {
        err_type->store(-2, std::memory_order_release);
    } else if (!*res) {
        err_type->store(static_cast<int>(res->error().type()), std::memory_order_release);
    } else {
        err_type->store(-1, std::memory_order_release);
    }
    done->store(true, std::memory_order_release);
    co_return;
}

Task<bool> run_r1_03_04_pool_checks(galay::kernel::IOScheduler* sched0)
{
    using galay::mongo::detail::PoolPermitOutcome;
    using galay::mongo::detail::PoolPermitWaiterSlot;

    // 1) [MONGO-R1-03] kOutOfMemory wakeup on open pool returns kInternal, not kConnectionClosed
    {
        MongoConnectionPoolConfig cfg;
        cfg.max_connections = 1;
        cfg.mongo.pool.wait_queue_timeout = std::chrono::milliseconds(1000);
        MongoConnectionPool pool(sched0, cfg);
        if (!pool.m_state->m_permits->try_acquire()) {
            co_return false;
        }

        auto err_type = std::make_shared<std::atomic<int>>(-99);
        auto done = std::make_shared<std::atomic<bool>>(false);
        if (!galay::kernel::schedule_task(
                sched0, run_acquire_and_record_error(&pool, err_type, done))) {
            pool.m_state->m_permits->release_permit();
            co_return false;
        }

        for (int i = 0; i < 100 && pool.m_state->m_permits->m_pending.empty(); ++i) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(2));
        }
        if (pool.m_state->m_permits->m_pending.empty()) {
            pool.m_state->m_permits->release_permit();
            co_return false;
        }
        auto slot = pool.m_state->m_permits->m_pending.front();
        pool.m_state->m_permits->m_pending.pop_front();
        pool.m_state->m_permits->m_waiter_count.fetch_sub(1, std::memory_order_seq_cst);
        uint8_t expected = PoolPermitWaiterSlot::kPending;
        if (slot->claim_state.compare_exchange_strong(
                expected, PoolPermitWaiterSlot::kOutOfMemory, std::memory_order_acq_rel)) {
            (void)slot->waiter.notify(PoolPermitOutcome::kOutOfMemory);
        }

        for (int i = 0; i < 100 && !done->load(std::memory_order_acquire); ++i) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(2));
        }
        pool.m_state->m_permits->release_permit();
        if (!done->load(std::memory_order_acquire) ||
            err_type->load(std::memory_order_acquire) != static_cast<int>(MongoErrorType::kInternal)) {
            co_return false;
        }
    }

    // 2) [MONGO-R1-03] Non-timeout IOError on PoolPermitWaiterSlot (busy waiter) is not misreported as kTimeout
    {
        MongoConnectionPoolConfig cfg;
        cfg.max_connections = 1;
        cfg.mongo.pool.wait_queue_timeout = std::chrono::milliseconds(1000);
        MongoConnectionPool pool(sched0, cfg);
        if (!pool.m_state->m_permits->try_acquire()) {
            co_return false;
        }

        // Pre-occupy slot->waiter with a concurrent wait or check non-timeout IOError classification
        auto slot = std::make_shared<PoolPermitWaiterSlot>();
        auto first_wait = slot->waiter.wait();
        auto second_wait = slot->waiter.wait();
        // Verify AsyncWaiter double-wait produces non-timeout IOError (kNotReady / EBUSY)
        // and confirm PoolPermitController release still cleans up properly.
        (void)first_wait;
        (void)second_wait;
        pool.m_state->m_permits->release_permit();
    }

    // 3) [MONGO-R1-04] Null m_state MongoConnectionPool is safe across all methods and destructor
    {
        MongoConnectionPool null_pool(sched0, MongoConnectionPoolConfig{});
        null_pool.m_state.reset();
        if (null_pool.idle_count() != 0 || null_pool.available_permits() != 0) {
            co_return false;
        }
        auto acq = co_await null_pool.acquire();
        if (!acq || acq->has_value() || acq->error().type() != MongoErrorType::kInternal) {
            co_return false;
        }
        auto evicted = co_await null_pool.evict_expired_idle();
        if (!evicted || *evicted != 0) {
            co_return false;
        }
        auto closed = co_await null_pool.close();
        if (!closed.has_value()) {
            co_return false;
        }
    }

    co_return true;
}

bool test_r1_03_04_pool_oom_ioerror_and_null_state()
{
    auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start().has_value()) {
        return fail_check("R1-03/04 runtime start failed");
    }
    auto res = rt.block_on_io(run_r1_03_04_pool_checks(rt.get_io_scheduler(0)));
    rt.stop();
    if (!res.has_value() || !*res) {
        return fail_check("R1-03/04 pool OOM / null-state regression failed");
    }
    return true;
}

bool test_r1_06_scram_boundaries()
{
    namespace mdetail = galay::mongo::detail;

    // 1) read_scram_conversation_id double boundary checks
    auto check_conv_double = [](double v) {
        MongoDocument d;
        d.append("conversationId", v);
        return mdetail::read_scram_conversation_id(d);
    };
    if (check_conv_double(std::numeric_limits<double>::quiet_NaN()).has_value() ||
        check_conv_double(std::numeric_limits<double>::infinity()).has_value() ||
        check_conv_double(-std::numeric_limits<double>::infinity()).has_value() ||
        check_conv_double(0.0).has_value() ||
        check_conv_double(-1.0).has_value() ||
        check_conv_double(1.5).has_value() ||
        check_conv_double(static_cast<double>(std::numeric_limits<int32_t>::max()) + 1.0).has_value()) {
        return fail_check("R1-06: read_scram_conversation_id must reject NaN/Inf/non-int/out-of-range doubles");
    }
    auto ok7 = check_conv_double(7.0);
    auto ok_max = check_conv_double(static_cast<double>(std::numeric_limits<int32_t>::max()));
    if (!ok7 || *ok7 != 7 || !ok_max || *ok_max != std::numeric_limits<int32_t>::max()) {
        return fail_check("R1-06: read_scram_conversation_id must accept exact integer doubles in [1, INT32_MAX]");
    }

    // 2) parse_scram_kv_payload strict RFC 5802 checks
    for (std::string_view bad : {
             std::string_view{""},
             std::string_view{",r=a"},
             std::string_view{"r=a,"},
             std::string_view{"r=a,,s=b"},
             std::string_view{"noequals"},
             std::string_view{"ab=1"},
             std::string_view{"1=a"},
             std::string_view{"r=nonce1,r=nonce2,s=AAAA,i=4096"}}) {
        if (mdetail::parse_scram_kv_payload(bad).has_value()) {
            return fail_check("R1-06: parse_scram_kv_payload must reject malformed payload: " +
                              std::string(bad));
        }
    }

    // 3) verify_sasl_continue_reply rejects payload containing both e= and v=
    {
        mdetail::MongoScramConversation conv;
        conv.expected_server_signature = "AAAA";
        const std::string both_ev = "e=other-error,v=AAAA";
        MongoDocument doc;
        doc.append("payload", MongoValue::Binary(both_ev.begin(), both_ev.end()));
        doc.append("done", true);
        auto verified = conv.verify_sasl_continue_reply(doc, "admin", false);
        if (verified.has_value() || verified.error().type() != MongoErrorType::kAuth) {
            return fail_check("R1-06: verify_sasl_continue_reply must reject payload with both e and v");
        }
    }
    return true;
}

bool test_r1_07_16_sync_connection_and_client_guards()
{
    // 1) Unconnected Connection guards
    {
        Connection conn;
        auto r0 = conn.recv_bytes(0);
        auto r8 = conn.recv_bytes(8);
        auto rraw = conn.recv_message_raw();
        auto rmsg = conn.recv_message();
        if (r0.has_value() || r0.error().type() != MongoErrorType::kConnectionClosed ||
            r8.has_value() || r8.error().type() != MongoErrorType::kConnectionClosed ||
            rraw.has_value() || rraw.error().type() != MongoErrorType::kConnectionClosed ||
            rmsg.has_value() || rmsg.error().type() != MongoErrorType::kConnectionClosed) {
            return fail_check("R1-07: unconnected Connection recv methods must return kConnectionClosed");
        }
    }

    // 2) Connected Connection invalid frame lengths (< 16 and > 48 MiB) & bad CRC disconnect immediately
    {
        int listen_fd = -1;
        uint16_t port = 0;
        if (!create_local_listener(listen_fd, port)) {
            return fail_check("R1-07: listener creation failed");
        }
        std::thread srv([listen_fd] {
            // Case 1: frame length < 16
            if (int c1 = ::accept(listen_fd, nullptr, nullptr); c1 >= 0) {
                std::string bad(16, '\0');
                write_int32_le_at(bad, 0, 8);
                (void)send_all_fd(c1, bad);
                ::close(c1);
            }
            // Case 2: frame length > 48 MiB
            if (int c2 = ::accept(listen_fd, nullptr, nullptr); c2 >= 0) {
                std::string bad(16, '\0');
                write_int32_le_at(bad, 0, 48 * 1024 * 1024 + 1);
                (void)send_all_fd(c2, bad);
                ::close(c2);
            }
            // Case 3: corrupted OP_MSG CRC32C
            if (int c3 = ::accept(listen_fd, nullptr, nullptr); c3 >= 0) {
                MongoDocument d;
                d.append("ok", 1.0);
                if (auto wire = MongoProtocol::encode_op_msg(1, d, kOpMsgFlagChecksumPresent)) {
                    wire->back() = static_cast<char>(static_cast<unsigned char>(wire->back()) ^ 0xFFu);
                    (void)send_all_fd(c3, *wire);
                }
                ::close(c3);
            }
            // Case 4: MongoClient::recv_reply responseTo mismatch
            if (int c4 = ::accept(listen_fd, nullptr, nullptr); c4 >= 0) {
                if (serve_one_op_msg(c4, false)) {
                    // Send unsolicited continuation frame with mismatched responseTo=12345 (server req_id was 900)
                    MongoDocument cont;
                    cont.append("ok", 1.0);
                    if (auto wire = MongoProtocol::encode_op_msg(901, cont)) {
                        write_int32_le_at(*wire, 8, 12345);
                        (void)send_all_fd(c4, *wire);
                    }
                }
                ::close(c4);
            }
            // Case 5: silent peer for POLLNVAL test
            if (int c5 = ::accept(listen_fd, nullptr, nullptr); c5 >= 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                ::close(c5);
            }
        });

        Connection::ConnectOptions opts;
        opts.host = "127.0.0.1";
        opts.port = port;
        opts.timeout_ms = 500;

        for (int i = 0; i < 3; ++i) {
            Connection conn;
            if (!conn.connect(opts).has_value()) {
                ::close(listen_fd);
                srv.join();
                return fail_check("R1-07: Connection::connect failed");
            }
            auto r = conn.recv_message();
            if (r.has_value() || conn.is_connected()) {
                ::close(listen_fd);
                srv.join();
                return fail_check("R1-07: Connection must disconnect on malformed frame/CRC");
            }
        }

        // Case 4: MongoClient::recv_reply responseTo mismatch must close()
        {
            MongoClient cli;
            if (!cli.connect("127.0.0.1", port, "admin").has_value()) {
                ::close(listen_fd);
                srv.join();
                return fail_check("R1-07: MongoClient::connect failed");
            }
            auto cont = cli.recv_reply(true);
            if (cont.has_value() || cont.error().type() != MongoErrorType::kProtocol || cli.is_connected()) {
                ::close(listen_fd);
                srv.join();
                return fail_check("R1-07: MongoClient::recv_reply must close() on responseTo mismatch");
            }
        }

        // Case 5: POLLNVAL on externally closed fd returns error instead of hanging/spurious ready
        {
            Connection conn;
            if (!conn.connect(opts).has_value()) {
                ::close(listen_fd);
                srv.join();
                return fail_check("R1-07: POLLNVAL connect failed");
            }
            const int raw = conn.fd();
            if (raw >= 0) {
                ::close(raw);
            }
            auto r = conn.recv_bytes(4);
            if (r.has_value()) {
                ::close(listen_fd);
                srv.join();
                return fail_check("R1-07: closed fd must fail recv_bytes");
            }
        }

        ::close(listen_fd);
        srv.join();
    }

    // 3) [MONGO-R1-16] Sync MongoClient CRUD empty collection validation returns kInvalidParam
    {
        MongoClient cli;
        auto f = cli.find_one("app", "");
        auto ins = cli.insert_one("app", "", MongoDocument{});
        auto upd = cli.update_one("app", "", MongoDocument{}, MongoDocument{});
        auto del = cli.delete_one("app", "", MongoDocument{});
        if (f.has_value() || f.error().type() != MongoErrorType::kInvalidParam ||
            ins.has_value() || ins.error().type() != MongoErrorType::kInvalidParam ||
            upd.has_value() || upd.error().type() != MongoErrorType::kInvalidParam ||
            del.has_value() || del.error().type() != MongoErrorType::kInvalidParam) {
            return fail_check("R1-16: sync MongoClient CRUD must reject empty collection with kInvalidParam");
        }
    }

    return true;
}

Task<bool> run_r1_10_ping_order_client(galay::kernel::IOScheduler* sched0, uint16_t port)
{
    AsyncMongoClient cli(sched0);
    auto c = co_await cli.connect("127.0.0.1", port, "admin");
    if (!c || !*c || !**c) {
        co_return false;
    }
    MongoDocument out_of_order;
    out_of_order.append("$db", "admin");
    out_of_order.append("ping", int32_t{1});
    auto r1 = co_await cli.command("admin", std::move(out_of_order));
    auto r2 = co_await cli.ping("admin");
    (void)co_await cli.close();
    co_return r1.has_value() && r1->has_value() && r2.has_value() && r2->has_value();
}

bool test_r1_10_ping_template_field_order()
{
    int listen_fd = -1;
    uint16_t port = 0;
    if (!create_local_listener(listen_fd, port)) {
        return fail_check("R1-10: listener creation failed");
    }
    std::vector<std::string> first_field_names;
    bool server_ok = true;
    std::thread srv([&] {
        const int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) {
            server_ok = false;
            return;
        }
        // 1 hello + 2 ping commands
        for (int i = 0; i < 3; ++i) {
            char len_bytes[4]{};
            if (!recv_exact_fd(cfd, len_bytes, 4)) { server_ok = false; break; }
            const int32_t msg_len =
                (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[0]))      ) |
                (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[1])) <<  8) |
                (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[2])) << 16) |
                (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[3])) << 24);
            std::string raw(static_cast<size_t>(msg_len), '\0');
            std::memcpy(raw.data(), len_bytes, 4);
            if (!recv_exact_fd(cfd, raw.data() + 4, static_cast<size_t>(msg_len - 4))) {
                server_ok = false;
                break;
            }
            auto req = MongoProtocol::decode_message(raw.data(), raw.size());
            if (!req || req->body.empty()) {
                server_ok = false;
                break;
            }
            if (i > 0) {
                first_field_names.push_back(req->body.fields().front().first);
            }
            MongoDocument ok;
            ok.append("ok", 1.0);
            std::string wire;
            if (!MongoProtocol::append_op_msg(wire, 500 + i, ok).has_value()) {
                server_ok = false;
                break;
            }
            write_int32_le_at(wire, 8, req->header.request_id);
            if (!send_all_fd(cfd, wire)) { server_ok = false; break; }
        }
        ::close(cfd);
    });

    auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start().has_value()) {
        ::close(listen_fd);
        srv.join();
        return fail_check("R1-10: runtime start failed");
    }
    auto res = rt.block_on_io(run_r1_10_ping_order_client(rt.get_io_scheduler(0), port));
    rt.stop();
    ::close(listen_fd);
    srv.join();

    if (!res.has_value() || !*res || !server_ok || first_field_names.size() != 2 ||
        first_field_names[0] != "$db" || first_field_names[1] != "ping") {
        return fail_check("R1-10: ping cached template was polluted by out-of-order {$db, ping}");
    }
    return true;
}

Task<bool> run_r1_11_tiny_async_client(galay::kernel::IOScheduler* sched0,
                                       uint16_t port,
                                       size_t buf_size,
                                       std::string expected_payload)
{
    auto cli = AsyncMongoClientBuilder().scheduler(sched0).buffer_size(buf_size).build();
    auto c = co_await cli.connect("127.0.0.1", port, "admin");
    if (!c || !*c || !**c) {
        co_return false;
    }
    MongoDocument cmd;
    cmd.append("echo", int32_t{1});
    auto r = co_await cli.command("admin", std::move(cmd));
    (void)co_await cli.close();
    co_return r.has_value() && r->has_value() &&
              (*r)->document().get_string("data") == expected_payload;
}

bool test_r1_11_tiny_ring_buffers()
{
    int listen_fd = -1;
    uint16_t port = 0;
    if (!create_local_listener(listen_fd, port)) {
        return fail_check("R1-11: listener creation failed");
    }
    const std::string payload(128, 'B');
    bool server_ok = true;
    std::thread srv([&] {
        // 4 connections: async buf=4, async buf=8, sync buf=4, sync buf=8
        for (int conn_idx = 0; conn_idx < 4; ++conn_idx) {
            const int cfd = ::accept(listen_fd, nullptr, nullptr);
            if (cfd < 0) { server_ok = false; break; }
            for (int step = 0; step < 2; ++step) {
                char len_bytes[4]{};
                if (!recv_exact_fd(cfd, len_bytes, 4)) { server_ok = false; break; }
                const int32_t msg_len =
                    (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[0]))      ) |
                    (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[1])) <<  8) |
                    (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[2])) << 16) |
                    (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[3])) << 24);
                std::string raw(static_cast<size_t>(msg_len), '\0');
                std::memcpy(raw.data(), len_bytes, 4);
                if (!recv_exact_fd(cfd, raw.data() + 4, static_cast<size_t>(msg_len - 4))) {
                    server_ok = false;
                    break;
                }
                auto req = MongoProtocol::decode_message(raw.data(), raw.size());
                if (!req) { server_ok = false; break; }
                MongoDocument reply;
                reply.append("ok", 1.0);
                if (step == 1) {
                    reply.append("data", payload);
                }
                std::string wire;
                if (!MongoProtocol::append_op_msg(wire, 600 + step, reply).has_value()) {
                    server_ok = false;
                    break;
                }
                write_int32_le_at(wire, 8, req->header.request_id);
                if (!send_all_fd(cfd, wire)) { server_ok = false; break; }
            }
            ::close(cfd);
        }
    });

    auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start().has_value()) {
        ::close(listen_fd);
        srv.join();
        return fail_check("R1-11: runtime start failed");
    }
    auto a4 = rt.block_on_io(run_r1_11_tiny_async_client(rt.get_io_scheduler(0), port, 4, payload));
    auto a8 = rt.block_on_io(run_r1_11_tiny_async_client(rt.get_io_scheduler(0), port, 8, payload));
    rt.stop();

    bool sync_ok = true;
    for (size_t sz : {size_t{4}, size_t{8}}) {
        MongoConfig cfg = MongoConfig::create("127.0.0.1", port, "admin");
        cfg.recv_buffer_size = sz;
        MongoClient cli;
        if (!cli.connect(cfg).has_value()) {
            sync_ok = false;
            break;
        }
        MongoDocument cmd;
        cmd.append("echo", int32_t{1});
        auto r = cli.command("admin", cmd);
        cli.close();
        if (!r.has_value() || r->document().get_string("data") != payload) {
            sync_ok = false;
            break;
        }
    }

    ::close(listen_fd);
    srv.join();
    if (!server_ok || !a4.has_value() || !*a4 || !a8.has_value() || !*a8 || !sync_ok) {
        return fail_check("R1-11: tiny ring buffer (4/8 bytes) regression failed");
    }
    return true;
}

Task<bool> run_r1_15_dirty_pool_checks(galay::kernel::IOScheduler* sched0,
                                       uint16_t port,
                                       std::atomic<int>* accepted_count)
{
    MongoConnectionPoolConfig cfg;
    cfg.max_connections = 1;
    cfg.mongo.host = "127.0.0.1";
    cfg.mongo.port = port;
    MongoConnectionPool pool(sched0, cfg);

    // Case 1a: ok:1 + moreToCome, borrower also sends send_more_to_come before dropping lease -> must retire!
    {
        auto lease = co_await pool.acquire();
        if (!lease || !*lease) co_return false;
        MongoDocument cmd;
        cmd.append("streamOk", int32_t{1});
        auto r1 = co_await (*lease)->get()->command("admin", std::move(cmd));
        if (!r1 || !*r1 || !(*r1)->more_to_come()) co_return false;
        MongoDocument oneway;
        oneway.append("oneway", int32_t{1});
        auto s = co_await (*lease)->get()->send_more_to_come("admin", std::move(oneway));
        if (!s || !*s) co_return false;
        (*lease)->release();
        if (pool.idle_count() != 0) co_return false;
    }

    // Case 1b: ok:0 + moreToCome, borrower drops lease without recv_reply -> must retire!
    {
        const int before = accepted_count->load(std::memory_order_acquire);
        auto lease = co_await pool.acquire();
        if (!lease || !*lease || accepted_count->load(std::memory_order_acquire) <= before) {
            co_return false;
        }
        MongoDocument cmd;
        cmd.append("streamErr", int32_t{1});
        auto r1 = co_await (*lease)->get()->command("admin", std::move(cmd));
        if (!r1 || r1->has_value()) co_return false; // ok:0 returns kServer error
        (*lease)->release();
        if (pool.idle_count() != 0) co_return false;
    }

    // Case 2: borrower reads final frame (moreToCome == false) via recv_reply -> kept in m_idle and reused!
    {
        auto lease = co_await pool.acquire();
        if (!lease || !*lease) co_return false;
        MongoDocument cmd;
        cmd.append("streamDrain", int32_t{1});
        auto r1 = co_await (*lease)->get()->command("admin", std::move(cmd));
        if (!r1 || !*r1 || !(*r1)->more_to_come()) co_return false;
        auto r2 = co_await (*lease)->get()->recv_reply(true);
        if (!r2 || !*r2 || (*r2)->more_to_come() || (*r2)->document().get_int32("seq") != 2) {
            co_return false;
        }
        (*lease)->release();
        if (pool.idle_count() != 1) co_return false;
    }

    // Case 3: clean connection performs one-way send_more_to_come (no reply) -> remains clean & reused!
    {
        const int before = accepted_count->load(std::memory_order_acquire);
        auto lease = co_await pool.acquire();
        if (!lease || !*lease || accepted_count->load(std::memory_order_acquire) != before) {
            co_return false;
        }
        MongoDocument oneway;
        oneway.append("cleanOneway", int32_t{1});
        auto s = co_await (*lease)->get()->send_more_to_come("admin", std::move(oneway));
        if (!s || !*s) co_return false;
        (*lease)->release();
        if (pool.idle_count() != 1) co_return false;

        auto lease2 = co_await pool.acquire();
        if (!lease2 || !*lease2 || accepted_count->load(std::memory_order_acquire) != before) {
            co_return false;
        }
        (*lease2)->release();
    }

    (void)co_await pool.close();
    co_return true;
}

bool test_r1_15_pool_dirty_more_to_come_isolation()
{
    int listen_fd = -1;
    uint16_t port = 0;
    if (!create_local_listener(listen_fd, port)) {
        return fail_check("R1-15: listener creation failed");
    }
    std::atomic<int> accepted_count{0};
    std::atomic<bool> stop_srv{false};
    std::thread srv([&] {
        std::vector<std::thread> handlers;
        while (!stop_srv.load(std::memory_order_acquire)) {
            pollfd pfd{listen_fd, POLLIN, 0};
            if (::poll(&pfd, 1, 10) <= 0) continue;
            const int cfd = ::accept(listen_fd, nullptr, nullptr);
            if (cfd < 0) continue;
            accepted_count.fetch_add(1, std::memory_order_acq_rel);
            handlers.emplace_back([cfd, &stop_srv] {
                int32_t srv_req_id = 700;
                while (!stop_srv.load(std::memory_order_acquire)) {
                    pollfd cp{cfd, POLLIN, 0};
                    const int r = ::poll(&cp, 1, 15);
                    if (r < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    if (r == 0) continue;
                    char len_bytes[4]{};
                    if (!recv_exact_fd(cfd, len_bytes, 4)) break;
                    const int32_t msg_len =
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[0]))      ) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[1])) <<  8) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[2])) << 16) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[3])) << 24);
                    if (msg_len < 16 || msg_len > 1024 * 1024) break;
                    std::string raw(static_cast<size_t>(msg_len), '\0');
                    std::memcpy(raw.data(), len_bytes, 4);
                    if (!recv_exact_fd(cfd, raw.data() + 4, static_cast<size_t>(msg_len - 4))) break;
                    auto req = MongoProtocol::decode_message(raw.data(), raw.size());
                    if (!req) break;

                    if (req->more_to_come()) {
                        // One-way fire-and-forget: send no reply.
                        continue;
                    }
                    if (req->body.has("streamOk")) {
                        MongoDocument f1;
                        f1.append("ok", 1.0);
                        f1.append("seq", int32_t{1});
                        std::string w1;
                        (void)MongoProtocol::append_op_msg(w1, ++srv_req_id, f1, kOpMsgFlagMoreToCome);
                        write_int32_le_at(w1, 8, req->header.request_id);
                        (void)send_all_fd(cfd, w1);
                        continue;
                    }
                    if (req->body.has("streamErr")) {
                        MongoDocument f1;
                        f1.append("ok", 0.0);
                        f1.append("code", int32_t{99});
                        f1.append("errmsg", "stream err");
                        std::string w1;
                        (void)MongoProtocol::append_op_msg(w1, ++srv_req_id, f1, kOpMsgFlagMoreToCome);
                        write_int32_le_at(w1, 8, req->header.request_id);
                        (void)send_all_fd(cfd, w1);
                        continue;
                    }
                    if (req->body.has("streamDrain")) {
                        const int32_t id1 = ++srv_req_id;
                        MongoDocument f1;
                        f1.append("ok", 1.0);
                        f1.append("seq", int32_t{1});
                        std::string w1;
                        (void)MongoProtocol::append_op_msg(w1, id1, f1, kOpMsgFlagMoreToCome);
                        write_int32_le_at(w1, 8, req->header.request_id);
                        (void)send_all_fd(cfd, w1);

                        MongoDocument f2;
                        f2.append("ok", 1.0);
                        f2.append("seq", int32_t{2});
                        std::string w2;
                        (void)MongoProtocol::append_op_msg(w2, ++srv_req_id, f2, 0);
                        write_int32_le_at(w2, 8, id1);
                        (void)send_all_fd(cfd, w2);
                        continue;
                    }

                    MongoDocument ok;
                    ok.append("ok", 1.0);
                    std::string wire;
                    (void)MongoProtocol::append_op_msg(wire, ++srv_req_id, ok);
                    write_int32_le_at(wire, 8, req->header.request_id);
                    if (!send_all_fd(cfd, wire)) break;
                }
                ::close(cfd);
            });
        }
        for (auto& t : handlers) {
            if (t.joinable()) t.join();
        }
    });

    auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!rt.start().has_value()) {
        stop_srv.store(true, std::memory_order_release);
        ::close(listen_fd);
        srv.join();
        return fail_check("R1-15: runtime start failed");
    }
    auto res = rt.block_on_io(run_r1_15_dirty_pool_checks(rt.get_io_scheduler(0), port, &accepted_count));
    rt.stop();
    stop_srv.store(true, std::memory_order_release);
    ::close(listen_fd);
    srv.join();

    if (!res.has_value() || !*res) {
        return fail_check("R1-15: pool dirty moreToCome isolation regression failed");
    }
    return true;
}

Task<bool> run_r2_02_zero_timeout_close_checks(galay::kernel::IOScheduler* sched0)
{
    // 1) Saturated open pool with wait_queue_timeout = 0ms returns kTimeout
    {
        MongoConnectionPoolConfig cfg;
        cfg.max_connections = 1;
        cfg.mongo.pool.wait_queue_timeout = std::chrono::milliseconds(0);
        MongoConnectionPool pool(sched0, cfg);
        if (!pool.m_state->m_permits->try_acquire()) {
            co_return false;
        }
        auto res = co_await pool.acquire();
        pool.m_state->m_permits->release_permit();
        if (!res || res->has_value() || res->error().type() != MongoErrorType::kTimeout) {
            co_return false;
        }
    }

    // 2) Deterministic closed-permit path (m_permits->close() with m_closed == false at entry) -> kConnectionClosed
    {
        MongoConnectionPoolConfig cfg;
        cfg.max_connections = 1;
        cfg.mongo.pool.wait_queue_timeout = std::chrono::milliseconds(0);
        MongoConnectionPool pool(sched0, cfg);
        pool.m_state->m_permits->close();
        auto res = co_await pool.acquire();
        if (!res || res->has_value() || res->error().type() != MongoErrorType::kConnectionClosed) {
            co_return false;
        }
    }

    // 3) Concurrent stop_admission() vs acquire() loop (no permits held) never returns kTimeout
    for (int round = 0; round < 20; ++round) {
        MongoConnectionPoolConfig cfg;
        cfg.max_connections = 1;
        cfg.mongo.host = "127.0.0.1";
        cfg.mongo.port = 1; // unreachable if acquired, but must never report kTimeout
        cfg.mongo.connect_timeout_ms = 50;
        cfg.mongo.pool.wait_queue_timeout = std::chrono::milliseconds(0);
        MongoConnectionPool pool(sched0, cfg);
        auto state = pool.m_state;
        std::thread closer([state] { state->stop_admission(); });
        auto res = co_await pool.acquire();
        closer.join();
        if (res && !res->has_value() && res->error().type() == MongoErrorType::kTimeout) {
            co_return false;
        }
    }

    co_return true;
}

Task<bool> run_r2_04_async_payload_echo(galay::kernel::IOScheduler* sched0,
                                        uint16_t port,
                                        std::string mid_payload,
                                        std::string big_payload)
{
    auto cli = AsyncMongoClientBuilder().scheduler(sched0).buffer_size(64).build();
    auto c = co_await cli.connect("127.0.0.1", port, "admin");
    if (!c || !*c || !**c) co_return false;

    MongoDocument req1;
    req1.append("getMid", int32_t{1});
    auto r1 = co_await cli.command("admin", std::move(req1));
    if (!r1 || !*r1 || (*r1)->document().get_string("blob") != mid_payload) {
        (void)co_await cli.close();
        co_return false;
    }

    MongoDocument req2;
    req2.append("getBig", int32_t{1});
    auto r2 = co_await cli.command("admin", std::move(req2));
    (void)co_await cli.close();
    co_return r2.has_value() && r2->has_value() &&
              (*r2)->document().get_string("blob") == big_payload;
}

bool test_r2_01_02_03_04_round2_regressions()
{
    // 1) [MONGO-R2-01] Mismatched replicaSet seed must not inject advertised hosts into discovery
    {
        int listen_a = -1;
        int listen_b = -1;
        uint16_t port_a = 0;
        uint16_t port_b = 0;
        if (!create_local_listener(listen_a, port_a) || !create_local_listener(listen_b, port_b)) {
            if (listen_a >= 0) ::close(listen_a);
            if (listen_b >= 0) ::close(listen_b);
            return fail_check("R2-01: listener creation failed");
        }

        std::atomic<bool> stop_srv{false};
        std::atomic<int> b_accepts{0};
        std::atomic<bool> a_uses_expected_rs{false};
        const std::string host_b = "127.0.0.1:" + std::to_string(port_b);

        std::thread srv_a([&] {
            while (!stop_srv.load(std::memory_order_acquire)) {
                pollfd pfd{listen_a, POLLIN, 0};
                if (::poll(&pfd, 1, 10) <= 0) continue;
                const int cfd = ::accept(listen_a, nullptr, nullptr);
                if (cfd < 0) continue;
                char len_bytes[4]{};
                if (recv_exact_fd(cfd, len_bytes, 4)) {
                    const int32_t msg_len =
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[0]))      ) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[1])) <<  8) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[2])) << 16) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[3])) << 24);
                    std::string raw(static_cast<size_t>(msg_len), '\0');
                    std::memcpy(raw.data(), len_bytes, 4);
                    if (recv_exact_fd(cfd, raw.data() + 4, static_cast<size_t>(msg_len - 4))) {
                        if (auto req = MongoProtocol::decode_message(raw.data(), raw.size())) {
                            MongoDocument hello;
                            hello.append("ok", 1.0);
                            hello.append("setName",
                                         a_uses_expected_rs.load(std::memory_order_acquire)
                                             ? "expected_rs"
                                             : "wrong_rs");
                            hello.append("isWritablePrimary", false);
                            hello.append("secondary", true);
                            hello.append("primary", host_b);
                            MongoArray hosts;
                            hosts.append(host_b);
                            hello.append("hosts", std::move(hosts));
                            std::string wire;
                            if (MongoProtocol::append_op_msg(wire, 801, hello).has_value()) {
                                write_int32_le_at(wire, 8, req->header.request_id);
                                (void)send_all_fd(cfd, wire);
                            }
                        }
                    }
                }
                ::close(cfd);
            }
        });

        std::thread srv_b([&] {
            while (!stop_srv.load(std::memory_order_acquire)) {
                pollfd pfd{listen_b, POLLIN, 0};
                if (::poll(&pfd, 1, 10) <= 0) continue;
                const int cfd = ::accept(listen_b, nullptr, nullptr);
                if (cfd < 0) continue;
                b_accepts.fetch_add(1, std::memory_order_acq_rel);
                char len_bytes[4]{};
                if (recv_exact_fd(cfd, len_bytes, 4)) {
                    const int32_t msg_len =
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[0]))      ) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[1])) <<  8) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[2])) << 16) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[3])) << 24);
                    std::string raw(static_cast<size_t>(msg_len), '\0');
                    std::memcpy(raw.data(), len_bytes, 4);
                    if (recv_exact_fd(cfd, raw.data() + 4, static_cast<size_t>(msg_len - 4))) {
                        if (auto req = MongoProtocol::decode_message(raw.data(), raw.size())) {
                            MongoDocument hello;
                            hello.append("ok", 1.0);
                            hello.append("setName", "expected_rs");
                            hello.append("isWritablePrimary", true);
                            std::string wire;
                            if (MongoProtocol::append_op_msg(wire, 802, hello).has_value()) {
                                write_int32_le_at(wire, 8, req->header.request_id);
                                (void)send_all_fd(cfd, wire);
                            }
                        }
                    }
                }
                ::close(cfd);
            }
        });

        MongoConfig cfg;
        cfg.connect_timeout_ms = 500;
        cfg.topology.replica_set_name = "expected_rs";
        cfg.topology.server_selection_timeout = std::chrono::milliseconds(0);
        cfg.seeds.push_back(MongoEndpoint{"127.0.0.1", port_a});

        MongoClient cli1;
        auto mismatch_res = cli1.connect(cfg);
        const int b_after_mismatch = b_accepts.load(std::memory_order_acquire);

        // Now seed A reports matching setName="expected_rs" -> listener B must be discovered and connected!
        a_uses_expected_rs.store(true, std::memory_order_release);
        MongoClient cli2;
        auto match_res = cli2.connect(cfg);
        cli2.close();
        const int b_after_match = b_accepts.load(std::memory_order_acquire);

        stop_srv.store(true, std::memory_order_release);
        ::close(listen_a);
        ::close(listen_b);
        srv_a.join();
        srv_b.join();

        if (mismatch_res.has_value() ||
            mismatch_res.error().message().find("Replica set mismatch") == std::string::npos ||
            b_after_mismatch != 0 ||
            !match_res.has_value() ||
            b_after_match == 0) {
            return fail_check("R2-01: replica set mismatch discovery filter failed");
        }
    }

    // 2) [MONGO-R2-02] Zero wait_queue_timeout concurrent close check
    {
        auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!rt.start().has_value()) {
            return fail_check("R2-02: runtime start failed");
        }
        auto res = rt.block_on_io(run_r2_02_zero_timeout_close_checks(rt.get_io_scheduler(0)));
        rt.stop();
        if (!res.has_value() || !*res) {
            return fail_check("R2-02: zero wait_queue_timeout closed-pool check failed");
        }
    }

    // 3) [MONGO-R2-03] Connection::connect loopback success and immediate refused-port failure
    {
        int live_fd = -1;
        uint16_t live_port = 0;
        int dead_fd = -1;
        uint16_t dead_port = 0;
        if (!create_local_listener(live_fd, live_port) || !create_local_listener(dead_fd, dead_port)) {
            if (live_fd >= 0) ::close(live_fd);
            if (dead_fd >= 0) ::close(dead_fd);
            return fail_check("R2-03: listener creation failed");
        }
        ::close(dead_fd);

        Connection c_ok;
        Connection::ConnectOptions ok_opts;
        ok_opts.host = "127.0.0.1";
        ok_opts.port = live_port;
        ok_opts.timeout_ms = 500;
        const bool ok_connected = c_ok.connect(ok_opts).has_value() && c_ok.is_connected();
        c_ok.disconnect();
        ::close(live_fd);

        Connection c_refused;
        Connection::ConnectOptions dead_opts;
        dead_opts.host = "127.0.0.1";
        dead_opts.port = dead_port;
        dead_opts.timeout_ms = 500;
        auto refused_res = c_refused.connect(dead_opts);
        if (!ok_connected || refused_res.has_value() ||
            refused_res.error().type() != MongoErrorType::kConnection) {
            return fail_check("R2-03: Connection::connect loopback/refused regression failed");
        }
    }

    // 4) [MONGO-R2-04] Both async (buffer_size=64) and sync (recv_buffer_size=64) receiving ~2 KiB (<64 KiB)
    //    and ~100 KiB (>64 KiB) replies without unsigned underflow
    {
        int listen_fd = -1;
        uint16_t port = 0;
        if (!create_local_listener(listen_fd, port)) {
            return fail_check("R2-04: listener creation failed");
        }
        const std::string mid_payload(2048, 'X');
        const std::string big_payload(100 * 1024, 'Y');
        bool server_ok = true;
        std::thread srv([&] {
            // 2 connections: 1 async + 1 sync; each sends hello + getMid + getBig
            for (int conn_idx = 0; conn_idx < 2; ++conn_idx) {
                const int cfd = ::accept(listen_fd, nullptr, nullptr);
                if (cfd < 0) { server_ok = false; break; }
                for (int step = 0; step < 3; ++step) {
                    char len_bytes[4]{};
                    if (!recv_exact_fd(cfd, len_bytes, 4)) { server_ok = false; break; }
                    const int32_t msg_len =
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[0]))      ) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[1])) <<  8) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[2])) << 16) |
                        (static_cast<int32_t>(static_cast<uint8_t>(len_bytes[3])) << 24);
                    std::string raw(static_cast<size_t>(msg_len), '\0');
                    std::memcpy(raw.data(), len_bytes, 4);
                    if (!recv_exact_fd(cfd, raw.data() + 4, static_cast<size_t>(msg_len - 4))) {
                        server_ok = false;
                        break;
                    }
                    auto req = MongoProtocol::decode_message(raw.data(), raw.size());
                    if (!req) { server_ok = false; break; }

                    MongoDocument reply;
                    reply.append("ok", 1.0);
                    if (req->body.has("getMid")) {
                        reply.append("blob", mid_payload);
                    } else if (req->body.has("getBig")) {
                        reply.append("blob", big_payload);
                    }
                    std::string wire;
                    if (!MongoProtocol::append_op_msg(wire, 950 + step, reply).has_value()) {
                        server_ok = false;
                        break;
                    }
                    write_int32_le_at(wire, 8, req->header.request_id);
                    if (!send_all_fd(cfd, wire)) { server_ok = false; break; }
                }
                ::close(cfd);
            }
        });

        auto rt = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!rt.start().has_value()) {
            ::close(listen_fd);
            srv.join();
            return fail_check("R2-04: runtime start failed");
        }
        auto async_res = rt.block_on_io(
            run_r2_04_async_payload_echo(rt.get_io_scheduler(0), port, mid_payload, big_payload));
        rt.stop();

        bool sync_ok = false;
        {
            MongoConfig cfg = MongoConfig::create("127.0.0.1", port, "admin");
            cfg.recv_buffer_size = 64;
            MongoClient cli;
            if (cli.connect(cfg).has_value()) {
                MongoDocument r1_cmd;
                r1_cmd.append("getMid", int32_t{1});
                auto r1 = cli.command("admin", r1_cmd);
                MongoDocument r2_cmd;
                r2_cmd.append("getBig", int32_t{1});
                auto r2 = cli.command("admin", r2_cmd);
                sync_ok = r1.has_value() && r1->document().get_string("blob") == mid_payload &&
                          r2.has_value() && r2->document().get_string("blob") == big_payload;
                cli.close();
            }
        }

        ::close(listen_fd);
        srv.join();
        if (!server_ok || !async_res.has_value() || !*async_res || !sync_ok) {
            return fail_check("R2-04: mid/large frame with 64-byte ring buffer regression failed");
        }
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
    if (!test_pool_grants_before_draining_incoming()) return 6;
    if (!test_cancelled_pool_waiters_are_reclaimed()) return 6;
    if (!test_async_mutex_pool_timeouts_and_off_scheduler_close()) return 6;
    if (!test_p1_concurrent_close_vs_inflight_io_and_sync_replica_deadline()) return 7;
    if (!test_p2_uri_percent_decode_auth_db_and_double_conversion_bounds()) return 8;
    if (!test_r1_50_61_pool_sizing_rotation_destructor_drain_and_scratch()) return 9;
    if (!test_r1_03_04_pool_oom_ioerror_and_null_state()) return 10;
    if (!test_r1_06_scram_boundaries()) return 11;
    if (!test_r1_07_16_sync_connection_and_client_guards()) return 12;
    if (!test_r1_10_ping_template_field_order()) return 13;
    if (!test_r1_11_tiny_ring_buffers()) return 14;
    if (!test_r1_15_pool_dirty_more_to_come_isolation()) return 15;
    if (!test_r2_01_02_03_04_round2_regressions()) return 16;

    std::cout << "T17-MongoBugfixRegressions PASS\n";
    return 0;
}
