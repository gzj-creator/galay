#include <iostream>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <thread>
#include <sys/socket.h>
#include <unistd.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-mysql/async/client.h>
#include <galay/cpp/galay-mysql/protoc/builder.h>
#include <galay/cpp/galay-mysql/protoc/mysql_protocol.h>
#include <galay/cpp/galay-mysql/protoc/mysql_packet.h>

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
    std::cout << "Testing encoder oversized packet rejection..." << std::endl;

    MysqlEncoder encoder;
    const std::string oversized_sql(MYSQL_MAX_PACKET_SIZE, 'x');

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
    const std::string oversized_sql(MYSQL_MAX_PACKET_SIZE, 'x');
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

    const std::string oversized_sql(MYSQL_MAX_PACKET_SIZE, 'x');
    MysqlCommandBuilder copy_builder;
    copy_builder.append_query("SELECT 1");
    copy_builder.append_query(oversized_sql);
    copy_builder.append_query("SELECT 2");

    auto copied = copy_builder.build();
    require(copied.encoded.empty(), "invalid copied batch must not expose partial encoded commands");
    require(copied.expected_responses == 0, "invalid copied batch must not expect unsent responses");

    MysqlCommandBuilder release_builder;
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
    auto join = runtime.spawn_io([&]() -> galay::kernel::Task<bool> {
        galay::mysql::AsyncMysqlClient<> client(scheduler);
        client.socket() = galay::async::AsyncTcpSocket(::GHandle{.fd = fds[0]});
        client.set_server_capabilities(CLIENT_PROTOCOL_41);
        auto nonblock = client.socket().option().handle_non_block();
        if (!nonblock) {
            (void)co_await client.close();
            co_return false;
        }
        auto ping_res = co_await client.ping();
        if (!ping_res || !ping_res->has_value()) {
            (void)co_await client.close();
            co_return false;
        }
        auto reset_res = co_await client.reset_connection();
        if (!reset_res || !reset_res->has_value()) {
            (void)co_await client.close();
            co_return false;
        }
        auto close_stmt_res = co_await client.stmt_close(42U);
        (void)co_await client.close();
        co_return close_stmt_res && close_stmt_res->has_value();
    }());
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
    auto join = runtime.spawn_io([&]() -> galay::kernel::Task<bool> {
        galay::mysql::AsyncMysqlClient<> client(scheduler);
        client.socket() = galay::async::AsyncTcpSocket(::GHandle{.fd = fds[0]});
        client.set_server_capabilities(CLIENT_PROTOCOL_41);
        if (!client.socket().option().handle_non_block()) {
            (void)co_await client.close();
            co_return false;
        }

        auto committed = co_await galay::mysql::with_transaction(
            client,
            [](galay::mysql::AsyncMysqlClient<>& tx_client)
                -> galay::kernel::Task<std::expected<int, galay::mysql::MysqlError>> {
                auto q = co_await tx_client.query("INSERT INTO t VALUES (1)");
                if (!q) co_return std::unexpected(std::move(q.error()));
                co_return 77;
            });
        const bool commit_ok = committed && committed->has_value() && committed->value() == 77;

        auto rolled_back = co_await galay::mysql::with_transaction(
            client,
            [](galay::mysql::AsyncMysqlClient<>&)
                -> galay::kernel::Task<std::expected<void, galay::mysql::MysqlError>> {
                co_return std::unexpected(galay::mysql::MysqlError(
                    galay::mysql::MysqlErrorType::kQuery, "forced tx error"));
            });
        const bool rollback_ok = rolled_back && !rolled_back->has_value() &&
                                 rolled_back->error().type() == galay::mysql::MysqlErrorType::kQuery &&
                                 rolled_back->error().message().find("forced tx error") != std::string::npos;

        (void)co_await client.close();
        co_return commit_ok && rollback_ok;
    }());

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

    std::cout << "\nAll protocol tests PASSED!" << std::endl;
    return 0;
}
