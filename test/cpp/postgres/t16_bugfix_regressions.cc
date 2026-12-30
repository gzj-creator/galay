#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-postgres/async/client.h>
#include <galay/cpp/galay-postgres/async/conn_pool.h>
#include <galay/cpp/galay-postgres/protoc/builder.h>
#include <galay/cpp/galay-postgres/protoc/postgres_auth.h>
#include <galay/cpp/galay-postgres/protoc/postgres_protocol.h>
#include <galay/cpp/galay-postgres/sync/postgres_client.h>
#include <galay/cpp/galay-utils/encoding/base64.hpp>

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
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
using namespace galay::postgres;
using namespace std::chrono_literals;

namespace
{

void require_true(bool cond, std::string_view msg)
{
    if (!cond) {
        std::cerr << "[postgres_t16] FAIL: " << msg << '\n';
        std::exit(EXIT_FAILURE);
    }
}

std::string pg_backend_msg(char type, std::string_view payload)
{
    std::string m;
    m.reserve(5 + payload.size());
    m.push_back(type);
    protocol::write_int32(m, static_cast<uint32_t>(4 + payload.size()));
    m.append(payload);
    return m;
}

std::string make_row_desc(std::span<const std::string_view> col_names)
{
    std::string p;
    protocol::write_int16(p, static_cast<uint16_t>(col_names.size()));
    for (size_t i = 0; i < col_names.size(); ++i) {
        protocol::write_c_string(p, col_names[i]);
        protocol::write_int32(p, 0);
        protocol::write_int16(p, static_cast<uint16_t>(i + 1));
        protocol::write_int32(p, static_cast<uint32_t>(PostgresOid::TEXT));
        protocol::write_int16(p, 0xFFFFU);
        protocol::write_int32(p, UINT32_MAX);
        protocol::write_int16(p, 0);
    }
    return pg_backend_msg(protocol::kMsgRowDescription, p);
}

std::string make_data_row(std::span<const std::string_view> vals)
{
    std::string p;
    protocol::write_int16(p, static_cast<uint16_t>(vals.size()));
    for (std::string_view v : vals) {
        protocol::write_int32(p, static_cast<uint32_t>(v.size()));
        p.append(v);
    }
    return pg_backend_msg(protocol::kMsgDataRow, p);
}

std::string make_cmd_complete(std::string_view tag)
{
    std::string p;
    protocol::write_c_string(p, tag);
    return pg_backend_msg(protocol::kMsgCommandComplete, p);
}

std::string make_notification_msg(uint32_t pid, std::string_view channel, std::string_view payload)
{
    std::string p;
    protocol::write_int32(p, pid);
    protocol::write_c_string(p, channel);
    protocol::write_c_string(p, payload);
    return pg_backend_msg(protocol::kMsgNotificationResponse, p);
}

std::string make_param_status_msg(std::string_view name, std::string_view val)
{
    std::string p;
    protocol::write_c_string(p, name);
    protocol::write_c_string(p, val);
    return pg_backend_msg(protocol::kMsgParameterStatus, p);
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

bool recv_startup(int fd)
{
    char hdr[4]{};
    if (!recv_exact(fd, hdr, 4)) {
        return false;
    }
    const uint32_t len = protocol::read_int32(hdr);
    if (len < 8 || len > protocol::kMaxStartupPacketLength) {
        return false;
    }
    std::string body(len - 4, '\0');
    return recv_exact(fd, body.data(), body.size());
}

bool recv_frontend_msg(int fd, char* type_out, std::string* payload_out)
{
    char hdr[5]{};
    if (!recv_exact(fd, hdr, 5)) {
        return false;
    }
    *type_out = hdr[0];
    const uint32_t len = protocol::read_int32(hdr + 1);
    if (len < 4 || len > 16 * 1024 * 1024) {
        return false;
    }
    payload_out->resize(len - 4);
    return payload_out->empty() || recv_exact(fd, payload_out->data(), payload_out->size());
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

void test_auth_protocol_and_value_regressions()
{
    // DB-B11: SCRAM iteration & salt length caps
    {
        protocol::ScramSha256 scram;
        require_true(scram.client_first_message("", "rOprNGfwEbeRWgbNEkqO").has_value(),
                     "scram client_first failed");
        auto too_many_iters = scram.parse_server_first(
            "r=rOprNGfwEbeRWgbNEkqOserver,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=1000001");
        require_true(!too_many_iters.has_value(),
                     "SCRAM iterations > 1,000,000 must be rejected");
    }
    {
        protocol::ScramSha256 scram;
        require_true(scram.client_first_message("", "rOprNGfwEbeRWgbNEkqO").has_value(),
                     "scram client_first failed");
        std::vector<uint8_t> big_salt(129, 0x42);
        const std::string b64_salt =
            galay::utils::Base64Util::base64_encode(big_salt.data(), big_salt.size());
        auto oversized_salt = scram.parse_server_first(
            "r=rOprNGfwEbeRWgbNEkqOserver,s=" + b64_salt + ",i=4096");
        require_true(!oversized_salt.has_value(), "SCRAM salt > 128 bytes must be rejected");
    }

    // PERF-HIGH-3: SCRAM hashed key cache hit produces identical RFC 7677 proof
    for (int i = 0; i < 2; ++i) {
        protocol::ScramSha256 scram;
        require_true(scram.client_first_message("user", "rOprNGfwEbeRWgbNEkqO").has_value(),
                     "RFC client_first failed");
        require_true(scram
                         .parse_server_first(
                             "r=rOprNGfwEbeRWgbNEkqO%hvYDpWUa2RaTCAfuxFIlj)hNlF$k0,"
                             "s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096")
                         .has_value(),
                     "RFC server_first failed");
        auto proof = scram.client_final_message("pencil");
        require_true(proof.has_value() &&
                         *proof ==
                             "c=biws,r=rOprNGfwEbeRWgbNEkqO%hvYDpWUa2RaTCAfuxFIlj)hNlF$k0,"
                             "p=dHzbZapWIk4jUhN+Ute9ytag9zjfMHgsqmmiz7AndVQ=",
                     "SCRAM cached proof mismatch");
    }

    // DB-B12: NotificationResponse parser
    protocol::PostgresParser parser;
    std::string notif_payload;
    protocol::write_int32(notif_payload, 4321);
    protocol::write_c_string(notif_payload, "events");
    protocol::write_c_string(notif_payload, "{\"ok\":true}");
    auto notif = parser.parse_notification_response(notif_payload.data(), notif_payload.size());
    require_true(notif.has_value() && notif->process_id == 4321 &&
                     notif->channel == "events" && notif->payload == "{\"ok\":true}",
                 "NotificationResponse parse mismatch");

    // PERF-HIGH-2 & DB-B10: single-buffer encode_*_into + builder invalidation flag
    protocol::PostgresEncoder encoder;
    std::string buf;
    require_true(encoder.encode_query_into(buf, "SELECT 1") &&
                     buf == encoder.encode_query("SELECT 1"),
                 "encode_query_into mismatch");

    protocol::PostgresCommandBuilder builder;
    builder.append_query("DEALLOCATE ALL");
    auto batch = builder.release();
    require_true(batch.invalidates_prepared_cache && batch.expected_ready == 1,
                 "DEALLOCATE ALL must mark invalidates_prepared_cache");

    // PERF-HIGH-1: shared fields + arena-backed PostgresResultSet
    auto shared_fields = std::make_shared<std::vector<PostgresField>>();
    shared_fields->emplace_back("col_a", 0, 1, static_cast<uint32_t>(PostgresOid::TEXT), -1, -1, 0);
    shared_fields->emplace_back("col_b", 0, 2, static_cast<uint32_t>(PostgresOid::INT4), 4, -1, 0);

    PostgresResultSet rs;
    rs.set_shared_fields(shared_fields);
    require_true(rs.field_count() == 2 && rs.fields()[0].name() == "col_a",
                 "shared_fields binding failed");

    std::string dr;
    protocol::write_int16(dr, 2);
    protocol::write_int32(dr, 5);
    dr.append("hello");
    protocol::write_int32(dr, UINT32_MAX); // NULL
    require_true(parser.parse_data_row_into_result(dr.data(), dr.size(), rs).has_value(),
                 "parse_data_row_into_result failed");
    require_true(rs.row_count() == 1 &&
                     rs.row(0).get_string(0) == "hello" &&
                     rs.row(0).is_null(1),
                 "arena-backed PostgresResultSet values mismatch");
}

class MockPgRegressionServer
{
public:
    MockPgRegressionServer()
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
        m_thread = std::thread([this]() { serve(); });
    }

    ~MockPgRegressionServer()
    {
        m_stop.store(true, std::memory_order_release);
        if (m_listen_fd >= 0) {
            (void)::shutdown(m_listen_fd, SHUT_RDWR);
            require_true(::close(m_listen_fd) == 0, "closing mock listener failed");
        }
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }

    [[nodiscard]] uint16_t port() const noexcept { return m_port; }

    std::atomic<bool> scram_downgrade_next{false};
    std::atomic<bool> implicit_rollback_next_commit{false};

private:
    void handle_client(int fd)
    {
        timeval tv{.tv_sec = 3, .tv_usec = 0};
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        if (!recv_startup(fd)) {
            (void)::close(fd);
            return;
        }

        if (scram_downgrade_next.exchange(false, std::memory_order_acq_rel)) {
            // Send AuthSASL("SCRAM-SHA-256"), receive SASLInitialResponse, then send CleartextPassword!
            std::string sasl_req;
            protocol::write_int32(sasl_req, 10);
            protocol::write_c_string(sasl_req, "SCRAM-SHA-256");
            sasl_req.push_back('\0');
            if (!send_all_fd(fd, pg_backend_msg(protocol::kMsgAuthentication, sasl_req))) {
                (void)::close(fd);
                return;
            }
            char ftype = 0;
            std::string fpayload;
            if (!recv_frontend_msg(fd, &ftype, &fpayload)) {
                (void)::close(fd);
                return;
            }
            std::string clear_req;
            protocol::write_int32(clear_req, 3); // CleartextPassword mid-SCRAM!
            (void)send_all_fd(fd, pg_backend_msg(protocol::kMsgAuthentication, clear_req));
            (void)::close(fd);
            return;
        }

        std::string auth_ok;
        protocol::write_int32(auth_ok, 0);
        std::string startup_reply = pg_backend_msg(protocol::kMsgAuthentication, auth_ok);
        startup_reply += make_notification_msg(100, "boot_chan", "ready");
        startup_reply += pg_backend_msg(protocol::kMsgReadyForQuery, "I");
        if (!send_all_fd(fd, startup_reply)) {
            (void)::close(fd);
            return;
        }

        char ftype = 0;
        std::string fpayload;
        while (recv_frontend_msg(fd, &ftype, &fpayload)) {
            if (ftype == protocol::kMsgTerminate) {
                break;
            }
            if (ftype == protocol::kMsgParse) {
                // Drain Describe + Sync
                char d_type = 0;
                char s_type = 0;
                std::string tmp;
                if (!recv_frontend_msg(fd, &d_type, &tmp) ||
                    !recv_frontend_msg(fd, &s_type, &tmp)) {
                    break;
                }
                std::string param_desc;
                protocol::write_int16(param_desc, 0);
                std::array<std::string_view, 1> cols{"prep_col"};
                std::string reply = pg_backend_msg(protocol::kMsgParseComplete, "");
                reply += make_param_status_msg("application_name", "galay_test");
                reply += make_notification_msg(101, "prep_chan", "ok");
                reply += pg_backend_msg(protocol::kMsgParameterDescription, param_desc);
                reply += make_row_desc(cols);
                reply += pg_backend_msg(protocol::kMsgReadyForQuery, "I");
                if (!send_all_fd(fd, reply)) {
                    break;
                }
                continue;
            }
            if (ftype == protocol::kMsgDescribe) {
                char s_type = 0;
                std::string tmp;
                if (!recv_frontend_msg(fd, &s_type, &tmp) || s_type != protocol::kMsgSync) {
                    break;
                }
                std::string param_desc;
                protocol::write_int16(param_desc, 1);
                protocol::write_int32(param_desc, static_cast<uint32_t>(PostgresOid::INT4));
                std::array<std::string_view, 1> cols{"desc_col"};
                std::string reply = pg_backend_msg(protocol::kMsgParameterDescription, param_desc);
                reply += make_row_desc(cols);
                reply += pg_backend_msg(protocol::kMsgReadyForQuery, "I");
                if (!send_all_fd(fd, reply)) {
                    break;
                }
                continue;
            }
            if (ftype != protocol::kMsgQuery || fpayload.empty()) {
                break;
            }
            const std::string_view sql(fpayload.data(), fpayload.size() - 1);
            if (sql == "SELECT seam_rows") {
                std::array<std::string_view, 3> cols{"id", "pad", "tail"};
                std::string reply = make_row_desc(cols);
                // 600 rows * ~530 bytes = ~318 KiB (> 256 KiB sync ring capacity -> forces ring-seam wraps!)
                const std::string pad(500, 'R');
                for (int r = 0; r < 600; ++r) {
                    const std::string id_str = std::to_string(r);
                    const std::string tail_str = "end_" + id_str;
                    std::array<std::string_view, 3> row{id_str, pad, tail_str};
                    reply += make_data_row(row);
                }
                reply += make_cmd_complete("SELECT 600") +
                         pg_backend_msg(protocol::kMsgReadyForQuery, "I");
                if (!send_all_fd(fd, reply)) {
                    break;
                }
                continue;
            }
            if (sql == "SELECT 2mb") {
                const std::string huge(2 * 1024 * 1024, 'Z');
                std::array<std::string_view, 1> cols{"huge"};
                std::array<std::string_view, 1> row{huge};
                std::string reply = make_row_desc(cols) + make_data_row(row) +
                                    make_cmd_complete("SELECT 1") +
                                    pg_backend_msg(protocol::kMsgReadyForQuery, "I");
                if (!send_all_fd(fd, reply)) {
                    break;
                }
                continue;
            }
            if (sql == "SELECT 1; SELECT 'a', 'b'") {
                std::array<std::string_view, 1> cols1{"c1"};
                std::array<std::string_view, 1> row1{"1"};
                std::array<std::string_view, 2> cols2{"k1", "k2"};
                std::array<std::string_view, 2> row2{"a", "b"};
                std::string reply = make_row_desc(cols1) + make_data_row(row1) +
                                    make_cmd_complete("SELECT 1") +
                                    make_row_desc(cols2) + make_data_row(row2) +
                                    make_cmd_complete("SELECT 1") +
                                    make_notification_msg(102, "q_chan", "ping") +
                                    pg_backend_msg(protocol::kMsgReadyForQuery, "I");
                if (!send_all_fd(fd, reply)) {
                    break;
                }
            } else if (sql == "SELECT large") {
                const std::string big(32 * 1024, 'P');
                std::array<std::string_view, 1> cols{"big"};
                std::array<std::string_view, 1> row{big};
                std::string reply = make_row_desc(cols) + make_data_row(row) +
                                    make_cmd_complete("SELECT 1") +
                                    pg_backend_msg(protocol::kMsgReadyForQuery, "I");
                if (!send_all_fd(fd, reply)) {
                    break;
                }
            } else if (sql == "DEALLOCATE ALL") {
                std::string reply = make_cmd_complete("DEALLOCATE ALL") +
                                    pg_backend_msg(protocol::kMsgReadyForQuery, "I");
                if (!send_all_fd(fd, reply)) {
                    break;
                }
            } else if (sql == "BEGIN") {
                std::string reply = make_cmd_complete("BEGIN") +
                                    pg_backend_msg(protocol::kMsgReadyForQuery, "T");
                if (!send_all_fd(fd, reply)) {
                    break;
                }
            } else if (sql == "SELECT fail_in_tx") {
                std::string err;
                err.push_back('S');
                protocol::write_c_string(err, "ERROR");
                err.push_back('C');
                protocol::write_c_string(err, "22012");
                err.push_back('M');
                protocol::write_c_string(err, "division by zero");
                err.push_back('\0');
                std::string reply = pg_backend_msg(protocol::kMsgErrorResponse, err) +
                                    pg_backend_msg(protocol::kMsgReadyForQuery, "E");
                if (!send_all_fd(fd, reply)) {
                    break;
                }
            } else if (sql == "COMMIT") {
                const bool do_rb =
                    implicit_rollback_next_commit.exchange(false, std::memory_order_acq_rel);
                std::string reply = make_cmd_complete(do_rb ? "ROLLBACK" : "COMMIT") +
                                    pg_backend_msg(protocol::kMsgReadyForQuery, "I");
                if (!send_all_fd(fd, reply)) {
                    break;
                }
            } else if (sql == "ROLLBACK") {
                std::string reply = make_cmd_complete("ROLLBACK") +
                                    pg_backend_msg(protocol::kMsgReadyForQuery, "I");
                if (!send_all_fd(fd, reply)) {
                    break;
                }
            } else if (sql == "SELECT malformed") {
                std::string bad = "T";
                protocol::write_int32(bad, 3); // invalid length < 4
                (void)send_all_fd(fd, bad);
                break;
            } else {
                std::array<std::string_view, 1> cols{"v"};
                std::array<std::string_view, 1> row{"1"};
                std::string reply = make_row_desc(cols) + make_data_row(row) +
                                    make_cmd_complete("SELECT 1") +
                                    pg_backend_msg(protocol::kMsgReadyForQuery, "I");
                if (!send_all_fd(fd, reply)) {
                    break;
                }
            }
        }
        (void)::close(fd);
    }

    void serve()
    {
        while (!m_stop.load(std::memory_order_acquire)) {
            const int client_fd = ::accept(m_listen_fd, nullptr, nullptr);
            if (client_fd < 0) {
                break;
            }
            handle_client(client_fd);
        }
    }

    int m_listen_fd = -1;
    uint16_t m_port = 0;
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
};

void test_sync_client_regressions(MockPgRegressionServer& server)
{
    // DB-B6: sync client must reject ssl_mode != kDisable
    {
        PostgresClient ssl_client;
        PostgresConfig ssl_cfg =
            PostgresConfig::create("127.0.0.1", server.port(), "postgres", "", "postgres");
        ssl_cfg.ssl_mode = PostgresSslMode::kRequire;
        auto r = ssl_client.connect(ssl_cfg);
        require_true(!r.has_value() && r.error().type() == PostgresErrorType::kConnection,
                     "sync PostgresClient must reject ssl_mode != kDisable");
    }

    // DB-B6: mid-SCRAM CleartextPassword downgrade rejected
    {
        server.scram_downgrade_next.store(true, std::memory_order_release);
        PostgresClient downgrade_client;
        auto r = downgrade_client.connect("localhost", server.port(), "postgres", "secret", "postgres");
        require_true(!r.has_value() && r.error().type() == PostgresErrorType::kAuth &&
                         !downgrade_client.is_connected(),
                     "mid-SCRAM CleartextPassword downgrade must fail with kAuth");
    }

    // localhost DNS + DB-B12 ('S' & 'A' in prepare) + DB-B10 (multi-statement RowDescription reset)
    // + DB-B4 (implicit ROLLBACK on COMMIT -> 25P02) + DB-B13 (close_socket on kProtocol)
    PostgresClient client;
    auto conn = client.connect("localhost", server.port(), "postgres", "", "postgres");
    require_true(conn.has_value(), "sync PostgresClient connect(localhost) failed");

    auto prep = client.prepare("s1", "SELECT 1");
    require_true(prep.has_value() && prep->fields.size() == 1 &&
                     client.server_parameters().at("application_name") == "galay_test",
                 "sync prepare with ParameterStatus + NotificationResponse failed");

    auto multi = client.query("SELECT 1; SELECT 'a', 'b'");
    require_true(multi.has_value() && multi->field_count() == 2 && multi->row_count() == 1 &&
                     multi->row(0).get_string(0) == "a" && multi->row(0).get_string(1) == "b",
                 "sync multi-statement RowDescription reset failed");

    require_true(client.begin_transaction().has_value(), "sync BEGIN failed");
    require_true(!client.query("SELECT fail_in_tx").has_value() &&
                     client.transaction_status() == 'E',
                 "sync failed tx should enter 'E'");
    server.implicit_rollback_next_commit.store(true, std::memory_order_release);
    auto bad_commit = client.commit();
    require_true(!bad_commit.has_value() &&
                     bad_commit.error().type() == PostgresErrorType::kTransaction &&
                     bad_commit.error().sql_state() == "25P02" &&
                     client.transaction_status() == 'I',
                 "sync commit() in aborted tx must return 25P02 and restore 'I'");

    auto proto_err = client.query("SELECT malformed");
    require_true(!proto_err.has_value() &&
                     proto_err.error().type() == PostgresErrorType::kProtocol &&
                     !client.is_connected(),
                 "sync malformed frame must close socket");
}

Task<int> test_async_and_pool_regressions(IOScheduler* sched, MockPgRegressionServer* server)
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    {
        AsyncPostgresClient tls_client(sched);
        PostgresConfig tls_cfg =
            PostgresConfig::create("127.0.0.1", server->port(), "postgres", "", "postgres");
        tls_cfg.ssl_mode = PostgresSslMode::kPrefer;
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
        PostgresConnectionPoolConfig zero_cfg;
        zero_cfg.max_connections = 0;
        PostgresConnectionPool zero_pool(sched, zero_cfg);
        auto zero_res = co_await zero_pool.lease();
        if (zero_res || zero_res.error().type() != PostgresErrorType::kInvalidParam) {
            co_return 12;
        }
    }

    // POOL-B1: PostgresPoolLease outliving ~PostgresConnectionPool() must not UAF
    {
        PostgresPoolLease outliving_lease;
        {
            PostgresConnectionPoolConfig pool_cfg;
            pool_cfg.postgres_config =
                PostgresConfig::create("localhost", server->port(), "postgres", "", "postgres");
            pool_cfg.min_connections = 0;
            pool_cfg.max_connections = 1;
            auto pool = std::make_unique<PostgresConnectionPool>(sched, pool_cfg);
            auto leased = co_await pool->lease().timeout(3s);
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

    // DB-B4, DB-B5, DB-B10, DB-B12 on 256-byte RingBuffer via "localhost"
    AsyncPostgresConfig async_cfg = AsyncPostgresConfig::no_timeout();
    async_cfg.buffer_size = 256;
    AsyncPostgresClient client(sched, async_cfg);
    auto connected = co_await client
                         .connect(PostgresConfig::create(
                             "localhost", server->port(), "postgres", "", "postgres"))
                         .timeout(3s);
    if (!connected || !connected->has_value()) {
        co_return 15;
    }

    // DB-B5: 32 KiB DataRow over 256-byte RingBuffer
    auto large_res = co_await client.query("SELECT large").timeout(3s);
    if (!large_res || !large_res->has_value() || large_res->value().row_count() != 1 ||
        large_res->value().row(0).get_string(0).size() != 32 * 1024) {
        co_return 16;
    }

    // DB-B10: multi-statement RowDescription reset
    auto multi = co_await client.query("SELECT 1; SELECT 'a', 'b'").timeout(3s);
    if (!multi || !multi->has_value() || multi->value().field_count() != 2 ||
        multi->value().row_count() != 1 || multi->value().row(0).get_string(0) != "a" ||
        multi->value().row(0).get_string(1) != "b") {
        co_return 17;
    }

    // DB-B10: DEALLOCATE ALL invalidates prepared fields cache
    auto prep = co_await client.prepare("s1", "SELECT 1").timeout(3s);
    if (!prep || !prep->has_value() || client.find_prepared_fields("s1") == nullptr) {
        co_return 18;
    }
    auto dealloc = co_await client.query("DEALLOCATE ALL").timeout(3s);
    if (!dealloc || !dealloc->has_value() || client.find_prepared_fields("s1") != nullptr) {
        co_return 19;
    }

    {
        PostgresTransactionGuard outer(client);
        auto started = co_await outer.begin();
        require_true(started && *started && client.transaction_status() == 'T', "outer BEGIN failed");
        for (char status : {'T', 'E'}) {
            if (status == 'E') {
                auto failed = co_await client.query("SELECT fail_in_tx").timeout(2s);
                require_true(!failed && client.transaction_status() == 'E', "expected failed transaction");
            }
            PostgresTransactionGuard inner(client);
            auto nested = co_await inner.begin();
            require_true(nested && !*nested && nested->error().type() == PostgresErrorType::kTransaction &&
                             !inner.is_active() && outer.is_active() && client.transaction_status() == status,
                         "a nested guard must leave the outer transaction intact");
        }
        auto rolled_back = co_await outer.rollback();
        require_true(rolled_back && *rolled_back && client.transaction_status() == 'I', "outer ROLLBACK failed");
    }

    // DB-B4: with_transaction rejects implicit ROLLBACK on COMMIT with 25P02
    server->implicit_rollback_next_commit.store(true, std::memory_order_release);
    auto tx_res = co_await with_transaction(
        client,
        [](AsyncPostgresClient& tx_client) -> Task<std::expected<int, PostgresError>> {
            auto ignored_err = co_await tx_client.query("SELECT fail_in_tx");
            (void)ignored_err; // Intentionally swallow error inside callback to trigger implicit rollback on COMMIT
            co_return 99;
        });
    if (!tx_res || tx_res->has_value() ||
        tx_res->error().type() != PostgresErrorType::kTransaction ||
        tx_res->error().sql_state() != "25P02" ||
        client.transaction_status() != 'I') {
        co_return 20;
    }

    auto cl = co_await client.close();
    if (!cl || !cl->has_value()) {
        co_return 21;
    }

    // P0-42: Slow-DNS hostname connect with explicit .timeout(15ms) against silent listener
    // followed by immediate AsyncPostgresClient destruction while slow-DNS task unwinds -> no UAF!
    {
        const int silent_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (silent_fd < 0) {
            co_return 22;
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
            co_return 23;
        }
        const uint16_t silent_port = ntohs(saddr.sin_port);
        {
            auto ephemeral_client = std::make_unique<AsyncPostgresClient>(sched, AsyncPostgresConfig::no_timeout());
            auto timed_conn = co_await ephemeral_client
                                  ->connect(PostgresConfig::create("localhost", silent_port, "postgres", "", "postgres"))
                                  .timeout(15ms);
            if (timed_conn.has_value()) {
                ::close(silent_fd);
                co_return 24;
            }
        } // ephemeral_client destroyed immediately while detached slow-DNS coroutine cleans up!
        ::close(silent_fd);
    }

    // P0-44: Broken/dirty slot replacement in PostgresConnectionPool without in-place overwrite UAF
    {
        PostgresConnectionPoolConfig pcfg;
        pcfg.postgres_config =
            PostgresConfig::create("localhost", server->port(), "postgres", "", "postgres");
        pcfg.min_connections = 0;
        pcfg.max_connections = 1;
        PostgresConnectionPool pg_pool(sched, pcfg);
        auto l1 = co_await pg_pool.lease().timeout(2s);
        if (!l1 || !l1->has_value()) {
            co_return 25;
        }
        (*l1)->get()->set_closed(true); // Mark closed so pool retires & replaces slot on release
        l1->value().release();
        auto l2 = co_await pg_pool.lease().timeout(2s);
        if (!l2 || !l2->has_value()) {
            co_return 26;
        }
        auto q2 = co_await (*l2)->get()->query("SELECT 1").timeout(2s);
        if (!q2 || !q2->has_value() || q2->value().row_count() != 1) {
            co_return 27;
        }

        // P1-68: Async batch without trailing Sync or Query must fail fast with kInvalidParam
        {
            protocol::PostgresCommandBuilder bad_builder;
            bad_builder.append_describe_statement("s1");
            auto bad_res = co_await (*l2)->get()->batch(bad_builder.commands()).timeout(2s);
            if (bad_res.has_value() ||
                bad_res.error().type() != PostgresErrorType::kInvalidParam) {
                co_return 28;
            }
            bad_builder.clear();
            bad_builder.append_parse("bad", "SELECT (").append_query("SELECT 1").append_sync();
            auto mixed = co_await (*l2)->get()->batch(bad_builder.commands()).timeout(2s);
            require_true(!mixed && mixed.error().type() == PostgresErrorType::kInvalidParam,
                         "async batch must reject Query before Sync");
        }

        // P1-69: Async batch with DescribeStatement + Sync handles ParameterDescription('t') cleanly
        {
            protocol::PostgresCommandBuilder ok_builder;
            ok_builder.append_describe_statement("s1");
            ok_builder.append_sync();
            auto desc_res = co_await (*l2)->get()->batch(ok_builder.commands()).timeout(2s);
            if (!desc_res || !desc_res->has_value() ||
                desc_res->value().size() != 1 ||
                desc_res->value()[0].field_count() != 1 ||
                desc_res->value()[0].fields()[0].name() != "desc_col") {
                co_return 29;
            }
        }
        (void)co_await (*l2)->get()->close();
        l2->value().release();
    }

    // P1-70: 2 MiB oversized message > 1 MiB initial cap streamed progressively on 4 KiB ring buffer
    {
        AsyncPostgresConfig small_buf_cfg = AsyncPostgresConfig::no_timeout();
        small_buf_cfg.buffer_size = 4096;
        AsyncPostgresClient huge_cli(sched, small_buf_cfg);
        auto hc = co_await huge_cli
                      .connect(PostgresConfig::create(
                          "127.0.0.1", server->port(), "postgres", "", "postgres"))
                      .timeout(2s);
        if (!hc || !hc->has_value()) {
            co_return 30;
        }
        auto hq = co_await huge_cli.query("SELECT 2mb").timeout(3s);
        if (!hq || !hq->has_value() || hq->value().row_count() != 1 ||
            hq->value().row(0).get_string(0).size() != 2 * 1024 * 1024) {
            co_return 31;
        }
        (void)co_await huge_cli.close();
    }

    co_return 0;
}

Task<int> test_r1_batch8_pool_timeout_retire_close_and_guards(
    Runtime* runtime,
    IOScheduler* sched0,
    IOScheduler* sched1,
    MockPgRegressionServer* server)
{
    // block_on_io selects the next scheduler. Keep the query and lease retirement on its owner.
    if (galay::kernel::detail::current_scheduler() == sched1) {
        std::swap(sched0, sched1);
    }
    auto open_silent_listener = []() -> std::pair<int, uint16_t> {
        const int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (lfd < 0) {
            return {-1, 0};
        }
        const int one = 1;
        (void)::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        socklen_t len = sizeof(addr);
        if (::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(lfd, 8) != 0 ||
            ::getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            ::close(lfd);
            return {-1, 0};
        }
        return {lfd, ntohs(addr.sin_port)};
    };

    // 1) R1-01 (State::kCreating timeout): deregisters active connect/startup I/O without UAF and returns slot
    {
        auto [silent_fd, silent_port] = open_silent_listener();
        if (silent_fd < 0) {
            co_return 101;
        }
        PostgresConnectionPoolConfig pcfg;
        pcfg.postgres_config =
            PostgresConfig::create("127.0.0.1", silent_port, "postgres", "", "postgres");
        pcfg.min_connections = 0;
        pcfg.max_connections = 1;
        {
            PostgresConnectionPool pool(sched0, pcfg);
            auto t1 = co_await pool.lease().timeout(25ms);
            if (t1.has_value() || t1.error().type() != PostgresErrorType::kTimeout) {
                ::close(silent_fd);
                co_return 102;
            }
            // Slot capacity must not be leaked after kCreating timeout: second attempt also enters kCreating & times out
            auto t2 = co_await pool.acquire().timeout(25ms);
            if (t2.has_value() || t2.error().type() != PostgresErrorType::kTimeout) {
                ::close(silent_fd);
                co_return 103;
            }
        }
        ::close(silent_fd);
    }

    // 2) R1-01 (State::kWaiting timeout + next live waiter handoff + CPU scheduler waiter timeout)
    {
        PostgresConnectionPoolConfig pcfg;
        pcfg.postgres_config =
            PostgresConfig::create("127.0.0.1", server->port(), "postgres", "", "postgres");
        pcfg.min_connections = 0;
        pcfg.max_connections = 1;
        PostgresConnectionPool pool(sched0, pcfg);

        auto first = co_await pool.lease().timeout(2s);
        if (!first || !first->has_value()) {
            co_return 104;
        }

        // Waiter 1 (on CPU/parallel scheduler) times out in kWaiting
        auto cpu_waiter = runtime->spawn_cpu([](PostgresConnectionPool* p) -> Task<int> {
            auto r = co_await p->lease().timeout(25ms);
            if (r.has_value() || r.error().type() != PostgresErrorType::kTimeout) {
                co_return 1;
            }
            co_return 0;
        }(&pool));
        if (!cpu_waiter) {
            co_return 105;
        }
        auto cpu_rc = co_await std::move(*cpu_waiter);
        if (!cpu_rc || *cpu_rc != 0) {
            co_return 106;
        }

        // Enqueue a short-timeout IO waiter followed by a long-timeout live waiter, let first expire, then release!
        auto expired_io = runtime->spawn_io([](PostgresConnectionPool* p) -> Task<int> {
            auto r = co_await p->lease().timeout(20ms);
            co_return (!r.has_value() && r.error().type() == PostgresErrorType::kTimeout) ? 0 : 1;
        }(&pool));
        auto live_io = runtime->spawn_io([](PostgresConnectionPool* p) -> Task<int> {
            auto r = co_await p->lease().timeout(2s);
            if (!r || !r->has_value()) {
                co_return 1;
            }
            auto q = co_await (*r)->get()->ping().timeout(2s);
            co_return (q && q->has_value()) ? 0 : 2;
        }(&pool));
        if (!expired_io || !live_io) {
            co_return 107;
        }
        auto exp_rc = co_await std::move(*expired_io);
        if (!exp_rc || *exp_rc != 0) {
            co_return 108;
        }
        first->value().release();
        auto live_rc = co_await std::move(*live_io);
        if (!live_rc || *live_rc != 0) {
            co_return 109;
        }
    }

    // 3) R1-06 & R1-45: Pool retirement with in-flight parked query + !has_in_flight_io() TLS/socket guards
    {
        auto [hang_listen_fd, hang_port] = open_silent_listener();
        if (hang_listen_fd < 0) {
            co_return 110;
        }
        std::atomic<bool> stop_hang_peer{false};
        std::thread hang_peer([hang_listen_fd, &stop_hang_peer]() {
            const int cfd = ::accept(hang_listen_fd, nullptr, nullptr);
            if (cfd < 0) {
                return;
            }
            timeval tv{.tv_sec = 2, .tv_usec = 0};
            (void)::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            if (recv_startup(cfd)) {
                std::string auth_ok;
                protocol::write_int32(auth_ok, 0);
                std::string reply = pg_backend_msg(protocol::kMsgAuthentication, auth_ok) +
                                    pg_backend_msg(protocol::kMsgReadyForQuery, "I");
                (void)send_all_fd(cfd, reply);
                char qbuf[256];
                (void)::recv(cfd, qbuf, sizeof(qbuf), 0);
                while (!stop_hang_peer.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(5ms);
                }
            }
            ::close(cfd);
        });

        PostgresConnectionPoolConfig pcfg;
        pcfg.postgres_config =
            PostgresConfig::create("127.0.0.1", hang_port, "postgres", "", "postgres");
        pcfg.min_connections = 0;
        pcfg.max_connections = 1;
        auto pool = std::make_unique<PostgresConnectionPool>(sched0, pcfg);
        auto leased = co_await pool->lease().timeout(2s);
        if (!leased || !leased->has_value()) {
            stop_hang_peer.store(true, std::memory_order_release);
            ::close(hang_listen_fd);
            hang_peer.join();
            co_return 111;
        }
        AsyncPostgresClient* raw_client = (*leased)->get();
#if defined(GALAY_SSL_FEATURE_ENABLED)
        PostgresConfig dummy_tls_cfg = pcfg.postgres_config;
        dummy_tls_cfg.ssl_mode = PostgresSslMode::kPrefer;
        if (!raw_client->init_tls(dummy_tls_cfg)) {
            stop_hang_peer.store(true, std::memory_order_release);
            ::close(hang_listen_fd);
            hang_peer.join();
            co_return 112;
        }
#endif
        const GHandle orig_handle = raw_client->socket().handle();
        std::atomic<bool> query_finished{false};
        std::atomic<int> query_status{0};
        const bool spawned = schedule_task(
            sched0,
            [](AsyncPostgresClient* cli,
               std::atomic<bool>* done,
               std::atomic<int>* status) -> Task<void> {
                auto q = co_await cli->query("SELECT hang");
                status->store(
                    (!q.has_value() && q.error().type() == PostgresErrorType::kConnectionClosed)
                        ? 1
                        : -1,
                    std::memory_order_release);
                done->store(true, std::memory_order_release);
                co_return;
            }(raw_client, &query_finished, &query_status));
        if (!spawned) {
            stop_hang_peer.store(true, std::memory_order_release);
            ::close(hang_listen_fd);
            hang_peer.join();
            co_return 113;
        }
        // Yield once on sched0 so query("SELECT hang") registers READV on IOController
        co_await galay::kernel::sleep(15ms);
        if (!raw_client->has_in_flight_io()) {
            stop_hang_peer.store(true, std::memory_order_release);
            ::close(hang_listen_fd);
            hang_peer.join();
            co_return 114;
        }

        // R1-45: clear_tls() and connect() while has_in_flight_io() must NOT free m_tls or replace m_socket
        raw_client->clear_tls();
#if defined(GALAY_SSL_FEATURE_ENABLED)
        if (raw_client->tls_state() == nullptr) {
            stop_hang_peer.store(true, std::memory_order_release);
            ::close(hang_listen_fd);
            hang_peer.join();
            co_return 115;
        }
#endif
        auto conflict_connect = co_await raw_client->connect(
            PostgresConfig::create("::1", hang_port, "postgres", "", "postgres"));
        if (conflict_connect.has_value() || raw_client->socket().handle() != orig_handle) {
            stop_hang_peer.store(true, std::memory_order_release);
            ::close(hang_listen_fd);
            hang_peer.join();
            co_return 116;
        }

        // R1-06: Release dirty lease (has_in_flight_io() == true) and destroy pool ->
        // retire_client_on_owner force-closes socket on owner and delivers kClosed synchronously before ~Client!
        leased->value().release();
        pool.reset();

        const auto wait_deadline = std::chrono::steady_clock::now() + 2s;
        while (!query_finished.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < wait_deadline) {
            co_await galay::kernel::sleep(5ms);
        }
        stop_hang_peer.store(true, std::memory_order_release);
        ::close(hang_listen_fd);
        hang_peer.join();
        if (!query_finished.load(std::memory_order_acquire) ||
            query_status.load(std::memory_order_acquire) != 1) {
            co_return 117;
        }
    }

    // 4) R1-06: Off-owner AsyncPostgresClient::close() from CPU scheduler and from sched1
    {
        AsyncPostgresClient pg_cli(sched0);
        auto conn = co_await pg_cli
                        .connect(PostgresConfig::create(
                            "127.0.0.1", server->port(), "postgres", "", "postgres"))
                        .timeout(2s);
        if (!conn || !conn->has_value()) {
            co_return 118;
        }
        auto close_on_cpu = runtime->spawn_cpu([](AsyncPostgresClient* c) -> Task<int> {
            auto r = co_await c->close();
            if (!r || !r->has_value()) {
                co_return 1;
            }
            co_return (c->is_closed() && c->socket().handle() == GHandle::invalid()) ? 0 : 2;
        }(&pg_cli));
        if (!close_on_cpu) {
            co_return 119;
        }
        auto close_cpu_rc = co_await std::move(*close_on_cpu);
        if (!close_cpu_rc || *close_cpu_rc != 0) {
            co_return 120;
        }

        // Also verify off-owner close from second IOScheduler (sched1)
        AsyncPostgresClient pg_cli2(sched0);
        auto conn2 = co_await pg_cli2
                         .connect(PostgresConfig::create(
                             "127.0.0.1", server->port(), "postgres", "", "postgres"))
                         .timeout(2s);
        if (!conn2 || !conn2->has_value()) {
            co_return 121;
        }
        std::atomic<int> sched1_close_rc{-1};
        std::atomic<bool> sched1_done{false};
        if (!schedule_task(
                sched1,
                [](AsyncPostgresClient* c,
                   std::atomic<int>* rc_out,
                   std::atomic<bool>* done_out) -> Task<void> {
                    auto r = co_await c->close();
                    rc_out->store(
                        (r && r->has_value() && c->is_closed() &&
                         c->socket().handle() == GHandle::invalid())
                            ? 0
                            : 1,
                        std::memory_order_release);
                    done_out->store(true, std::memory_order_release);
                    co_return;
                }(&pg_cli2, &sched1_close_rc, &sched1_done))) {
            co_return 122;
        }
        while (!sched1_done.load(std::memory_order_acquire)) {
            co_await galay::kernel::sleep(5ms);
        }
        if (sched1_close_rc.load(std::memory_order_acquire) != 0) {
            co_return 123;
        }

        // R2-03: Stopped-owner off-owner close must return kConnectionClosed without mutating
        // m_socket/m_tls inline on the wrong thread.
        {
            Runtime ephemeral_rt =
                RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
            if (!ephemeral_rt.start()) {
                co_return 127;
            }
            AsyncPostgresClient stopped_pg(ephemeral_rt.get_io_scheduler(0));
            stopped_pg.set_closed(false);
            ephemeral_rt.stop();
            auto stopped_res = co_await stopped_pg.close();
            if (!stopped_res || stopped_res->has_value() ||
                stopped_res->error().type() != PostgresErrorType::kConnectionClosed ||
                stopped_pg.is_closed() ||
                stopped_pg.socket().handle() == GHandle::invalid()) {
                co_return 128;
            }
        }
    }

    // 5) R1-06: Bounded Terminate send loop when peer receive window is saturated and send_timeout <= 0
    {
        auto [stall_listen_fd, stall_port] = open_silent_listener();
        if (stall_listen_fd < 0) {
            co_return 124;
        }
        const int small_rcv = 4096;
        (void)::setsockopt(stall_listen_fd, SOL_SOCKET, SO_RCVBUF, &small_rcv, sizeof(small_rcv));
        std::atomic<bool> release_stall_peer{false};
        std::thread stall_peer([stall_listen_fd, small_rcv, &release_stall_peer]() {
            const int cfd = ::accept(stall_listen_fd, nullptr, nullptr);
            if (cfd < 0) {
                return;
            }
            (void)::setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &small_rcv, sizeof(small_rcv));
            if (recv_startup(cfd)) {
                std::string auth_ok;
                protocol::write_int32(auth_ok, 0);
                std::string reply = pg_backend_msg(protocol::kMsgAuthentication, auth_ok) +
                                    pg_backend_msg(protocol::kMsgReadyForQuery, "I");
                (void)send_all_fd(cfd, reply);
                while (!release_stall_peer.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(10ms);
                }
            }
            ::close(cfd);
        });

        AsyncPostgresClient stall_cli(sched0, AsyncPostgresConfig::no_timeout());
        auto sconn = co_await stall_cli
                         .connect(PostgresConfig::create(
                             "127.0.0.1", stall_port, "postgres", "", "postgres"))
                         .timeout(2s);
        if (!sconn || !sconn->has_value()) {
            release_stall_peer.store(true, std::memory_order_release);
            ::close(stall_listen_fd);
            stall_peer.join();
            co_return 125;
        }
        const int cli_fd = stall_cli.socket().handle().fd;
        const int small_snd = 4096;
        (void)::setsockopt(cli_fd, SOL_SOCKET, SO_SNDBUF, &small_snd, sizeof(small_snd));
        std::string filler(65536, 'X');
        while (::send(cli_fd, filler.data(), filler.size(), MSG_DONTWAIT | MSG_NOSIGNAL) > 0) {
        }

        const auto t_start = std::chrono::steady_clock::now();
        auto closed = co_await stall_cli.close();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t_start);
        release_stall_peer.store(true, std::memory_order_release);
        ::close(stall_listen_fd);
        stall_peer.join();

        if (!closed || !closed->has_value() ||
            !stall_cli.is_closed() ||
            stall_cli.socket().handle() != GHandle::invalid() ||
            elapsed > 2500ms) {
            co_return 126;
        }
    }

    co_return 0;
}

void test_p1_sync_batch_sync_guard_param_desc_and_progressive_frame(MockPgRegressionServer& server)
{
    auto cfg = PostgresConfig::create("127.0.0.1", server.port(), "postgres", "", "postgres");
    PostgresClient client;
    require_true(client.connect(cfg).has_value(), "P1 sync pg connect failed");

    // P1-68: Sync batch missing trailing Sync/Query rejected upfront with kInvalidParam
    {
        protocol::PostgresCommandBuilder bad_builder;
        bad_builder.append_describe_statement("s1");
        auto bad_res = client.batch(bad_builder.commands());
        require_true(!bad_res.has_value() && bad_res.error().type() == PostgresErrorType::kInvalidParam,
                     "P1-68 sync batch missing trailing Sync/Query must fail with kInvalidParam");
        bad_builder.clear();
        bad_builder.append_parse("bad", "SELECT (").append_query("SELECT 1").append_sync();
        auto mixed = client.batch(bad_builder.commands());
        require_true(!mixed && mixed.error().type() == PostgresErrorType::kInvalidParam,
                     "sync batch must reject Query before Sync");
    }

    // P1-69: Sync batch with DescribeStatement + Sync consumes ParameterDescription('t')
    {
        protocol::PostgresCommandBuilder ok_builder;
        ok_builder.append_describe_statement("s1");
        ok_builder.append_sync();
        auto ok_res = client.batch(ok_builder.commands());
        require_true(ok_res.has_value() && ok_res->size() == 1 &&
                         (*ok_res)[0].field_count() == 1 &&
                         (*ok_res)[0].fields()[0].name() == "desc_col",
                     "P1-69 sync batch DescribeStatement + Sync failed");
    }

    // P1-70: Sync 2 MiB DataRow > 1 MiB initial cap streamed progressively on 4 KiB ring buffer
    auto huge_res = client.query("SELECT 2mb");
    require_true(huge_res.has_value() && huge_res->row_count() == 1 &&
                     huge_res->row(0).get_string(0).size() == 2 * 1024 * 1024,
                 "P1-70 sync progressive 2 MiB DataRow failed");
    client.close();
}

void test_r1_55_73_sync_cloexec_nosigpipe_and_zerocopy_seam_wrap(MockPgRegressionServer& server)
{
    // R1-55: Locate the connected PostgresClient socket FD (uniquely identified by
    // peer port == server.port() && local port != server.port()) and verify FD_CLOEXEC
    // (and SO_NOSIGPIPE on BSD/macOS).
    const int probe_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require_true(probe_fd >= 0, "R1-55: probe socket() failed");
    require_true(::close(probe_fd) == 0, "R1-55: close(probe_fd) failed");

    auto cfg = PostgresConfig::create("127.0.0.1", server.port(), "postgres", "", "postgres");
    PostgresClient client;
    require_true(client.connect(cfg).has_value(), "R1-55/73: sync connect failed");

    int client_fd = -1;
    for (int fd = 3; fd < probe_fd + 64; ++fd) {
        sockaddr_in local{};
        sockaddr_in peer{};
        socklen_t local_len = sizeof(local);
        socklen_t peer_len = sizeof(peer);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &local_len) == 0 &&
            ::getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &peer_len) == 0 &&
            local.sin_family == AF_INET &&
            peer.sin_family == AF_INET &&
            ntohs(peer.sin_port) == server.port() &&
            ntohs(local.sin_port) != server.port()) {
            client_fd = fd;
            break;
        }
    }
    require_true(client_fd >= 0,
                 "R1-55: failed to locate connected sync PostgresClient socket FD");

    const int fd_flags = ::fcntl(client_fd, F_GETFD);
    require_true(fd_flags >= 0 && (fd_flags & FD_CLOEXEC) != 0,
                 "R1-55: sync PostgresClient socket missing FD_CLOEXEC");

#ifdef SO_NOSIGPIPE
    int nosigpipe = 0;
    socklen_t opt_len = sizeof(nosigpipe);
    require_true(::getsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &nosigpipe, &opt_len) == 0 &&
                     nosigpipe != 0,
                 "R1-55: sync PostgresClient socket missing SO_NOSIGPIPE");
#endif

    // R1-73: Zero-copy MessageView extraction + m_parse_scratch seam wrap across > 256 KiB multi-row stream
    // and pipelined queries!
    for (int round = 0; round < 2; ++round) {
        auto res = client.query("SELECT seam_rows");
        require_true(res.has_value() && res->row_count() == 600 && res->field_count() == 3,
                     "R1-73: sync seam_rows row/field count mismatch");
        for (size_t r = 0; r < 600; ++r) {
            const auto& row = res->row(r);
            require_true(row.get_int64(0, -1) == static_cast<int64_t>(r) &&
                             row.get_string(1).size() == 500 &&
                             row.get_string(1).front() == 'R' &&
                             row.get_string(1).back() == 'R' &&
                             row.get_string(2) == ("end_" + std::to_string(r)),
                         "R1-73: sync seam_rows corrupted DataRow across ring buffer wrap");
        }
    }

    std::array<std::string_view, 2> pipe_sqls{"SELECT seam_rows", "SELECT seam_rows"};
    auto pipe_res = client.pipeline(pipe_sqls);
    require_true(pipe_res.has_value() && pipe_res->size() == 2 &&
                     (*pipe_res)[0].row_count() == 600 &&
                     (*pipe_res)[1].row_count() == 600 &&
                     (*pipe_res)[1].row(599).get_string(2) == "end_599",
                 "R1-73: sync pipeline across multiple ring wraps failed");
    client.close();
}

static_assert(std::is_const_v<decltype(galay::postgres::detail::PostgresPoolWaiter::timeout_timer)>);

Task<int> test_r2_02_pg_pool_waiter_timeout_vs_release_race(
    IOScheduler* sched0, IOScheduler* sched1, MockPgRegressionServer* server)
{
    PostgresConnectionPoolConfig pcfg;
    pcfg.postgres_config = PostgresConfig::create(
        "127.0.0.1", server->port(), "postgres", "", "postgres");
    pcfg.async_config = AsyncPostgresConfig::with_timeout(2s, 2s);
    pcfg.min_connections = 0;
    pcfg.max_connections = 1;

    PostgresConnectionPool pool(sched0, pcfg);
    auto first = co_await pool.acquire().timeout(2s);
    if (!first || !first->has_value() || first->value() == nullptr) {
        co_return 1;
    }
    auto* held = first->value();

    for (int round = 0; round < 30; ++round) {
        auto done = std::make_shared<AsyncWaiter<void>>();
        std::atomic<AsyncPostgresClient*> acquired_client{nullptr};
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
    test_auth_protocol_and_value_regressions();

    MockPgRegressionServer server;
    test_sync_client_regressions(server);
    test_p1_sync_batch_sync_guard_param_desc_and_progressive_frame(server);
    test_r1_55_73_sync_cloexec_nosigpipe_and_zerocopy_seam_wrap(server);

    Runtime runtime = RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(1).build();
    require_true(static_cast<bool>(runtime.start()), "runtime.start() failed");
    auto* sched0 = runtime.get_io_scheduler(0);
    auto* sched1 = runtime.get_io_scheduler(1);
    auto rc = runtime.block_on_io(test_async_and_pool_regressions(sched0, &server));
    require_true(rc.has_value() && *rc == 0,
                 "async/pool regressions failed with code " + std::to_string(rc ? *rc : -1));
    auto r1_rc = runtime.block_on_io(
        test_r1_batch8_pool_timeout_retire_close_and_guards(&runtime, sched0, sched1, &server));
    auto r2_02_rc = runtime.block_on_io(
        test_r2_02_pg_pool_waiter_timeout_vs_release_race(sched0, sched1, &server));
    runtime.stop();
    require_true(r1_rc.has_value() && *r1_rc == 0,
                 "R1 batch8 postgres regressions failed with code " +
                     std::to_string(r1_rc ? *r1_rc : -1));
    require_true(r2_02_rc.has_value() && *r2_02_rc == 0,
                 "R2-02 postgres pool waiter timeout vs release race failed with code " +
                     std::to_string(r2_02_rc ? *r2_02_rc : -1));
    return EXIT_SUCCESS;
}
