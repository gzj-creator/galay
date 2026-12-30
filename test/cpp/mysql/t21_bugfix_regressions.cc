#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/when_all.hpp>
#include <galay/cpp/galay-mysql/async/client.h>
#include <galay/cpp/galay-mysql/async/conn_pool.h>
#include <galay/cpp/galay-mysql/protoc/builder.h>
#include <galay/cpp/galay-mysql/protoc/mysql_protocol.h>
#include <galay/cpp/galay-mysql/sync/mysql_client.h>

#ifdef USE_KQUEUE
#include <galay/cpp/galay-kernel/common/handle_option.h>
#include <cerrno>
#include <poll.h>
#endif

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace galay::kernel;
using namespace galay::mysql;
using namespace std::chrono_literals;

namespace
{

void require_true(bool cond, std::string_view msg)
{
    if (!cond) {
        std::cerr << "[mysql_t21] FAIL: " << msg << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void append_lenenc_int(std::string& out, uint64_t val)
{
    if (val < 251) {
        out.push_back(static_cast<char>(val));
    } else if (val < 65536) {
        out.push_back(static_cast<char>(0xFC));
        out.push_back(static_cast<char>(val & 0xFF));
        out.push_back(static_cast<char>((val >> 8) & 0xFF));
    } else {
        out.push_back(static_cast<char>(0xFD));
        out.push_back(static_cast<char>(val & 0xFF));
        out.push_back(static_cast<char>((val >> 8) & 0xFF));
        out.push_back(static_cast<char>((val >> 16) & 0xFF));
    }
}

void append_lenenc_str(std::string& out, std::string_view s)
{
    append_lenenc_int(out, s.size());
    out.append(s);
}

std::string wrap_pkt(std::string_view payload, uint8_t seq)
{
    return protocol::wrap_mysql_payload(payload, seq);
}

std::string make_handshake_packet()
{
    std::string p;
    p.push_back(10); // protocol_version
    p.append("8.0.36-mock\0", 12);
    // connection_id = 1
    p.append("\x01\x00\x00\x00", 4);
    // auth_plugin_data_part_1 (8 bytes) + filler
    p.append("12345678\0", 9);
    // capability_flags_lower: CLIENT_PROTOCOL_41 (0x0200) | CLIENT_TRANSACTIONS (0x2000) | CLIENT_SECURE_CONNECTION (0x8000)
    const uint16_t cap_lo = 0x0200U | 0x2000U | 0x8000U;
    p.push_back(static_cast<char>(cap_lo & 0xFF));
    p.push_back(static_cast<char>((cap_lo >> 8) & 0xFF));
    p.push_back(static_cast<char>(33)); // utf8
    // status_flags = SERVER_STATUS_AUTOCOMMIT (0x0002)
    p.append("\x02\x00", 2);
    // capability_flags_upper: CLIENT_PLUGIN_AUTH (0x0008) | CLIENT_DEPRECATE_EOF (0x0100) | CLIENT_MULTI_RESULTS (0x0002)
    const uint16_t cap_hi = 0x0008U | 0x0100U | 0x0002U;
    p.push_back(static_cast<char>(cap_hi & 0xFF));
    p.push_back(static_cast<char>((cap_hi >> 8) & 0xFF));
    p.push_back(static_cast<char>(21)); // auth_plugin_data_len
    p.append(10, '\0');                 // reserved
    p.append("901234567890\0", 13);     // auth_plugin_data_part_2 (12 + NUL)
    p.append("mysql_native_password\0", 22);
    return wrap_pkt(p, 0);
}

std::string make_ok_packet(uint8_t seq, uint16_t status_flags = protocol::SERVER_STATUS_AUTOCOMMIT)
{
    std::string p;
    p.push_back(0x00); // OK header
    p.push_back(0x00); // affected_rows = 0
    p.push_back(0x00); // last_insert_id = 0
    p.push_back(static_cast<char>(status_flags & 0xFF));
    p.push_back(static_cast<char>((status_flags >> 8) & 0xFF));
    p.append("\x00\x00", 2); // warnings = 0
    return wrap_pkt(p, seq);
}

std::string make_err_packet(uint8_t seq, uint16_t code, std::string_view sql_state, std::string_view msg)
{
    std::string p;
    p.push_back(static_cast<char>(0xFF));
    p.push_back(static_cast<char>(code & 0xFF));
    p.push_back(static_cast<char>((code >> 8) & 0xFF));
    p.push_back('#');
    p.append(sql_state.substr(0, 5));
    p.append(msg);
    return wrap_pkt(p, seq);
}

std::string make_col_def_packet(uint8_t seq, std::string_view name)
{
    std::string p;
    append_lenenc_str(p, "def");
    append_lenenc_str(p, "");
    append_lenenc_str(p, "");
    append_lenenc_str(p, "");
    append_lenenc_str(p, name);
    append_lenenc_str(p, name);
    p.push_back(0x0C);
    p.append("\x21\x00", 2);         // charset = 33
    p.append("\xFF\xFF\x00\x00", 4); // col_len
    p.push_back(static_cast<char>(MysqlFieldType::VAR_STRING));
    p.append("\x00\x00", 2); // flags
    p.push_back(0x00);       // decimals
    p.append("\x00\x00", 2); // filler
    return wrap_pkt(p, seq);
}

std::string make_single_text_result(std::string_view col_name,
                                    std::string_view cell_val,
                                    uint8_t start_seq,
                                    uint16_t eof_status_flags,
                                    uint8_t* next_seq_out = nullptr)
{
    uint8_t seq = start_seq;
    std::string out;
    std::string cnt(1, '\x01');
    out += wrap_pkt(cnt, seq++);
    out += make_col_def_packet(seq++, col_name);

    std::string row;
    append_lenenc_str(row, cell_val);
    out += wrap_pkt(row, seq++);

    // Deprecate-EOF resultset terminator (0xFE with payload >= 7 bytes)
    std::string eof;
    eof.push_back(static_cast<char>(0xFE));
    eof.push_back(0x00); // affected_rows
    eof.push_back(0x00); // last_insert_id
    eof.push_back(static_cast<char>(eof_status_flags & 0xFF));
    eof.push_back(static_cast<char>((eof_status_flags >> 8) & 0xFF));
    eof.append("\x00\x00", 2); // warnings
    out += wrap_pkt(eof, seq++);
    if (next_seq_out != nullptr) {
        *next_seq_out = seq;
    }
    return out;
}

bool recv_exact(int fd, char* buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        const ssize_t r = ::recv(fd, buf + got, n - got, 0);
        if (r <= 0) {
            return false;
        }
        got += static_cast<size_t>(r);
    }
    return true;
}

bool recv_mysql_packet(int fd, std::string* payload, uint8_t* seq_out = nullptr)
{
    char hdr[4]{};
    if (!recv_exact(fd, hdr, 4)) {
        return false;
    }
    const uint32_t len = static_cast<uint8_t>(hdr[0]) |
                         (static_cast<uint32_t>(static_cast<uint8_t>(hdr[1])) << 8) |
                         (static_cast<uint32_t>(static_cast<uint8_t>(hdr[2])) << 16);
    if (seq_out != nullptr) {
        *seq_out = static_cast<uint8_t>(hdr[3]);
    }
    payload->resize(len);
    return len == 0 || recv_exact(fd, payload->data(), len);
}

bool send_all_fd(int fd, std::string_view data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

void test_shutdown_during_waiter_publication()
{
    using State = galay::mysql::detail::MysqlPoolSharedState;
    using Waiter = galay::mysql::detail::MysqlPoolWaiter;
    using Phase = galay::utils::detail::PoolWaiterPhase;
    std::shared_ptr<State> state;
    std::atomic<bool> ready{false};
    constexpr size_t rounds = 256;
    std::jthread closer([&] {
        for (size_t round = 0; round < rounds; ++round) {
            ready.wait(false, std::memory_order_acquire);
            state->shutdown();
            ready.store(false, std::memory_order_release);
            ready.notify_one();
        }
    });
    for (size_t round = 0; round < rounds; ++round) {
        state = std::make_shared<State>(nullptr, MysqlConnectionPoolConfig{});
        auto waiter = std::make_shared<Waiter>(state, Waker{});
        ready.store(true, std::memory_order_release);
        ready.notify_one();
        const bool queued = state->enqueue_waiter(waiter);
        ready.wait(true, std::memory_order_acquire);
        require_true(!queued || waiter->phase.load() == Phase::kAssigned,
                     "shutdown missed an accepted waiter");
        require_true(waiter.use_count() == 1, "closed pool retained a waiter");
    }
}

void test_protocol_and_value_regressions()
{
    // DB-B3: multi_statements disabled by default
    const auto def_cfg = MysqlConfig::default_config();
    require_true(!def_cfg.multi_statements, "multi_statements must be false by default");
    require_true(def_cfg.max_packet_size == protocol::MYSQL_DEFAULT_MAX_PACKET_SIZE,
                 "default max_packet_size must be 64 MiB");

    // DB-B9: strict full-string numeric conversions
    std::vector<std::optional<std::string>> vals{
        std::string("123abc"),
        std::string("456xyz"),
        std::string("3.14tail"),
        std::string("-9876543210"),
    };
    MysqlRow row(std::move(vals));
    require_true(row.get_int64(0, -1) == -1, "get_int64 must reject trailing garbage");
    require_true(row.get_uint64(1, 77) == 77, "get_uint64 must reject trailing garbage");
    require_true(row.get_double(2, -2.5) == -2.5, "get_double must reject trailing garbage");
    require_true(row.get_int64(3, -1) == -9876543210LL, "get_int64 must accept valid integer");

    // DB-B9: binary DATETIME with dlen==4 -> "YYYY-MM-DD 00:00:00" + strict length checks
    protocol::MysqlParser parser;
    std::vector<MysqlField> dt_fields;
    dt_fields.emplace_back("ts", MysqlFieldType::DATETIME, 0, 19, 0);

    std::string bin_dt;
    bin_dt.push_back(0x00); // packet header
    bin_dt.push_back(0x00); // null bitmap (1 col, offset 2 -> 1 byte)
    bin_dt.push_back(4);    // dlen = 4
    const uint16_t year = 2026;
    bin_dt.push_back(static_cast<char>(year & 0xFF));
    bin_dt.push_back(static_cast<char>((year >> 8) & 0xFF));
    bin_dt.push_back(8); // month
    bin_dt.push_back(9); // day
    auto parsed_dt = parser.parse_binary_row(bin_dt.data(), bin_dt.size(), dt_fields);
    require_true(parsed_dt.has_value() && parsed_dt->size() == 1 && (*parsed_dt)[0].has_value(),
                 "valid dlen==4 binary DATETIME should parse");
    require_true(*(*parsed_dt)[0] == "2026-08-09 00:00:00",
                 "dlen==4 DATETIME must include 00:00:00 time component");

    // Trailing extra byte must be rejected (pos != len)
    std::string bin_dt_trailing = bin_dt;
    bin_dt_trailing.push_back(0x01);
    require_true(!parser.parse_binary_row(
                     bin_dt_trailing.data(), bin_dt_trailing.size(), dt_fields).has_value(),
                 "binary row with trailing unconsumed bytes must fail");

    // Invalid dlen == 5 must be rejected
    std::string bin_dt_bad = bin_dt;
    bin_dt_bad[2] = 5;
    bin_dt_bad.push_back(0);
    require_true(!parser.parse_binary_row(
                     bin_dt_bad.data(), bin_dt_bad.size(), dt_fields).has_value(),
                 "binary DATETIME with dlen==5 must fail");

    // DB-B8: typed binary parameter encoding in encode_stmt_execute
    protocol::MysqlEncoder encoder;
    std::vector<std::optional<std::string_view>> params{
        std::string_view("42"),
        std::string_view("2026-08-09"),
    };
    std::array<uint8_t, 2> param_types{
        static_cast<uint8_t>(MysqlFieldType::LONGLONG),
        static_cast<uint8_t>(MysqlFieldType::DATE),
    };
    const std::string exec_pkt = encoder.encode_stmt_execute(7, params, param_types, 0);
    // Header(4) + cmd(1) + stmt_id(4) + flags(1) + iter(4) + null_bitmap(1) + bound_flag(1) + types(4) + int64(8) + date(5) = 33 bytes
    require_true(exec_pkt.size() == 33, "typed binary COM_STMT_EXECUTE packet length mismatch");

    // DB-B5: 0xFFFFFF multi-packet splitting & NUL validation
    std::string exact_16mb(protocol::MYSQL_MAX_PACKET_SIZE, 'A');
    const std::string split_wire = protocol::wrap_mysql_payload(exact_16mb, 0);
    require_true(split_wire.size() == 4 + protocol::MYSQL_MAX_PACKET_SIZE + 4,
                 "exact 0xFFFFFF payload must emit trailing 0-length continuation packet");
    require_true(static_cast<uint8_t>(split_wire[split_wire.size() - 1]) == 1,
                 "continuation packet sequence id must increment");

    protocol::HandshakeResponse41 hs_req{};
    hs_req.capability_flags = 0x0008FFFFU;
    hs_req.max_packet_size = 16 * 1024 * 1024;
    hs_req.character_set = 33;
    hs_req.username.assign("bad\0user", 8);
    hs_req.auth_plugin_name = "mysql_native_password";
    const std::string bad_hs = encoder.encode_handshake_response(hs_req, 1);
    require_true(bad_hs.empty(), "handshake response with embedded NUL in username must fail");

    // PERF-HIGH-1: zero-alloc parse_text_row_view_into & arena-backed MysqlResultSet
    std::string text_row;
    append_lenenc_str(text_row, "alpha");
    text_row.push_back(static_cast<char>(0xFB)); // NULL
    append_lenenc_str(text_row, "omega");

    std::vector<std::optional<std::string_view>> view_scratch;
    view_scratch.reserve(8);
    const auto* orig_data = view_scratch.data();
    const auto vr = parser.parse_text_row_view_into(text_row.data(), text_row.size(), 3, view_scratch);
    require_true(vr == protocol::ParseError::kSuccess &&
                     view_scratch.data() == orig_data &&
                     view_scratch.size() == 3,
                 "parse_text_row_view_into must reuse caller buffer without reallocating");
    require_true(view_scratch[0] == "alpha" && !view_scratch[1].has_value() && view_scratch[2] == "omega",
                 "parse_text_row_view_into content mismatch");

    MysqlResultSet arena_rs;
    arena_rs.add_field(MysqlField("c1", MysqlFieldType::VAR_STRING, 0, 64, 0));
    arena_rs.add_field(MysqlField("c2", MysqlFieldType::VAR_STRING, 0, 64, 0));
    arena_rs.add_field(MysqlField("c3", MysqlFieldType::VAR_STRING, 0, 64, 0));
    const auto ar = parser.parse_text_row_into_result(text_row.data(), text_row.size(), 3, arena_rs);
    require_true(ar == protocol::ParseError::kSuccess && arena_rs.row_count() == 1,
                 "arena text row parse failed");
    require_true(arena_rs.row(0).get_string(0) == "alpha" &&
                     arena_rs.row(0).is_null(1) &&
                     arena_rs.row(0).get_string(2) == "omega",
                 "arena text row values mismatch");
}

class MockMysqlRegressionServer
{
public:
    explicit MockMysqlRegressionServer(unsigned switches = 0, unsigned fast_results = 0)
        : m_switches(switches), m_fast_results(fast_results)
    {
        m_listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        require_true(m_listen_fd >= 0, "socket() failed");
        const int one = 1;
        (void)::setsockopt(m_listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        socklen_t len = sizeof(addr);
        require_true(::bind(m_listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                         ::listen(m_listen_fd, 8) == 0 &&
                         ::getsockname(m_listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0,
                     "bind/listen failed");
        m_port = ntohs(addr.sin_port);
#ifdef USE_KQUEUE
        require_true(HandleOption(GHandle{m_listen_fd}).handle_non_block().has_value(),
                     "set nonblocking listener failed");
        require_true(::pipe(m_stop_pipe) == 0, "create listener stop pipe failed");
#endif
        m_thread = std::thread([this]() { serve(); });
    }

    ~MockMysqlRegressionServer()
    {
        m_stop.store(true, std::memory_order_release);
#ifdef USE_KQUEUE
        // 关闭写端让 poll 收到挂断事件，即便停止请求先于 poll 到达也能唤醒。
        require_true(::close(m_stop_pipe[1]) == 0, "close stop pipe writer failed");
#else
        if (m_listen_fd >= 0) {
            (void)::shutdown(m_listen_fd, SHUT_RDWR);
        }
#endif
        if (m_thread.joinable()) {
            m_thread.join();
        }
#ifdef USE_KQUEUE
        require_true(::close(m_stop_pipe[0]) == 0, "close stop pipe reader failed");
#endif
        if (m_listen_fd >= 0) {
            (void)::close(m_listen_fd);
            m_listen_fd = -1;
        }
    }

    [[nodiscard]] uint16_t port() const noexcept { return m_port; }

private:
    void handle_client(int fd)
    {
        timeval tv{.tv_sec = 3, .tv_usec = 0};
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        if (m_hold_greeting.exchange(false, std::memory_order_acq_rel)) {
            char byte;
            require_true(::recv(fd, &byte, 1, 0) == 0, "temporary handshake connection was not closed");
            require_true(::close(fd) == 0, "closing silent handshake peer failed");
            return;
        }
        if (!send_all_fd(fd, make_handshake_packet())) {
            (void)::close(fd);
            return;
        }
        std::string hs_resp;
        if (!recv_mysql_packet(fd, &hs_resp)) {
            (void)::close(fd);
            return;
        }
        if (hs_resp.size() >= 9) {
            m_last_handshake_charset.store(
                static_cast<uint8_t>(hs_resp[8]), std::memory_order_release);
        }
        uint8_t sequence = 2;
        for (unsigned i = 0; i < m_switches; ++i) {
            std::string change(1, static_cast<char>(0xfe));
            change.append(m_fast_results ? "caching_sha2_password" : "mysql_native_password");
            change.push_back('\0');
            change.append("12345678901234567890");
            change.push_back('\0');
            if (!send_all_fd(fd, wrap_pkt(change, sequence++)) ||
                !recv_mysql_packet(fd, &hs_resp)) {
                require_true(::close(fd) == 0, "closing rejected switch");
                return;
            }
            ++sequence;
        }
        std::string result;
        for (unsigned i = 0; i < m_fast_results; ++i) {
            result += wrap_pkt("\x01\x03", sequence++);
        }
        result += make_ok_packet(sequence);
        if (!send_all_fd(fd, result)) {
            (void)::close(fd);
            return;
        }

        std::string cmd;
        while (recv_mysql_packet(fd, &cmd)) {
            if (cmd.empty()) {
                break;
            }
            const auto cmd_type = static_cast<uint8_t>(cmd[0]);
            if (cmd_type == static_cast<uint8_t>(protocol::CommandType::COM_QUIT)) {
                break;
            }
            const std::string_view sql(cmd.data() + 1, cmd.size() - 1);
            if (cmd_type == static_cast<uint8_t>(protocol::CommandType::COM_INIT_DB)) {
                m_init_db_count.fetch_add(1, std::memory_order_acq_rel);
                m_last_init_db_matches_special.store(
                    sql == "db`inject;DROP TABLE t", std::memory_order_release);
                if (!send_all_fd(fd, make_ok_packet(1, protocol::SERVER_STATUS_AUTOCOMMIT))) {
                    break;
                }
                continue;
            }
            if (sql == "CALL proc()") {
                uint8_t next_seq = 1;
                std::string reply = make_single_text_result(
                    "proc_col",
                    "proc_val",
                    1,
                    protocol::SERVER_STATUS_AUTOCOMMIT | protocol::SERVER_MORE_RESULTS_EXISTS,
                    &next_seq);
                reply += make_ok_packet(next_seq, protocol::SERVER_STATUS_AUTOCOMMIT);
                if (!send_all_fd(fd, reply)) {
                    break;
                }
            } else if (sql == "SELECT large") {
                const std::string big_val(32 * 1024, 'L');
                if (!send_all_fd(
                        fd,
                        make_single_text_result(
                            "big", big_val, 1, protocol::SERVER_STATUS_AUTOCOMMIT))) {
                    break;
                }
            } else if (sql == "BEGIN") {
                if (!send_all_fd(
                        fd,
                        make_ok_packet(
                            1, protocol::SERVER_STATUS_AUTOCOMMIT | protocol::SERVER_STATUS_IN_TRANS))) {
                    break;
                }
            } else if (sql == "COMMIT") {
                if (m_fail_next_commit.exchange(false, std::memory_order_acq_rel)) {
                    if (!send_all_fd(fd, make_err_packet(1, 1213, "40001", "mock commit failure"))) {
                        break;
                    }
                } else if (!send_all_fd(fd, make_ok_packet(1, protocol::SERVER_STATUS_AUTOCOMMIT))) {
                    break;
                }
            } else if (sql == "ROLLBACK") {
                if (!send_all_fd(fd, make_ok_packet(1, protocol::SERVER_STATUS_AUTOCOMMIT))) {
                    break;
                }
            } else {
                if (!send_all_fd(
                        fd,
                        make_single_text_result(
                            "v", "42", 1, protocol::SERVER_STATUS_AUTOCOMMIT))) {
                    break;
                }
            }
        }
        (void)::close(fd);
    }

    void serve()
    {
        while (!m_stop.load(std::memory_order_acquire)) {
#ifdef USE_KQUEUE
            pollfd events[]{{m_listen_fd, POLLIN, 0}, {m_stop_pipe[0], POLLIN, 0}};
            const int ready = ::poll(events, 2, -1);
            if (ready < 0 && errno == EINTR) {
                continue;
            }
            require_true(ready > 0, "listener poll failed");
            if (events[1].revents & POLLHUP) {
                break;
            }
            require_true((events[0].revents & POLLIN) != 0, "unexpected listener event");
#endif
            const int client_fd = ::accept(m_listen_fd, nullptr, nullptr);
#ifdef USE_KQUEUE
            if (client_fd < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                continue;
            }
            require_true(client_fd >= 0 && HandleOption(GHandle{client_fd}).handle_block().has_value(),
                         "accept blocking mock connection failed");
#else
            if (client_fd < 0) {
                break;
            }
#endif
            handle_client(client_fd);
        }
    }

public:
    std::atomic<bool> m_hold_greeting{false};
    std::atomic<bool> m_fail_next_commit{false};
    std::atomic<int> m_init_db_count{0};
    std::atomic<bool> m_last_init_db_matches_special{false};
    std::atomic<uint8_t> m_last_handshake_charset{0};

private:
    const unsigned m_switches;
    const unsigned m_fast_results;
    int m_listen_fd = -1;
#ifdef USE_KQUEUE
    int m_stop_pipe[2]{-1, -1};
#endif
    uint16_t m_port = 0;
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
};

Task<bool> check_async_auth_switch(IOScheduler* owner, uint16_t port, bool valid)
{
    AsyncMysqlClient client(owner);
    auto connected = co_await client.connect(
        MysqlConfig::create("127.0.0.1", port, "test", "", "test")).timeout(3s);
    if (!connected) co_return !valid && connected.error().type() == MysqlErrorType::kAuth;
    if (!connected->value_or(false)) co_return false;
    auto closed = co_await client.close();
    co_return valid && closed.has_value();
}

void test_auth_switch_progress()
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    require_true(runtime.start().has_value(), "auth test runtime startup");
    bool sync_ok = true;
    bool async_ok = true;
    struct Case { unsigned switches; unsigned fast_results; bool valid; };
    for (const auto [switches, fast_results, valid] :
         {Case{1, 0, true}, Case{2, 0, false}, Case{1, 1, true}, Case{1, 2, false}}) {
        MockMysqlRegressionServer peer(switches, fast_results);
        MysqlClient client;
        auto connected = client.connect("127.0.0.1", peer.port(), "test", "", "test");
        sync_ok = sync_ok && (connected ? valid : !valid && connected.error().type() == MysqlErrorType::kAuth);
        client.close();
        const auto checked = runtime.block_on_io(
            check_async_auth_switch(runtime.get_io_scheduler(0), peer.port(), valid));
        async_ok = async_ok && checked && *checked;
    }
    runtime.stop();
    require_true(sync_ok && async_ok, "sync and async login must accept valid transitions and reject repeats");
}

void test_sync_client_regressions(uint16_t port)
{
    // DB-B6: sync client must reject ssl_mode != kDisable instead of silently downgrading
    MysqlClient ssl_client;
    MysqlConfig ssl_cfg = MysqlConfig::create("127.0.0.1", port, "root", "", "test");
    ssl_cfg.ssl_mode = MysqlSslMode::kRequire;
    auto ssl_res = ssl_client.connect(ssl_cfg);
    require_true(!ssl_res.has_value() && ssl_res.error().type() == MysqlErrorType::kConnection,
                 "sync MysqlClient must reject ssl_mode != kDisable");

    // localhost DNS + DB-B3 multi-result CALL proc() draining
    MysqlClient client;
    MysqlConfig cfg = MysqlConfig::create("localhost", port, "root", "", "test");
    auto conn = client.connect(cfg);
    require_true(conn.has_value(), "sync MysqlClient connect(localhost) failed");

    auto call_res = client.query("CALL proc()");
    require_true(call_res.has_value() && call_res->row_count() == 1 &&
                     call_res->row(0).get_string(0) == "proc_val",
                 "sync CALL proc() result mismatch");

    auto after_call = client.query("SELECT 42");
    require_true(after_call.has_value() && after_call->row_count() == 1 &&
                     after_call->row(0).get_string(0) == "42",
                 "sync query after CALL proc() failed (trailing OK packet not drained)");
    client.close();
}

Task<int> test_async_and_pool_regressions(IOScheduler* sched0,
                                          IOScheduler* sched1,
                                          MockMysqlRegressionServer* server)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    {
        AsyncMysqlClient tls_client(sched0);
        MysqlConfig tls_cfg = MysqlConfig::create("127.0.0.1", server->port(), "root", "", "test");
        tls_cfg.ssl_mode = MysqlSslMode::kPrefer;
        auto inited = tls_client.init_tls(tls_cfg);
        if (!inited) {
            co_return 10;
        }
        tls_client.set_closed(true);
        if (tls_client.tls_state() == nullptr || !tls_client.is_closed()) {
            co_return 11;
        }
    }
#endif

    // POOL-B1: max_connections == 0 -> kInvalidParam
    {
        MysqlConnectionPoolConfig zero_cfg;
        zero_cfg.max_connections = 0;
        MysqlConnectionPool zero_pool(sched0, zero_cfg);
        auto zero_res = co_await zero_pool.acquire_lease();
        if (zero_res || zero_res.error().type() != MysqlErrorType::kInvalidParam) {
            co_return 12;
        }
    }

    // POOL-B1: MysqlPoolLease outliving ~MysqlConnectionPool() must not UAF
    {
        MysqlPoolLease outliving_lease;
        {
            MysqlConnectionPoolConfig pool_cfg;
            pool_cfg.mysql_config =
                MysqlConfig::create("localhost", server->port(), "root", "", "test");
            pool_cfg.min_connections = 0;
            pool_cfg.max_connections = 1;
            auto pool = std::make_unique<MysqlConnectionPool>(sched0, pool_cfg);
            auto leased = co_await pool->acquire_lease().timeout(3s);
            if (!leased || !leased->has_value()) {
                co_return 13;
            }
            outliving_lease = std::move(**leased);
            pool.reset();
        }
        auto closed = co_await outliving_lease->close();
        if (!closed) {
            co_return 14;
        }
        outliving_lease.release();
    }
    (void)sched1;

    // DB-B3, DB-B4, DB-B5 on 256-byte RingBuffer via "localhost"
    AsyncMysqlConfig async_cfg = AsyncMysqlConfig::no_timeout();
    async_cfg.buffer_size = 256;
    AsyncMysqlClient client(sched0, async_cfg);
    auto connected = co_await client
                         .connect(MysqlConfig::create("localhost", server->port(), "root", "", "test"))
                         .timeout(3s);
    if (!connected || !connected->has_value()) {
        co_return 15;
    }

    // DB-B5: 32 KiB row over 256-byte RingBuffer
    auto large_res = co_await client.query("SELECT large").timeout(3s);
    if (!large_res || !large_res->has_value() || large_res->value().row_count() != 1 ||
        large_res->value().row(0).get_string(0).size() != 32 * 1024) {
        co_return 16;
    }

    // DB-B3: CALL proc() drains trailing OK packet
    auto call_res = co_await client.query("CALL proc()").timeout(3s);
    if (!call_res || !call_res->has_value() || call_res->value().row_count() != 1 ||
        call_res->value().row(0).get_string(0) != "proc_val" || client.has_more_results()) {
        co_return 17;
    }
    auto next_res = co_await client.query("SELECT 42").timeout(3s);
    if (!next_res || !next_res->has_value() || next_res->value().row_count() != 1) {
        co_return 18;
    }

    // DB-B4: MysqlTransactionGuard remains active if COMMIT fails while still in transaction
    {
        MysqlTransactionGuard guard(client);
        auto b = co_await guard.begin();
        if (!b || !b->has_value() || !guard.is_active()) {
            co_return 19;
        }
        server->m_fail_next_commit.store(true, std::memory_order_release);
        auto c = co_await guard.commit();
        if (!c || c->has_value() || !guard.is_active()) {
            co_return 20;
        }
        auto rb = co_await guard.rollback();
        if (!rb || !rb->has_value() || guard.is_active()) {
            co_return 21;
        }
    }

    auto cl = co_await client.close();
    if (!cl) {
        co_return 22;
    }

    // P0-41: Slow-DNS hostname connect with explicit .timeout(10ms) against silent listener
    // followed by immediate AsyncMysqlClient destruction while slow-DNS task unwinds -> no UAF!
    {
        const int silent_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (silent_fd < 0) {
            co_return 23;
        }
        sockaddr_in saddr{};
        saddr.sin_family = AF_INET;
        saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        saddr.sin_port = 0;
        socklen_t slen = sizeof(saddr);
        if (::bind(silent_fd, reinterpret_cast<sockaddr*>(&saddr), sizeof(saddr)) != 0 ||
            ::listen(silent_fd, 4) != 0 ||
            ::getsockname(silent_fd, reinterpret_cast<sockaddr*>(&saddr), &slen) != 0) {
            ::close(silent_fd);
            co_return 24;
        }
        const uint16_t silent_port = ntohs(saddr.sin_port);
        {
            galay::kernel::detail::clear_dns_cache();
            auto ephemeral_client = std::make_unique<AsyncMysqlClient>(sched0, AsyncMysqlConfig::no_timeout());
            auto timed_conn = co_await ephemeral_client
                                  ->connect(MysqlConfig::create("127.1", silent_port, "root", "", "test"))
                                  .timeout(15ms);
            if (timed_conn || timed_conn.error().type() != MysqlErrorType::kTimeout) {
                ::close(silent_fd);
                co_return 25;
            }
        } // ephemeral_client destroyed immediately while detached slow-DNS coroutine cleans up!
        ::close(silent_fd);
    }

    // P0-43: Broken/closed MysqlConnectionPool slot replacement & re-acquire on owner scheduler
    {
        MysqlConnectionPoolConfig pcfg;
        pcfg.mysql_config = MysqlConfig::create("localhost", server->port(), "root", "", "test");
        pcfg.min_connections = 0;
        pcfg.max_connections = 1;
        MysqlConnectionPool mpool(sched0, pcfg);
        auto l1 = co_await mpool.acquire_lease().timeout(2s);
        if (!l1 || !l1->has_value()) {
            co_return 26;
        }
        auto cl1 = co_await (*l1)->get()->close();
        (void)cl1;
        l1->value().release();
        auto l2 = co_await mpool.acquire_lease().timeout(2s);
        if (!l2 || !l2->has_value()) {
            co_return 27;
        }
        auto q2 = co_await (*l2)->get()->query("SELECT 42").timeout(2s);
        if (!q2 || !q2->has_value() || q2->value().row_count() != 1) {
            co_return 28;
        }

        // P1-66: AsyncMysqlClient::use_database sends COM_INIT_DB with raw schema name (no SQL injection)
        auto udb = co_await (*l2)->get()->use_database("db`inject;DROP TABLE t").timeout(2s);
        if (!udb || !udb->has_value() ||
            !server->m_last_init_db_matches_special.load(std::memory_order_acquire)) {
            co_return 29;
        }

        // P1-67: AsyncMysqlClient::batch rejects StmtPrepare and Quit with kInvalidParam without corrupting session
        protocol::MysqlEncoder enc;
        const std::string prep_pkt = enc.encode_stmt_prepare("SELECT ?", 0);
        std::array<protocol::MysqlCommandView, 1> bad_prep{{
            protocol::MysqlCommandView{
                .encoded = prep_pkt,
                .kind = protocol::MysqlCommandKind::StmtPrepare,
            },
        }};
        auto prep_batch = co_await (*l2)->get()->batch(bad_prep).timeout(2s);
        if (prep_batch.has_value() ||
            prep_batch.error().type() != MysqlErrorType::kInvalidParam) {
            co_return 30;
        }

        const std::string quit_pkt = enc.encode_quit(0);
        std::array<protocol::MysqlCommandView, 1> bad_quit{{
            protocol::MysqlCommandView{
                .encoded = quit_pkt,
                .kind = protocol::MysqlCommandKind::Quit,
            },
        }};
        auto quit_batch = co_await (*l2)->get()->batch(bad_quit).timeout(2s);
        if (quit_batch.has_value() ||
            quit_batch.error().type() != MysqlErrorType::kInvalidParam) {
            co_return 31;
        }

        auto q3 = co_await (*l2)->get()->query("SELECT 42").timeout(2s);
        if (!q3 || !q3->has_value() || q3->value().row_count() != 1) {
            co_return 32;
        }
    }

    co_return 0;
}

Task<bool> reuse_close_awaitable(IOScheduler* owner)
{
    AsyncMysqlClient first(owner);
    AsyncMysqlClient second(owner);
    auto closing = first.close();
    const auto first_result = co_await closing;
    if (!first_result || !first.is_closed()) {
        co_return false;
    }
    closing = second.close();
    const auto second_result = co_await closing;
    co_return second_result && second.is_closed();
}

Task<bool> close_while_owner_busy(AsyncMysqlClient* client, std::atomic<bool>* done)
{
    const auto result = co_await client->close().timeout(10ms);
    done->store(true, std::memory_order_release);
    co_return !result && IOError::contains(result.error().code(), kTimeout);
}

Task<bool> connect_via_slow_dns(AsyncMysqlClient& client, uint16_t port)
{
    // getaddrinfo accepts abbreviated loopback, while inet_pton rejects it.
    auto result = co_await client.connect("127.1", port, "root", "", "test").timeout(2s);
    co_return !result && result.error().type() == MysqlErrorType::kConnectionClosed;
}

Task<bool> wait_for_greeting(AsyncMysqlClient& client, uint16_t port)
{
    auto* owner = static_cast<IOScheduler*>(galay::kernel::detail::current_scheduler());
    auto first = galay::kernel::detail::TaskAccess::detach_task(connect_via_slow_dns(client, port));
    require_true(owner->schedule_immediately(first), "could not suspend first DNS connect");
    auto closed = co_await client.close();
    require_true(closed.has_value(), "could not close first DNS connect");

    // Start the retry before the cancelled connect can resume and release its registration.
    auto config = MysqlConfig::create("127.1", port, "root", "", "test");
    config.connect_timeout_ms = 0;
    auto result = co_await client.connect(std::move(config));
    auto cancelled = co_await JoinHandle<bool>(std::move(first));
    co_return cancelled && *cancelled && !result &&
              result.error().type() == MysqlErrorType::kConnectionClosed;
}

Task<bool> close_during_greeting(AsyncMysqlClient& client)
{
    const auto closed = co_await client.close();
    co_return closed && client.is_closed();
}

void test_close_during_greeting(Runtime& runtime, MockMysqlRegressionServer& server)
{
    AsyncMysqlClient client(runtime.get_io_scheduler(0));
    galay::kernel::detail::clear_dns_cache();
    server.m_hold_greeting.store(true, std::memory_order_release);
    auto connecting = runtime.spawn_io(wait_for_greeting(client, server.port()));
    require_true(connecting.has_value(), "could not start cold DNS connect");
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (server.m_hold_greeting.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    require_true(!server.m_hold_greeting.load(), "silent server did not accept cold DNS connection");
    auto closed = runtime.block_on_cpu(close_during_greeting(client));
    require_true(closed && *closed, "off-owner close during handshake failed");
    auto result = connecting->join();
    require_true(result && *result, "close did not interrupt the pending greeting");
}

Task<bool> check_close_during_dns(Runtime& runtime, MockMysqlRegressionServer& server)
{
    const auto port = server.port();
    auto* owner = static_cast<IOScheduler*>(galay::kernel::detail::current_scheduler());
    auto* configured = runtime.get_io_scheduler(0) == owner ? runtime.get_io_scheduler(1)
                                                            : runtime.get_io_scheduler(0);
    AsyncMysqlClient client(configured);
    galay::kernel::detail::clear_dns_cache();
    auto deferred = client.connect("127.1", port, "root", "", "test");
    auto task = galay::kernel::detail::TaskAccess::detach_task(connect_via_slow_dns(client, port));
    // Run to the DNS suspension, then close before the owner processes its result.
    if (!owner->schedule_immediately(task)) {
        co_return false;
    }
    // Only the DNS scheduler is busy. A close routed to the constructor's
    // scheduler would incorrectly complete before the CPU deadline.
    std::atomic<bool> done{false};
    auto closing = runtime.spawn_cpu(close_while_owner_busy(&client, &done));
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (closing && !done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    auto closed = co_await client.close();
    auto cancelled = co_await JoinHandle<bool>(std::move(task));
    if (!closing) {
        co_return false;
    }
    auto timed_out = co_await std::move(*closing);
    require_true(timed_out && *timed_out, "CPU close did not time out on the busy DNS scheduler");
    require_true(closed.has_value(), "owner close during DNS failed");
    require_true(cancelled && *cancelled, "cold DNS connect did not report connection closed");
    require_true(client.is_closed() && client.socket().handle() == GHandle::invalid(),
                 "late DNS connect restored a closed MySQL session");
    server.m_last_handshake_charset.store(0, std::memory_order_release);
    auto stale = co_await std::move(deferred).timeout(2s);
    require_true(!stale && stale.error().type() == MysqlErrorType::kConnectionClosed &&
                     server.m_last_handshake_charset.load(std::memory_order_acquire) == 0,
                 "an unsubmitted DNS connect sent a handshake after close");
    galay::kernel::detail::clear_dns_cache();
    auto retry = co_await client.connect("127.1", port, "root", "", "test").timeout(2s);
    auto cleanup = co_await client.close();
    require_true(retry && retry->has_value(), "cold DNS reconnect after close failed");
    co_return cleanup.has_value();
}

Task<IOErrorCode> close_busy_client(AsyncMysqlClient& client)
{
    const auto result = co_await client.close().timeout(50ms);
    require_true(!result, "close completed while owner was busy");
    co_return static_cast<IOErrorCode>(static_cast<uint32_t>(result.error().code()));
}

Task<bool> overlapping_closes(AsyncMysqlClient& client, std::atomic<bool>& done)
{
    auto [first, second] = co_await when_all(close_busy_client(client), close_busy_client(client));
    done.store(true, std::memory_order_release);
    co_return first && second && ((*first == kTimeout && *second == kNotReady) ||
                                  (*second == kTimeout && *first == kNotReady));
}

Task<bool> check_close_handoff(Runtime* runtime)
{
    auto* owner = static_cast<IOScheduler*>(galay::kernel::detail::current_scheduler());
    AsyncMysqlClient client(owner);
    client.set_in_transaction(true);
    if (client.ring_buffer().try_write_batch("x") != 1) {
        co_return false;
    }
    std::atomic<bool> done{false};
    auto closing = runtime->spawn_cpu(overlapping_closes(client, done));
    if (!closing) {
        co_return false;
    }
    // Model an owner callback still borrowing data while the caller times out.
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    auto timed_out = co_await std::move(*closing);
    co_await galay::kernel::sleep(5ms);
    const bool intact = timed_out && *timed_out && client.in_transaction() &&
                        client.ring_buffer().readable() == 1 && !client.is_closed();
    const auto closed = co_await client.close();
    co_return intact && closed && client.is_closed();
}

Task<int> test_r1_batch8_mysql_pool_timeout_and_close(
    Runtime* runtime,
    IOScheduler* sched0,
    IOScheduler* sched1,
    MockMysqlRegressionServer* server)
{
    // 1) R1-01: MysqlConnectionPool State::kCreating timeout against silent listener
    {
        const int silent_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (silent_fd < 0) {
            co_return 101;
        }
        const int one = 1;
        (void)::setsockopt(silent_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in saddr{};
        saddr.sin_family = AF_INET;
        saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        saddr.sin_port = 0;
        socklen_t slen = sizeof(saddr);
        if (::bind(silent_fd, reinterpret_cast<sockaddr*>(&saddr), sizeof(saddr)) != 0 ||
            ::listen(silent_fd, 4) != 0 ||
            ::getsockname(silent_fd, reinterpret_cast<sockaddr*>(&saddr), &slen) != 0) {
            ::close(silent_fd);
            co_return 102;
        }
        const uint16_t silent_port = ntohs(saddr.sin_port);

        MysqlConnectionPoolConfig pcfg;
        pcfg.mysql_config = MysqlConfig::create("127.0.0.1", silent_port, "root", "", "test");
        pcfg.min_connections = 0;
        pcfg.max_connections = 1;
        {
            MysqlConnectionPool pool(sched0, pcfg);
            auto t1 = co_await pool.acquire_lease().timeout(25ms);
            if (t1.has_value() || t1.error().type() != MysqlErrorType::kTimeout) {
                ::close(silent_fd);
                co_return 103;
            }
            auto t2 = co_await pool.acquire().timeout(25ms);
            if (t2.has_value() || t2.error().type() != MysqlErrorType::kTimeout) {
                ::close(silent_fd);
                co_return 104;
            }
        }
        ::close(silent_fd);
    }

    // 2) R1-01: MysqlConnectionPool State::kWaiting timeout skips expired waiter and hands slot to live waiter
    {
        MysqlConnectionPoolConfig pcfg;
        pcfg.mysql_config = MysqlConfig::create("127.0.0.1", server->port(), "root", "", "test");
        pcfg.min_connections = 0;
        pcfg.max_connections = 1;
        MysqlConnectionPool pool(sched0, pcfg);

        auto first = co_await pool.acquire_lease().timeout(2s);
        if (!first || !first->has_value()) {
            co_return 105;
        }

        auto expired_cpu = runtime->spawn_cpu([](MysqlConnectionPool* p) -> Task<int> {
            auto r = co_await p->acquire_lease().timeout(20ms);
            co_return (!r.has_value() && r.error().type() == MysqlErrorType::kTimeout) ? 0 : 1;
        }(&pool));
        if (!expired_cpu) {
            co_return 106;
        }
        auto exp_cpu_rc = co_await std::move(*expired_cpu);
        if (!exp_cpu_rc || *exp_cpu_rc != 0) {
            co_return 107;
        }

        auto expired_io = runtime->spawn_io([](MysqlConnectionPool* p) -> Task<int> {
            auto r = co_await p->acquire_lease().timeout(20ms);
            co_return (!r.has_value() && r.error().type() == MysqlErrorType::kTimeout) ? 0 : 1;
        }(&pool));
        auto live_io = runtime->spawn_io([](MysqlConnectionPool* p) -> Task<int> {
            auto r = co_await p->acquire_lease().timeout(2s);
            if (!r || !r->has_value()) {
                co_return 1;
            }
            auto q = co_await (*r)->get()->query("SELECT 42").timeout(2s);
            co_return (q && q->has_value() && q->value().row_count() == 1) ? 0 : 2;
        }(&pool));
        if (!expired_io || !live_io) {
            co_return 108;
        }
        auto exp_io_rc = co_await std::move(*expired_io);
        if (!exp_io_rc || *exp_io_rc != 0) {
            co_return 109;
        }
        first->value().release();
        auto live_io_rc = co_await std::move(*live_io);
        if (!live_io_rc || *live_io_rc != 0) {
            co_return 110;
        }
    }

    // 3) R1-07: Zero mutation before co_await + off-owner close from CPU scheduler & second IOScheduler
    {
        AsyncMysqlClient cli1(sched0);
        auto conn1 = co_await cli1
                         .connect(MysqlConfig::create("127.0.0.1", server->port(), "root", "", "test"))
                         .timeout(2s);
        if (!conn1 || !conn1->has_value()) {
            co_return 111;
        }
        // Calling close() without co_await must NOT mutate closed state or invalidate handle prematurely
        auto pending_close = cli1.close();
        if (cli1.is_closed() || cli1.socket().handle() == GHandle::invalid()) {
            co_return 112;
        }
        // Await pending_close off-owner on CPU scheduler!
        auto cpu_close = runtime->spawn_cpu(
            [](AsyncMysqlClient* c, AsyncMysqlClient::CloseAwaitable aw) -> Task<int> {
                auto r = co_await std::move(aw);
                if (!r.has_value()) {
                    co_return 1;
                }
                co_return (c->is_closed() && c->socket().handle() == GHandle::invalid()) ? 0 : 2;
            }(&cli1, std::move(pending_close)));
        if (!cpu_close) {
            co_return 113;
        }
        auto cpu_close_rc = co_await std::move(*cpu_close);
        if (!cpu_close_rc || *cpu_close_rc != 0) {
            co_return 114;
        }

        // Off-owner close from second IOScheduler (sched1)
        AsyncMysqlClient cli2(sched0);
        auto conn2 = co_await cli2
                         .connect(MysqlConfig::create("127.0.0.1", server->port(), "root", "", "test"))
                         .timeout(2s);
        if (!conn2 || !conn2->has_value()) {
            co_return 115;
        }
        std::atomic<int> sched1_rc{-1};
        std::atomic<bool> sched1_done{false};
        if (!schedule_task(
                sched1,
                [](AsyncMysqlClient* c,
                   std::atomic<int>* rc_out,
                   std::atomic<bool>* done_out) -> Task<void> {
                    auto r = co_await c->close();
                    rc_out->store(
                        (r.has_value() && c->is_closed() &&
                         c->socket().handle() == GHandle::invalid())
                            ? 0
                            : 1,
                        std::memory_order_release);
                    done_out->store(true, std::memory_order_release);
                    co_return;
                }(&cli2, &sched1_rc, &sched1_done))) {
            co_return 116;
        }
        while (!sched1_done.load(std::memory_order_acquire)) {
            co_await galay::kernel::sleep(5ms);
        }
        if (sched1_rc.load(std::memory_order_acquire) != 0) {
            co_return 117;
        }

        // R2-03: Stopped-owner off-owner close must NOT close socket inline on wrong thread;
        // keep ephemeral_rt alive across close() and expect kClosed / ESHUTDOWN with socket restored.
        {
            Runtime ephemeral_rt =
                RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
            if (!ephemeral_rt.start()) {
                co_return 118;
            }
            AsyncMysqlClient stopped_owner_cli(ephemeral_rt.get_io_scheduler(0));
            stopped_owner_cli.set_in_transaction(true);
            const auto flags = stopped_owner_cli.status_flags();
            if (stopped_owner_cli.ring_buffer().try_write_batch("x") != 1) {
                co_return 119;
            }
            ephemeral_rt.stop();
            auto stopped_res = co_await stopped_owner_cli.close();
            if (stopped_res.has_value() ||
                !galay::kernel::IOError::contains(stopped_res.error().code(), galay::kernel::kClosed) ||
                static_cast<uint32_t>(stopped_res.error().code() >> 32) !=
                    static_cast<uint32_t>(ESHUTDOWN) ||
                stopped_owner_cli.is_closed() ||
                !stopped_owner_cli.in_transaction() ||
                stopped_owner_cli.status_flags() != flags ||
                stopped_owner_cli.ring_buffer().readable() != 1 ||
                stopped_owner_cli.socket().handle() == GHandle::invalid()) {
                co_return 119;
            }
        }

        // R2-03: Off-owner close().timeout(0ms) followed by immediate destruction / move-assignment
        // must not UAF the detached owner close task.
        {
            auto cli_destroy = std::make_unique<AsyncMysqlClient>(sched0);
            auto cd = co_await cli_destroy->connect(
                MysqlConfig::create("127.0.0.1", server->port(), "root", "", "test")).timeout(2s);
            if (!cd || !cd->has_value()) {
                co_return 120;
            }
            auto close_destroy = runtime->spawn_cpu(
                [](std::unique_ptr<AsyncMysqlClient> c) -> Task<int> {
                    auto r = co_await c->close().timeout(0ms);
                    // Whether timeout or close won the race, client is detached and safe to destroy immediately
                    const bool ok = r.has_value() ||
                        galay::kernel::IOError::contains(r.error().code(), galay::kernel::kTimeout);
                    c.reset();
                    co_return ok ? 0 : 1;
                }(std::move(cli_destroy)));
            if (!close_destroy) {
                co_return 121;
            }
            auto destroy_rc = co_await std::move(*close_destroy);
            if (!destroy_rc || *destroy_rc != 0) {
                co_return 122;
            }

            AsyncMysqlClient cli_move(sched0);
            auto cm = co_await cli_move.connect(
                MysqlConfig::create("127.0.0.1", server->port(), "root", "", "test")).timeout(2s);
            if (!cm || !cm->has_value()) {
                co_return 123;
            }
            auto close_move = runtime->spawn_cpu(
                [](AsyncMysqlClient* c, IOScheduler* s) -> Task<int> {
                    auto r = co_await c->close().timeout(0ms);
                    const bool ok = r.has_value() ||
                        galay::kernel::IOError::contains(r.error().code(), galay::kernel::kTimeout);
                    *c = AsyncMysqlClient(s);
                    co_return ok ? 0 : 1;
                }(&cli_move, sched0));
            if (!close_move) {
                co_return 124;
            }
            auto move_rc = co_await std::move(*close_move);
            if (!move_rc || *move_rc != 0) {
                co_return 125;
            }
            co_await galay::kernel::sleep(20ms);
            (void)co_await cli_move.close();
        }
    }

    co_return 0;
}

void test_p1_sync_init_db_and_batch_rejections(MockMysqlRegressionServer& server)
{
    MysqlClient client;
    auto connected = client.connect("127.0.0.1", server.port(), "root", "", "test");
    require_true(connected.has_value(), "sync connect failed in P1 test");

    server.m_last_init_db_matches_special.store(false, std::memory_order_release);
    const int before = server.m_init_db_count.load(std::memory_order_acquire);
    auto init_res = client.use_database("db`inject;DROP TABLE t");
    require_true(init_res.has_value() &&
                     server.m_init_db_count.load(std::memory_order_acquire) == before + 1 &&
                     server.m_last_init_db_matches_special.load(std::memory_order_acquire),
                 "P1-66 sync use_database must send COM_INIT_DB directly");

    protocol::MysqlEncoder enc;
    const std::string prep_pkt = enc.encode_stmt_prepare("SELECT ?", 0);
    std::array<protocol::MysqlCommandView, 1> bad_prep{{
        protocol::MysqlCommandView{
            .encoded = prep_pkt,
            .kind = protocol::MysqlCommandKind::StmtPrepare,
        },
    }};
    auto bad_res = client.batch(bad_prep);
    require_true(!bad_res.has_value() && bad_res.error().type() == MysqlErrorType::kInvalidParam,
                 "P1-67 sync batch must reject StmtPrepare with kInvalidParam");

    auto after_q = client.query("SELECT 42");
    require_true(after_q.has_value() && after_q->row_count() == 1,
                 "P1-67 sync session must remain usable after rejected batch");
    client.close();
}

void test_p2_prehandshake_err_and_lenenc_null_sentinel()
{
    // P2-42: Pre-handshake ERR_Packet without '#' sql_state marker must preserve full error_message
    const std::string pre_hs_err = std::string("\xFF\x10\x04", 3) + "Too many connections";
    protocol::MysqlParser parser;
    auto err_pkt = parser.parse_err(pre_hs_err.data(), pre_hs_err.size(), protocol::CLIENT_PROTOCOL_41);
    require_true(err_pkt.has_value() &&
                     err_pkt->error_code == 1040 &&
                     err_pkt->sql_state.empty() &&
                     err_pkt->error_message == "Too many connections",
                 "P2-42: pre-handshake ERR packet without '#' truncated error_message");

    // Post-handshake 4.1 ERR_Packet WITH '#' still extracts 5-char sql_state
    const std::string post_hs_err = std::string("\xFF\x15\x04#28000Access denied", 22);
    auto err_41 = parser.parse_err(post_hs_err.data(), post_hs_err.size(), protocol::CLIENT_PROTOCOL_41);
    require_true(err_41.has_value() &&
                     err_41->error_code == 1045 &&
                     err_41->sql_state == "28000" &&
                     err_41->error_message == "Access denied",
                 "P2-42: protocol 4.1 ERR packet with '#' failed to parse sql_state");

    // P2-43: read_len_enc_int must reject 0xFB (NULL sentinel) as kInvalidFormat, while 251 (0xFC 0xFB 0x00) succeeds
    size_t consumed = 0;
    const char null_byte = '\xFB';
    auto bad_null = protocol::read_len_enc_int(&null_byte, 1, consumed);
    require_true(!bad_null.has_value() && bad_null.error() == protocol::ParseError::kInvalidFormat,
                 "P2-43: read_len_enc_int accepted 0xFB NULL sentinel as integer 251");

    const char enc_251[3] = {'\xFC', '\xFB', '\x00'};
    auto good_251 = protocol::read_len_enc_int(enc_251, sizeof(enc_251), consumed);
    require_true(good_251.has_value() && *good_251 == 251 && consumed == 3,
                 "P2-43: 3-byte lenenc integer 251 failed to decode");
}

void test_r1_49_mysql_charset_resolution_and_sync_handshake(MockMysqlRegressionServer& server)
{
    auto check_id = [](std::string_view name, uint8_t expected) {
        auto id = protocol::resolve_charset_id(name);
        require_true(id.has_value() && *id == expected,
                     "R1-49: resolve_charset_id mismatch for " + std::string(name));
    };
    check_id("utf8mb4", 45);
    check_id("UTF8MB4", 45);
    check_id("utf8mb4_0900_ai_ci", 255);
    check_id("utf8mb4_unicode_ci", 224);
    check_id("utf8mb4_bin", 46);
    check_id("utf8", 33);
    check_id("utf8mb3", 33);
    check_id("binary", 63);
    check_id("latin1", 8);
    check_id("ascii", 11);
    check_id("gbk", 28);

    auto bad_empty = protocol::resolve_charset_id("");
    require_true(!bad_empty.has_value() && bad_empty.error().type() == MysqlErrorType::kInvalidParam,
                 "R1-49: empty charset must fail with kInvalidParam");
    auto bad_unknown = protocol::resolve_charset_id("utf16_invalid");
    require_true(!bad_unknown.has_value() && bad_unknown.error().type() == MysqlErrorType::kInvalidParam,
                 "R1-49: unknown charset must fail with kInvalidParam");

    // Sync MysqlClient must reject unknown charset upfront and wire configured charset ID
    {
        auto bad_cfg = MysqlConfig::create("127.0.0.1", server.port(), "root", "", "test");
        bad_cfg.charset = "unknown_charset";
        MysqlClient bad_cli;
        auto bad_conn = bad_cli.connect(bad_cfg);
        require_true(!bad_conn.has_value() && bad_conn.error().type() == MysqlErrorType::kInvalidParam,
                     "R1-49: sync MysqlClient::connect must reject unknown charset with kInvalidParam");

        auto cfg_255 = MysqlConfig::create("127.0.0.1", server.port(), "root", "", "test");
        cfg_255.charset = "utf8mb4_0900_ai_ci";
        server.m_last_handshake_charset.store(0, std::memory_order_release);
        MysqlClient cli_255;
        require_true(cli_255.connect(cfg_255).has_value(), "R1-49: sync utf8mb4_0900_ai_ci connect failed");
        require_true(server.m_last_handshake_charset.load(std::memory_order_acquire) == 255,
                     "R1-49: sync handshake did not wire utf8mb4_0900_ai_ci (255)");
        cli_255.close();

        auto cfg_latin1 = MysqlConfig::create("127.0.0.1", server.port(), "root", "", "test");
        cfg_latin1.charset = "latin1";
        server.m_last_handshake_charset.store(0, std::memory_order_release);
        MysqlClient cli_latin1;
        require_true(cli_latin1.connect(cfg_latin1).has_value(), "R1-49: sync latin1 connect failed");
        require_true(server.m_last_handshake_charset.load(std::memory_order_acquire) == 8,
                     "R1-49: sync handshake did not wire latin1 (8)");
        cli_latin1.close();
    }
}

Task<int> test_r1_49_async_mysql_charset_handshake(IOScheduler* sched, MockMysqlRegressionServer* server)
{
    {
        auto bad_cfg = MysqlConfig::create("127.0.0.1", server->port(), "root", "", "test");
        bad_cfg.charset = "bogus_charset";
        AsyncMysqlClient bad_cli(sched);
        auto bad_conn = co_await bad_cli.connect(bad_cfg);
        if (bad_conn.has_value() || bad_conn.error().type() != MysqlErrorType::kInvalidParam) {
            co_return 1;
        }
    }
    {
        auto cfg_224 = MysqlConfig::create("127.0.0.1", server->port(), "root", "", "test");
        cfg_224.charset = "utf8mb4_unicode_ci";
        server->m_last_handshake_charset.store(0, std::memory_order_release);
        AsyncMysqlClient cli(sched);
        auto conn = co_await cli.connect(cfg_224);
        if (!conn.has_value() || server->m_last_handshake_charset.load(std::memory_order_acquire) != 224) {
            co_return 2;
        }
        auto cl = co_await cli.close();
        if (!cl.has_value()) {
            co_return 3;
        }
    }
    {
        auto cfg_28 = MysqlConfig::create("127.0.0.1", server->port(), "root", "", "test");
        cfg_28.charset = "gbk";
        server->m_last_handshake_charset.store(0, std::memory_order_release);
        AsyncMysqlClient cli(sched);
        auto conn = co_await cli.connect(cfg_28);
        if (!conn.has_value() || server->m_last_handshake_charset.load(std::memory_order_acquire) != 28) {
            co_return 4;
        }
        auto cl = co_await cli.close();
        if (!cl.has_value()) {
            co_return 5;
        }
    }
    co_return 0;
}

static_assert(std::is_const_v<decltype(galay::mysql::detail::MysqlPoolWaiter::timeout_timer)>);

Task<int> test_r2_02_mysql_pool_waiter_timeout_vs_release_race(
    IOScheduler* sched0, IOScheduler* sched1, MockMysqlRegressionServer* server)
{
    MysqlConnectionPoolConfig pcfg;
    pcfg.mysql_config = MysqlConfig::create("127.0.0.1", server->port(), "root", "", "test");
    pcfg.async_config = AsyncMysqlConfig::with_timeout(2s, 2s);
    pcfg.min_connections = 0;
    pcfg.max_connections = 1;

    MysqlConnectionPool pool(sched0, pcfg);
    auto first = co_await pool.acquire().timeout(2s);
    if (!first || !first->has_value() || first->value() == nullptr) {
        co_return 1;
    }
    auto* held = first->value();

    for (int round = 0; round < 30; ++round) {
        auto done = std::make_shared<AsyncWaiter<void>>();
        std::atomic<AsyncMysqlClient*> acquired_client{nullptr};
        auto waiter_task = [&pool, done, &acquired_client]() -> Task<void> {
            auto r = co_await pool.acquire().timeout(1ms);
            if (r && r->has_value() && r->value() != nullptr) {
                acquired_client.store(r->value(), std::memory_order_release);
            }
            done->notify();
        };
        if (!schedule_task(sched1, waiter_task())) {
            pool.release(held);
            co_return 2;
        }
        if ((round & 1) == 0) {
            co_await sleep(1ms);
        }
        pool.release(held);
        auto w = co_await done->wait().timeout(3s);
        if (!w) {
            co_return 3;
        }
        if (auto* got = acquired_client.exchange(nullptr, std::memory_order_acq_rel);
            got != nullptr) {
            held = got;
        } else {
            auto re = co_await pool.acquire().timeout(2s);
            if (!re || !re->has_value() || re->value() == nullptr) {
                co_return 4;
            }
            held = re->value();
        }
    }

    pool.release(held);
    co_return 0;
}

} // namespace

int main()
{
    test_auth_switch_progress();
    test_shutdown_during_waiter_publication();
    test_protocol_and_value_regressions();
    test_p2_prehandshake_err_and_lenenc_null_sentinel();

    MockMysqlRegressionServer server;
    test_sync_client_regressions(server.port());
    test_p1_sync_init_db_and_batch_rejections(server);
    test_r1_49_mysql_charset_resolution_and_sync_handshake(server);

    Runtime runtime = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(1).build();
    require_true(static_cast<bool>(runtime.start()), "runtime.start() failed");
    auto* sched0 = runtime.get_io_scheduler(0);
    auto* sched1 = runtime.get_io_scheduler(1);
    auto handoff = runtime.block_on_io(check_close_handoff(&runtime));
    require_true(handoff && *handoff, "off-owner close changed the session before owner acceptance");
    auto reuse = runtime.spawn_cpu(reuse_close_awaitable(sched0));
    require_true(reuse.has_value(), "could not start close reuse test");
    const auto reused = reuse->join();
    require_true(reused && *reused, "reassigned close completed before the second owner operation");
    auto dns_close = runtime.block_on_io(check_close_during_dns(runtime, server));
    require_true(dns_close && *dns_close, "cold DNS close test scheduling or cleanup failed");
    test_close_during_greeting(runtime, server);
    auto rc = runtime.block_on_io(test_async_and_pool_regressions(sched0, sched1, &server));
    require_true(rc.has_value() && *rc == 0,
                 "async/pool regressions failed with code " + std::to_string(rc ? *rc : -1));
    auto r1_rc = runtime.block_on_io(
        test_r1_batch8_mysql_pool_timeout_and_close(&runtime, sched0, sched1, &server));
    auto r1_49_rc = runtime.block_on_io(
        test_r1_49_async_mysql_charset_handshake(sched0, &server));
    auto r2_02_rc = runtime.block_on_io(
        test_r2_02_mysql_pool_waiter_timeout_vs_release_race(sched0, sched1, &server));
    runtime.stop();
    require_true(r1_rc.has_value() && *r1_rc == 0,
                 "R1 batch8 mysql regressions failed with code " +
                     std::to_string(r1_rc ? *r1_rc : -1));
    require_true(r1_49_rc.has_value() && *r1_49_rc == 0,
                 "R1-49 async mysql charset regression failed with code " +
                     std::to_string(r1_49_rc ? *r1_49_rc : -1));
    require_true(r2_02_rc.has_value() && *r2_02_rc == 0,
                 "R2-02 mysql pool waiter timeout vs release race failed with code " +
                     std::to_string(r2_02_rc ? *r2_02_rc : -1));
    return EXIT_SUCCESS;
}
