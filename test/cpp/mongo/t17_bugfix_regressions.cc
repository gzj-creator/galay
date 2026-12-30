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

    // Close on owner IOScheduler: await shared_client.close() on sched0
    std::atomic<bool> owner_close_done{false};
    std::atomic<bool> owner_close_ok{false};
    auto owner_close_coro = [](AsyncMongoClient* cli,
                               std::atomic<bool>* ok_flag,
                               std::atomic<bool>* done_flag) -> Task<void> {
        auto cl = co_await cli->close();
        ok_flag->store(cl.has_value() && cli->is_closed(), std::memory_order_release);
        done_flag->store(true, std::memory_order_release);
        co_return;
    };
    if (!galay::kernel::schedule_task(
            sched0, owner_close_coro(&shared_client, &owner_close_ok, &owner_close_done))) {
        concurrent_ok = false;
    }
    for (int i = 0; i < 200 && !owner_close_done.load(std::memory_order_acquire); ++i) {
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

        // P0-47 regression: High-contention PoolPermitController stress on owner IOScheduler (max_connections = 2,
        // 8 concurrent waiters on sched0 * 6 rounds) -> zero lost wakeups!
        MongoConnectionPoolConfig stress_cfg;
        stress_cfg.max_connections = 2;
        stress_cfg.mongo.host = "127.0.0.1";
        stress_cfg.mongo.port = port;
        stress_cfg.mongo.pool.wait_queue_timeout = std::chrono::milliseconds(1500);
        MongoConnectionPool stress_pool(sched0, stress_cfg);

        constexpr int kWorkers = 8;
        std::atomic<int> workers_done{0};
        std::atomic<int> workers_ok{0};
        for (int w = 0; w < kWorkers; ++w) {
            auto worker = [](MongoConnectionPool* p,
                             int wid,
                             std::atomic<int>* ok_cnt,
                             std::atomic<int>* done_cnt) -> Task<void> {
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
            };
            (void)galay::kernel::schedule_task(
                sched0, worker(&stress_pool, w, &workers_ok, &workers_done));
        }
        for (int i = 0; i < 1000 && workers_done.load(std::memory_order_acquire) < kWorkers; ++i) {
            co_await galay::kernel::sleep(std::chrono::milliseconds(2));
        }
        (void)co_await stress_pool.close();
        co_return workers_ok.load(std::memory_order_acquire) == kWorkers;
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
    if (!owner_close_done.load() || !owner_close_ok.load()) {
        return fail_check("Owner-scheduler AsyncMongoClient::close() failed");
    }
    if (!pool_coro_done.load() || !pool_ok) {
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

        auto p1_coro = [&]() -> Task<bool> {
            // Case A: An awaited close and a detached close arrive from other threads during a parked read.
            AsyncMongoClient cli_a = AsyncMongoClientBuilder().scheduler(sched0).build();
            auto ca = co_await cli_a.connect("127.0.0.1", port, "admin");
            if (!ca.has_value() || !ca->has_value()) {
                co_return false;
            }

            std::atomic<bool> cmd_a_done{false};
            std::atomic<bool> cmd_a_failed{false};
            (void)galay::kernel::schedule_task(
                sched0,
                [](AsyncMongoClient* c,
                   std::atomic<bool>* failed_out,
                   std::atomic<bool>* done_out) -> Task<void> {
                    MongoDocument slow_cmd;
                    slow_cmd.append("find", "items");
                    auto r = co_await c->command("admin", std::move(slow_cmd));
                    failed_out->store(!r.has_value() || !r->has_value(), std::memory_order_release);
                    done_out->store(true, std::memory_order_release);
                }(&cli_a, &cmd_a_failed, &cmd_a_done));

            for (int i = 0; i < 200 && stalled_commands_seen.load(std::memory_order_acquire) < 1; ++i) {
                co_await galay::kernel::sleep(std::chrono::milliseconds(5));
            }
            if (stalled_commands_seen.load(std::memory_order_acquire) < 1) {
                co_return false;
            }

            std::atomic<bool> close_a_done{false};
            std::atomic<bool> close_a_ok{false};
            if (!galay::kernel::schedule_task(
                sched1,
                [](AsyncMongoClient* c, std::atomic<bool>* done_out, std::atomic<bool>* ok_out) -> Task<void> {
                    const auto closed = co_await c->close();
                    ok_out->store(closed.has_value(), std::memory_order_release);
                    done_out->store(true, std::memory_order_release);
                }(&cli_a, &close_a_done, &close_a_ok))) {
                co_return false;
            }
            std::thread detached_closer([&] { cli_a.close_detached(); });

            for (int i = 0;
                 i < 200 && (!close_a_done.load(std::memory_order_acquire) ||
                             !cmd_a_done.load(std::memory_order_acquire));
                 ++i) {
                co_await galay::kernel::sleep(std::chrono::milliseconds(5));
            }
            detached_closer.join();
            if (!close_a_done.load() || !close_a_ok.load() || !cmd_a_done.load() ||
                !cmd_a_failed.load() || !cli_a.is_closed()) {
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

            std::atomic<bool> cmd_b_done{false};
            std::atomic<bool> cmd_b_failed{false};
            (void)galay::kernel::schedule_task(
                sched0,
                [](AsyncMongoClient* c,
                   std::atomic<bool>* failed_out,
                   std::atomic<bool>* done_out) -> Task<void> {
                    MongoDocument slow_cmd;
                    slow_cmd.append("find", "items2");
                    auto r = co_await c->command("admin", std::move(slow_cmd));
                    failed_out->store(!r.has_value() || !r->has_value(), std::memory_order_release);
                    done_out->store(true, std::memory_order_release);
                }(cli_b.get(), &cmd_b_failed, &cmd_b_done));

            for (int i = 0; i < 200 && stalled_commands_seen.load(std::memory_order_acquire) < 2; ++i) {
                co_await galay::kernel::sleep(std::chrono::milliseconds(5));
            }
            if (stalled_commands_seen.load(std::memory_order_acquire) < 2) {
                co_return false;
            }

            // Destroy AsyncMongoClient before in-flight command() resumes and unwinds!
            cli_b.reset();

            for (int i = 0; i < 200 && !cmd_b_done.load(std::memory_order_acquire); ++i) {
                co_await galay::kernel::sleep(std::chrono::milliseconds(5));
            }
            co_return cmd_b_done.load() && cmd_b_failed.load();
        };

        bool async_ok = false;
        if (auto j = rt.spawn_io(p1_coro()); j.has_value()) {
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

    auto run_checks = [&]() -> Task<bool> {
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
            const int before_reuse = accepted_total.load(std::memory_order_acquire);
            auto reused = co_await rot_pool.acquire();
            if (!reused || !*reused ||
                accepted_total.load(std::memory_order_acquire) != before_reuse) {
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
            for (int i = 0; i < 100 && active_peer_sockets.load(std::memory_order_acquire) < 2; ++i) {
                co_await galay::kernel::sleep(std::chrono::milliseconds(5));
            }
            (*l1)->release(); // l1 sits in m_idle; l2 remains checked out!
            if (pool_holder->idle_count() != 1) {
                co_return false;
            }

            // Destroy pool while l2 is still checked out -> l1 MUST close promptly!
            pool_holder.reset();
            for (int i = 0; i < 100 && active_peer_sockets.load(std::memory_order_acquire) != 1; ++i) {
                co_await galay::kernel::sleep(std::chrono::milliseconds(5));
            }
            if (active_peer_sockets.load(std::memory_order_acquire) != 1) {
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
            for (int i = 0; i < 100 && active_peer_sockets.load(std::memory_order_acquire) != 0; ++i) {
                co_await galay::kernel::sleep(std::chrono::milliseconds(5));
            }
            if (active_peer_sockets.load(std::memory_order_acquire) != 0) {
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
    };

    auto checked = rt.block_on_io(run_checks());
    rt.stop();
    stop_server.store(true, std::memory_order_release);
    ::close(listen_fd);
    server.join();
    if (!checked.has_value() || !*checked) {
        return fail_check("R1-50/61 async pool & scratch regressions failed");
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

    std::cout << "T17-MongoBugfixRegressions PASS\n";
    return 0;
}
