#include <iostream>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <thread>
#include <type_traits>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-mysql/async/client.h>
#include <galay/cpp/galay-mysql/async/conn_pool.h>
#include <galay/cpp/galay-mysql/sync/mysql_client.h>
#include <galay/cpp/galay-mysql/protoc/builder.h>
#include <galay/cpp/galay-mysql/protoc/mysql_protocol.h>
#include <galay/cpp/galay-mysql/protoc/mysql_packet.h>

#if defined(GALAY_SSL_FEATURE_ENABLED)
#include <galay/cpp/galay-ssl/ssl/ssl_bio_codec.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#endif

using namespace galay::mysql::protocol;

void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << std::endl;
        std::exit(1);
    }
}

void test_read_write_integers()
{
    std::cout << "Testing integer read/write..." << std::endl;

    // Test uint16
    {
        std::string buf;
        write_uint16(buf, 0x1234);
        assert(buf.size() == 2);
        assert(read_uint16(buf.data()) == 0x1234);
    }

    // Test uint24
    {
        std::string buf;
        write_uint24(buf, 0x123456);
        assert(buf.size() == 3);
        assert(read_uint24(buf.data()) == 0x123456);
    }

    // Test uint32
    {
        std::string buf;
        write_uint32(buf, 0x12345678);
        assert(buf.size() == 4);
        assert(read_uint32(buf.data()) == 0x12345678);
    }

    // Test uint64
    {
        std::string buf;
        write_uint64(buf, 0x123456789ABCDEF0ULL);
        assert(buf.size() == 8);
        assert(read_uint64(buf.data()) == 0x123456789ABCDEF0ULL);
    }

    std::cout << "  PASSED" << std::endl;
}

void test_len_enc_int()
{
    std::cout << "Testing length-encoded integer..." << std::endl;

    // 1-byte
    {
        std::string buf;
        write_len_enc_int(buf, 100);
        size_t consumed = 0;
        auto result = read_len_enc_int(buf.data(), buf.size(), consumed);
        assert(result.has_value());
        assert(result.value() == 100);
        assert(consumed == 1);
    }

    // 2-byte (0xFC prefix)
    {
        std::string buf;
        write_len_enc_int(buf, 1000);
        size_t consumed = 0;
        auto result = read_len_enc_int(buf.data(), buf.size(), consumed);
        assert(result.has_value());
        assert(result.value() == 1000);
        assert(consumed == 3);
    }

    // 3-byte (0xFD prefix)
    {
        std::string buf;
        write_len_enc_int(buf, 100000);
        size_t consumed = 0;
        auto result = read_len_enc_int(buf.data(), buf.size(), consumed);
        assert(result.has_value());
        assert(result.value() == 100000);
        assert(consumed == 4);
    }

    // 8-byte (0xFE prefix)
    {
        std::string buf;
        write_len_enc_int(buf, 0x1000000ULL);
        size_t consumed = 0;
        auto result = read_len_enc_int(buf.data(), buf.size(), consumed);
        assert(result.has_value());
        assert(result.value() == 0x1000000ULL);
        assert(consumed == 9);
    }

    std::cout << "  PASSED" << std::endl;
}

void test_len_enc_string()
{
    std::cout << "Testing length-encoded string..." << std::endl;

    std::string buf;
    write_len_enc_string(buf, "hello");
    size_t consumed = 0;
    auto result = read_len_enc_string(buf.data(), buf.size(), consumed);
    assert(result.has_value());
    assert(result.value() == "hello");
    assert(consumed == 6); // 1 byte length + 5 bytes data

    std::cout << "  PASSED" << std::endl;
}

void test_len_enc_string_overflow()
{
    std::cout << "Testing length-encoded string overflow..." << std::endl;

    std::string buf;
    buf.push_back(static_cast<char>(0xFE));
    write_uint64(buf, std::numeric_limits<uint64_t>::max());

    size_t consumed = 0;
    try {
        auto result = read_len_enc_string(buf.data(), buf.size(), consumed);
        assert(!result.has_value());
        assert(result.error() == ParseError::kBufferOverflow);
        assert(consumed == 0);
    } catch (...) {
        assert(false && "readLenEncString must return BufferOverflow instead of throwing on overflow");
    }

    std::cout << "  PASSED" << std::endl;
}

void test_len_enc_string_view_borrows_packet_buffer()
{
    std::cout << "Testing length-encoded string view borrowing..." << std::endl;

    std::string buf;
    write_len_enc_string(buf, "0123456789abcdef");

    size_t consumed = 0;
    auto result = read_len_enc_string_view(buf.data(), buf.size(), consumed);
    assert(result.has_value());
    assert(result.value() == "0123456789abcdef");
    assert(result.value().data() == buf.data() + 1);
    assert(result.value().size() == 16);
    assert(consumed == buf.size());

    buf[1] = 'X';
    assert(result.value().front() == 'X');

    std::string overflow;
    overflow.push_back(static_cast<char>(0xFE));
    write_uint64(overflow, std::numeric_limits<uint64_t>::max());
    consumed = 0;
    auto overflow_result = read_len_enc_string_view(overflow.data(), overflow.size(), consumed);
    assert(!overflow_result.has_value());
    assert(overflow_result.error() == ParseError::kBufferOverflow);
    assert(consumed == 0);

    std::string incomplete;
    write_len_enc_int(incomplete, 5);
    incomplete.append("abc");
    consumed = 0;
    auto incomplete_result = read_len_enc_string_view(incomplete.data(), incomplete.size(), consumed);
    assert(!incomplete_result.has_value());
    assert(incomplete_result.error() == ParseError::kIncomplete);
    assert(consumed == 0);

    std::cout << "  PASSED" << std::endl;
}

void test_text_row_view_borrows_packet_buffer()
{
    std::cout << "Testing text row view borrowing..." << std::endl;

    std::string row_payload;
    write_len_enc_string(row_payload, "alpha");
    row_payload.push_back(static_cast<char>(0xFB));
    const size_t second_value_offset = row_payload.size() + 1;
    write_len_enc_string(row_payload, "bravo-bravo-bravo");

    MysqlParser parser;
    auto row = parser.parse_text_row_view(row_payload.data(), row_payload.size(), 3);
    assert(row.has_value());
    assert(row->size() == 3);
    assert(row->at(0).has_value());
    assert(row->at(0).value() == "alpha");
    assert(row->at(0).value().data() == row_payload.data() + 1);
    assert(!row->at(1).has_value());
    assert(row->at(2).has_value());
    assert(row->at(2).value() == "bravo-bravo-bravo");
    assert(row->at(2).value().data() == row_payload.data() + second_value_offset);

    row_payload[1] = 'A';
    assert(row->at(0).value().front() == 'A');

    auto owned_row = parser.parse_text_row(row_payload.data(), row_payload.size(), 3);
    assert(owned_row.has_value());
    assert(owned_row->at(0).has_value());
    assert(owned_row->at(0).value() == "Alpha");
    assert(!owned_row->at(1).has_value());
    assert(owned_row->at(2).has_value());
    assert(owned_row->at(2).value() == "bravo-bravo-bravo");

    std::cout << "  PASSED" << std::endl;
}

void test_packet_header()
{
    std::cout << "Testing packet header parse..." << std::endl;

    MysqlParser parser;

    // 构造一个包头: length=5, sequence_id=1
    std::string header;
    write_uint24(header, 5);
    header.push_back(0x01);

    auto result = parser.parse_header(header.data(), header.size());
    assert(result.has_value());
    assert(result->length == 5);
    assert(result->sequence_id == 1);

    // 不完整的包头
    auto incomplete = parser.parse_header(header.data(), 2);
    assert(!incomplete.has_value());
    assert(incomplete.error() == ParseError::kIncomplete);

    std::cout << "  PASSED" << std::endl;
}

void test_encoder()
{
    std::cout << "Testing encoder..." << std::endl;

    MysqlEncoder encoder;

    // COM_QUERY
    auto query_pkt = encoder.encode_query("SELECT 1", 0);
    assert(query_pkt.size() > 4);
    // 包头: 3字节长度 + 1字节seq
    uint32_t payload_len = read_uint24(query_pkt.data());
    assert(payload_len == 1 + 8); // 1 byte cmd + "SELECT 1"
    assert(static_cast<uint8_t>(query_pkt[4]) == static_cast<uint8_t>(CommandType::COM_QUERY));
    assert(query_pkt.substr(5) == "SELECT 1");

    // COM_QUIT
    auto quit_pkt = encoder.encode_quit(0);
    assert(quit_pkt.size() == 5);
    assert(read_uint24(quit_pkt.data()) == 1);
    assert(static_cast<uint8_t>(quit_pkt[4]) == static_cast<uint8_t>(CommandType::COM_QUIT));

    // COM_PING
    auto ping_pkt = encoder.encode_ping(0);
    assert(ping_pkt.size() == 5);
    assert(static_cast<uint8_t>(ping_pkt[4]) == static_cast<uint8_t>(CommandType::COM_PING));

    std::cout << "  PASSED" << std::endl;
}

void test_encoder_rejects_oversized_packet()
{
    std::cout << "Testing encoder multi-packet split & max_packet_size rejection..." << std::endl;

    MysqlEncoder encoder;
    // 1) Payload with total logical size == MYSQL_MAX_PACKET_SIZE + 1 splits into 2 wire packets
    const std::string multi_pkt_sql(MYSQL_MAX_PACKET_SIZE, 'x');
    auto split_pkt = encoder.encode_query(multi_pkt_sql, 0);
    assert(split_pkt.size() == (1U + multi_pkt_sql.size()) + 2U * MYSQL_PACKET_HEADER_SIZE);
    assert(read_uint24(split_pkt.data()) == MYSQL_MAX_PACKET_SIZE);
    assert(static_cast<uint8_t>(split_pkt[3]) == 0);
    assert(static_cast<uint8_t>(split_pkt[4]) == static_cast<uint8_t>(CommandType::COM_QUERY));
    const size_t second_hdr = MYSQL_PACKET_HEADER_SIZE + MYSQL_MAX_PACKET_SIZE;
    assert(read_uint24(split_pkt.data() + second_hdr) == 1U);
    assert(static_cast<uint8_t>(split_pkt[second_hdr + 3]) == 1);
    assert(split_pkt[second_hdr + 4] == 'x');

    // 2) Payload exceeding configured max_packet_size is rejected
    encoder.set_max_packet_size(4096);
    const std::string oversized_sql(4096, 'x');
    assert(encoder.encode_query(oversized_sql).empty());
    assert(encoder.encode_stmt_prepare(oversized_sql).empty());

    std::cout << "  PASSED" << std::endl;
}

void test_command_builder()
{
    std::cout << "Testing command builder..." << std::endl;

    MysqlCommandBuilder builder;
    builder.reserve(3, 128);
    builder.append_query("SELECT 1");
    builder.append_ping();
    builder.append_init_db("test_db");

    assert(builder.size() == 3);
    assert(!builder.empty());

    const auto views = builder.commands();
    assert(views.size() == 3);
    assert(views[0].kind == MysqlCommandKind::Query);
    assert(views[1].kind == MysqlCommandKind::Ping);
    assert(views[2].kind == MysqlCommandKind::InitDb);

    const std::string& encoded = builder.encoded();
    size_t offset = 0;

    auto assert_command = [&](CommandType cmd, std::string_view payload) {
        assert(offset + MYSQL_PACKET_HEADER_SIZE <= encoded.size());
        const uint32_t packet_len = read_uint24(encoded.data() + offset);
        assert(packet_len == payload.size() + 1);
        assert(static_cast<uint8_t>(encoded[offset + 4]) == static_cast<uint8_t>(cmd));
        if (!payload.empty()) {
            assert(encoded.substr(offset + 5, payload.size()) == payload);
        }
        offset += MYSQL_PACKET_HEADER_SIZE + packet_len;
    };

    assert_command(CommandType::COM_QUERY, "SELECT 1");
    assert_command(CommandType::COM_PING, "");
    assert_command(CommandType::COM_INIT_DB, "test_db");
    assert(offset == encoded.size());

    auto released = builder.release();
    assert(builder.empty());
    assert(released.expected_responses == 3);
    assert(!released.encoded.empty());

    std::cout << "  PASSED" << std::endl;
}

void test_command_builder_rejects_oversized_packet()
{
    std::cout << "Testing command builder oversized packet rejection..." << std::endl;

    MysqlCommandBuilder builder;
    builder.set_max_packet_size(4096);
    const std::string oversized_sql(4096, 'x');
    builder.append_query("SELECT 1");
    builder.append_query(oversized_sql);
    builder.append_query("SELECT 2");

    require(builder.size() == 3, "oversized command must preserve an invalid command slot");
    const auto views = builder.commands();
    require(views.size() == 3, "oversized command view count mismatch");
    require(!views[0].encoded.empty(), "first command should remain encoded");
    require(views[1].encoded.empty(), "oversized command should be marked by an empty encoded view");
    require(views[1].kind == MysqlCommandKind::Query, "oversized command kind should be preserved");
    require(!views[2].encoded.empty(), "commands after oversized input should remain visible");

    std::cout << "  PASSED" << std::endl;
}

void test_command_builder_invalid_batch_not_released()
{
    std::cout << "Testing command builder invalid batch release..." << std::endl;

    const std::string oversized_sql(4096, 'x');
    MysqlCommandBuilder copy_builder;
    copy_builder.set_max_packet_size(4096);
    copy_builder.append_query("SELECT 1");
    copy_builder.append_query(oversized_sql);
    copy_builder.append_query("SELECT 2");

    auto copied = copy_builder.build();
    require(copied.encoded.empty(), "invalid copied batch must not expose partial encoded commands");
    require(copied.expected_responses == 0, "invalid copied batch must not expect unsent responses");

    MysqlCommandBuilder release_builder;
    release_builder.set_max_packet_size(4096);
    release_builder.append_query("SELECT 1");
    release_builder.append_query(oversized_sql);
    release_builder.append_query("SELECT 2");

    auto released = release_builder.release();
    require(released.encoded.empty(), "invalid released batch must not expose partial encoded commands");
    require(released.expected_responses == 0, "invalid released batch must not expect unsent responses");
    require(release_builder.empty(), "release should still clear an invalid builder");

    std::cout << "  PASSED" << std::endl;
}

void test_ok_packet_parse()
{
    std::cout << "Testing OK packet parse..." << std::endl;

    MysqlParser parser;

    // 构造一个简单的OK包: 0x00, affected_rows=1, last_insert_id=5, status=0x0002, warnings=0
    std::string payload;
    payload.push_back(0x00); // OK marker
    write_len_enc_int(payload, 1);  // affected_rows
    write_len_enc_int(payload, 5);  // last_insert_id
    write_uint16(payload, 0x0002); // status_flags (AUTOCOMMIT)
    write_uint16(payload, 0);      // warnings

    auto result = parser.parse_ok(payload.data(), payload.size(), CLIENT_PROTOCOL_41);
    assert(result.has_value());
    assert(result->affected_rows == 1);
    assert(result->last_insert_id == 5);
    assert(result->status_flags == 0x0002);
    assert(result->warnings == 0);

    std::cout << "  PASSED" << std::endl;
}

void test_err_packet_parse()
{
    std::cout << "Testing ERR packet parse..." << std::endl;

    MysqlParser parser;

    // 构造ERR包: 0xFF, error_code=1045, '#', sql_state='28000', message
    std::string payload;
    payload.push_back(static_cast<char>(0xFF));
    write_uint16(payload, 1045);
    payload.push_back('#');
    payload.append("28000");
    payload.append("Access denied for user");

    auto result = parser.parse_err(payload.data(), payload.size(), CLIENT_PROTOCOL_41);
    assert(result.has_value());
    assert(result->error_code == 1045);
    assert(result->sql_state == "28000");
    assert(result->error_message == "Access denied for user");

    std::cout << "  PASSED" << std::endl;
}

void test_auth_switch_request_parse()
{
    std::cout << "Testing auth switch request parse..." << std::endl;

    MysqlParser parser;
    const std::string salt = "12345678901234567890";

    std::string payload;
    payload.push_back(static_cast<char>(0xFE));
    payload.append("mysql_native_password");
    payload.push_back('\0');
    payload.append(salt);
    payload.push_back('\0');

    auto result = parser.parse_auth_switch_request(payload.data(), payload.size());
    assert(result.has_value());
    assert(result->auth_plugin_name == "mysql_native_password");
    assert(result->auth_plugin_data == salt);

    std::string binary_salt_payload;
    binary_salt_payload.push_back(static_cast<char>(0xFE));
    binary_salt_payload.append("caching_sha2_password");
    binary_salt_payload.push_back('\0');
    binary_salt_payload.append("ab");
    binary_salt_payload.push_back('\0');
    binary_salt_payload.append("cd");
    binary_salt_payload.push_back('\0');
    auto binary_salt_result = parser.parse_auth_switch_request(binary_salt_payload.data(),
                                                            binary_salt_payload.size());
    assert(binary_salt_result.has_value());
    assert(binary_salt_result->auth_plugin_name == "caching_sha2_password");
    assert(binary_salt_result->auth_plugin_data.size() == 5);
    assert(binary_salt_result->auth_plugin_data == std::string("ab\0cd", 5));

    std::string no_salt;
    no_salt.push_back(static_cast<char>(0xFE));
    no_salt.append("mysql_native_password");
    no_salt.push_back('\0');
    auto no_salt_result = parser.parse_auth_switch_request(no_salt.data(), no_salt.size());
    assert(no_salt_result.has_value());
    assert(no_salt_result->auth_plugin_name == "mysql_native_password");
    assert(no_salt_result->auth_plugin_data.empty());

    const std::string empty_plugin = std::string(1, static_cast<char>(0xFE)) + '\0';
    auto empty_plugin_result = parser.parse_auth_switch_request(empty_plugin.data(), empty_plugin.size());
    assert(empty_plugin_result.has_value());
    assert(empty_plugin_result->auth_plugin_name.empty());
    assert(empty_plugin_result->auth_plugin_data.empty());

    std::string invalid = payload;
    invalid[0] = '\0';
    auto invalid_result = parser.parse_auth_switch_request(invalid.data(), invalid.size());
    assert(!invalid_result.has_value());
    assert(invalid_result.error() == ParseError::kInvalidType);

    const std::string empty_payload;
    auto empty_result = parser.parse_auth_switch_request(empty_payload.data(), empty_payload.size());
    assert(!empty_result.has_value());
    assert(empty_result.error() == ParseError::kIncomplete);

    const std::string marker_only(1, static_cast<char>(0xFE));
    auto marker_only_result = parser.parse_auth_switch_request(marker_only.data(), marker_only.size());
    assert(!marker_only_result.has_value());
    assert(marker_only_result.error() == ParseError::kIncomplete);

    const std::string incomplete = std::string(1, static_cast<char>(0xFE)) + "mysql_native_password";
    auto incomplete_result = parser.parse_auth_switch_request(incomplete.data(), incomplete.size());
    assert(!incomplete_result.has_value());
    assert(incomplete_result.error() == ParseError::kIncomplete);

    std::cout << "  PASSED" << std::endl;
}

void test_binary_row_parse()
{
    std::cout << "Testing binary row parse..." << std::endl;

    MysqlParser parser;
    std::vector<galay::mysql::MysqlField> fields;
    fields.emplace_back("id", galay::mysql::MysqlFieldType::LONG, 0, 11, 0);
    fields.emplace_back("name", galay::mysql::MysqlFieldType::VAR_STRING, 0, 255, 0);
    fields.emplace_back("note", galay::mysql::MysqlFieldType::VAR_STRING, 0, 255, 0);
    fields.emplace_back("big", galay::mysql::MysqlFieldType::LONGLONG, galay::mysql::UNSIGNED_FLAG, 20, 0);

    // 4 columns -> null_bitmap_len = (4 + 7 + 2) / 8 = 1 byte
    // Column 2 (index 2, bit 2+2=4 -> 0x10) is NULL
    std::string payload;
    payload.push_back(static_cast<char>(0x00)); // binary row header
    payload.push_back(static_cast<char>(0x10)); // col 2 is NULL
    write_uint32(payload, static_cast<uint32_t>(-42));
    write_len_enc_string(payload, "alice");
    write_uint64(payload, 18446744073709551615ULL);

    auto row = parser.parse_binary_row(payload.data(), payload.size(), fields);
    assert(row.has_value());
    assert(row->size() == 4);
    assert((*row)[0].has_value() && *(*row)[0] == "-42");
    assert((*row)[1].has_value() && *(*row)[1] == "alice");
    assert(!(*row)[2].has_value());
    assert((*row)[3].has_value() && *(*row)[3] == "18446744073709551615");

    std::cout << "  PASSED" << std::endl;
}

galay::kernel::Task<bool> check_async_ping_reset_and_stmt_close(
    galay::kernel::IOScheduler* scheduler, int fd)
{
    galay::mysql::AsyncMysqlClient client(scheduler);
    client.socket() = galay::async::AsyncTcpSocket(::GHandle{.fd = fd});
    client.set_server_capabilities(CLIENT_PROTOCOL_41);
    auto nonblock = client.socket().option().handle_non_block();
    if (!nonblock) {
        if (auto cl = co_await client.close(); !cl && !client.is_closed()) {
            co_return false;
        }
        co_return false;
    }
    auto ping_res = co_await client.ping();
    if (!ping_res || !ping_res->has_value()) {
        if (auto cl = co_await client.close(); !cl && !client.is_closed()) {
            co_return false;
        }
        co_return false;
    }
    auto reset_res = co_await client.reset_connection();
    if (!reset_res || !reset_res->has_value()) {
        if (auto cl = co_await client.close(); !cl && !client.is_closed()) {
            co_return false;
        }
        co_return false;
    }
    auto close_stmt_res = co_await client.stmt_close(42U);
    auto cl = co_await client.close();
    co_return close_stmt_res && close_stmt_res->has_value() && (cl.has_value() || client.is_closed());
}

void test_async_ping_reset_and_stmt_close()
{
    std::cout << "Testing async COM_PING, COM_RESET_CONNECTION, and COM_STMT_CLOSE..." << std::endl;

    int fds[2]{-1, -1};
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair failed");

    auto recv_exact = [](int fd, char* buf, size_t n) -> bool {
        size_t got = 0;
        while (got < n) {
            const ssize_t r = ::recv(fd, buf + got, n - got, 0);
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    };

    const uint8_t ok_pkt[11] = {0x07, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
    bool server_ok = false;
    std::thread server_thread([&] {
        char pkt[16]{};
        if (!recv_exact(fds[1], pkt, 5)) return;
        if (read_uint24(pkt) != 1 || static_cast<uint8_t>(pkt[4]) != static_cast<uint8_t>(CommandType::COM_PING)) {
            return;
        }
        if (::send(fds[1], ok_pkt, sizeof(ok_pkt), 0) != static_cast<ssize_t>(sizeof(ok_pkt))) return;

        if (!recv_exact(fds[1], pkt, 5)) return;
        if (read_uint24(pkt) != 1 ||
            static_cast<uint8_t>(pkt[4]) != static_cast<uint8_t>(CommandType::COM_RESET_CONNECTION)) {
            return;
        }
        if (::send(fds[1], ok_pkt, sizeof(ok_pkt), 0) != static_cast<ssize_t>(sizeof(ok_pkt))) return;

        if (!recv_exact(fds[1], pkt, 9)) return;
        if (read_uint24(pkt) != 5 ||
            static_cast<uint8_t>(pkt[4]) != static_cast<uint8_t>(CommandType::COM_STMT_CLOSE) ||
            read_uint32(pkt + 5) != 42U) {
            return;
        }
        // COM_STMT_CLOSE has no server response per MySQL wire protocol.
        server_ok = true;
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(check_async_ping_reset_and_stmt_close(scheduler, fds[0]));
    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(fds[1]);

    require(client_ok, "async ping/reset_connection/stmt_close client check failed");
    require(server_ok, "async ping/reset_connection/stmt_close wire protocol check failed");
    std::cout << "  PASSED" << std::endl;
}

galay::kernel::Task<std::expected<int, galay::mysql::MysqlError>>
insert_transaction_row(galay::mysql::AsyncMysqlClient& client)
{
    auto result = co_await client.query("INSERT INTO t VALUES (1)");
    if (!result) co_return std::unexpected(std::move(result.error()));
    co_return 77;
}

galay::kernel::Task<std::expected<void, galay::mysql::MysqlError>>
fail_transaction(galay::mysql::AsyncMysqlClient&)
{
    co_return std::unexpected(galay::mysql::MysqlError(galay::mysql::MysqlErrorType::kQuery, "forced tx error"));
}

galay::kernel::Task<bool> check_async_transactions(
    galay::kernel::IOScheduler* scheduler, int fd)
{
    galay::mysql::AsyncMysqlClient client(scheduler);
    client.socket() = galay::async::AsyncTcpSocket(::GHandle{.fd = fd});
    client.set_server_capabilities(CLIENT_PROTOCOL_41);
    if (!client.socket().option().handle_non_block()) {
        if (auto cl = co_await client.close(); !cl && !client.is_closed()) {
            co_return false;
        }
        co_return false;
    }

    auto committed = co_await galay::mysql::with_transaction(client, insert_transaction_row);
    const bool commit_ok = committed && committed->has_value() && committed->value() == 77;

    auto rolled_back = co_await galay::mysql::with_transaction(client, fail_transaction);
    const bool rollback_ok = rolled_back && !rolled_back->has_value() &&
                             rolled_back->error().type() == galay::mysql::MysqlErrorType::kQuery &&
                             rolled_back->error().message().find("forced tx error") != std::string::npos;

    auto cl = co_await client.close();
    co_return commit_ok && rollback_ok && (cl.has_value() || client.is_closed());
}

void test_async_with_transaction_commit_and_rollback()
{
    std::cout << "Testing async with_transaction commit & auto-rollback..." << std::endl;

    int fds[2]{-1, -1};
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair failed");

    auto recv_exact = [](int fd, char* buf, size_t n) -> bool {
        size_t got = 0;
        while (got < n) {
            const ssize_t r = ::recv(fd, buf + got, n - got, 0);
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    };

    const uint8_t ok_pkt[11] = {0x07, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
    std::vector<std::string> observed_sql;
    bool server_ok = true;
    std::thread server_thread([&] {
        // Expect 5 COM_QUERY packets: BEGIN, INSERT 1, COMMIT, BEGIN, ROLLBACK.
        for (int i = 0; i < 5; ++i) {
            char hdr[4]{};
            if (!recv_exact(fds[1], hdr, 4)) {
                server_ok = false;
                return;
            }
            const uint32_t len = read_uint24(hdr);
            std::string payload(len, '\0');
            if (!recv_exact(fds[1], payload.data(), len)) {
                server_ok = false;
                return;
            }
            if (payload.empty() ||
                static_cast<uint8_t>(payload[0]) != static_cast<uint8_t>(CommandType::COM_QUERY)) {
                server_ok = false;
                return;
            }
            observed_sql.push_back(payload.substr(1));
            if (::send(fds[1], ok_pkt, sizeof(ok_pkt), 0) != static_cast<ssize_t>(sizeof(ok_pkt))) {
                server_ok = false;
                return;
            }
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(check_async_transactions(scheduler, fds[0]));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(fds[1]);

    require(client_ok && server_ok, "mysql async with_transaction check failed");
    require(observed_sql.size() == 5 &&
                observed_sql[0] == "BEGIN" &&
                observed_sql[1] == "INSERT INTO t VALUES (1)" &&
                observed_sql[2] == "COMMIT" &&
                observed_sql[3] == "BEGIN" &&
                observed_sql[4] == "ROLLBACK",
            "mysql async with_transaction SQL wire sequence mismatch");
    std::cout << "  PASSED" << std::endl;
}

#if defined(GALAY_SSL_FEATURE_ENABLED)
galay::kernel::Task<bool> run_async_tls_upgrade_check(
    galay::kernel::IOScheduler* sched, uint16_t target_port, std::string ca_file)
{
    galay::mysql::AsyncMysqlClient client(sched);
    auto cfg = galay::mysql::MysqlConfig::create("127.0.0.1", target_port, "root", "pw", "");
    cfg.ssl_mode = galay::mysql::MysqlSslMode::kVerifyIdentity;
    cfg.ssl_ca_path = std::move(ca_file);
    cfg.ssl_server_name = "localhost";

    auto conn = co_await client.connect(cfg);
    if (!conn || !conn->has_value() || !client.is_tls_active()) {
        std::cerr << "mysql TLS connect failed: "
                  << (!conn ? conn.error().message()
                            : (!conn->has_value() ? std::string("empty optional")
                                                  : std::string("tls not active")))
                  << "\n";
        if (auto cl = co_await client.close(); !cl && !client.is_closed()) {
            co_return false;
        }
        co_return false;
    }
    auto ping = co_await client.ping();
    const bool ping_ok = ping && ping->has_value();
    if (!ping_ok) {
        std::cerr << "mysql TLS ping failed: "
                  << (!ping ? ping.error().message() : std::string("empty optional")) << "\n";
    }
    auto cl = co_await client.close();
    co_return ping_ok && (cl.has_value() || client.is_closed());
}
#endif

void test_ssl_request_codec_and_async_tls_upgrade()
{
    std::cout << "Testing MySQL SSLRequest codec & async TLS upgrade..." << std::endl;

    MysqlEncoder encoder;
    const std::string ssl_req = encoder.encode_ssl_request(
        CLIENT_PROTOCOL_41 | CLIENT_SECURE_CONNECTION,
        MYSQL_MAX_PACKET_SIZE,
        CHARSET_UTF8MB4_GENERAL_CI,
        1);
    require(ssl_req.size() == 36 &&
                read_uint24(ssl_req.data()) == 32U &&
                static_cast<uint8_t>(ssl_req[3]) == 1U &&
                (read_uint32(ssl_req.data() + 4) & CLIENT_SSL) != 0,
            "MySQL SSLRequest wire encoding mismatch");

#if defined(GALAY_SSL_FEATURE_ENABLED)
    using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
    using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using SslPtr = std::unique_ptr<SSL, decltype(&SSL_free)>;

    PkeyCtxPtr kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free);
    require(kctx && EVP_PKEY_keygen_init(kctx.get()) > 0 &&
                EVP_PKEY_CTX_set_rsa_keygen_bits(kctx.get(), 2048) > 0,
            "mysql TLS keygen init failed");
    EVP_PKEY* raw_key = nullptr;
    require(EVP_PKEY_keygen(kctx.get(), &raw_key) > 0 && raw_key != nullptr,
            "mysql TLS keygen failed");
    PkeyPtr pkey(raw_key, &EVP_PKEY_free);

    X509Ptr cert(X509_new(), &X509_free);
    require(cert != nullptr, "mysql TLS X509_new failed");
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
    X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(cert.get()), 86400);
    X509_set_pubkey(cert.get(), pkey.get());
    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(cert.get(), name);
    X509V3_CTX v3ctx;
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
    if (X509_EXTENSION* san = X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name,
                                                  "DNS:localhost,IP:127.0.0.1");
        san != nullptr) {
        X509_add_ext(cert.get(), san, -1);
        X509_EXTENSION_free(san);
    }
    require(X509_sign(cert.get(), pkey.get(), EVP_sha256()) > 0, "mysql TLS cert sign failed");

    const auto ca_path = std::filesystem::temp_directory_path() /
                         ("galay_mysql_tls_ca_" + std::to_string(static_cast<long>(::getpid())) + ".pem");
    struct TempFileGuard {
        std::filesystem::path path;
        ~TempFileGuard() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } ca_guard{ca_path};
    {
        FILE* fp = std::fopen(ca_path.c_str(), "wb");
        require(fp != nullptr && PEM_write_X509(fp, cert.get()) == 1, "write mysql CA PEM failed");
        std::fclose(fp);
    }

    SslCtxPtr server_ctx(SSL_CTX_new(TLS_server_method()), &SSL_CTX_free);
    require(server_ctx != nullptr &&
                SSL_CTX_use_certificate(server_ctx.get(), cert.get()) == 1 &&
                SSL_CTX_use_PrivateKey(server_ctx.get(), pkey.get()) == 1,
            "mysql mock server SSL_CTX init failed");

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listen_fd >= 0, "mysql TLS listen socket failed");
    int opt = 1;
    require(::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == 0,
            "mysql TLS setsockopt SO_REUSEADDR failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(listen_fd, 4) == 0,
            "mysql TLS bind/listen failed");
    socklen_t addr_len = sizeof(addr);
    require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
            "mysql TLS getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);

    bool server_ok = false;
    std::thread server_thread([&] {
        int client_fd = ::accept(listen_fd, nullptr, nullptr);
        if (client_fd < 0) return;

        // Build HandshakeV10 advertising CLIENT_SSL
        std::string hs_payload;
        hs_payload.push_back(10); // protocol version
        hs_payload.append("8.0.36-galay-mock");
        hs_payload.push_back('\0');
        write_uint32(hs_payload, 1); // connection_id
        hs_payload.append("12345678", 8); // auth-plugin-data-part-1
        hs_payload.push_back('\0'); // filler
        const uint32_t caps = CLIENT_PROTOCOL_41 | CLIENT_SECURE_CONNECTION |
                              CLIENT_PLUGIN_AUTH | CLIENT_SSL |
                              CLIENT_TRANSACTIONS | CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA;
        write_uint16(hs_payload, static_cast<uint16_t>(caps & 0xFFFFU));
        hs_payload.push_back(static_cast<char>(CHARSET_UTF8MB4_GENERAL_CI));
        write_uint16(hs_payload, 0x0002); // status_flags
        write_uint16(hs_payload, static_cast<uint16_t>((caps >> 16) & 0xFFFFU));
        hs_payload.push_back(21); // auth_plugin_data_len
        hs_payload.append(10, '\0'); // reserved
        hs_payload.append("901234567890", 12); // auth-plugin-data-part-2
        hs_payload.push_back('\0');
        hs_payload.append("mysql_native_password");
        hs_payload.push_back('\0');

        std::string hs_pkt;
        write_uint24(hs_pkt, static_cast<uint32_t>(hs_payload.size()));
        hs_pkt.push_back(0); // seq = 0
        hs_pkt.append(hs_payload);
        if (::send(client_fd, hs_pkt.data(), hs_pkt.size(), 0) != static_cast<ssize_t>(hs_pkt.size())) {
            ::close(client_fd);
            return;
        }

        auto recv_plain = [&](char* buf, size_t n) -> bool {
            size_t got = 0;
            while (got < n) {
                const ssize_t r = ::recv(client_fd, buf + got, n - got, 0);
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            return true;
        };

        // Read plaintext SSLRequest (4-byte header + 32-byte payload, seq=1)
        char ssl_req_wire[36]{};
        if (!recv_plain(ssl_req_wire, 36) ||
            read_uint24(ssl_req_wire) != 32U ||
            static_cast<uint8_t>(ssl_req_wire[3]) != 1U ||
            (read_uint32(ssl_req_wire + 4) & CLIENT_SSL) == 0) {
            ::close(client_fd);
            return;
        }

        SslPtr ssl(SSL_new(server_ctx.get()), &SSL_free);
        if (!ssl || SSL_set_fd(ssl.get(), client_fd) != 1 || SSL_accept(ssl.get()) != 1) {
            ::close(client_fd);
            return;
        }

        auto ssl_read_exact = [&](char* buf, size_t n) -> bool {
            size_t got = 0;
            while (got < n) {
                const int r = SSL_read(ssl.get(), buf + got, static_cast<int>(n - got));
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            return true;
        };
        auto ssl_write_all = [&](const void* data, size_t n) -> bool {
            const auto* bytes = static_cast<const char*>(data);
            size_t sent = 0;
            while (sent < n) {
                const int w = SSL_write(ssl.get(), bytes + sent, static_cast<int>(n - sent));
                if (w <= 0) return false;
                sent += static_cast<size_t>(w);
            }
            return true;
        };

        // Read encrypted HandshakeResponse41 (seq=2)
        char hdr[4]{};
        if (!ssl_read_exact(hdr, 4) || static_cast<uint8_t>(hdr[3]) != 2U) {
            ::close(client_fd);
            return;
        }
        const uint32_t resp_len = read_uint24(hdr);
        std::string resp_body(resp_len, '\0');
        if (!ssl_read_exact(resp_body.data(), resp_len) ||
            (read_uint32(resp_body.data()) & CLIENT_SSL) == 0) {
            ::close(client_fd);
            return;
        }

        // Send encrypted OK packet (seq=3)
        const uint8_t auth_ok_pkt[11] = {0x07, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
        if (!ssl_write_all(auth_ok_pkt, sizeof(auth_ok_pkt))) {
            ::close(client_fd);
            return;
        }

        // Expect encrypted COM_PING (5 bytes, seq=0)
        char ping_wire[5]{};
        if (!ssl_read_exact(ping_wire, 5) ||
            read_uint24(ping_wire) != 1U ||
            static_cast<uint8_t>(ping_wire[4]) != static_cast<uint8_t>(CommandType::COM_PING)) {
            ::close(client_fd);
            return;
        }

        const uint8_t ping_ok_pkt[11] = {0x07, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
        if (ssl_write_all(ping_ok_pkt, sizeof(ping_ok_pkt))) {
            server_ok = true;
        }
        SSL_shutdown(ssl.get());
        ::close(client_fd);
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "mysql TLS runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(
        run_async_tls_upgrade_check(scheduler, port, ca_path.string()));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(listen_fd);

    require(client_ok && server_ok, "mysql async TLS upgrade loopback test failed");
#endif
    std::cout << "  PASSED" << std::endl;
}

#if defined(GALAY_SSL_FEATURE_ENABLED)
galay::kernel::Task<bool> run_tls_injection_and_large_result_check(
    galay::kernel::IOScheduler* sched, uint16_t target_port, std::string ca_file)
{
    galay::mysql::AsyncMysqlClient injected_client(sched);
    auto cfg = galay::mysql::MysqlConfig::create("127.0.0.1", target_port, "root", "pw", "");
    cfg.ssl_mode = galay::mysql::MysqlSslMode::kVerifyIdentity;
    cfg.ssl_ca_path = ca_file;

    auto bad_conn = co_await injected_client.connect(cfg);
    if (bad_conn.has_value() ||
        bad_conn.error().type() != galay::mysql::MysqlErrorType::kProtocol ||
        !injected_client.is_closed()) {
        if (auto cl = co_await injected_client.close(); !cl && !injected_client.is_closed()) {
            co_return false;
        }
        co_return false;
    }
    if (auto cl = co_await injected_client.close(); !cl && !injected_client.is_closed()) {
        co_return false;
    }

    // IP-SAN 127.0.0.1 kVerifyIdentity (empty ssl_server_name) + >16 KB TLS result set
    galay::mysql::AsyncMysqlClient large_client(sched);
    auto conn = co_await large_client.connect(cfg);
    if (!conn || !conn->has_value() || !large_client.is_tls_active()) {
        if (auto cl = co_await large_client.close(); !cl && !large_client.is_closed()) {
            co_return false;
        }
        co_return false;
    }
    auto qr = co_await large_client.query("SELECT big_blob");
    if (!qr || !qr->has_value() || qr->value().row_count() != 40 ||
        qr->value().row(39).get_string(0) != std::string(1000, static_cast<char>('a' + (39 % 26)))) {
        if (auto cl = co_await large_client.close(); !cl && !large_client.is_closed()) {
            co_return false;
        }
        co_return false;
    }
    auto after_eof = co_await large_client.ping();
    const bool peer_close_detected =
        !after_eof.has_value() &&
        after_eof.error().type() == galay::mysql::MysqlErrorType::kConnectionClosed &&
        large_client.is_closed();
    auto cl = co_await large_client.close();
    co_return peer_close_detected && (cl.has_value() || large_client.is_closed());
}
#endif

void test_tls_large_result_and_plaintext_injection()
{
    std::cout << "Testing MySQL STARTTLS plaintext injection guard & >16 KB TLS result..." << std::endl;
#if defined(GALAY_SSL_FEATURE_ENABLED)
    using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
    using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using SslPtr = std::unique_ptr<SSL, decltype(&SSL_free)>;

    PkeyCtxPtr kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free);
    require(kctx && EVP_PKEY_keygen_init(kctx.get()) > 0 &&
                EVP_PKEY_CTX_set_rsa_keygen_bits(kctx.get(), 2048) > 0,
            "mysql TLS keygen init failed");
    EVP_PKEY* raw_key = nullptr;
    require(EVP_PKEY_keygen(kctx.get(), &raw_key) > 0 && raw_key != nullptr,
            "mysql TLS keygen failed");
    PkeyPtr pkey(raw_key, &EVP_PKEY_free);

    X509Ptr cert(X509_new(), &X509_free);
    require(cert != nullptr, "mysql TLS X509_new failed");
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 2);
    X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(cert.get()), 86400);
    X509_set_pubkey(cert.get(), pkey.get());
    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(cert.get(), name);
    X509V3_CTX v3ctx;
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
    if (X509_EXTENSION* san = X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name,
                                                  "DNS:localhost,IP:127.0.0.1");
        san != nullptr) {
        X509_add_ext(cert.get(), san, -1);
        X509_EXTENSION_free(san);
    }
    require(X509_sign(cert.get(), pkey.get(), EVP_sha256()) > 0, "mysql TLS cert sign failed");

    const auto ca_path = std::filesystem::temp_directory_path() /
                         ("galay_mysql_tls_large_ca_" + std::to_string(static_cast<long>(::getpid())) + ".pem");
    struct TempFileGuard {
        std::filesystem::path path;
        ~TempFileGuard() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } ca_guard{ca_path};
    {
        FILE* fp = std::fopen(ca_path.c_str(), "wb");
        require(fp != nullptr && PEM_write_X509(fp, cert.get()) == 1, "write mysql CA PEM failed");
        std::fclose(fp);
    }

    SslCtxPtr server_ctx(SSL_CTX_new(TLS_server_method()), &SSL_CTX_free);
    require(server_ctx != nullptr &&
                SSL_CTX_use_certificate(server_ctx.get(), cert.get()) == 1 &&
                SSL_CTX_use_PrivateKey(server_ctx.get(), pkey.get()) == 1,
            "mysql mock server SSL_CTX init failed");

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listen_fd >= 0, "mysql TLS listen socket failed");
    int opt = 1;
    require(::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == 0,
            "mysql TLS setsockopt SO_REUSEADDR failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(listen_fd, 4) == 0,
            "mysql TLS bind/listen failed");
    socklen_t addr_len = sizeof(addr);
    require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
            "mysql TLS getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);

    auto make_handshake_packet = []() {
        std::string hs_payload;
        hs_payload.push_back(10);
        hs_payload.append("8.0.36-galay-mock");
        hs_payload.push_back('\0');
        write_uint32(hs_payload, 1);
        hs_payload.append("12345678", 8);
        hs_payload.push_back('\0');
        const uint32_t caps = CLIENT_PROTOCOL_41 | CLIENT_SECURE_CONNECTION |
                              CLIENT_PLUGIN_AUTH | CLIENT_SSL |
                              CLIENT_TRANSACTIONS | CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA;
        write_uint16(hs_payload, static_cast<uint16_t>(caps & 0xFFFFU));
        hs_payload.push_back(static_cast<char>(CHARSET_UTF8MB4_GENERAL_CI));
        write_uint16(hs_payload, 0x0002);
        write_uint16(hs_payload, static_cast<uint16_t>((caps >> 16) & 0xFFFFU));
        hs_payload.push_back(21);
        hs_payload.append(10, '\0');
        hs_payload.append("901234567890", 12);
        hs_payload.push_back('\0');
        hs_payload.append("mysql_native_password");
        hs_payload.push_back('\0');

        std::string hs_pkt;
        write_uint24(hs_pkt, static_cast<uint32_t>(hs_payload.size()));
        hs_pkt.push_back(0);
        hs_pkt.append(hs_payload);
        return hs_pkt;
    };

    auto wrap_packet = [](std::string_view payload, uint8_t seq) {
        std::string pkt;
        pkt.reserve(4 + payload.size());
        write_uint24(pkt, static_cast<uint32_t>(payload.size()));
        pkt.push_back(static_cast<char>(seq));
        pkt.append(payload);
        return pkt;
    };

    bool server_ok = false;
    std::thread server_thread([&] {
        // Conn 1: send HandshakeV10 + injected trailing plaintext bytes before TLS
        int fd1 = ::accept(listen_fd, nullptr, nullptr);
        if (fd1 < 0) return;
        std::string injected = make_handshake_packet();
        injected.append("\x01\x00\x00\x01\x00", 5);
        if (::send(fd1, injected.data(), injected.size(), 0) != static_cast<ssize_t>(injected.size())) {
            ::close(fd1);
            return;
        }
        char sink[16]{};
        while (::recv(fd1, sink, sizeof(sink), 0) > 0) {}
        ::close(fd1);

        // Conn 2: valid TLS upgrade (IP SAN 127.0.0.1) + >16 KB result set + coalesced SSL_shutdown
        int fd2 = ::accept(listen_fd, nullptr, nullptr);
        if (fd2 < 0) return;
        std::string hs_pkt = make_handshake_packet();
        if (::send(fd2, hs_pkt.data(), hs_pkt.size(), 0) != static_cast<ssize_t>(hs_pkt.size())) {
            ::close(fd2);
            return;
        }

        char ssl_req_wire[36]{};
        size_t plain_got = 0;
        while (plain_got < sizeof(ssl_req_wire)) {
            const ssize_t r = ::recv(fd2, ssl_req_wire + plain_got, sizeof(ssl_req_wire) - plain_got, 0);
            if (r <= 0) {
                ::close(fd2);
                return;
            }
            plain_got += static_cast<size_t>(r);
        }

        SslPtr ssl(SSL_new(server_ctx.get()), &SSL_free);
        if (!ssl || SSL_set_fd(ssl.get(), fd2) != 1 || SSL_accept(ssl.get()) != 1) {
            ::close(fd2);
            return;
        }

        auto ssl_read_exact = [&](char* buf, size_t n) -> bool {
            size_t got = 0;
            while (got < n) {
                const int r = SSL_read(ssl.get(), buf + got, static_cast<int>(n - got));
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            return true;
        };
        auto ssl_write_all = [&](std::string_view data) -> bool {
            size_t sent = 0;
            while (sent < data.size()) {
                const int w = SSL_write(ssl.get(), data.data() + sent, static_cast<int>(data.size() - sent));
                if (w <= 0) return false;
                sent += static_cast<size_t>(w);
            }
            return true;
        };

        char hdr[4]{};
        if (!ssl_read_exact(hdr, 4)) {
            ::close(fd2);
            return;
        }
        std::string auth_body(read_uint24(hdr), '\0');
        if (!ssl_read_exact(auth_body.data(), auth_body.size())) {
            ::close(fd2);
            return;
        }

        const char auth_ok_raw[11] = {0x07, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
        if (!ssl_write_all(std::string_view(auth_ok_raw, sizeof(auth_ok_raw)))) {
            ::close(fd2);
            return;
        }

        // Read COM_QUERY
        if (!ssl_read_exact(hdr, 4)) {
            ::close(fd2);
            return;
        }
        std::string query_body(read_uint24(hdr), '\0');
        if (!ssl_read_exact(query_body.data(), query_body.size()) ||
            query_body.empty() ||
            static_cast<uint8_t>(query_body[0]) != static_cast<uint8_t>(CommandType::COM_QUERY)) {
            ::close(fd2);
            return;
        }

        // Stream ~40 KB result set (40 rows x 1000 bytes) + EOF + immediate SSL_shutdown
        std::string wire_stream;
        wire_stream.append(wrap_packet(std::string_view("\x01", 1), 1));

        std::string col_def;
        write_len_enc_string(col_def, "def");
        write_len_enc_string(col_def, "");
        write_len_enc_string(col_def, "");
        write_len_enc_string(col_def, "");
        write_len_enc_string(col_def, "val");
        write_len_enc_string(col_def, "val");
        col_def.push_back(0x0c);
        write_uint16(col_def, CHARSET_UTF8MB4_GENERAL_CI);
        write_uint32(col_def, 2048);
        col_def.push_back(static_cast<char>(galay::mysql::MysqlFieldType::VAR_STRING));
        write_uint16(col_def, 0);
        col_def.push_back(0);
        write_uint16(col_def, 0);
        wire_stream.append(wrap_packet(col_def, 2));

        const char eof_payload[5] = {'\xFE', '\x00', '\x00', '\x02', '\x00'};
        wire_stream.append(wrap_packet(std::string_view(eof_payload, sizeof(eof_payload)), 3));

        uint8_t seq = 4;
        for (size_t i = 0; i < 40; ++i) {
            std::string row_payload;
            write_len_enc_string(row_payload, std::string(1000, static_cast<char>('a' + (i % 26))));
            wire_stream.append(wrap_packet(row_payload, seq++));
        }
        wire_stream.append(wrap_packet(std::string_view(eof_payload, sizeof(eof_payload)), seq++));

        if (ssl_write_all(wire_stream)) {
            server_ok = true;
        }
        SSL_shutdown(ssl.get());
        ::close(fd2);
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "mysql TLS large runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(
        run_tls_injection_and_large_result_check(scheduler, port, ca_path.string()));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(listen_fd);

    require(client_ok && server_ok, "mysql STARTTLS injection / >16 KB TLS result check failed");
#endif
    std::cout << "  PASSED" << std::endl;
}

galay::kernel::Task<bool> check_transaction_guard_and_pool_eviction(
    galay::kernel::IOScheduler* scheduler, int guard_fd, uint16_t pool_port)
{
    galay::mysql::AsyncMysqlClient standalone(scheduler);
    standalone.socket() = galay::async::AsyncTcpSocket(::GHandle{.fd = guard_fd});
    standalone.set_server_capabilities(CLIENT_PROTOCOL_41 | CLIENT_TRANSACTIONS);
    if (!standalone.socket().option().handle_non_block()) {
        if (auto cl = co_await standalone.close(); !cl && !standalone.is_closed()) {
            co_return false;
        }
        co_return false;
    }
    {
        galay::mysql::MysqlTransactionGuard guard(standalone);
        auto began = co_await guard.begin();
        if (!began || !began->has_value() || !standalone.in_transaction()) {
            if (auto cl = co_await standalone.close(); !cl && !standalone.is_closed()) {
                co_return false;
            }
            co_return false;
        }
        // Destroy guard without commit()/rollback() -> must poison standalone client!
    }
    const bool guard_poisoned = standalone.is_closed();
    auto cl = co_await standalone.close();
    if (!guard_poisoned || (!cl.has_value() && !standalone.is_closed())) {
        co_return false;
    }

    galay::mysql::MysqlConnectionPoolConfig pool_cfg;
    pool_cfg.mysql_config = galay::mysql::MysqlConfig::create("127.0.0.1", pool_port, "root", "pw", "");
    pool_cfg.min_connections = 0;
    pool_cfg.max_connections = 1;
    galay::mysql::MysqlConnectionPool pool(scheduler, std::move(pool_cfg));
    {
        auto lease = co_await pool.acquire_lease();
        if (!lease || !lease->has_value()) {
            co_return false;
        }
        auto began = co_await lease->value()->begin_transaction();
        if (!began || !began->has_value() || !lease->value()->in_transaction()) {
            co_return false;
        }
        // Release lease while SERVER_STATUS_IN_TRANS is still set!
    }
    co_return pool.idle_count() == 0;
}

void test_transaction_guard_and_pool_eviction()
{
    std::cout << "Testing uncommitted MysqlTransactionGuard & pool dirty eviction..." << std::endl;

    int guard_fds[2]{-1, -1};
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, guard_fds) == 0, "socketpair failed");

    // OK packet with SERVER_STATUS_IN_TRANS (0x0001) | SERVER_STATUS_AUTOCOMMIT (0x0002) = 0x0003
    const uint8_t in_tx_ok_pkt[11] = {0x07, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00};
    bool guard_server_ok = false;
    std::thread guard_server([&] {
        char buf[64]{};
        if (::recv(guard_fds[1], buf, sizeof(buf), 0) > 0) {
            guard_server_ok =
                (::send(guard_fds[1], in_tx_ok_pkt, sizeof(in_tx_ok_pkt), 0) ==
                 static_cast<ssize_t>(sizeof(in_tx_ok_pkt)));
        }
    });

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listen_fd >= 0, "pool listen socket failed");
    int opt = 1;
    require(::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == 0,
            "pool setsockopt SO_REUSEADDR failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(listen_fd, 4) == 0,
            "pool bind/listen failed");
    socklen_t addr_len = sizeof(addr);
    require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
            "pool getsockname failed");
    const uint16_t pool_port = ntohs(addr.sin_port);

    bool pool_server_ok = false;
    std::thread pool_server([&] {
        int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) return;

        std::string hs_payload;
        hs_payload.push_back(10);
        hs_payload.append("8.0.36-galay-mock");
        hs_payload.push_back('\0');
        write_uint32(hs_payload, 1);
        hs_payload.append("12345678", 8);
        hs_payload.push_back('\0');
        const uint32_t caps = CLIENT_PROTOCOL_41 | CLIENT_SECURE_CONNECTION |
                              CLIENT_PLUGIN_AUTH | CLIENT_TRANSACTIONS |
                              CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA;
        write_uint16(hs_payload, static_cast<uint16_t>(caps & 0xFFFFU));
        hs_payload.push_back(static_cast<char>(CHARSET_UTF8MB4_GENERAL_CI));
        write_uint16(hs_payload, 0x0002);
        write_uint16(hs_payload, static_cast<uint16_t>((caps >> 16) & 0xFFFFU));
        hs_payload.push_back(21);
        hs_payload.append(10, '\0');
        hs_payload.append("901234567890", 12);
        hs_payload.push_back('\0');
        hs_payload.append("mysql_native_password");
        hs_payload.push_back('\0');

        std::string hs_pkt;
        write_uint24(hs_pkt, static_cast<uint32_t>(hs_payload.size()));
        hs_pkt.push_back(0);
        hs_pkt.append(hs_payload);
        if (::send(cfd, hs_pkt.data(), hs_pkt.size(), 0) != static_cast<ssize_t>(hs_pkt.size())) {
            ::close(cfd);
            return;
        }

        char hdr[4]{};
        if (::recv(cfd, hdr, 4, MSG_WAITALL) == 4) {
            std::string body(read_uint24(hdr), '\0');
            if (::recv(cfd, body.data(), body.size(), MSG_WAITALL) == static_cast<ssize_t>(body.size())) {
                const uint8_t auth_ok[11] = {0x07, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
                if (::send(cfd, auth_ok, sizeof(auth_ok), 0) != static_cast<ssize_t>(sizeof(auth_ok))) {
                    ::close(cfd);
                    return;
                }
            }
        }
        if (::recv(cfd, hdr, 4, MSG_WAITALL) == 4) {
            std::string qbody(read_uint24(hdr), '\0');
            if (::recv(cfd, qbody.data(), qbody.size(), MSG_WAITALL) == static_cast<ssize_t>(qbody.size())) {
                pool_server_ok =
                    (::send(cfd, in_tx_ok_pkt, sizeof(in_tx_ok_pkt), 0) ==
                     static_cast<ssize_t>(sizeof(in_tx_ok_pkt)));
            }
        }
        ::close(cfd);
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(check_transaction_guard_and_pool_eviction(scheduler, guard_fds[0], pool_port));
    require(join.has_value(), "failed to start transaction guard test");
    auto joined = join->join();
    runtime.stop();
    // On client failure the pool server may still be waiting in accept().
    require(joined.has_value() && *joined, "uncommitted MysqlTransactionGuard / pool dirty eviction check failed");
    guard_server.join();
    pool_server.join();
    require(::close(guard_fds[1]) == 0, "guard server close failed");
    require(::close(listen_fd) == 0, "pool listener close failed");
    require(guard_server_ok && pool_server_ok, "transaction guard / pool server check failed");
    std::cout << "  PASSED" << std::endl;
}

#if defined(GALAY_SSL_FEATURE_ENABLED)
using QueryWaiter = galay::kernel::AsyncWaiter<
    std::expected<std::optional<galay::mysql::MysqlResultSet>, galay::mysql::MysqlError>>;

galay::kernel::Task<void> run_held_query(galay::mysql::AsyncMysqlClient& client,
                                         std::string sql,
                                         std::shared_ptr<QueryWaiter> waiter)
{
    require(waiter->notify(co_await client.query(sql)), "held query notification failed");
}

galay::kernel::Task<bool> check_tls_key_update_and_conflict(
    galay::kernel::IOScheduler* scheduler, uint16_t port, std::string ca_file,
    std::atomic<bool>& conflicts_checked, std::atomic<bool>& deferred_err_checked)
{
    galay::mysql::AsyncMysqlClient client(scheduler);
    auto cfg = galay::mysql::MysqlConfig::create("127.0.0.1", port, "root", "pw", "");
    cfg.ssl_mode = galay::mysql::MysqlSslMode::kVerifyIdentity;
    cfg.ssl_ca_path = std::move(ca_file);
    cfg.ssl_server_name = "localhost";

    auto conn = co_await client.connect(cfg);
    if (!conn || !conn->has_value() || !client.is_tls_active()) {
        co_return false;
    }

    auto held_done = std::make_shared<QueryWaiter>();
    std::string large_sql = "SELECT '";
    large_sql.append(70000, 'Q');
    large_sql.push_back('\'');

    if (!galay::kernel::schedule_task(scheduler, run_held_query(client, std::move(large_sql), held_done))) {
        co_return false;
    }
    co_yield true;

    // Conflicting query() and connect() while TLS query is in-flight:
    // must fail with kInternal, must NOT prematurely SSL_write in SharedState, and must NOT close/clear_tls()!
    auto overlap_q = co_await client.query("SELECT conflict");
    const bool q_conflict_ok = !overlap_q.has_value() &&
                               overlap_q.error().type() == galay::mysql::MysqlErrorType::kInternal &&
                               !client.is_closed() &&
                               client.is_tls_active();

    auto overlap_conn = co_await client.connect(cfg);
    const bool conn_conflict_ok = !overlap_conn.has_value() &&
                                  overlap_conn.error().type() == galay::mysql::MysqlErrorType::kInternal &&
                                  !client.is_closed() &&
                                  client.is_tls_active();
    conflicts_checked.store(true, std::memory_order_release);

    auto held_res = co_await held_done->wait();
    const bool held_ok = held_res.has_value() && held_res->has_value() &&
                         held_res->value().has_value() &&
                         held_res->value()->row_count() == 1 &&
                         held_res->value()->row(0).get_string(0) == "key-updated";

    auto ping_res = co_await client.ping();
    const bool ping_ok = ping_res.has_value() && ping_res->has_value();

    // R1-12 (1/2): Complete ERR_Packet followed in the same burst by corrupt TLS record -> must return kServer.
    auto err_q = co_await client.query("SELECT trigger_err_then_corrupt_tls");
    const bool preserved_server_err =
        !err_q.has_value() &&
        err_q.error().type() == galay::mysql::MysqlErrorType::kServer &&
        err_q.error().message().find("Access denied after KU") != std::string::npos;

    // R1-12 (2/2): Partial ResultSet (col_cnt only) followed in the same burst by corrupt TLS record
    // while server socket stays open -> must immediately surface deferred kRecv without hanging on wait_readv.
    auto conn2 = co_await client.connect(cfg);
    bool surfaced_deferred_err = false;
    if (conn2 && conn2->has_value() && client.is_tls_active()) {
        auto partial_q = co_await client.query("SELECT partial_then_corrupt_tls");
        surfaced_deferred_err =
            !partial_q.has_value() &&
            partial_q.error().type() == galay::mysql::MysqlErrorType::kRecv;
    }
    deferred_err_checked.store(true, std::memory_order_release);

    auto cl = co_await client.close();
    co_return q_conflict_ok && conn_conflict_ok && held_ok && ping_ok &&
              preserved_server_err && surfaced_deferred_err &&
              (cl.has_value() || client.is_closed());
}
#endif

void test_ssl_bio_session_and_tls_key_update_and_conflict()
{
    std::cout << "Testing SslMemoryBioSession, TLS 1.3 KeyUpdate flush, >64KB payload, and conflict safety..."
              << std::endl;
#if defined(GALAY_SSL_FEATURE_ENABLED)
    static_assert(!std::is_copy_constructible_v<galay::ssl::SslMemoryBioSession>);
    static_assert(!std::is_copy_assignable_v<galay::ssl::SslMemoryBioSession>);
    static_assert(!std::is_move_constructible_v<galay::ssl::SslMemoryBioSession>);
    static_assert(!std::is_move_assignable_v<galay::ssl::SslMemoryBioSession>);

    {
        galay::ssl::SslMemoryBioSession bio_session;
        require(!bio_session.engine.is_valid(),
                "SslMemoryBioSession default constructor must not allocate an unused SSL*");
        require(!bio_session.has_pending_encrypted_output(),
                "uninitialized SslMemoryBioSession must report no pending output");
        auto empty_host = bio_session.configure_client_tls({}, {}, {}, "", true, true);
        require(!empty_host.has_value() &&
                    empty_host.error().code() == galay::ssl::SslErrorCode::kSNISetFailed,
                "configure_client_tls with empty host and verify_identity=true must return kSNISetFailed");
    }

    using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
    using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using SslPtr = std::unique_ptr<SSL, decltype(&SSL_free)>;

    PkeyCtxPtr kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free);
    require(kctx && EVP_PKEY_keygen_init(kctx.get()) > 0 &&
                EVP_PKEY_CTX_set_rsa_keygen_bits(kctx.get(), 2048) > 0,
            "mysql KeyUpdate TLS keygen init failed");
    EVP_PKEY* raw_key = nullptr;
    require(EVP_PKEY_keygen(kctx.get(), &raw_key) > 0 && raw_key != nullptr,
            "mysql KeyUpdate TLS keygen failed");
    PkeyPtr pkey(raw_key, &EVP_PKEY_free);

    X509Ptr cert(X509_new(), &X509_free);
    require(cert != nullptr, "mysql KeyUpdate TLS X509_new failed");
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 3);
    X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(cert.get()), 86400);
    X509_set_pubkey(cert.get(), pkey.get());
    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(cert.get(), name);
    X509V3_CTX v3ctx;
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
    if (X509_EXTENSION* san = X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name,
                                                  "DNS:localhost,IP:127.0.0.1");
        san != nullptr) {
        X509_add_ext(cert.get(), san, -1);
        X509_EXTENSION_free(san);
    }
    require(X509_sign(cert.get(), pkey.get(), EVP_sha256()) > 0,
            "mysql KeyUpdate TLS cert sign failed");

    const auto ca_path = std::filesystem::temp_directory_path() /
                         ("galay_mysql_tls_ku_ca_" + std::to_string(static_cast<long>(::getpid())) + ".pem");
    struct TempFileGuard {
        std::filesystem::path path;
        ~TempFileGuard() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } ca_guard{ca_path};
    {
        FILE* fp = std::fopen(ca_path.c_str(), "wb");
        require(fp != nullptr && PEM_write_X509(fp, cert.get()) == 1, "write mysql KU CA PEM failed");
        std::fclose(fp);
    }

    SslCtxPtr server_ctx(SSL_CTX_new(TLS_server_method()), &SSL_CTX_free);
    require(server_ctx != nullptr &&
                SSL_CTX_set_min_proto_version(server_ctx.get(), TLS1_3_VERSION) == 1 &&
                SSL_CTX_use_certificate(server_ctx.get(), cert.get()) == 1 &&
                SSL_CTX_use_PrivateKey(server_ctx.get(), pkey.get()) == 1,
            "mysql KeyUpdate server SSL_CTX init failed");

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listen_fd >= 0, "mysql KeyUpdate listen socket failed");
    int opt = 1;
    require(::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == 0,
            "mysql KeyUpdate setsockopt failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(listen_fd, 4) == 0,
            "mysql KeyUpdate bind/listen failed");
    socklen_t addr_len = sizeof(addr);
    require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
            "mysql KeyUpdate getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);

    std::atomic<bool> conflicts_checked{false};
    std::atomic<bool> deferred_err_checked{false};
    bool server_ok = false;
    std::thread server_thread([&] {
        int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) return;

        std::string hs_payload;
        hs_payload.push_back(10);
        hs_payload.append("8.0.36-galay-mock");
        hs_payload.push_back('\0');
        write_uint32(hs_payload, 1);
        hs_payload.append("12345678", 8);
        hs_payload.push_back('\0');
        const uint32_t caps = CLIENT_PROTOCOL_41 | CLIENT_SECURE_CONNECTION |
                              CLIENT_PLUGIN_AUTH | CLIENT_SSL |
                              CLIENT_TRANSACTIONS | CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA;
        write_uint16(hs_payload, static_cast<uint16_t>(caps & 0xFFFFU));
        hs_payload.push_back(static_cast<char>(CHARSET_UTF8MB4_GENERAL_CI));
        write_uint16(hs_payload, 0x0002);
        write_uint16(hs_payload, static_cast<uint16_t>((caps >> 16) & 0xFFFFU));
        hs_payload.push_back(21);
        hs_payload.append(10, '\0');
        hs_payload.append("901234567890", 12);
        hs_payload.push_back('\0');
        hs_payload.append("mysql_native_password");
        hs_payload.push_back('\0');

        std::string hs_pkt;
        write_uint24(hs_pkt, static_cast<uint32_t>(hs_payload.size()));
        hs_pkt.push_back(0);
        hs_pkt.append(hs_payload);
        if (::send(cfd, hs_pkt.data(), hs_pkt.size(), 0) != static_cast<ssize_t>(hs_pkt.size())) {
            ::close(cfd);
            return;
        }

        char ssl_req_wire[36]{};
        if (::recv(cfd, ssl_req_wire, sizeof(ssl_req_wire), MSG_WAITALL) !=
            static_cast<ssize_t>(sizeof(ssl_req_wire))) {
            ::close(cfd);
            return;
        }

        SslPtr ssl(SSL_new(server_ctx.get()), &SSL_free);
        if (!ssl || SSL_set_fd(ssl.get(), cfd) != 1 || SSL_accept(ssl.get()) != 1) {
            ::close(cfd);
            return;
        }

        auto ssl_read_exact = [&](char* buf, size_t n) -> bool {
            size_t got = 0;
            while (got < n) {
                const int r = SSL_read(ssl.get(), buf + got, static_cast<int>(n - got));
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            return true;
        };
        auto ssl_write_all = [&](std::string_view data) -> bool {
            size_t sent = 0;
            while (sent < data.size()) {
                const int w = SSL_write(ssl.get(), data.data() + sent,
                                        static_cast<int>(data.size() - sent));
                if (w <= 0) return false;
                sent += static_cast<size_t>(w);
            }
            return true;
        };

        char hdr[4]{};
        if (!ssl_read_exact(hdr, 4)) { ::close(cfd); return; }
        std::string auth_body(read_uint24(hdr), '\0');
        if (!ssl_read_exact(auth_body.data(), auth_body.size())) { ::close(cfd); return; }

        const char auth_ok_raw[11] = {0x07, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
        if (!ssl_write_all(std::string_view(auth_ok_raw, sizeof(auth_ok_raw)))) {
            ::close(cfd);
            return;
        }

        // Read >64 KB COM_QUERY
        if (!ssl_read_exact(hdr, 4)) { ::close(cfd); return; }
        std::string big_query(read_uint24(hdr), '\0');
        if (!ssl_read_exact(big_query.data(), big_query.size()) || big_query.size() < 70000) {
            ::close(cfd);
            return;
        }

        // Wait until client has tested conflicting query() and connect() while query is in-flight
        for (int spin = 0; spin < 200 && !conflicts_checked.load(std::memory_order_acquire); ++spin) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        auto wrap_pkt = [](std::string_view payload, uint8_t seq) {
            std::string pkt;
            write_uint24(pkt, static_cast<uint32_t>(payload.size()));
            pkt.push_back(static_cast<char>(seq));
            pkt.append(payload);
            return pkt;
        };

        // Queue TLS 1.3 KeyUpdate(REQUESTED), flush via SSL_do_handshake, then send first packet!
        if (SSL_key_update(ssl.get(), SSL_KEY_UPDATE_REQUESTED) != 1 ||
            SSL_do_handshake(ssl.get()) != 1) {
            ::close(cfd);
            return;
        }
        const std::string col_cnt_pkt = wrap_pkt(std::string_view("\x01", 1), 1);
        if (!ssl_write_all(col_cnt_pkt)) {
            ::close(cfd);
            return;
        }

        // Client MUST flush its pending KeyUpdate response from wbio BEFORE blocking on readv!
        pollfd pfd{.fd = cfd, .events = POLLIN, .revents = 0};
        if (::poll(&pfd, 1, 2000) <= 0 || (pfd.revents & POLLIN) == 0) {
            ::close(cfd);
            return;
        }

        // Now send remaining result set packets (col_def + EOF + row + EOF)
        std::string rest;
        std::string col_def;
        write_len_enc_string(col_def, "def");
        write_len_enc_string(col_def, "");
        write_len_enc_string(col_def, "");
        write_len_enc_string(col_def, "");
        write_len_enc_string(col_def, "k");
        write_len_enc_string(col_def, "k");
        col_def.push_back(0x0c);
        write_uint16(col_def, CHARSET_UTF8MB4_GENERAL_CI);
        write_uint32(col_def, 32);
        col_def.push_back(static_cast<char>(galay::mysql::MysqlFieldType::VAR_STRING));
        write_uint16(col_def, 0);
        col_def.push_back(0);
        write_uint16(col_def, 0);
        rest.append(wrap_pkt(col_def, 2));

        const char eof_payload[5] = {'\xFE', '\x00', '\x00', '\x02', '\x00'};
        rest.append(wrap_pkt(std::string_view(eof_payload, sizeof(eof_payload)), 3));
        std::string row_payload;
        write_len_enc_string(row_payload, "key-updated");
        rest.append(wrap_pkt(row_payload, 4));
        rest.append(wrap_pkt(std::string_view(eof_payload, sizeof(eof_payload)), 5));
        if (!ssl_write_all(rest)) {
            ::close(cfd);
            return;
        }

        // Read follow-up COM_PING encrypted under rotated client traffic secret
        char ping_wire[5]{};
        if (!ssl_read_exact(ping_wire, 5) ||
            read_uint24(ping_wire) != 1U ||
            static_cast<uint8_t>(ping_wire[4]) != static_cast<uint8_t>(CommandType::COM_PING)) {
            ::close(cfd);
            return;
        }
        const char ping_ok_raw[11] = {0x07, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
        if (!ssl_write_all(std::string_view(ping_ok_raw, sizeof(ping_ok_raw)))) {
            ::close(cfd);
            return;
        }

        // R1-12 (1/2): Reply to COM_QUERY with [valid encrypted MySQL ERR_Packet || corrupt TLS record]
        // in a single TCP send; client must preserve and return kServer ("Access denied after KU").
        if (!ssl_read_exact(hdr, 4)) { ::close(cfd); return; }
        std::string err_trigger_q(read_uint24(hdr), '\0');
        if (!ssl_read_exact(err_trigger_q.data(), err_trigger_q.size())) { ::close(cfd); return; }

        BIO* mem_wbio = BIO_new(BIO_s_mem());
        if (mem_wbio == nullptr) { ::close(cfd); return; }
        SSL_set0_wbio(ssl.get(), mem_wbio);

        std::string err_payload;
        err_payload.push_back(static_cast<char>(0xFF));
        write_uint16(err_payload, 1045);
        err_payload.push_back('#');
        err_payload.append("28000");
        err_payload.append("Access denied after KU");
        const std::string err_pkt = wrap_pkt(err_payload, 1);
        if (SSL_write(ssl.get(), err_pkt.data(), static_cast<int>(err_pkt.size())) !=
            static_cast<int>(err_pkt.size())) {
            ::close(cfd);
            return;
        }
        char* cipher_ptr = nullptr;
        const long cipher_len = BIO_get_mem_data(mem_wbio, &cipher_ptr);
        if (cipher_len <= 0 || cipher_ptr == nullptr) {
            ::close(cfd);
            return;
        }
        std::string wire_burst(cipher_ptr, static_cast<size_t>(cipher_len));
        wire_burst.append("\x17\x03\x03\x00\x05" "zzzzz", 10);
        if (::send(cfd, wire_burst.data(), wire_burst.size(), 0) !=
            static_cast<ssize_t>(wire_burst.size())) {
            ::close(cfd);
            return;
        }
        ::close(cfd);

        // R1-12 (2/2): Accept second TLS connection and reply with [partial ResultSet (col_cnt only) ||
        // corrupt TLS record] while keeping cfd2 OPEN; client must immediately surface deferred kRecv
        // without hanging on wait_readv.
        int cfd2 = ::accept(listen_fd, nullptr, nullptr);
        if (cfd2 < 0) return;
        if (::send(cfd2, hs_pkt.data(), hs_pkt.size(), 0) != static_cast<ssize_t>(hs_pkt.size()) ||
            ::recv(cfd2, ssl_req_wire, sizeof(ssl_req_wire), MSG_WAITALL) !=
                static_cast<ssize_t>(sizeof(ssl_req_wire))) {
            ::close(cfd2);
            return;
        }
        SslPtr ssl2(SSL_new(server_ctx.get()), &SSL_free);
        if (!ssl2 || SSL_set_fd(ssl2.get(), cfd2) != 1 || SSL_accept(ssl2.get()) != 1) {
            ::close(cfd2);
            return;
        }
        auto ssl2_read_exact = [&](char* buf, size_t n) -> bool {
            size_t got = 0;
            while (got < n) {
                const int r = SSL_read(ssl2.get(), buf + got, static_cast<int>(n - got));
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            return true;
        };
        if (!ssl2_read_exact(hdr, 4)) { ::close(cfd2); return; }
        std::string auth_body2(read_uint24(hdr), '\0');
        if (!ssl2_read_exact(auth_body2.data(), auth_body2.size()) ||
            SSL_write(ssl2.get(), auth_ok_raw, sizeof(auth_ok_raw)) != static_cast<int>(sizeof(auth_ok_raw))) {
            ::close(cfd2);
            return;
        }
        if (!ssl2_read_exact(hdr, 4)) { ::close(cfd2); return; }
        std::string partial_q(read_uint24(hdr), '\0');
        if (!ssl2_read_exact(partial_q.data(), partial_q.size())) { ::close(cfd2); return; }

        BIO* mem_wbio2 = BIO_new(BIO_s_mem());
        if (mem_wbio2 == nullptr) { ::close(cfd2); return; }
        SSL_set0_wbio(ssl2.get(), mem_wbio2);
        if (SSL_write(ssl2.get(), col_cnt_pkt.data(), static_cast<int>(col_cnt_pkt.size())) !=
            static_cast<int>(col_cnt_pkt.size())) {
            ::close(cfd2);
            return;
        }
        char* cipher_ptr2 = nullptr;
        const long cipher_len2 = BIO_get_mem_data(mem_wbio2, &cipher_ptr2);
        if (cipher_len2 > 0 && cipher_ptr2 != nullptr) {
            std::string wire_burst2(cipher_ptr2, static_cast<size_t>(cipher_len2));
            wire_burst2.append("\x17\x03\x03\x00\x05" "zzzzz", 10);
            if (::send(cfd2, wire_burst2.data(), wire_burst2.size(), 0) ==
                static_cast<ssize_t>(wire_burst2.size())) {
                for (int spin = 0; spin < 400 && !deferred_err_checked.load(std::memory_order_acquire); ++spin) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                server_ok = deferred_err_checked.load(std::memory_order_acquire);
            }
        }
        ::close(cfd2);
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "mysql KeyUpdate runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(check_tls_key_update_and_conflict(
        scheduler, port, ca_path.string(), conflicts_checked, deferred_err_checked));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(listen_fd);

    require(client_ok && server_ok,
            "mysql SslMemoryBioSession / TLS 1.3 KeyUpdate / >64KB / conflict check failed");
#endif
    std::cout << "  PASSED" << std::endl;
}

galay::kernel::Task<bool> check_pipeline_bounds_and_reconnect(
    galay::kernel::IOScheduler* scheduler, uint16_t port)
{
    galay::mysql::AsyncMysqlConfig async_cfg = galay::mysql::AsyncMysqlConfig::no_timeout();
    async_cfg.buffer_size = 4096;
    galay::mysql::AsyncMysqlClient client(scheduler, async_cfg);
    const auto cfg = galay::mysql::MysqlConfig::create("127.0.0.1", port, "root", "pw", "");

    auto conn1 = co_await client.connect(cfg);
    if (!conn1 || !conn1->has_value()) co_return false;

    // 1) Mid-pipeline kServer error must drain remaining results and keep connection usable
    const std::array<std::string_view, 3> cmds{"DO 1", "BAD SQL", "SELECT 'drained-row'"};
    auto pipe_res = co_await client.pipeline(cmds);
    if (pipe_res.has_value() ||
        pipe_res.error().type() != galay::mysql::MysqlErrorType::kServer ||
        client.is_closed()) {
        co_return false;
    }

    auto ping_after_pipe = co_await client.ping();
    if (!ping_after_pipe || !ping_after_pipe->has_value()) {
        co_return false;
    }

    // 2) Position ring buffer right before wrap boundary so response straddles end of ring
    if (client.ring_buffer().readable() != 0) co_return false;
    const size_t shift = client.ring_buffer().capacity() - 120;
    client.ring_buffer().produce(shift);
    client.ring_buffer().consume(shift);

    auto wrapped_res = co_await client.query("SELECT wrap_rows");
    if (!wrapped_res || !wrapped_res->has_value() ||
        wrapped_res->value().row_count() != 6 ||
        wrapped_res->value().row(0).get_string(0) != std::string(40, 'A') ||
        wrapped_res->value().row(5).get_string(0) != std::string(40, 'F')) {
        co_return false;
    }

    // 3) Empty-payload packet -> kProtocol & closed
    auto empty_res = co_await client.query("SELECT empty_pkt");
    if (empty_res.has_value() ||
        empty_res.error().type() != galay::mysql::MysqlErrorType::kProtocol ||
        !client.is_closed()) {
        co_return false;
    }

    // 4) Reconnect SAME client without close() -> must recreate socket (no EISCONN/EINVAL) + reject 0xFB
    auto conn2 = co_await client.connect(cfg);
    if (!conn2 || !conn2->has_value()) co_return false;
    auto infile_res = co_await client.query("LOAD DATA LOCAL INFILE");
    if (infile_res.has_value() ||
        infile_res.error().type() != galay::mysql::MysqlErrorType::kProtocol ||
        !client.is_closed()) {
        co_return false;
    }

    // 5) Reconnect SAME client -> reject column_count == 0
    auto conn3 = co_await client.connect(cfg);
    if (!conn3 || !conn3->has_value()) co_return false;
    auto zero_col_res = co_await client.query("SELECT zero_cols");
    if (zero_col_res.has_value() ||
        zero_col_res.error().type() != galay::mysql::MysqlErrorType::kProtocol ||
        !client.is_closed()) {
        co_return false;
    }

    // 6) Reconnect SAME client -> reject column_count > 65535
    auto conn4 = co_await client.connect(cfg);
    if (!conn4 || !conn4->has_value()) co_return false;
    auto huge_col_res = co_await client.query("SELECT huge_cols");
    const bool huge_ok = !huge_col_res.has_value() &&
                         huge_col_res.error().type() == galay::mysql::MysqlErrorType::kProtocol &&
                         client.is_closed();
    auto cl = co_await client.close();
    co_return huge_ok && (cl.has_value() || client.is_closed());
}

void test_pipeline_mid_error_protocol_bounds_wrap_and_reconnect()
{
    std::cout << "Testing mid-pipeline kServer drain, empty/0xFB/col_count bounds, ring wrap, and reconnect..."
              << std::endl;

    auto wrap_pkt = [](std::string_view payload, uint8_t seq) {
        std::string pkt;
        write_uint24(pkt, static_cast<uint32_t>(payload.size()));
        pkt.push_back(static_cast<char>(seq));
        pkt.append(payload);
        return pkt;
    };

    auto recv_one_mysql_pkt = [](int fd) -> bool {
        char hdr[4]{};
        if (::recv(fd, hdr, 4, MSG_WAITALL) != 4) return false;
        const uint32_t len = read_uint24(hdr);
        std::string body(len, '\0');
        return len == 0 || ::recv(fd, body.data(), len, MSG_WAITALL) == static_cast<ssize_t>(len);
    };

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listen_fd >= 0, "mysql bounds/pipeline listen socket failed");
    int opt = 1;
    require(::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == 0,
            "mysql bounds/pipeline setsockopt failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(listen_fd, 8) == 0,
            "mysql bounds/pipeline bind/listen failed");
    socklen_t addr_len = sizeof(addr);
    require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
            "mysql bounds/pipeline getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);

    auto accept_and_handshake = [&]() -> int {
        int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) return -1;
        std::string hs_payload;
        hs_payload.push_back(10);
        hs_payload.append("8.0.36-galay-mock");
        hs_payload.push_back('\0');
        write_uint32(hs_payload, 1);
        hs_payload.append("12345678", 8);
        hs_payload.push_back('\0');
        const uint32_t caps = CLIENT_PROTOCOL_41 | CLIENT_SECURE_CONNECTION |
                              CLIENT_PLUGIN_AUTH | CLIENT_TRANSACTIONS |
                              CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA;
        write_uint16(hs_payload, static_cast<uint16_t>(caps & 0xFFFFU));
        hs_payload.push_back(static_cast<char>(CHARSET_UTF8MB4_GENERAL_CI));
        write_uint16(hs_payload, 0x0002);
        write_uint16(hs_payload, static_cast<uint16_t>((caps >> 16) & 0xFFFFU));
        hs_payload.push_back(21);
        hs_payload.append(10, '\0');
        hs_payload.append("901234567890", 12);
        hs_payload.push_back('\0');
        hs_payload.append("mysql_native_password");
        hs_payload.push_back('\0');

        const std::string hs_pkt = wrap_pkt(hs_payload, 0);
        if (::send(cfd, hs_pkt.data(), hs_pkt.size(), 0) != static_cast<ssize_t>(hs_pkt.size()) ||
            !recv_one_mysql_pkt(cfd)) {
            ::close(cfd);
            return -1;
        }
        const uint8_t auth_ok[11] = {0x07, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
        if (::send(cfd, auth_ok, sizeof(auth_ok), 0) != static_cast<ssize_t>(sizeof(auth_ok))) {
            ::close(cfd);
            return -1;
        }
        return cfd;
    };

    auto make_single_col_result = [&](std::span<const std::string> values) {
        std::string out;
        out.append(wrap_pkt(std::string_view("\x01", 1), 1));
        std::string col_def;
        write_len_enc_string(col_def, "def");
        write_len_enc_string(col_def, "");
        write_len_enc_string(col_def, "");
        write_len_enc_string(col_def, "");
        write_len_enc_string(col_def, "v");
        write_len_enc_string(col_def, "v");
        col_def.push_back(0x0c);
        write_uint16(col_def, CHARSET_UTF8MB4_GENERAL_CI);
        write_uint32(col_def, 64);
        col_def.push_back(static_cast<char>(galay::mysql::MysqlFieldType::VAR_STRING));
        write_uint16(col_def, 0);
        col_def.push_back(0);
        write_uint16(col_def, 0);
        out.append(wrap_pkt(col_def, 2));
        const char eof_payload[5] = {'\xFE', '\x00', '\x00', '\x02', '\x00'};
        out.append(wrap_pkt(std::string_view(eof_payload, sizeof(eof_payload)), 3));
        uint8_t seq = 4;
        for (const auto& val : values) {
            std::string row_payload;
            write_len_enc_string(row_payload, val);
            out.append(wrap_pkt(row_payload, seq++));
        }
        out.append(wrap_pkt(std::string_view(eof_payload, sizeof(eof_payload)), seq++));
        return out;
    };

    bool server_ok = false;
    std::thread server_thread([&] {
        // Conn 1: pipeline (OK + ERR + ResultSet) + follow-up PING + wrapped ring-buffer ResultSet + empty-payload packet
        int fd1 = accept_and_handshake();
        if (fd1 < 0) return;

        // 3 pipelined commands
        if (!recv_one_mysql_pkt(fd1) || !recv_one_mysql_pkt(fd1) || !recv_one_mysql_pkt(fd1)) {
            ::close(fd1);
            return;
        }
        std::string pipe_wire;
        // Reply 1: OK
        const char ok_payload[7] = {'\x00', '\x01', '\x00', '\x02', '\x00', '\x00', '\x00'};
        pipe_wire.append(wrap_pkt(std::string_view(ok_payload, sizeof(ok_payload)), 1));
        // Reply 2: ERR (0xFF, 1064, #42000, "syntax error")
        std::string err_payload;
        err_payload.push_back(static_cast<char>(0xFF));
        write_uint16(err_payload, 1064);
        err_payload.push_back('#');
        err_payload.append("42000");
        err_payload.append("syntax error in cmd 2");
        pipe_wire.append(wrap_pkt(err_payload, 1));
        // Reply 3: 1-row result set (must be drained so connection stays in sync!)
        const std::array<std::string, 1> third_rows{"drained-row"};
        pipe_wire.append(make_single_col_result(third_rows));
        if (::send(fd1, pipe_wire.data(), pipe_wire.size(), 0) != static_cast<ssize_t>(pipe_wire.size())) {
            ::close(fd1);
            return;
        }

        // Follow-up COM_PING on same connection proving pipeline did not desync
        if (!recv_one_mysql_pkt(fd1)) { ::close(fd1); return; }
        const std::string ping_ok = wrap_pkt(std::string_view(ok_payload, sizeof(ok_payload)), 1);
        if (::send(fd1, ping_ok.data(), ping_ok.size(), 0) != static_cast<ssize_t>(ping_ok.size())) {
            ::close(fd1);
            return;
        }

        // Wrapped ring-buffer multi-row query
        if (!recv_one_mysql_pkt(fd1)) { ::close(fd1); return; }
        const std::array<std::string, 6> wrap_rows{
            std::string(40, 'A'),
            std::string(40, 'B'),
            std::string(40, 'C'),
            std::string(40, 'D'),
            std::string(40, 'E'),
            std::string(40, 'F'),
        };
        const std::string wrap_reply = make_single_col_result(wrap_rows);
        if (::send(fd1, wrap_reply.data(), wrap_reply.size(), 0) != static_cast<ssize_t>(wrap_reply.size())) {
            ::close(fd1);
            return;
        }

        // Empty-payload packet (payload_len == 0) -> client must reject with kProtocol and close
        if (!recv_one_mysql_pkt(fd1)) { ::close(fd1); return; }
        const uint8_t empty_pkt[4] = {0x00, 0x00, 0x00, 0x01};
        if (::send(fd1, empty_pkt, sizeof(empty_pkt), 0) != 4) { ::close(fd1); return; }
        ::close(fd1);

        // Conn 2 (reconnected on SAME AsyncMysqlClient without calling close()): 0xFB LOCAL_INFILE -> kProtocol
        int fd2 = accept_and_handshake();
        if (fd2 < 0) return;
        if (!recv_one_mysql_pkt(fd2)) { ::close(fd2); return; }
        const std::string local_infile = wrap_pkt(std::string_view("\xFB/etc/passwd", 12), 1);
        if (::send(fd2, local_infile.data(), local_infile.size(), 0) !=
            static_cast<ssize_t>(local_infile.size())) {
            ::close(fd2);
            return;
        }
        ::close(fd2);

        // Conn 3 (reconnected again): column_count == 0 (0xFC 0x00 0x00) -> kProtocol
        int fd3 = accept_and_handshake();
        if (fd3 < 0) return;
        if (!recv_one_mysql_pkt(fd3)) { ::close(fd3); return; }
        const std::string zero_cols = wrap_pkt(std::string_view("\xFC\x00\x00", 3), 1);
        if (::send(fd3, zero_cols.data(), zero_cols.size(), 0) != static_cast<ssize_t>(zero_cols.size())) {
            ::close(fd3);
            return;
        }
        ::close(fd3);

        // Conn 4 (reconnected again): column_count == 70000 (> 65535, 0xFD 0x70 0x11 0x01) -> kProtocol
        int fd4 = accept_and_handshake();
        if (fd4 < 0) return;
        if (!recv_one_mysql_pkt(fd4)) { ::close(fd4); return; }
        const std::string huge_cols = wrap_pkt(std::string_view("\xFD\x70\x11\x01", 4), 1);
        if (::send(fd4, huge_cols.data(), huge_cols.size(), 0) == static_cast<ssize_t>(huge_cols.size())) {
            server_ok = true;
        }
        ::close(fd4);
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "mysql bounds/pipeline runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(check_pipeline_bounds_and_reconnect(scheduler, port));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(listen_fd);

    require(client_ok && server_ok,
            "mysql mid-pipeline kServer drain / bounds / ring wrap / reconnect check failed");
    std::cout << "  PASSED" << std::endl;
}

#if defined(GALAY_SSL_FEATURE_ENABLED)
galay::kernel::Task<bool> run_tls_direct_reconnect_check(
    galay::kernel::IOScheduler* sched, uint16_t target_port, std::string ca_file)
{
    galay::mysql::AsyncMysqlClient client(sched);

    auto tls_cfg = galay::mysql::MysqlConfig::create("127.0.0.1", target_port, "root", "pw", "");
    tls_cfg.ssl_mode = galay::mysql::MysqlSslMode::kVerifyIdentity;
    tls_cfg.ssl_ca_path = ca_file;
    tls_cfg.ssl_server_name = "localhost";

    auto plain_cfg = galay::mysql::MysqlConfig::create("127.0.0.1", target_port, "root", "pw", "");
    plain_cfg.ssl_mode = galay::mysql::MysqlSslMode::kDisable;

    // 1) Initial TLS connect -> peer disconnects during ping
    auto conn1 = co_await client.connect(tls_cfg);
    if (!conn1 || !conn1->has_value() || !client.is_tls_active() || client.is_closed()) {
        co_return false;
    }
    auto drop1 = co_await client.ping();
    if (drop1.has_value()) {
        co_return false;
    }

    // 2) Direct TLS-to-TLS reconnect WITHOUT calling close()
    auto conn2 = co_await client.connect(tls_cfg);
    if (!conn2 || !conn2->has_value() || !client.is_tls_active() || client.is_closed()) {
        co_return false;
    }
    auto ping2 = co_await client.ping();
    if (!ping2 || !ping2->has_value() || client.is_closed()) {
        co_return false;
    }
    auto drop2 = co_await client.ping();
    if (drop2.has_value()) {
        co_return false;
    }

    // 3) Direct TLS-to-plaintext reconnect WITHOUT calling close()
    auto conn3 = co_await client.connect(plain_cfg);
    if (!conn3 || !conn3->has_value() || client.is_tls_active() || client.is_closed()) {
        co_return false;
    }
    auto ping3 = co_await client.ping();
    if (!ping3 || !ping3->has_value() || client.is_closed()) {
        co_return false;
    }

    auto cl = co_await client.close();
    co_return cl.has_value() || client.is_closed();
}
#endif

void test_tls_disconnect_direct_reconnect_without_close()
{
    std::cout << "Testing MySQL TLS disconnect direct reconnect without close() (TLS->TLS & TLS->plain)..." << std::endl;
#if defined(GALAY_SSL_FEATURE_ENABLED)
    using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
    using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using SslPtr = std::unique_ptr<SSL, decltype(&SSL_free)>;

    PkeyCtxPtr kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free);
    require(kctx && EVP_PKEY_keygen_init(kctx.get()) > 0 &&
                EVP_PKEY_CTX_set_rsa_keygen_bits(kctx.get(), 2048) > 0,
            "mysql R4-03 TLS keygen init failed");
    EVP_PKEY* raw_key = nullptr;
    require(EVP_PKEY_keygen(kctx.get(), &raw_key) > 0 && raw_key != nullptr,
            "mysql R4-03 TLS keygen failed");
    PkeyPtr pkey(raw_key, &EVP_PKEY_free);

    X509Ptr cert(X509_new(), &X509_free);
    require(cert != nullptr, "mysql R4-03 X509_new failed");
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 403);
    X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(cert.get()), 86400);
    X509_set_pubkey(cert.get(), pkey.get());
    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(cert.get(), name);
    X509V3_CTX v3ctx;
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
    if (X509_EXTENSION* san = X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name,
                                                  "DNS:localhost,IP:127.0.0.1");
        san != nullptr) {
        X509_add_ext(cert.get(), san, -1);
        X509_EXTENSION_free(san);
    }
    require(X509_sign(cert.get(), pkey.get(), EVP_sha256()) > 0, "mysql R4-03 cert sign failed");

    const auto ca_path = std::filesystem::temp_directory_path() /
                         ("galay_mysql_r4_03_ca_" + std::to_string(static_cast<long>(::getpid())) + ".pem");
    struct TempFileGuard {
        std::filesystem::path path;
        ~TempFileGuard() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } ca_guard{ca_path};
    {
        FILE* fp = std::fopen(ca_path.c_str(), "wb");
        require(fp != nullptr && PEM_write_X509(fp, cert.get()) == 1, "write mysql R4-03 CA PEM failed");
        std::fclose(fp);
    }

    SslCtxPtr server_ctx(SSL_CTX_new(TLS_server_method()), &SSL_CTX_free);
    require(server_ctx != nullptr &&
                SSL_CTX_use_certificate(server_ctx.get(), cert.get()) == 1 &&
                SSL_CTX_use_PrivateKey(server_ctx.get(), pkey.get()) == 1,
            "mysql R4-03 server SSL_CTX init failed");

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listen_fd >= 0, "mysql R4-03 listen socket failed");
    int opt = 1;
    require(::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == 0,
            "mysql R4-03 setsockopt failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(listen_fd, 8) == 0,
            "mysql R4-03 bind/listen failed");
    socklen_t addr_len = sizeof(addr);
    require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
            "mysql R4-03 getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);

    auto make_handshake_pkt = [](uint32_t conn_id, bool advertise_ssl) {
        std::string hs_payload;
        hs_payload.push_back(10);
        hs_payload.append("8.0.36-galay-r4-03");
        hs_payload.push_back('\0');
        write_uint32(hs_payload, conn_id);
        hs_payload.append("12345678", 8);
        hs_payload.push_back('\0');
        uint32_t caps = CLIENT_PROTOCOL_41 | CLIENT_SECURE_CONNECTION |
                        CLIENT_PLUGIN_AUTH | CLIENT_TRANSACTIONS |
                        CLIENT_PLUGIN_AUTH_LENENC_CLIENT_DATA;
        if (advertise_ssl) {
            caps |= CLIENT_SSL;
        }
        write_uint16(hs_payload, static_cast<uint16_t>(caps & 0xFFFFU));
        hs_payload.push_back(static_cast<char>(CHARSET_UTF8MB4_GENERAL_CI));
        write_uint16(hs_payload, 0x0002);
        write_uint16(hs_payload, static_cast<uint16_t>((caps >> 16) & 0xFFFFU));
        hs_payload.push_back(21);
        hs_payload.append(10, '\0');
        hs_payload.append("901234567890", 12);
        hs_payload.push_back('\0');
        hs_payload.append("mysql_native_password");
        hs_payload.push_back('\0');

        std::string hs_pkt;
        write_uint24(hs_pkt, static_cast<uint32_t>(hs_payload.size()));
        hs_pkt.push_back(0);
        hs_pkt.append(hs_payload);
        return hs_pkt;
    };

    auto send_all_plain = [](int fd, const void* data, size_t n) -> bool {
        const auto* bytes = static_cast<const char*>(data);
        size_t sent = 0;
        while (sent < n) {
            const ssize_t w = ::send(fd, bytes + sent, n - sent, 0);
            if (w <= 0) return false;
            sent += static_cast<size_t>(w);
        }
        return true;
    };
    auto recv_all_plain = [](int fd, char* buf, size_t n) -> bool {
        size_t got = 0;
        while (got < n) {
            const ssize_t r = ::recv(fd, buf + got, n - got, 0);
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    };

    bool server_ok = false;
    std::thread server_thread([&] {
        // Session 1: TLS connect -> receive ping -> abrupt close
        {
            int fd = ::accept(listen_fd, nullptr, nullptr);
            if (fd < 0) return;
            const std::string hs = make_handshake_pkt(1, true);
            if (!send_all_plain(fd, hs.data(), hs.size())) {
                ::close(fd);
                return;
            }
            char ssl_req[36]{};
            if (!recv_all_plain(fd, ssl_req, sizeof(ssl_req)) ||
                read_uint24(ssl_req) != 32U ||
                static_cast<uint8_t>(ssl_req[3]) != 1U ||
                (read_uint32(ssl_req + 4) & CLIENT_SSL) == 0) {
                ::close(fd);
                return;
            }
            SslPtr ssl(SSL_new(server_ctx.get()), &SSL_free);
            if (!ssl || SSL_set_fd(ssl.get(), fd) != 1 || SSL_accept(ssl.get()) != 1) {
                ::close(fd);
                return;
            }
            auto ssl_read_exact = [&](char* buf, size_t n) -> bool {
                size_t got = 0;
                while (got < n) {
                    const int r = SSL_read(ssl.get(), buf + got, static_cast<int>(n - got));
                    if (r <= 0) return false;
                    got += static_cast<size_t>(r);
                }
                return true;
            };
            auto ssl_write_all = [&](const void* data, size_t n) -> bool {
                const auto* bytes = static_cast<const char*>(data);
                size_t sent = 0;
                while (sent < n) {
                    const int w = SSL_write(ssl.get(), bytes + sent, static_cast<int>(n - sent));
                    if (w <= 0) return false;
                    sent += static_cast<size_t>(w);
                }
                return true;
            };
            char hdr[4]{};
            if (!ssl_read_exact(hdr, 4) || static_cast<uint8_t>(hdr[3]) != 2U) {
                ::close(fd);
                return;
            }
            const uint32_t resp_len = read_uint24(hdr);
            std::string resp_body(resp_len, '\0');
            if (!ssl_read_exact(resp_body.data(), resp_len)) {
                ::close(fd);
                return;
            }
            const uint8_t auth_ok[11] = {0x07, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
            if (!ssl_write_all(auth_ok, sizeof(auth_ok))) {
                ::close(fd);
                return;
            }
            char ping_wire[5]{};
            if (!ssl_read_exact(ping_wire, 5) ||
                static_cast<uint8_t>(ping_wire[4]) != static_cast<uint8_t>(CommandType::COM_PING)) {
                ::close(fd);
                return;
            }
            // Abruptly drop TLS connection without replying to COM_PING
            SSL_shutdown(ssl.get());
            ::close(fd);
        }

        // Session 2: Direct TLS-to-TLS reconnect (without client.close()) -> ping succeeds -> second ping drops
        {
            int fd = ::accept(listen_fd, nullptr, nullptr);
            if (fd < 0) return;
            const std::string hs = make_handshake_pkt(2, true);
            if (!send_all_plain(fd, hs.data(), hs.size())) {
                ::close(fd);
                return;
            }
            char ssl_req[36]{};
            if (!recv_all_plain(fd, ssl_req, sizeof(ssl_req)) ||
                read_uint24(ssl_req) != 32U ||
                static_cast<uint8_t>(ssl_req[3]) != 1U ||
                (read_uint32(ssl_req + 4) & CLIENT_SSL) == 0) {
                ::close(fd);
                return;
            }
            SslPtr ssl(SSL_new(server_ctx.get()), &SSL_free);
            if (!ssl || SSL_set_fd(ssl.get(), fd) != 1 || SSL_accept(ssl.get()) != 1) {
                ::close(fd);
                return;
            }
            auto ssl_read_exact = [&](char* buf, size_t n) -> bool {
                size_t got = 0;
                while (got < n) {
                    const int r = SSL_read(ssl.get(), buf + got, static_cast<int>(n - got));
                    if (r <= 0) return false;
                    got += static_cast<size_t>(r);
                }
                return true;
            };
            auto ssl_write_all = [&](const void* data, size_t n) -> bool {
                const auto* bytes = static_cast<const char*>(data);
                size_t sent = 0;
                while (sent < n) {
                    const int w = SSL_write(ssl.get(), bytes + sent, static_cast<int>(n - sent));
                    if (w <= 0) return false;
                    sent += static_cast<size_t>(w);
                }
                return true;
            };
            char hdr[4]{};
            if (!ssl_read_exact(hdr, 4) || static_cast<uint8_t>(hdr[3]) != 2U) {
                ::close(fd);
                return;
            }
            const uint32_t resp_len = read_uint24(hdr);
            std::string resp_body(resp_len, '\0');
            if (!ssl_read_exact(resp_body.data(), resp_len)) {
                ::close(fd);
                return;
            }
            const uint8_t auth_ok[11] = {0x07, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
            const uint8_t ping_ok[11] = {0x07, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
            if (!ssl_write_all(auth_ok, sizeof(auth_ok))) {
                ::close(fd);
                return;
            }
            char ping_wire[5]{};
            if (!ssl_read_exact(ping_wire, 5) ||
                static_cast<uint8_t>(ping_wire[4]) != static_cast<uint8_t>(CommandType::COM_PING) ||
                !ssl_write_all(ping_ok, sizeof(ping_ok))) {
                ::close(fd);
                return;
            }
            if (!ssl_read_exact(ping_wire, 5) ||
                static_cast<uint8_t>(ping_wire[4]) != static_cast<uint8_t>(CommandType::COM_PING)) {
                ::close(fd);
                return;
            }
            SSL_shutdown(ssl.get());
            ::close(fd);
        }

        // Session 3: Direct TLS-to-plaintext reconnect (without client.close()) -> plaintext handshake & ping
        {
            int fd = ::accept(listen_fd, nullptr, nullptr);
            if (fd < 0) return;
            const std::string hs = make_handshake_pkt(3, false);
            if (!send_all_plain(fd, hs.data(), hs.size())) {
                ::close(fd);
                return;
            }
            char hdr[4]{};
            if (!recv_all_plain(fd, hdr, 4) || static_cast<uint8_t>(hdr[3]) != 1U) {
                ::close(fd);
                return;
            }
            const uint32_t resp_len = read_uint24(hdr);
            std::string resp_body(resp_len, '\0');
            if (!recv_all_plain(fd, resp_body.data(), resp_len) ||
                (read_uint32(resp_body.data()) & CLIENT_SSL) != 0) {
                ::close(fd);
                return;
            }
            const uint8_t auth_ok[11] = {0x07, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
            const uint8_t ping_ok[11] = {0x07, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00};
            if (!send_all_plain(fd, auth_ok, sizeof(auth_ok))) {
                ::close(fd);
                return;
            }
            char ping_wire[5]{};
            if (recv_all_plain(fd, ping_wire, 5) &&
                read_uint24(ping_wire) == 1U &&
                static_cast<uint8_t>(ping_wire[4]) == static_cast<uint8_t>(CommandType::COM_PING) &&
                send_all_plain(fd, ping_ok, sizeof(ping_ok))) {
                server_ok = true;
            }
            ::close(fd);
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "mysql R4-03 runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(
        run_tls_direct_reconnect_check(scheduler, port, ca_path.string()));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(listen_fd);

    require(client_ok && server_ok, "mysql R4-03 TLS disconnect direct reconnect failed");
#endif
    std::cout << "  PASSED" << std::endl;
}

void test_mysql_08_strict_protocol_parsing()
{
    std::cout << "Testing MYSQL-08 strict protocol packet & row parsing..." << std::endl;
    MysqlParser parser;

    // 1) parse_stmt_prepare_ok header and reserved byte checks
    {
        auto empty = parser.parse_stmt_prepare_ok("", 0);
        require(!empty && empty.error() == ParseError::kIncomplete, "prepare_ok empty");

        std::string bad_hdr(12, '\0');
        bad_hdr[0] = static_cast<char>(0x01);
        auto r_hdr = parser.parse_stmt_prepare_ok(bad_hdr.data(), bad_hdr.size());
        require(!r_hdr && r_hdr.error() == ParseError::kInvalidType, "prepare_ok non-0x00 header");

        std::string short_ok(11, '\0');
        auto r_short = parser.parse_stmt_prepare_ok(short_ok.data(), short_ok.size());
        require(!r_short && r_short.error() == ParseError::kIncomplete, "prepare_ok len < 12");

        std::string bad_res(12, '\0');
        bad_res[9] = static_cast<char>(0x01);
        auto r_res = parser.parse_stmt_prepare_ok(bad_res.data(), bad_res.size());
        require(!r_res && r_res.error() == ParseError::kInvalidFormat, "prepare_ok non-zero reserved byte");

        std::string good_ok(12, '\0');
        good_ok[1] = 7; // stmt_id = 7
        auto r_good = parser.parse_stmt_prepare_ok(good_ok.data(), good_ok.size());
        require(r_good.has_value() && r_good->statement_id == 7, "prepare_ok valid");
    }

    // 2) parse_ok / parse_err / parse_eof strict header and length checks
    {
        const std::string bad_ok = std::string("\x01\x00\x00\x02\x00\x00\x00", 7);
        auto r1 = parser.parse_ok(bad_ok.data(), bad_ok.size(), CLIENT_PROTOCOL_41 | CLIENT_DEPRECATE_EOF);
        require(!r1 && r1.error() == ParseError::kInvalidType, "parse_ok bad header");

        const std::string fe_ok = std::string("\xFE\x00\x00\x02\x00\x00\x00", 7);
        auto r2 = parser.parse_ok(fe_ok.data(), fe_ok.size(), CLIENT_PROTOCOL_41);
        require(!r2 && r2.error() == ParseError::kInvalidType, "parse_ok rejects 0xFE without CLIENT_DEPRECATE_EOF");
        auto r3 = parser.parse_ok(fe_ok.data(), fe_ok.size(), CLIENT_PROTOCOL_41 | CLIENT_DEPRECATE_EOF);
        require(r3.has_value(), "parse_ok accepts 0xFE with CLIENT_DEPRECATE_EOF");

        const std::string bad_err = std::string("\x00\x15\x04", 3);
        auto e1 = parser.parse_err(bad_err.data(), bad_err.size(), CLIENT_PROTOCOL_41);
        require(!e1 && e1.error() == ParseError::kInvalidType, "parse_err non-0xFF header");

        const std::string short_err = std::string("\xFF\x15", 2);
        auto e2 = parser.parse_err(short_err.data(), short_err.size(), CLIENT_PROTOCOL_41);
        require(!e2 && e2.error() == ParseError::kIncomplete, "parse_err len < 3");

        const std::string eof1(1, static_cast<char>(0xFE));
        require(parser.parse_eof(eof1.data(), eof1.size()).has_value(), "parse_eof len 1");
        for (size_t bad_len : {size_t{2}, size_t{3}, size_t{4}}) {
            std::string s(bad_len, '\0');
            s[0] = static_cast<char>(0xFE);
            auto re = parser.parse_eof(s.data(), s.size());
            require(!re && re.error() == ParseError::kIncomplete, "parse_eof len 2..4 incomplete");
        }
        const std::string eof5 = std::string("\xFE\x00\x00\x02\x00", 5);
        require(parser.parse_eof(eof5.data(), eof5.size()).has_value(), "parse_eof len 5");
        const std::string eof6 = std::string("\xFE\x00\x00\x02\x00\x99", 6);
        auto re6 = parser.parse_eof(eof6.data(), eof6.size());
        require(!re6 && re6.error() == ParseError::kInvalidFormat, "parse_eof len > 5 invalid format");
    }

    // 3) Text row trailing garbage rejection + arena rollback
    {
        const std::string bad_row = std::string("\x02hiX", 4);
        auto tr = parser.parse_text_row(bad_row.data(), bad_row.size(), 1);
        require(!tr && tr.error() == ParseError::kInvalidFormat, "parse_text_row rejects trailing bytes");

        std::vector<std::optional<std::string_view>> views;
        auto tv = parser.parse_text_row_view_into(bad_row.data(), bad_row.size(), 1, views);
        require(tv == ParseError::kInvalidFormat && views.empty(),
                "parse_text_row_view_into rejects trailing bytes and clears output");

        galay::mysql::MysqlResultSet rs;
        auto t_res = parser.parse_text_row_into_result(bad_row.data(), bad_row.size(), 1, rs);
        require(t_res == ParseError::kInvalidFormat && rs.row_count() == 0,
                "parse_text_row_into_result rejects trailing bytes and rolls back arena");
    }

    // 4) Traditional row-phase 0xFE >= 9 bytes lenenc text row when CLIENT_DEPRECATE_EOF is disabled
    {
        int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        require(listen_fd >= 0, "legacy EOF mock socket");
        int one = 1;
        ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "bind");
        socklen_t alen = sizeof(addr);
        require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &alen) == 0, "getsockname");
        const uint16_t port = ntohs(addr.sin_port);
        require(::listen(listen_fd, 4) == 0, "listen");

        std::thread srv([listen_fd]() {
            int fd = ::accept(listen_fd, nullptr, nullptr);
            if (fd < 0) return;
            auto send_all_raw = [fd](std::string_view data) {
                size_t sent = 0;
                while (sent < data.size()) {
                    ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
                    if (n <= 0) break;
                    sent += static_cast<size_t>(n);
                }
            };
            auto read_one_pkt = [fd]() -> bool {
                char hdr[4];
                size_t got = 0;
                while (got < 4) {
                    ssize_t n = ::recv(fd, hdr + got, 4 - got, 0);
                    if (n <= 0) return false;
                    got += static_cast<size_t>(n);
                }
                const uint32_t plen = read_uint24(hdr);
                std::string body(plen, '\0');
                got = 0;
                while (got < plen) {
                    ssize_t n = ::recv(fd, body.data() + got, plen - got, 0);
                    if (n <= 0) return false;
                    got += static_cast<size_t>(n);
                }
                return true;
            };

            // Handshake WITHOUT CLIENT_DEPRECATE_EOF
            std::string hs;
            hs.push_back(10);
            hs.append("5.7.0-legacy\0", 13);
            hs.append("\x01\x00\x00\x00", 4);
            hs.append("12345678\0", 9);
            const uint16_t cap_lo = 0x0200U | 0x2000U | 0x8000U;
            hs.push_back(static_cast<char>(cap_lo & 0xFF));
            hs.push_back(static_cast<char>((cap_lo >> 8) & 0xFF));
            hs.push_back(33);
            hs.append("\x02\x00", 2);
            const uint16_t cap_hi = 0x0008U; // PLUGIN_AUTH only, NO DEPRECATE_EOF
            hs.push_back(static_cast<char>(cap_hi & 0xFF));
            hs.push_back(static_cast<char>((cap_hi >> 8) & 0xFF));
            hs.push_back(21);
            hs.append(10, '\0');
            hs.append("901234567890\0", 13);
            hs.append("mysql_native_password\0", 22);
            send_all_raw(wrap_mysql_payload(hs, 0));

            if (read_one_pkt()) {
                // Auth OK
                send_all_raw(wrap_mysql_payload(std::string("\x00\x00\x00\x02\x00\x00\x00", 7), 2));
                if (read_one_pkt()) {
                    uint8_t seq = 1;
                    // 1 column
                    send_all_raw(wrap_mysql_payload(std::string(1, '\x01'), seq++));
                    // column def
                    std::string col;
                    write_len_enc_string(col, "def");
                    write_len_enc_string(col, "");
                    write_len_enc_string(col, "");
                    write_len_enc_string(col, "");
                    write_len_enc_string(col, "c");
                    write_len_enc_string(col, "c");
                    col.push_back(0x0C);
                    col.append("\x21\x00\xFF\xFF\x00\x00", 6);
                    col.push_back(static_cast<char>(galay::mysql::MysqlFieldType::VAR_STRING));
                    col.append("\x00\x00\x00\x00\x00", 5);
                    send_all_raw(wrap_mysql_payload(col, seq++));
                    // column EOF (5 bytes)
                    send_all_raw(wrap_mysql_payload(std::string("\xFE\x00\x00\x02\x00", 5), seq++));
                    // text row starting with 0xFE (8-byte lenenc length = 10, total len = 19 >= 9)
                    std::string row;
                    row.push_back(static_cast<char>(0xFE));
                    write_uint64(row, 10);
                    row.append(10, 'a');
                    send_all_raw(wrap_mysql_payload(row, seq++));
                    // row EOF (5 bytes)
                    send_all_raw(wrap_mysql_payload(std::string("\xFE\x00\x00\x02\x00", 5), seq++));
                }
            }
            ::close(fd);
        });

        galay::mysql::MysqlClient cli;
        auto conn = cli.connect("127.0.0.1", port, "root", "", "");
        require(conn.has_value(), "legacy EOF sync connect failed");
        auto q = cli.query("SELECT c");
        require(q.has_value() && q->row_count() == 1 && q->row(0).get_string(0) == std::string(10, 'a'),
                "legacy EOF 0xFE >= 9 byte row must be parsed as data row");
        cli.close();
        srv.join();
        ::close(listen_fd);
    }

    std::cout << "  PASSED" << std::endl;
}

void test_mysql_09_stmt_execute_and_reserve_rows_bounds()
{
    std::cout << "Testing MYSQL-09 stmt_execute & reserve_rows bounds..." << std::endl;

    // 1) Small max_packet_size rejects huge string param cleanly without giant allocation
    {
        MysqlEncoder enc;
        enc.set_max_packet_size(64);
        std::string huge(2 * 1024 * 1024, 'x');
        std::array<std::optional<std::string_view>, 1> params{std::string_view(huge)};
        auto pkt = enc.encode_stmt_execute(1, params, {}, 0);
        require(pkt.empty(), "oversized stmt_execute string must return empty");
    }

    // 2) Valid 20-char LONGLONG text encoded as 8-byte binary uint64 is NOT falsely rejected
    {
        MysqlEncoder enc;
        enc.set_max_packet_size(24); // 10 header + 1 bitmap + 1 flag + 2 type + 8 binary = 22 <= 24
        std::array<std::optional<std::string_view>, 1> params{std::string_view("18446744073709551615")};
        std::array<uint8_t, 1> types{static_cast<uint8_t>(galay::mysql::MysqlFieldType::LONGLONG)};
        auto pkt = enc.encode_stmt_execute(1, params, types, 0);
        require(!pkt.empty() && pkt.size() == MYSQL_PACKET_HEADER_SIZE + 22,
                "valid 20-digit LONGLONG must encode to 22-byte payload");
    }

    // 3) MysqlResultSet::reserve_rows overflow protection
    {
        galay::mysql::MysqlResultSet rs;
        rs.add_field(galay::mysql::MysqlField("a", galay::mysql::MysqlFieldType::VAR_STRING, 0, 0, 0));
        rs.add_field(galay::mysql::MysqlField("b", galay::mysql::MysqlFieldType::VAR_STRING, 0, 0, 0));
        rs.reserve_rows(std::numeric_limits<size_t>::max());
        rs.reserve_rows(std::numeric_limits<size_t>::max() / 2U + 1U);
        require(rs.row_count() == 0, "reserve_rows overflow must be safely ignored");
    }

    std::cout << "  PASSED" << std::endl;
}

void test_read_null_term_string_bounds()
{
    std::cout << "Testing MYSQL-R2-02 read_null_term_string bounds..." << std::endl;

    size_t consumed = 99;
    auto null_zero = read_null_term_string(nullptr, 0, consumed);
    require(!null_zero.has_value() && null_zero.error() == ParseError::kIncomplete && consumed == 99,
            "read_null_term_string(nullptr, 0) must return kIncomplete without modifying consumed");

    auto null_non_zero = read_null_term_string(nullptr, 16, consumed);
    require(!null_non_zero.has_value() && null_non_zero.error() == ParseError::kIncomplete && consumed == 99,
            "read_null_term_string(nullptr, 16) must return kIncomplete without modifying consumed");

    auto empty_zero = read_null_term_string("", 0, consumed);
    require(!empty_zero.has_value() && empty_zero.error() == ParseError::kIncomplete && consumed == 99,
            "read_null_term_string(\"\", 0) must return kIncomplete without modifying consumed");

    const char with_nul[] = {'a', 'b', 'c', '\0', 't', 'a', 'i', 'l'};
    auto valid = read_null_term_string(with_nul, sizeof(with_nul), consumed);
    require(valid.has_value() && *valid == "abc" && consumed == 4,
            "read_null_term_string valid NUL-terminated string mismatch");

    consumed = 77;
    auto no_nul = read_null_term_string("abc", 3, consumed);
    require(!no_nul.has_value() && no_nul.error() == ParseError::kIncomplete && consumed == 77,
            "read_null_term_string without NUL must return kIncomplete without modifying consumed");

    std::cout << "  PASSED" << std::endl;
}

int main()
{
    std::cout << "=== T1: MySQL Protocol Tests ===" << std::endl;

    test_read_write_integers();
    test_len_enc_int();
    test_len_enc_string();
    test_len_enc_string_overflow();
    test_len_enc_string_view_borrows_packet_buffer();
    test_text_row_view_borrows_packet_buffer();
    test_packet_header();
    test_encoder();
    test_encoder_rejects_oversized_packet();
    test_command_builder();
    test_command_builder_rejects_oversized_packet();
    test_command_builder_invalid_batch_not_released();
    test_ok_packet_parse();
    test_err_packet_parse();
    test_auth_switch_request_parse();
    test_binary_row_parse();
    test_async_ping_reset_and_stmt_close();
    test_async_with_transaction_commit_and_rollback();
    test_ssl_request_codec_and_async_tls_upgrade();
    test_tls_large_result_and_plaintext_injection();
    test_transaction_guard_and_pool_eviction();
    test_ssl_bio_session_and_tls_key_update_and_conflict();
    test_pipeline_mid_error_protocol_bounds_wrap_and_reconnect();
    test_tls_disconnect_direct_reconnect_without_close();
    test_mysql_08_strict_protocol_parsing();
    test_mysql_09_stmt_execute_and_reserve_rows_bounds();
    test_read_null_term_string_bounds();

    std::cout << "\nAll protocol tests PASSED!" << std::endl;
    return 0;
}
