#include <arpa/inet.h>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "async_result_helper.h"

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-mongo/async/client.h>
#include <galay/cpp/galay-mongo/protoc/bson.h>
#include <galay/cpp/galay-mongo/protoc/mongo_protocol.h>

using namespace galay::mongo;
using namespace galay::mongo::protocol;

namespace
{

uint32_t crc32c(std::string_view bytes)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (const unsigned char byte : bytes) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = 0u - (crc & 1u);
            crc = (crc >> 1) ^ (0x82F63B78u & mask);
        }
    }
    return ~crc;
}

void write_int32_le_at(std::string& out, size_t pos, int32_t value)
{
    const auto u = static_cast<uint32_t>(value);
    out[pos + 0] = static_cast<char>(u & 0xFF);
    out[pos + 1] = static_cast<char>((u >> 8) & 0xFF);
    out[pos + 2] = static_cast<char>((u >> 16) & 0xFF);
    out[pos + 3] = static_cast<char>((u >> 24) & 0xFF);
}

bool fail_case(const std::string& message)
{
    std::cerr << "  FAILED: " << message << std::endl;
    return false;
}

} // namespace

bool test_bson_encode_decode()
{
    std::cout << "Testing BSON encode/decode..." << std::endl;

    MongoDocument doc;
    doc.append("name", "galay");
    doc.append("age", int32_t(18));
    doc.append("score", 95.5);
    doc.append("active", true);

    MongoDocument nested;
    nested.append("city", "shanghai");
    nested.append("zip", int32_t(200000));
    doc.append("profile", std::move(nested));

    MongoArray tags;
    tags.append("cpp");
    tags.append("mongodb");
    doc.append("tags", std::move(tags));

    const auto encoded = BsonCodec::encode_document(doc);
    if (!encoded) {
        return fail_case("encodeDocument failed: " + encoded.error());
    }
    auto decoded = BsonCodec::decode_document(encoded->data(), encoded->size());
    if (!decoded.has_value()) {
        return fail_case("decodeDocument failed: " + decoded.error());
    }

    if (decoded->get_string("name") != "galay") {
        return fail_case("field name mismatch");
    }
    if (decoded->get_int32("age") != 18) {
        return fail_case("field age mismatch");
    }
    if (!decoded->get_bool("active")) {
        return fail_case("field active mismatch");
    }

    const auto* profile = decoded->find("profile");
    if (profile == nullptr || !profile->is_document()) {
        return fail_case("profile missing or invalid type");
    }
    if (profile->to_document().get_string("city") != "shanghai") {
        return fail_case("profile.city mismatch");
    }

    const auto* tag_values = decoded->find("tags");
    if (tag_values == nullptr || !tag_values->is_array()) {
        return fail_case("tags missing or invalid type");
    }
    if (tag_values->to_array().size() != 2) {
        return fail_case("tags size mismatch");
    }

    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_bson_boundaries()
{
    std::cout << "Testing BSON boundaries..." << std::endl;

    std::string too_short_length;
    too_short_length.push_back('\x04');
    too_short_length.push_back('\0');
    too_short_length.push_back('\0');
    too_short_length.push_back('\0');
    size_t consumed = 123;
    auto too_short = BsonCodec::decode_document(too_short_length.data(),
                                               too_short_length.size(),
                                               consumed);
    if (too_short.has_value()) {
        return fail_case("BSON length smaller than minimum should fail");
    }
    if (consumed != 123) {
        return fail_case("failed BSON decode should not report consumed bytes");
    }

    auto invalid_oid = MongoValue::from_object_id("not-a-24-byte-objectid");
    if (invalid_oid.has_value()) {
        return fail_case("ObjectId must reject non-24-hex input through std::expected");
    }
    auto valid_oid = MongoValue::from_object_id("0123456789abcdefABCDEF12");
    if (!valid_oid.has_value()) {
        return fail_case("ObjectId must accept 24-character hex input: " + valid_oid.error());
    }
    if (!valid_oid->is_object_id() || valid_oid->is_string() ||
        valid_oid->to_object_id_hex() != "0123456789abcdefabcdef12" ||
        valid_oid->to_object_id_bytes()[0] != 0x01 ||
        valid_oid->to_object_id_bytes()[11] != 0x12) {
        return fail_case("ObjectId expected inline 12-byte value mismatch");
    }
    MongoDocument oid_doc;
    oid_doc.append("_id", std::move(*valid_oid));
    auto encoded_oid_doc = BsonCodec::encode_document(oid_doc);
    if (!encoded_oid_doc) {
        return fail_case("ObjectId BSON encode failed: " + encoded_oid_doc.error());
    }
    size_t oid_consumed = 0;
    auto decoded_oid_doc = BsonCodec::decode_document(
        encoded_oid_doc->data(), encoded_oid_doc->size(), oid_consumed);
    if (!decoded_oid_doc || oid_consumed != encoded_oid_doc->size()) {
        return fail_case("ObjectId BSON decode failed");
    }
    const MongoValue* decoded_id = decoded_oid_doc->find("_id");
    if (decoded_id == nullptr || !decoded_id->is_object_id() ||
        decoded_id->to_object_id_hex() != "0123456789abcdefabcdef12") {
        return fail_case("ObjectId BSON round-trip mismatch");
    }

    MongoDocument invalid_key_doc;
    invalid_key_doc.append(std::string("bad\0key", 7), int32_t(1));
    auto invalid_key = BsonCodec::encode_document(invalid_key_doc);
    if (invalid_key.has_value()) {
        return fail_case("BSON keys with embedded NUL must fail through std::expected");
    }

    // 1) Reject BSON depth > BsonCodec::kMaxBsonDepth (encode & decode)
    auto build_wire_nested_bson = [](size_t depth) {
        std::string doc(5, '\0');
        write_int32_le_at(doc, 0, 5);
        for (size_t i = 0; i < depth; ++i) {
            std::string outer;
            const int32_t total = static_cast<int32_t>(4 + 1 + 2 + doc.size() + 1);
            outer.resize(4);
            write_int32_le_at(outer, 0, total);
            outer.push_back('\x03'); // embedded document
            outer.push_back('n');
            outer.push_back('\0');
            outer.append(doc);
            outer.push_back('\0');
            doc = std::move(outer);
        }
        return doc;
    };
    const std::string deep_wire = build_wire_nested_bson(BsonCodec::kMaxBsonDepth + 2);
    if (BsonCodec::decode_document(deep_wire.data(), deep_wire.size()).has_value()) {
        return fail_case("BSON decode exceeding kMaxBsonDepth must fail");
    }

    MongoDocument deep_doc;
    deep_doc.append("leaf", int32_t(1));
    for (size_t i = 0; i < BsonCodec::kMaxBsonDepth + 2; ++i) {
        MongoDocument parent;
        parent.append("n", std::move(deep_doc));
        deep_doc = std::move(parent);
    }
    if (BsonCodec::encode_document(deep_doc).has_value()) {
        return fail_case("BSON encode exceeding kMaxBsonDepth must fail");
    }

    // 2) Reject element key overrunning into final EOO byte & early EOO before total_len - 1
    std::string overrun_eoo(8, '\0');
    write_int32_le_at(overrun_eoo, 0, 8);
    overrun_eoo[4] = '\x10'; // int32 element
    overrun_eoo[5] = 'a';
    overrun_eoo[6] = 'b';
    overrun_eoo[7] = '\0'; // final EOO byte, not a key terminator + 4-byte int32!
    if (BsonCodec::decode_document(overrun_eoo.data(), overrun_eoo.size()).has_value()) {
        return fail_case("BSON element key overrunning into EOO byte must fail");
    }

    std::string early_eoo(8, '\0');
    write_int32_le_at(early_eoo, 0, 8);
    // byte 4 is 0x00 (early EOO while total_len = 8)
    if (BsonCodec::decode_document(early_eoo.data(), early_eoo.size()).has_value()) {
        return fail_case("BSON document with trailing unconsumed bytes after EOO must fail");
    }

    // 3) Reject duplicate kind-0 body sections in OP_MSG
    MongoDocument ping_cmd;
    ping_cmd.append("ping", int32_t(1));
    auto dup_kind0_or_err = MongoProtocol::encode_op_msg(7, ping_cmd);
    if (!dup_kind0_or_err) {
        return fail_case("encode_op_msg failed: " + dup_kind0_or_err.error());
    }
    std::string dup_kind0 = std::move(*dup_kind0_or_err);
    dup_kind0.push_back('\x00'); // second kind-0 section!
    std::string empty_bson(5, '\0');
    write_int32_le_at(empty_bson, 0, 5);
    dup_kind0.append(empty_bson);
    write_int32_le_at(dup_kind0, 0, static_cast<int32_t>(dup_kind0.size()));
    if (MongoProtocol::decode_message(dup_kind0.data(), dup_kind0.size()).has_value()) {
        return fail_case("OP_MSG with duplicate kind-0 body sections must fail");
    }

    // 4) [MONGO-R1-14] BSON Bool must only accept 0x00 and 0x01
    for (uint8_t valid_byte : {uint8_t{0x00}, uint8_t{0x01}}) {
        std::string bool_doc;
        bool_doc.resize(4, '\0');
        bool_doc.push_back('\x08'); // BsonType::Bool
        bool_doc.push_back('b');
        bool_doc.push_back('\0');
        bool_doc.push_back(static_cast<char>(valid_byte));
        bool_doc.push_back('\0');
        write_int32_le_at(bool_doc, 0, static_cast<int32_t>(bool_doc.size()));
        auto parsed_bool = BsonCodec::decode_document(bool_doc.data(), bool_doc.size());
        if (!parsed_bool || parsed_bool->get_bool("b", valid_byte == 0) != (valid_byte == 1)) {
            return fail_case("valid BSON bool byte should decode cleanly");
        }
    }
    for (uint8_t bad_byte : {uint8_t{0x02}, uint8_t{0x7F}, uint8_t{0xFF}}) {
        std::string bad_bool_doc;
        bad_bool_doc.resize(4, '\0');
        bad_bool_doc.push_back('\x08');
        bad_bool_doc.push_back('b');
        bad_bool_doc.push_back('\0');
        bad_bool_doc.push_back(static_cast<char>(bad_byte));
        bad_bool_doc.push_back('\0');
        write_int32_le_at(bad_bool_doc, 0, static_cast<int32_t>(bad_bool_doc.size()));
        if (BsonCodec::decode_document(bad_bool_doc.data(), bad_bool_doc.size()).has_value()) {
            return fail_case("invalid BSON bool byte must be rejected");
        }
    }

    // 5) [MONGO-R1-14] extract_message must not clobber consumed on decode_message failure
    {
        auto crc_msg_or_err = MongoProtocol::encode_op_msg(55, ping_cmd, kOpMsgFlagChecksumPresent);
        if (!crc_msg_or_err) {
            return fail_case("encode_op_msg(checksum) failed for extract_message test");
        }
        std::string bad_crc_msg = *crc_msg_or_err;
        bad_crc_msg.back() = static_cast<char>(static_cast<unsigned char>(bad_crc_msg.back()) ^ 0xFFu);
        size_t sentinel = 98765;
        if (MongoProtocol::extract_message(bad_crc_msg.data(), bad_crc_msg.size(), sentinel).has_value()) {
            return fail_case("extract_message must reject CRC mismatch");
        }
        if (sentinel != 98765) {
            return fail_case("extract_message must not modify consumed on CRC failure");
        }

        std::string bad_opcode_msg = *MongoProtocol::encode_op_msg(56, ping_cmd);
        write_int32_le_at(bad_opcode_msg, 12, 9999);
        sentinel = 54321;
        if (MongoProtocol::extract_message(bad_opcode_msg.data(), bad_opcode_msg.size(), sentinel).has_value()) {
            return fail_case("extract_message must reject invalid opcode");
        }
        if (sentinel != 54321) {
            return fail_case("extract_message must not modify consumed on opcode failure");
        }

        std::string bad_section_msg = *MongoProtocol::encode_op_msg(57, ping_cmd);
        bad_section_msg.push_back('\x09');
        write_int32_le_at(bad_section_msg, 0, static_cast<int32_t>(bad_section_msg.size()));
        sentinel = 24680;
        if (MongoProtocol::extract_message(bad_section_msg.data(), bad_section_msg.size(), sentinel).has_value()) {
            return fail_case("extract_message must reject unknown section kind");
        }
        if (sentinel != 24680) {
            return fail_case("extract_message must not modify consumed on section failure");
        }
    }

    // 6) [MONGO-R1-14] OP_MSG Section Kind 1 duplicate/collision checks
    {
        auto build_section1 = [](std::string_view identifier, const MongoDocument& doc) {
            std::string sec;
            sec.push_back('\x01');
            const size_t size_pos = sec.size();
            sec.resize(size_pos + 4, '\0');
            sec.append(identifier.data(), identifier.size());
            sec.push_back('\0');
            auto enc = BsonCodec::encode_document(doc);
            if (enc) {
                sec.append(*enc);
            }
            write_int32_le_at(sec, size_pos, static_cast<int32_t>(sec.size() - size_pos));
            return sec;
        };
        auto build_op_msg_raw = [](int32_t req_id, const std::string& payload) {
            std::string frame(20, '\0');
            frame.append(payload);
            write_int32_le_at(frame, 0, static_cast<int32_t>(frame.size()));
            write_int32_le_at(frame, 4, req_id);
            write_int32_le_at(frame, 8, 0);
            write_int32_le_at(frame, 12, kMongoOpMsg);
            write_int32_le_at(frame, 16, 0);
            return frame;
        };

        MongoDocument elem_doc;
        elem_doc.append("x", int32_t(1));
        const std::string sec1_docs = build_section1("documents", elem_doc);

        MongoDocument base_body;
        base_body.append("insert", "users");
        auto base_bson = BsonCodec::encode_document(base_body);
        if (!base_bson) {
            return fail_case("encode base_body failed");
        }
        std::string sec0_base;
        sec0_base.push_back('\x00');
        sec0_base.append(*base_bson);

        // Duplicate Section Kind 1 identifiers
        const std::string dup_sec1 = build_op_msg_raw(60, sec0_base + sec1_docs + sec1_docs);
        auto dup_res = MongoProtocol::decode_message(dup_sec1.data(), dup_sec1.size());
        if (dup_res.has_value() || dup_res.error().type() != MongoErrorType::kProtocol) {
            return fail_case("OP_MSG with duplicate section(1) identifiers must fail with kProtocol");
        }

        // Collision with Section Kind 0 array field (Section 1 after Section 0 & before Section 0)
        MongoDocument body_with_arr;
        body_with_arr.append("insert", "users");
        MongoArray existing_arr;
        existing_arr.append(elem_doc.clone());
        body_with_arr.append("documents", std::move(existing_arr));
        auto arr_bson = BsonCodec::encode_document(body_with_arr);
        if (!arr_bson) {
            return fail_case("encode body_with_arr failed");
        }
        std::string sec0_arr;
        sec0_arr.push_back('\x00');
        sec0_arr.append(*arr_bson);

        const std::string collide_arr_after = build_op_msg_raw(61, sec0_arr + sec1_docs);
        if (MongoProtocol::decode_message(collide_arr_after.data(), collide_arr_after.size()).has_value()) {
            return fail_case("OP_MSG section(1) colliding with section(0) array (after) must fail");
        }
        const std::string collide_arr_before = build_op_msg_raw(62, sec1_docs + sec0_arr);
        if (MongoProtocol::decode_message(collide_arr_before.data(), collide_arr_before.size()).has_value()) {
            return fail_case("OP_MSG section(1) colliding with section(0) array (before) must fail");
        }

        // Collision with Section Kind 0 scalar field
        MongoDocument body_with_scalar;
        body_with_scalar.append("insert", "users");
        body_with_scalar.append("documents", int32_t(42));
        auto scalar_bson = BsonCodec::encode_document(body_with_scalar);
        if (!scalar_bson) {
            return fail_case("encode body_with_scalar failed");
        }
        std::string sec0_scalar;
        sec0_scalar.push_back('\x00');
        sec0_scalar.append(*scalar_bson);

        const std::string collide_scalar_after = build_op_msg_raw(63, sec0_scalar + sec1_docs);
        if (MongoProtocol::decode_message(collide_scalar_after.data(), collide_scalar_after.size()).has_value()) {
            return fail_case("OP_MSG section(1) colliding with section(0) scalar (after) must fail");
        }
        const std::string collide_scalar_before = build_op_msg_raw(64, sec1_docs + sec0_scalar);
        if (MongoProtocol::decode_message(collide_scalar_before.data(), collide_scalar_before.size()).has_value()) {
            return fail_case("OP_MSG section(1) colliding with section(0) scalar (before) must fail");
        }
    }

    // 7) [MONGO-R1-05 / MONGO-R1-17] append_document* / append_op_msg* rollback & String/JavaScript round-trip
    {
        std::string prefix = "PREFIX_BYTES";
        const size_t base_len = prefix.size();
        if (BsonCodec::append_document(prefix, invalid_key_doc).has_value() ||
            prefix.size() != base_len || prefix != "PREFIX_BYTES") {
            return fail_case("BsonCodec::append_document must roll back out on failure");
        }
        if (BsonCodec::append_document_with_database(prefix, invalid_key_doc, "admin").has_value() ||
            prefix.size() != base_len || prefix != "PREFIX_BYTES") {
            return fail_case("BsonCodec::append_document_with_database must roll back out on failure");
        }
        if (MongoProtocol::append_op_msg(prefix, 70, invalid_key_doc).has_value() ||
            prefix.size() != base_len || prefix != "PREFIX_BYTES") {
            return fail_case("MongoProtocol::append_op_msg must roll back out on failure");
        }
        if (MongoProtocol::append_op_msg_with_database(prefix, 71, invalid_key_doc, "admin").has_value() ||
            prefix.size() != base_len || prefix != "PREFIX_BYTES") {
            return fail_case("MongoProtocol::append_op_msg_with_database must roll back out on failure");
        }

        MongoDocument js_doc;
        js_doc.append("label", "hello");
        js_doc.append("code", MongoValue::from_javascript("function() { return 1; }"));
        MongoArray arr;
        arr.append("item1");
        arr.append(MongoValue::from_javascript("return 2;"));
        js_doc.append("items", std::move(arr));
        auto js_enc = BsonCodec::encode_document(js_doc);
        if (!js_enc) {
            return fail_case("encode String/JavaScript doc failed");
        }
        auto js_dec = BsonCodec::decode_document(js_enc->data(), js_enc->size());
        if (!js_dec ||
            js_dec->get_string("label") != "hello" ||
            js_dec->find("code") == nullptr ||
            !js_dec->find("code")->is_javascript() ||
            js_dec->find("code")->to_javascript() != "function() { return 1; }" ||
            js_dec->find("items")->to_array().size() != 2 ||
            js_dec->find("items")->to_array()[1].to_javascript() != "return 2;") {
            return fail_case("String/JavaScript/Array round-trip mismatch");
        }
    }

    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_op_msg_encode_decode()
{
    std::cout << "Testing OP_MSG encode/decode..." << std::endl;

    MongoDocument command;
    command.append("ping", int32_t(1));
    command.append("$db", "admin");

    const auto wire = MongoProtocol::encode_op_msg(123, command);
    if (!wire) {
        return fail_case("encodeOpMsg failed: " + wire.error());
    }

    size_t consumed = 0;
    auto parsed = MongoProtocol::extract_message(wire->data(), wire->size(), consumed);
    if (!parsed.has_value()) {
        return fail_case("extractMessage failed: " + parsed.error().message());
    }
    if (consumed != wire->size()) {
        return fail_case("consumed bytes mismatch");
    }
    if (parsed->header.request_id != 123) {
        return fail_case("request_id mismatch");
    }
    if (parsed->header.op_code != kMongoOpMsg) {
        return fail_case("op_code mismatch");
    }
    if (parsed->body.get_int32("ping") != 1) {
        return fail_case("ping value mismatch");
    }
    if (parsed->body.get_string("$db") != "admin") {
        return fail_case("$db value mismatch");
    }

    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_op_msg_checksum()
{
    std::cout << "Testing OP_MSG checksum verification..." << std::endl;

    MongoDocument command;
    command.append("ping", int32_t(1));
    command.append("$db", "admin");

    auto valid_or_err = MongoProtocol::encode_op_msg(124, command, 0x01);
    if (!valid_or_err) {
        return fail_case("encodeOpMsg(checksum) failed: " + valid_or_err.error());
    }
    auto valid = std::move(valid_or_err.value());
    if (valid.size() < 20) {
        return fail_case("encoded OP_MSG with checksum is unexpectedly short");
    }
    const uint32_t expected_crc = crc32c(std::string_view(valid.data(), valid.size() - 4));
    const uint32_t actual_crc =
        (static_cast<uint32_t>(static_cast<unsigned char>(valid[valid.size() - 4]))      ) |
        (static_cast<uint32_t>(static_cast<unsigned char>(valid[valid.size() - 3])) <<  8) |
        (static_cast<uint32_t>(static_cast<unsigned char>(valid[valid.size() - 2])) << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(valid[valid.size() - 1])) << 24);
    if (actual_crc != expected_crc) {
        return fail_case("encoded OP_MSG trailing CRC32C mismatch");
    }
    auto parsed = MongoProtocol::decode_message(valid.data(), valid.size());
    if (!parsed) {
        return fail_case("valid OP_MSG checksum should decode: " + parsed.error().message());
    }

    auto invalid = valid;
    invalid.back() = static_cast<char>(static_cast<unsigned char>(invalid.back()) ^ 0x01u);
    auto rejected = MongoProtocol::decode_message(invalid.data(), invalid.size());
    if (rejected) {
        return fail_case("invalid OP_MSG checksum should be rejected");
    }

    std::cout << "  PASSED" << std::endl;
    return true;
}

galay::kernel::Task<bool> check_large_reply(galay::kernel::IOScheduler* scheduler, uint16_t port, std::string_view big_payload)
{
    auto client = AsyncMongoClientBuilder()
        .scheduler(scheduler)
        .buffer_size(4096)
        .build();
    auto connected = mongo_test::unwrap_mongo_task_result(
        co_await client.connect("127.0.0.1", port, "admin"));
    if (!connected.has_value() || !*connected || client.is_closed()) {
        if (auto closed = co_await client.close(); !closed && !client.is_closed()) {
            co_return false;
        }
        co_return false;
    }

    // Empty database validation
    MongoDocument dummy_cmd;
    dummy_cmd.append("ping", int32_t(1));
    auto empty_db = mongo_test::unwrap_mongo_task_result(
        co_await client.command("", std::move(dummy_cmd)));
    if (empty_db.has_value() || empty_db.error().type() != MongoErrorType::kInvalidParam) {
        if (auto closed = co_await client.close(); !closed && !client.is_closed()) {
            co_return false;
        }
        co_return false;
    }

    MongoDocument get_big;
    get_big.append("getBig", int32_t(1));
    auto big_res = mongo_test::unwrap_mongo_task_result(
        co_await client.command("testdb", std::move(get_big)));
    if (!big_res.has_value() ||
        big_res->document().get_string("blob") != big_payload ||
        client.is_closed()) {
        if (auto closed = co_await client.close(); !closed && !client.is_closed()) {
            co_return false;
        }
        co_return false;
    }

    auto bad_ping = mongo_test::unwrap_mongo_task_result(co_await client.ping("admin"));
    const bool closed_on_framing_error = !bad_ping.has_value() && client.is_closed();
    auto closed = co_await client.close();
    co_return closed_on_framing_error && (closed.has_value() || client.is_closed());
}

bool test_async_large_op_msg_and_error_close()
{
    std::cout << "Testing async >16 KB OP_MSG reply & error close state..." << std::endl;

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        return fail_case("mongo loopback socket failed");
    }
    int opt = 1;
    if (::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        ::close(listen_fd);
        return fail_case("mongo loopback setsockopt failed");
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd, 4) != 0) {
        ::close(listen_fd);
        return fail_case("mongo loopback bind/listen failed");
    }
    socklen_t addr_len = sizeof(addr);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        ::close(listen_fd);
        return fail_case("mongo loopback getsockname failed");
    }
    const uint16_t port = ntohs(addr.sin_port);

    auto recv_op_msg_req_id = [](int fd, int32_t& out_req_id) -> bool {
        char hdr[16]{};
        size_t got = 0;
        while (got < sizeof(hdr)) {
            const ssize_t r = ::recv(fd, hdr + got, sizeof(hdr) - got, 0);
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
        }
        uint32_t len_u = 0;
        uint32_t req_u = 0;
        for (int i = 0; i < 4; ++i) {
            len_u |= static_cast<uint32_t>(static_cast<unsigned char>(hdr[i])) << (8 * i);
            req_u |= static_cast<uint32_t>(static_cast<unsigned char>(hdr[4 + i])) << (8 * i);
        }
        if (len_u < 16 || len_u > 1024 * 1024) {
            return false;
        }
        std::string body(len_u - 16, '\0');
        size_t bgot = 0;
        while (bgot < body.size()) {
            const ssize_t r = ::recv(fd, body.data() + bgot, body.size() - bgot, 0);
            if (r <= 0) return false;
            bgot += static_cast<size_t>(r);
        }
        out_req_id = static_cast<int32_t>(req_u);
        return true;
    };

    auto send_all_bytes = [](int fd, std::string_view data) -> bool {
        size_t sent = 0;
        while (sent < data.size()) {
            const ssize_t s = ::send(fd, data.data() + sent, data.size() - sent, 0);
            if (s <= 0) return false;
            sent += static_cast<size_t>(s);
        }
        return true;
    };

    const std::string big_payload(40 * 1024, 'M');
    bool server_ok = false;
    std::thread server_thread([&] {
        int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) return;

        // 1) hello handshake
        int32_t req1 = 0;
        if (!recv_op_msg_req_id(cfd, req1)) { ::close(cfd); return; }
        MongoDocument hello_ok;
        hello_ok.append("ok", 1.0);
        auto hello_wire = MongoProtocol::encode_op_msg(100, hello_ok);
        if (!hello_wire) { ::close(cfd); return; }
        write_int32_le_at(*hello_wire, 8, req1);
        if (!send_all_bytes(cfd, *hello_wire)) { ::close(cfd); return; }

        // 2) Command expecting >16 KB (~40 KB) OP_MSG reply (exceeds 4 KB RingBuffer!)
        int32_t req2 = 0;
        if (!recv_op_msg_req_id(cfd, req2)) { ::close(cfd); return; }
        MongoDocument large_reply;
        large_reply.append("ok", 1.0);
        large_reply.append("blob", big_payload);
        auto large_wire = MongoProtocol::encode_op_msg(101, large_reply);
        if (!large_wire) { ::close(cfd); return; }
        write_int32_le_at(*large_wire, 8, req2);
        if (!send_all_bytes(cfd, *large_wire)) { ::close(cfd); return; }

        // 3) Malformed OP_MSG frame (message_length = 8 < 16) -> client must mark_closed!
        int32_t req3 = 0;
        if (!recv_op_msg_req_id(cfd, req3)) { ::close(cfd); return; }
        std::string bad_hdr(16, '\0');
        write_int32_le_at(bad_hdr, 0, 8);
        write_int32_le_at(bad_hdr, 4, 102);
        write_int32_le_at(bad_hdr, 8, req3);
        write_int32_le_at(bad_hdr, 12, kMongoOpMsg);
        server_ok = send_all_bytes(cfd, bad_hdr);
        ::close(cfd);
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    if (!runtime.start()) {
        ::close(listen_fd);
        server_thread.join();
        return fail_case("mongo runtime start failed");
    }
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(check_large_reply(scheduler, port, big_payload));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    ::close(listen_fd);
    server_thread.join();

    if (!client_ok || !server_ok) {
        return fail_case("async >16 KB OP_MSG / error close test failed");
    }
    std::cout << "  PASSED" << std::endl;
    return true;
}

int main()
{
    std::cout << "=== T1: BSON & Mongo Protocol Tests ===" << std::endl;
    if (!test_bson_encode_decode()) {
        return 1;
    }
    if (!test_bson_boundaries()) {
        return 1;
    }
    if (!test_op_msg_encode_decode()) {
        return 1;
    }
    if (!test_op_msg_checksum()) {
        return 1;
    }
    if (!test_async_large_op_msg_and_error_close()) {
        return 1;
    }
    std::cout << "\nAll protocol tests PASSED!" << std::endl;
    return 0;
}
