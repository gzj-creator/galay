/**
 * @file T41-H2CloseTcpTeardown.cc
 * @brief HTTP/2 close path should stay in transport teardown scope
 */

#include "../common/test_socket.h"
#include <galay/cpp/galay-http2/kernel/http2_conn.h>
#include <galay/cpp/galay-http2/kernel/stream_manager.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <cerrno>
#include <chrono>
#include <iostream>
#include <sys/socket.h>
#include <unistd.h>

using namespace galay::http2;
using namespace galay::async;
using namespace galay::kernel;

int main() {
    std::cout << "[T41] Starting HTTP/2 close TCP teardown contract tests\n";

    auto check = [](bool cond, const char* msg) {
        if (!cond) {
            std::cerr << "[T41] CHECK FAILED: " << msg << "\n";
            return false;
        }
        return true;
    };

    static_assert(requires(Http2Conn* conn) {
        conn->initiate_close();
        { conn->is_closing() } -> std::same_as<bool>;
        { conn->is_goaway_sent() } -> std::same_as<bool>;
        { conn->is_goaway_received() } -> std::same_as<bool>;
        { conn->is_draining() } -> std::same_as<bool>;
    }, "Http2Conn close contract must expose close/protocol state queries");

    {
        std::cout << "[T41] Scenario 1: initiateClose() only marks closing and keeps protocol flags\n";

        AsyncTcpSocket socket(GHandle{-1});
        Http2Conn conn(std::move(socket));

        if (!check(!conn.is_closing(), "new conn should not be closing")) return 1;
        if (!check(!conn.is_goaway_sent(), "new conn should not have GOAWAY sent")) return 1;
        if (!check(!conn.is_goaway_received(), "new conn should not have GOAWAY received")) return 1;
        if (!check(!conn.is_draining(), "new conn should not be draining")) return 1;

        errno = 0;
        conn.initiate_close();

        if (!check(conn.is_closing(), "initiateClose() must set closing")) return 1;
        if (!check(!conn.is_goaway_sent(), "initiateClose() must not mark GOAWAY sent")) return 1;
        if (!check(!conn.is_goaway_received(), "initiateClose() must not mark GOAWAY received")) return 1;
        if (!check(!conn.is_draining(), "initiateClose() must not enter draining state")) return 1;
        if (!check(errno == 0, "initiateClose() should skip TCP shutdown when fd is invalid")) return 1;

        std::cout << "[T41] Scenario 1 PASS: close path stays in transport scope\n";
    }

    {
        std::cout << "[T41] Scenario 2: initiateClose() is idempotent on invalid fd\n";

        AsyncTcpSocket socket(GHandle{-1});
        Http2Conn conn(std::move(socket));

        errno = 0;
        conn.initiate_close();
        if (!check(errno == 0, "first initiateClose() should not touch errno for invalid fd")) return 1;

        errno = 0;
        conn.initiate_close();
        if (!check(errno == 0, "second initiateClose() should remain a no-op for invalid fd")) return 1;

        std::cout << "[T41] Scenario 2 PASS: repeated close initiation is safe\n";
    }

    {
        std::cout << "[T41] Scenario 3: R1-29 active_conn_mode shutdown exits promptly without 5000ms self-stall\n";

        Runtime rt = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!check(rt.start().has_value(), "Runtime start failed")) return 1;

        auto ok = rt.block_on_io([]() -> Task<bool> {
            int fds[2]{-1, -1};
            if (test_socket_pair(fds) != 0) {
                co_return false;
            }
            Http2Conn conn((AsyncTcpSocket(GHandle{fds[0]})));
            conn.runtime_config().graceful_shutdown_rtt = std::chrono::milliseconds(0);
            conn.runtime_config().graceful_shutdown_timeout = std::chrono::milliseconds(5000);
            conn.init_stream_manager();
            auto* mgr = conn.stream_manager();

            auto started = std::make_shared<AsyncWaiter<void>>();
            auto finished = std::make_shared<AsyncWaiter<void>>();
            const bool launched = co_await start_detached_task(
                [](Http2StreamManager* m,
                   std::shared_ptr<AsyncWaiter<void>> on_start,
                   std::shared_ptr<AsyncWaiter<void>> on_done) -> Task<void> {
                    co_await m->start([on_start](Http2ConnContext& ctx) -> Task<void> {
                        (void)on_start->notify();
                        while (auto batch = co_await ctx.get_active_streams(16)) {
                            (void)batch;
                        }
                        co_return;
                    });
                    (void)on_done->notify();
                }(mgr, started, finished));
            if (!launched) {
                ::close(fds[1]);
                (void)co_await conn.close();
                co_return false;
            }
            const auto wait_started = co_await started->wait().timeout(std::chrono::milliseconds(1000));
            if (!wait_started) {
                ::close(fds[1]);
                (void)co_await conn.close();
                co_await finished->wait();
                co_return false;
            }

            const auto t0 = std::chrono::steady_clock::now();
            const auto shut = co_await mgr->shutdown(Http2ErrorCode::kNoError);
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            const auto wait_finished = co_await finished->wait().timeout(std::chrono::milliseconds(1000));
            ::close(fds[1]);

            co_return shut.has_value() && wait_finished.has_value() && elapsed_ms < 500;
        }());
        rt.stop();
        if (!check(ok.has_value() && *ok, "active_conn_mode shutdown stalled or failed")) return 1;

        std::cout << "[T41] Scenario 3 PASS: active_conn_mode shutdown completed without self-stall\n";
    }

    std::cout << "[T41] All scenarios PASS\n";
    return 0;
}
