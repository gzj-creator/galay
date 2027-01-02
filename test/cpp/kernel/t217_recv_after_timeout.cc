/**
 * @file t217_recv_after_timeout.cc
 * @brief 验证 recv().timeout() 超时后，同一 socket 上的下一次 recv 能及时收到后续数据。
 *
 * @details io_uring 修复前：超时路径取消了持久 multishot recv，但 add_recv() 仍认为它已挂载，
 * 不再提交新请求；取消产生的终止 CQE 到达时只清掉挂载标记，不为正在等待的 recv 重挂。
 * 之后的数据不再产生 CQE，第二次 recv 一直挂起到自己的超时（无超时则永远挂起）。
 */
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <chrono>
#include <iostream>
#include <sys/socket.h>

using namespace galay::kernel;
using namespace galay::async;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

Task<void> delayed_ping_writer(AsyncTcpSocket* w)
{
    co_await sleep(5ms);
    (void)co_await w->send("ping", 4);
}

Task<bool> recv_after_timeout(Runtime* runtime)
{
    int fds[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        std::cerr << "[T217] socketpair failed\n";
        co_return false;
    }
    AsyncTcpSocket reader(GHandle{.fd = fds[0]});
    AsyncTcpSocket writer(GHandle{.fd = fds[1]});
    if (!reader.option().handle_non_block() || !writer.option().handle_non_block()) {
        std::cerr << "[T217] failed to set non-blocking\n";
        co_return false;
    }

    bool ok = true;
    char buf[16]{};
    for (int round = 0; round < 3 && ok; ++round) {
        auto timed_out = co_await reader.recv(buf, sizeof(buf)).timeout(10ms);
        if (timed_out || !IOError::contains(timed_out.error().code(), kTimeout)) {
            std::cerr << "[T217] round " << round << ": expected kTimeout on empty socket\n";
            ok = false;
            break;
        }

        auto writer_handle = runtime->spawn_io(delayed_ping_writer(&writer));
        if (!writer_handle) {
            std::cerr << "[T217] failed to spawn writer\n";
            ok = false;
            break;
        }

        // 数据约 5ms 后到达；2s 超时只作看门狗，修复前会一直等到它触发。
        const auto start = Clock::now();
        auto received = co_await reader.recv(buf, 4).timeout(2000ms);
        const auto waited = Clock::now() - start;
        (void)co_await *writer_handle;
        if (!received || *received != 4) {
            std::cerr << "[T217] round " << round << ": recv after timeout failed: "
                      << (received ? "short read" : received.error().message()) << '\n';
            ok = false;
        } else if (waited > 500ms) {
            std::cerr << "[T217] round " << round << ": recv after timeout took "
                      << std::chrono::duration_cast<std::chrono::milliseconds>(waited).count()
                      << "ms\n";
            ok = false;
        }
    }

    (void)co_await reader.close();
    (void)co_await writer.close();
    co_return ok;
}

} // namespace

int main()
{
    Runtime runtime = RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!runtime.start()) {
        return 1;
    }
    auto ok = runtime.block_on_io(recv_after_timeout(&runtime));
    runtime.stop();
    if (!ok || !*ok) {
        return 1;
    }
    std::cout << "T217-RecvAfterTimeout PASS\n";
    return 0;
}
