#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-mongo/async/client.h>
#include <galay/cpp/galay-mongo/protoc/builder.h>
#include <galay/cpp/galay-mongo/protoc/mongo_protocol.h>

using namespace galay::mongo;
using namespace galay::mongo::protocol;

namespace
{

bool fail_case(const std::string& message)
{
    std::cerr << "  FAILED: " << message << std::endl;
    return false;
}

bool test_builder_pipeline_encode()
{
    std::cout << "Testing MongoCommandBuilder pipeline encode..." << std::endl;

    MongoCommandBuilder builder;
    builder.reserve(2);

    builder.append("ping", int32_t(1));

    MongoDocument build_info_args;
    build_info_args.append("comment", "galay");
    builder.append("buildInfo", int32_t(1), std::move(build_info_args));

    if (builder.size() != 2) {
        return fail_case("builder size mismatch");
    }

    const int32_t first_request_id = 100;
    const auto encoded_or_err = builder.encode_pipeline("admin", first_request_id);
    if (!encoded_or_err) {
        return fail_case("encodePipeline failed: " + encoded_or_err.error());
    }
    const std::string& encoded = encoded_or_err.value();

    if (encoded.empty()) {
        return fail_case("encoded pipeline is empty");
    }

    size_t consumed = 0;
    auto first_msg = MongoProtocol::extract_message(encoded.data(), encoded.size(), consumed);
    if (!first_msg) {
        return fail_case("decode first message failed: " + first_msg.error().message());
    }
    if (first_msg->header.request_id != first_request_id) {
        return fail_case("first request_id mismatch");
    }
    if (first_msg->body.get_int32("ping") != 1) {
        return fail_case("first command mismatch");
    }
    if (first_msg->body.get_string("$db") != "admin") {
        return fail_case("first command missing $db");
    }

    size_t consumed2 = 0;
    const char* second_data = encoded.data() + consumed;
    const size_t second_len = encoded.size() - consumed;
    auto second_msg = MongoProtocol::extract_message(second_data, second_len, consumed2);
    if (!second_msg) {
        return fail_case("decode second message failed: " + second_msg.error().message());
    }
    if (second_msg->header.request_id != first_request_id + 1) {
        return fail_case("second request_id mismatch");
    }
    if (second_msg->body.get_int32("buildInfo") != 1) {
        return fail_case("second command mismatch");
    }
    if (second_msg->body.get_string("$db") != "admin") {
        return fail_case("second command missing $db");
    }

    if (consumed + consumed2 != encoded.size()) {
        return fail_case("encoded payload has trailing bytes");
    }

    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_append_op_msg_with_database()
{
    std::cout << "Testing MongoProtocol::appendOpMsgWithDatabase..." << std::endl;

    MongoDocument ping_without_db;
    ping_without_db.append("ping", int32_t(1));

    std::string encoded;
    auto appended = MongoProtocol::append_op_msg_with_database(encoded, 101, ping_without_db, "admin");
    if (!appended) {
        return fail_case("appendOpMsgWithDatabase failed: " + appended.error());
    }

    size_t consumed = 0;
    auto parsed = MongoProtocol::extract_message(encoded.data(), encoded.size(), consumed);
    if (!parsed) {
        return fail_case("decode appendOpMsgWithDatabase payload failed: " +
                        parsed.error().message());
    }
    if (parsed->header.request_id != 101) {
        return fail_case("appendOpMsgWithDatabase request_id mismatch");
    }
    if (parsed->body.get_int32("ping") != 1) {
        return fail_case("appendOpMsgWithDatabase ping mismatch");
    }
    if (parsed->body.get_string("$db") != "admin") {
        return fail_case("appendOpMsgWithDatabase missing injected $db");
    }

    MongoDocument ping_with_db;
    ping_with_db.append("ping", int32_t(1));
    ping_with_db.append("$db", "custom_db");
    encoded.clear();
    appended = MongoProtocol::append_op_msg_with_database(encoded, 102, ping_with_db, "admin");
    if (!appended) {
        return fail_case("appendOpMsgWithDatabase(with $db) failed: " + appended.error());
    }

    consumed = 0;
    parsed = MongoProtocol::extract_message(encoded.data(), encoded.size(), consumed);
    if (!parsed) {
        return fail_case("decode appendOpMsgWithDatabase(with $db) payload failed: " +
                        parsed.error().message());
    }
    if (parsed->body.get_string("$db") != "custom_db") {
        return fail_case("appendOpMsgWithDatabase should keep existing $db");
    }

    std::cout << "  PASSED" << std::endl;
    return true;
}

bool recv_exact_bytes(int fd, char* dst, size_t n)
{
    size_t got = 0;
    while (got < n) {
        const ssize_t r = ::recv(fd, dst + got, n - got, 0);
        if (r <= 0) {
            return false;
        }
        got += static_cast<size_t>(r);
    }
    return true;
}

bool send_all_bytes(int fd, const std::string& data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

galay::kernel::Task<bool> check_crud_wire_protocol(galay::kernel::IOScheduler* scheduler, uint16_t port)
{
    AsyncMongoClient client(scheduler);
    auto conn = co_await client.connect("127.0.0.1", port, "app");
    if (!conn || !*conn || !**conn) {
        co_return false;
    }

    // Validation guards (must fail locally without hitting the wire).
    auto empty_ins = co_await client.insert_many("app", "users", {});
    auto bad_cursor = co_await client.get_more("app", "users", 0);
    auto empty_kill = co_await client.kill_cursors("app", "users", {});
    if ((empty_ins && empty_ins->has_value()) ||
        (bad_cursor && bad_cursor->has_value()) ||
        (empty_kill && empty_kill->has_value())) {
        if (auto closed = co_await client.close(); !closed && !client.is_closed()) {
            co_return false;
        }
        co_return false;
    }

    MongoDocument doc1;
    doc1.append("name", "alice");
    auto r1 = co_await client.insert_one("app", "users", std::move(doc1));

    std::vector<MongoDocument> docs;
    MongoDocument doc2;
    doc2.append("name", "bob");
    MongoDocument doc3;
    doc3.append("name", "carol");
    docs.push_back(std::move(doc2));
    docs.push_back(std::move(doc3));
    auto r2 = co_await client.insert_many("app", "users", std::move(docs), false);

    MongoDocument filter1;
    filter1.append("name", "alice");
    MongoDocument proj1;
    proj1.append("name", int32_t(1));
    auto r3 = co_await client.find_one("app", "users", std::move(filter1), std::move(proj1));

    MongoDocument filter2;
    filter2.append("active", true);
    MongoFindOptions opts;
    opts.sort.append("name", int32_t(1));
    opts.limit = 10;
    opts.skip = 2;
    opts.batch_size = 5;
    auto r4 = co_await client.find("app", "users", std::move(filter2), std::move(opts));

    MongoDocument uq1, uu1;
    uq1.append("name", "alice");
    uu1.append("$set", MongoDocument{});
    auto r5 = co_await client.update_one("app", "users", std::move(uq1), std::move(uu1), true);

    MongoDocument uq2, uu2;
    uq2.append("active", false);
    uu2.append("$set", MongoDocument{});
    auto r6 = co_await client.update_many("app", "users", std::move(uq2), std::move(uu2), false);

    MongoDocument dq1;
    dq1.append("name", "bob");
    auto r7 = co_await client.delete_one("app", "users", std::move(dq1));

    MongoDocument dq2;
    dq2.append("active", false);
    auto r8 = co_await client.delete_many("app", "users", std::move(dq2));

    auto r9 = co_await client.get_more("app", "users", int64_t(777), int32_t(50));
    auto r10 = co_await client.kill_cursors("app", "users", std::vector<int64_t>{777, 888});

    auto closed = co_await client.close();
    auto ok_cmd = [](const auto& res) {
        return res.has_value() && res->has_value();
    };
    co_return (closed.has_value() || client.is_closed()) &&
              ok_cmd(r1) && ok_cmd(r2) && ok_cmd(r3) && ok_cmd(r4) &&
              ok_cmd(r5) && ok_cmd(r6) && ok_cmd(r7) && ok_cmd(r8) &&
              ok_cmd(r9) && ok_cmd(r10);
}

bool test_async_crud_and_cursors_wire_protocol()
{
    std::cout << "Testing AsyncMongoClient CRUD and cursor wire protocol..." << std::endl;

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        return fail_case("socket failed");
    }
    int opt = 1;
    if (::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        ::close(listen_fd);
        return fail_case("setsockopt failed");
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd, 1) != 0) {
        ::close(listen_fd);
        return fail_case("bind/listen failed");
    }
    socklen_t addr_len = sizeof(addr);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        ::close(listen_fd);
        return fail_case("getsockname failed");
    }
    const uint16_t port = ntohs(addr.sin_port);

    std::vector<MongoDocument> captured_commands;
    bool server_ok = true;
    std::thread server_thread([&] {
        int conn_fd = ::accept(listen_fd, nullptr, nullptr);
        if (conn_fd < 0) {
            server_ok = false;
            return;
        }
        // Expect 1 hello handshake + 10 CRUD/cursor commands = 11 OP_MSG frames.
        for (int i = 0; i < 11; ++i) {
            char len_buf[4]{};
            if (!recv_exact_bytes(conn_fd, len_buf, 4)) {
                server_ok = false;
                break;
            }
            int32_t msg_len = 0;
            std::memcpy(&msg_len, len_buf, 4);
            if (msg_len < 16 || msg_len > 1024 * 1024) {
                server_ok = false;
                break;
            }
            std::string frame(static_cast<size_t>(msg_len), '\0');
            std::memcpy(frame.data(), len_buf, 4);
            if (!recv_exact_bytes(conn_fd, frame.data() + 4, static_cast<size_t>(msg_len - 4))) {
                server_ok = false;
                break;
            }
            auto decoded = MongoProtocol::decode_message(frame.data(), frame.size());
            if (!decoded) {
                server_ok = false;
                break;
            }
            if (i > 0) {
                captured_commands.push_back(std::move(decoded->body));
            }

            MongoDocument reply_doc;
            reply_doc.append("ok", 1.0);
            std::string reply_wire;
            auto enc = MongoProtocol::append_op_msg(reply_wire, 1000 + i, reply_doc);
            if (!enc || reply_wire.size() < 12) {
                server_ok = false;
                break;
            }
            const int32_t response_to = decoded->header.request_id;
            std::memcpy(reply_wire.data() + 8, &response_to, sizeof(response_to));
            if (!send_all_bytes(conn_fd, reply_wire)) {
                server_ok = false;
                break;
            }
        }
        ::close(conn_fd);
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    if (!runtime.start()) {
        ::close(listen_fd);
        server_thread.join();
        return fail_case("runtime start failed");
    }
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(check_crud_wire_protocol(scheduler, port));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    ::close(listen_fd);
    server_thread.join();

    if (!client_ok || !server_ok || captured_commands.size() != 10) {
        return fail_case("async CRUD/cursor roundtrip failed");
    }
    if (captured_commands[0].get_string("insert") != "users" ||
        captured_commands[0].find("documents")->to_array().size() != 1) {
        return fail_case("insert_one command mismatch");
    }
    if (captured_commands[1].get_string("insert") != "users" ||
        captured_commands[1].find("documents")->to_array().size() != 2 ||
        captured_commands[1].get_bool("ordered", true)) {
        return fail_case("insert_many command mismatch");
    }
    if (captured_commands[2].get_string("find") != "users" ||
        captured_commands[2].get_int64("limit") != 1 ||
        captured_commands[2].find("projection") == nullptr) {
        return fail_case("find_one command mismatch");
    }
    if (captured_commands[3].get_string("find") != "users" ||
        captured_commands[3].get_int64("limit") != 10 ||
        captured_commands[3].get_int64("skip") != 2 ||
        captured_commands[3].get_int32("batchSize") != 5 ||
        captured_commands[3].find("sort") == nullptr) {
        return fail_case("find options command mismatch");
    }
    const auto& u1_item = captured_commands[4].find("updates")->to_array().values()[0].to_document();
    const auto& u2_item = captured_commands[5].find("updates")->to_array().values()[0].to_document();
    if (u1_item.get_bool("multi", true) || !u1_item.get_bool("upsert", false) ||
        !u2_item.get_bool("multi", false) || u2_item.get_bool("upsert", true)) {
        return fail_case("update_one/update_many command mismatch");
    }
    const auto& d1_item = captured_commands[6].find("deletes")->to_array().values()[0].to_document();
    const auto& d2_item = captured_commands[7].find("deletes")->to_array().values()[0].to_document();
    if (d1_item.get_int32("limit") != 1 || d2_item.get_int32("limit") != 0) {
        return fail_case("delete_one/delete_many command mismatch");
    }
    if (captured_commands[8].get_int64("getMore") != 777 ||
        captured_commands[8].get_string("collection") != "users" ||
        captured_commands[8].get_int32("batchSize") != 50) {
        return fail_case("get_more command mismatch");
    }
    if (captured_commands[9].get_string("killCursors") != "users" ||
        captured_commands[9].find("cursors")->to_array().size() != 2 ||
        captured_commands[9].find("cursors")->to_array().values()[1].to_int64() != 888) {
        return fail_case("kill_cursors command mismatch");
    }

    std::cout << "  PASSED" << std::endl;
    return true;
}

galay::kernel::Task<bool> run_queued_pipeline_after_destroy(
    AsyncMongoClient* client,
    std::atomic<bool>* task_created,
    std::atomic<bool>* done,
    std::atomic<bool>* ok)
{
    MongoPipelineAwaitable pipe_task = [&]() {
        std::vector<MongoDocument> temp_cmds;
        MongoDocument c1;
        c1.append("queuedCmd", "first_snapshot");
        MongoDocument c2;
        c2.append("queuedCmd", "second_snapshot");
        temp_cmds.push_back(std::move(c1));
        temp_cmds.push_back(std::move(c2));
        auto task = client->pipeline("app", temp_cmds);
        // Mutate and destroy caller storage before co_await (and while op_mutex is held).
        temp_cmds[0].set("queuedCmd", "corrupted_1");
        temp_cmds[1].set("queuedCmd", "corrupted_2");
        temp_cmds.clear();
        return task;
    }();
    task_created->store(true, std::memory_order_release);

    auto res = co_await std::move(pipe_task);
    const bool passed = res.has_value() && res->has_value() && res->value().size() == 2 &&
                        res->value()[0].ok() && res->value()[1].ok();
    ok->store(passed, std::memory_order_release);
    done->store(true, std::memory_order_release);
    co_return passed;
}

galay::kernel::Task<bool> check_pipeline_lifetime_and_reserve_cap(
    galay::kernel::IOScheduler* scheduler,
    uint16_t port)
{
    auto client = AsyncMongoClientBuilder()
        .scheduler(scheduler)
        .pipeline_reserve_per_command(std::numeric_limits<size_t>::max())
        .build();
    auto conn = co_await client.connect("127.0.0.1", port, "app");
    if (!conn || !*conn || !**conn) {
        co_return false;
    }

    // 1) Create pipeline task, mutate + clear + destroy builder before co_await.
    MongoPipelineAwaitable immediate_pipe = [&]() {
        MongoCommandBuilder builder;
        MongoDocument d1;
        d1.append("snap", "alpha");
        MongoDocument d2;
        d2.append("snap", "beta");
        builder.append(std::move(d1));
        builder.append(std::move(d2));
        auto task = client.pipeline("app", builder.commands());
        builder.clear();
        MongoDocument d3;
        d3.append("snap", "poison");
        builder.append(std::move(d3));
        builder.clear();
        return task;
    }();

    auto r1 = co_await std::move(immediate_pipe);
    if (!r1 || !*r1 || r1->value().size() != 2 ||
        !r1->value()[0].ok() || !r1->value()[1].ok()) {
        (void)co_await client.close();
        co_return false;
    }

    // 2) Hold op_mutex via an in-flight command while queueing a pipeline whose
    //    source vector is destroyed before op_mutex is acquired.
    std::atomic<bool> queued_created{false};
    std::atomic<bool> queued_done{false};
    std::atomic<bool> queued_ok{false};

    MongoDocument hold_cmd;
    hold_cmd.append("holdOp", int32_t(1));
    auto hold_task = client.command("app", std::move(hold_cmd));
    galay::kernel::schedule_task(
        scheduler,
        run_queued_pipeline_after_destroy(&client, &queued_created, &queued_done, &queued_ok));

    auto hold_res = co_await std::move(hold_task);
    if (!hold_res || !*hold_res) {
        (void)co_await client.close();
        co_return false;
    }

    // Yield via a follow-up ping serialized behind the queued pipeline.
    auto tail_ping = co_await client.ping("app");
    auto closed = co_await client.close();
    co_return queued_created.load(std::memory_order_acquire) &&
              queued_done.load(std::memory_order_acquire) &&
              queued_ok.load(std::memory_order_acquire) &&
              tail_ping.has_value() && tail_ping->has_value() &&
              (closed.has_value() || client.is_closed());
}

bool test_pipeline_lifetime_overflow_and_request_id_wrap()
{
    std::cout << "Testing pipeline span lifetime, reserve cap, and request_id wrap..." << std::endl;

    // [MONGO-R1-13 / MONGO-R1-17] Overflow-safe reserve_per_command & INT32_MAX request_id wrap
    {
        MongoCommandBuilder builder;
        builder.append_ping();
        builder.append_ping();
        auto encoded = builder.encode_pipeline(
            "admin",
            std::numeric_limits<int32_t>::max(),
            std::numeric_limits<size_t>::max());
        if (!encoded) {
            return fail_case("encode_pipeline with max reserve_per_command failed: " +
                             encoded.error());
        }
        size_t c1 = 0;
        auto m1 = MongoProtocol::extract_message(encoded->data(), encoded->size(), c1);
        if (!m1 || m1->header.request_id != std::numeric_limits<int32_t>::max()) {
            return fail_case("first wrapped request_id must be INT32_MAX");
        }
        size_t c2 = 0;
        auto m2 = MongoProtocol::extract_message(
            encoded->data() + c1, encoded->size() - c1, c2);
        if (!m2 || m2->header.request_id != 1 || c1 + c2 != encoded->size()) {
            return fail_case("second wrapped request_id must wrap to 1");
        }
    }

    // [MONGO-R1-01 / MONGO-R1-13] Loopback mock server verifying deep-copied pipeline commands
    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        return fail_case("socket failed");
    }
    int opt = 1;
    if (::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        ::close(listen_fd);
        return fail_case("setsockopt failed");
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd, 1) != 0) {
        ::close(listen_fd);
        return fail_case("bind/listen failed");
    }
    socklen_t addr_len = sizeof(addr);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
        ::close(listen_fd);
        return fail_case("getsockname failed");
    }
    const uint16_t port = ntohs(addr.sin_port);

    std::vector<MongoDocument> received_cmds;
    bool server_ok = true;
    std::thread server_thread([&] {
        int conn_fd = ::accept(listen_fd, nullptr, nullptr);
        if (conn_fd < 0) {
            server_ok = false;
            return;
        }
        // 1 hello + 2 immediate pipeline + 1 holdOp + 2 queued pipeline + 1 tail ping = 7 frames
        for (int i = 0; i < 7; ++i) {
            char len_buf[4]{};
            if (!recv_exact_bytes(conn_fd, len_buf, 4)) {
                server_ok = false;
                break;
            }
            int32_t msg_len = 0;
            std::memcpy(&msg_len, len_buf, 4);
            if (msg_len < 16 || msg_len > 1024 * 1024) {
                server_ok = false;
                break;
            }
            std::string frame(static_cast<size_t>(msg_len), '\0');
            std::memcpy(frame.data(), len_buf, 4);
            if (!recv_exact_bytes(conn_fd, frame.data() + 4, static_cast<size_t>(msg_len - 4))) {
                server_ok = false;
                break;
            }
            auto decoded = MongoProtocol::decode_message(frame.data(), frame.size());
            if (!decoded) {
                server_ok = false;
                break;
            }
            if (i > 0) {
                received_cmds.push_back(decoded->body.clone());
            }
            if (decoded->body.has("holdOp")) {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }

            MongoDocument reply_doc;
            reply_doc.append("ok", 1.0);
            std::string reply_wire;
            auto enc = MongoProtocol::append_op_msg(reply_wire, 2000 + i, reply_doc);
            if (!enc || reply_wire.size() < 12) {
                server_ok = false;
                break;
            }
            const int32_t response_to = decoded->header.request_id;
            std::memcpy(reply_wire.data() + 8, &response_to, sizeof(response_to));
            if (!send_all_bytes(conn_fd, reply_wire)) {
                server_ok = false;
                break;
            }
        }
        ::close(conn_fd);
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    if (!runtime.start()) {
        ::close(listen_fd);
        server_thread.join();
        return fail_case("runtime start failed");
    }
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(check_pipeline_lifetime_and_reserve_cap(scheduler, port));
    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    ::close(listen_fd);
    server_thread.join();

    if (!client_ok || !server_ok || received_cmds.size() != 6) {
        return fail_case("pipeline lifetime test roundtrip failed");
    }
    if (received_cmds[0].get_string("snap") != "alpha" ||
        received_cmds[1].get_string("snap") != "beta" ||
        !received_cmds[2].has("holdOp") ||
        received_cmds[3].get_string("queuedCmd") != "first_snapshot" ||
        received_cmds[4].get_string("queuedCmd") != "second_snapshot") {
        return fail_case("pipeline command snapshots did not survive caller mutation/destruction");
    }

    std::cout << "  PASSED" << std::endl;
    return true;
}

} // namespace

int main()
{
    std::cout << "=== T8: Mongo Protocol Builder Tests ===" << std::endl;
    if (!test_builder_pipeline_encode()) {
        return 1;
    }
    if (!test_append_op_msg_with_database()) {
        return 1;
    }
    if (!test_async_crud_and_cursors_wire_protocol()) {
        return 1;
    }
    if (!test_pipeline_lifetime_overflow_and_request_id_wrap()) {
        return 1;
    }
    std::cout << "\nAll protocol builder tests PASSED!" << std::endl;
    return 0;
}
