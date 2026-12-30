/**
 * @file t18_ringio.cc
 * @brief 用途：验证 `RingBuffer` 与网络 IO 组合使用时的数据读写闭环。
 * 关键覆盖点：环形缓冲区读写、`iovec` 借用接口、与 Socket IO 的集成路径。
 * 通过条件：缓冲区内容与网络收发结果一致，测试返回 0。
 */

#include <iostream>
#include <array>
#include <cstring>
#include <cassert>
#include <atomic>
#include <galay/cpp/galay-kernel/async/async_tcp.h>
#include <galay/cpp/galay-kernel/common/buffer.h>
#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/task.h>
#include "test/cpp/common/stdout_log.h"

#ifdef USE_KQUEUE
#include <galay/cpp/galay-kernel/core/kqueue_scheduler.h>
#endif

#ifdef USE_EPOLL
#include <galay/cpp/galay-kernel/core/epoll_scheduler.h>
#endif

#ifdef USE_IOURING
#include <galay/cpp/galay-kernel/core/uring_scheduler.h>
#endif

using namespace galay::async;
using namespace galay::kernel;

using DefaultRingBuffer = RingBuffer<galay::utils::RingBufferBackendStrategy::Mmap, std::dynamic_extent>;
using VectorRingBuffer =
    RingBuffer<galay::utils::RingBufferBackendStrategy::Vector,
               std::dynamic_extent>;

std::atomic<uint16_t> g_server_port{0};
std::atomic<bool> g_test_passed{false};

// ============ 单元测试 ============

template<galay::utils::RingBufferBackendStrategy Strategy>
std::string collect_readable(const RingBuffer<Strategy, std::dynamic_extent>& buffer) {
    std::array<struct iovec, 2> iovecs{};
    const size_t count = buffer.get_read_iovecs(iovecs);
    std::string collected;
    for (size_t i = 0; i < count; ++i) {
        const auto& iov = iovecs[i];
        collected.append(static_cast<const char*>(iov.iov_base), iov.iov_len);
    }
    return collected;
}

void test_basic_operations() {
    LogInfo("=== Test: Basic Operations ===");

    VectorRingBuffer buf(100);
    assert(buf.capacity() == 100);
    assert(buf.readable() == 0);
    assert(buf.writable() == 100);
    assert(buf.empty());
    assert(!buf.full());

    // 写入数据
    const char* data = "Hello World";
    size_t written = buf.try_write_batch(data, strlen(data));
    assert(written == 11);
    assert(buf.readable() == 11);
    assert(buf.writable() == 89);

    // 消费部分数据
    buf.consume(6);
    assert(buf.readable() == 5);

    // 清空
    buf.clear();
    assert(buf.empty());
    assert(buf.readable() == 0);

    LogInfo("Test: Basic Operations PASSED");
}

void test_wrap_around() {
    LogInfo("=== Test: Wrap Around ===");

    VectorRingBuffer buf(20);

    // 写入15字节
    assert(buf.try_write_batch("123456789012345", 15) == 15);
    assert(buf.readable() == 15);

    // 消费10字节，readIndex=10, writeIndex=15, size=5
    buf.consume(10);
    assert(buf.readable() == 5);

    // 再写入10字节，会环绕
    // writeIndex: 15 -> 20 -> 0 -> 5
    // 数据布局: [10,15)="12345", [15,20)="ABCDE", [0,5)="FGHIJ"
    assert(buf.try_write_batch("ABCDEFGHIJ", 10) == 10);
    assert(buf.readable() == 15);

    // 验证 get_read_iovecs 返回两段
    std::array<struct iovec, 2> readIovecs{};
    const size_t readCount = buf.get_read_iovecs(readIovecs);
    assert(readCount == 2);

    // 第一段: [10, 20) = "12345ABCDE" (10字节)
    assert(readIovecs[0].iov_len == 10);
    assert(std::memcmp(readIovecs[0].iov_base, "12345ABCDE", 10) == 0);

    // 第二段: [0, 5) = "FGHIJ" (5字节)
    assert(readIovecs[1].iov_len == 5);
    assert(std::memcmp(readIovecs[1].iov_base, "FGHIJ", 5) == 0);

    LogInfo("Test: Wrap Around PASSED");
}

void test_get_write_iovecs() {
    LogInfo("=== Test: getWriteIovecs ===");

    VectorRingBuffer buf(20);

    // 空缓冲区，应该返回一段 [0, 20)
    std::array<struct iovec, 2> iovecs1{};
    const size_t iovecs1Count = buf.get_write_iovecs(iovecs1);
    assert(iovecs1Count == 1);
    assert(iovecs1[0].iov_len == 20);

    // 写入10字节
    assert(buf.try_write_batch("0123456789", 10) == 10);

    // 应该返回一段 [10, 20)
    std::array<struct iovec, 2> iovecs2{};
    const size_t iovecs2Count = buf.get_write_iovecs(iovecs2);
    assert(iovecs2Count == 1);
    assert(iovecs2[0].iov_len == 10);

    // 消费5字节，readIndex=5
    buf.consume(5);

    // 应该返回两段 [10, 20) 和 [0, 5)
    std::array<struct iovec, 2> iovecs3{};
    const size_t iovecs3Count = buf.get_write_iovecs(iovecs3);
    assert(iovecs3Count == 2);
    assert(iovecs3[0].iov_len == 10);
    assert(iovecs3[1].iov_len == 5);

    LogInfo("Test: getWriteIovecs PASSED");
}

void test_get_read_iovecs() {
    LogInfo("=== Test: getReadIovecs ===");

    VectorRingBuffer buf(20);

    // 空缓冲区
    std::array<struct iovec, 2> iovecs1{};
    const size_t iovecs1Count = buf.get_read_iovecs(iovecs1);
    assert(iovecs1Count == 0);

    // 写入数据（连续）
    assert(buf.try_write_batch("Hello", 5) == 5);
    std::array<struct iovec, 2> iovecs2{};
    const size_t iovecs2Count = buf.get_read_iovecs(iovecs2);
    assert(iovecs2Count == 1);
    assert(iovecs2[0].iov_len == 5);

    // 制造环绕情况
    buf.consume(5);
    assert(buf.try_write_batch("12345678901234567890", 20) == 20); // 写满
    buf.consume(15); // 消费15字节
    assert(buf.try_write_batch("ABCDE", 5) == 5); // 环绕写入

    std::array<struct iovec, 2> iovecs3{};
    const size_t iovecs3Count = buf.get_read_iovecs(iovecs3);
    assert(iovecs3Count == 2);

    LogInfo("Test: getReadIovecs PASSED");
}

void test_full_and_empty() {
    LogInfo("=== Test: Full and Empty ===");

    VectorRingBuffer buf(10);

    assert(buf.empty());
    assert(!buf.full());

    assert(buf.try_write_batch("1234567890", 10) == 10);
    assert(!buf.empty());
    assert(buf.full());
    assert(buf.writable() == 0);

    // 满时 get_write_iovecs 应该返回空
    std::array<struct iovec, 2> iovecs{};
    const size_t iovecCount = buf.get_write_iovecs(iovecs);
    assert(iovecCount == 0);

    buf.consume(10);
    assert(buf.empty());
    assert(!buf.full());

    LogInfo("Test: Full and Empty PASSED");
}

void test_move_semantics() {
    LogInfo("=== Test: Move Semantics ===");

    VectorRingBuffer buf1(100);
    assert(buf1.try_write_batch("Test Data", 9) == 9);

    // 移动构造
    VectorRingBuffer buf2(std::move(buf1));
    assert(buf2.readable() == 9);
    assert(buf2.capacity() == 100);

    // 移动赋值
    VectorRingBuffer buf3(50);
    buf3 = std::move(buf2);
    assert(buf3.readable() == 9);
    assert(buf3.capacity() == 100);

    LogInfo("Test: Move Semantics PASSED");
}

// ============ 集成测试（网络 IO）============

// 服务器协程 - 使用 RingBuffer + readv 接收数据
Task<void> ring_buffer_server([[maybe_unused]] IOScheduler* scheduler) {
    LogInfo("[Server] Starting...");
    AsyncTcpSocket listener;

    auto optionResult = listener.option().handle_reuse_addr();
    if (!optionResult) {
        LogError("[Server] Failed to enable reuse addr: {}", optionResult.error().message());
        co_return;
    }
    optionResult = listener.option().handle_non_block();
    if (!optionResult) {
        LogError("[Server] Failed to enable non-block: {}", optionResult.error().message());
        co_return;
    }

    Host bindHost(IPType::IPV4, "127.0.0.1", 0);
    auto bindResult = listener.bind(bindHost);
    if (!bindResult) {
        LogError("[Server] Failed to bind: {}", bindResult.error().message());
        co_return;
    }

    auto listenResult = listener.listen(128);
    if (!listenResult) {
        LogError("[Server] Failed to listen: {}", listenResult.error().message());
        co_return;
    }

    const auto address = listener.local_addr();
    if (!address) {
        LogError("[Server] local_addr failed: {}", address.error().message());
        co_return;
    }
    g_server_port.store(address->port(), std::memory_order_release);

    Host clientHost;
    auto acceptResult = co_await listener.accept(&clientHost);
    if (!acceptResult) {
        LogError("[Server] Failed to accept: {}", acceptResult.error().message());
        co_return;
    }

    LogInfo("[Server] Client connected from {}:{}", clientHost.ip(), clientHost.port());

    AsyncTcpSocket client(acceptResult.value());
    optionResult = client.option().handle_non_block();
    if (!optionResult) {
        LogError("[Server] Failed to enable client non-block: {}", optionResult.error().message());
        co_await client.close();
        co_await listener.close();
        co_return;
    }

    // 使用 RingBuffer 接收数据
    DefaultRingBuffer recvBuffer(1024);
    std::array<struct iovec, 2> recvWriteIovecs{};
    std::array<struct iovec, 2> sendReadIovecs{};

    // 获取可写 iovec 用于 readv
    size_t recvWriteCount = recvBuffer.get_write_iovecs(recvWriteIovecs);
    LogInfo("[Server] Prepared {} iovecs for readv", recvWriteCount);

    auto readvResult = co_await client.readv(recvWriteIovecs, recvWriteCount);
    if (!readvResult) {
        LogError("[Server] readv failed: {}", readvResult.error().message());
        co_await client.close();
        co_await listener.close();
        co_return;
    }

    size_t bytesRead = readvResult.value();
    recvBuffer.produce(bytesRead);
    LogInfo("[Server] readv received {} bytes, readable: {}", bytesRead, recvBuffer.readable());

    // 获取可读数据验证
    const std::string received = collect_readable(recvBuffer);
    LogInfo("[Server] Received data: '{}'", received);

    bool dataOk = (received.find("Hello from RingBuffer client!") != std::string::npos);
    if (dataOk) {
        LogInfo("[Server] Data verification PASSED!");
        g_test_passed = true;
    } else {
        LogError("[Server] Data verification FAILED!");
    }

    // 使用 RingBuffer + writev 发送响应
    DefaultRingBuffer sendBuffer(1024);
    std::string response = "Response: " + received + " [echoed]";
    const size_t prepared =
        sendBuffer.try_write_batch(response.data(), response.size());
    if (prepared != response.size()) {
        LogError("[Server] Response does not fit RingBuffer");
        co_await client.close();
        co_await listener.close();
        co_return;
    }

    LogInfo("[Server] Sending {} bytes via writev", sendBuffer.readable());

    size_t sendReadCount = sendBuffer.get_read_iovecs(sendReadIovecs);
    if (sendReadCount != 0) {
        auto writevResult = co_await client.writev(sendReadIovecs, sendReadCount);
        if (!writevResult) {
            LogError("[Server] writev failed: {}", writevResult.error().message());
        } else {
            sendBuffer.consume(writevResult.value());
            LogInfo("[Server] writev sent {} bytes", writevResult.value());
        }
    }

    co_await client.close();
    co_await listener.close();
    LogInfo("[Server] Stopped");
    co_return;
}

// 客户端协程 - 使用 RingBuffer + writev 发送数据
Task<void> ring_buffer_client([[maybe_unused]] IOScheduler* scheduler) {
    // 等待服务器就绪
    auto port = g_server_port.load(std::memory_order_acquire);
    while (port == 0) {
        co_await galay::kernel::sleep(std::chrono::milliseconds(10));
        port = g_server_port.load(std::memory_order_acquire);
    }

    LogInfo("[Client] Starting...");
    AsyncTcpSocket client;
    auto optionResult = client.option().handle_non_block();
    if (!optionResult) {
        LogError("[Client] Failed to enable non-block: {}", optionResult.error().message());
        co_return;
    }

    Host serverHost(IPType::IPV4, "127.0.0.1", port);
    auto connectResult = co_await client.connect(serverHost);
    if (!connectResult) {
        LogError("[Client] Failed to connect: {}", connectResult.error().message());
        co_return;
    }

    LogInfo("[Client] Connected to server");

    // 使用 RingBuffer 准备发送数据
    DefaultRingBuffer sendBuffer(1024);
    const char* msg = "Hello from RingBuffer client!";
    const size_t prepared = sendBuffer.try_write_batch(msg, strlen(msg));
    if (prepared != strlen(msg)) {
        LogError("[Client] Request does not fit RingBuffer");
        co_await client.close();
        co_return;
    }
    std::array<struct iovec, 2> sendReadIovecs{};
    std::array<struct iovec, 2> recvWriteIovecs{};

    LogInfo("[Client] Sending {} bytes via writev", sendBuffer.readable());

    // 使用 writev 发送
    size_t sendReadCount = sendBuffer.get_read_iovecs(sendReadIovecs);
    auto writevResult = co_await client.writev(sendReadIovecs, sendReadCount);
    if (!writevResult) {
        LogError("[Client] writev failed: {}", writevResult.error().message());
        co_await client.close();
        co_return;
    }

    sendBuffer.consume(writevResult.value());
    LogInfo("[Client] writev sent {} bytes", writevResult.value());

    // 使用 RingBuffer + readv 接收响应
    DefaultRingBuffer recvBuffer(1024);

    size_t recvWriteCount = recvBuffer.get_write_iovecs(recvWriteIovecs);
    auto readvResult = co_await client.readv(recvWriteIovecs, recvWriteCount);
    if (!readvResult) {
        LogError("[Client] readv failed: {}", readvResult.error().message());
    } else {
        recvBuffer.produce(readvResult.value());

        // 读取响应内容
        const std::string response = collect_readable(recvBuffer);
        LogInfo("[Client] Received {} bytes: '{}'", recvBuffer.readable(), response);
    }

    co_await client.close();
    LogInfo("[Client] Stopped");
    co_return;
}

int main() {
    LogInfo("=== RingBuffer Unit Tests ===");

    // 运行单元测试
    test_basic_operations();
    test_wrap_around();
    test_get_write_iovecs();
    test_get_read_iovecs();
    test_full_and_empty();
    test_move_semantics();

    LogInfo("=== All Unit Tests PASSED ===");
    LogInfo("");
    LogInfo("=== RingBuffer + readv/writev Integration Test ===");

#ifdef USE_KQUEUE
    LogInfo("Using KqueueScheduler (macOS)");
    KqueueScheduler scheduler;
#elif defined(USE_EPOLL)
    LogInfo("Using EpollScheduler (Linux)");
    EpollScheduler scheduler;
#elif defined(USE_IOURING)
    LogInfo("Using IOUringScheduler (Linux io_uring)");
    IOUringScheduler scheduler;
#else
    LogWarn("No supported scheduler available, skipping integration test");
    return 0;
#endif

    scheduler.start();

    if (!schedule_task(scheduler, ring_buffer_server(&scheduler)) ||
        !schedule_task(scheduler, ring_buffer_client(&scheduler))) {
        LogError("Failed to schedule RingBuffer server/client task");
        scheduler.stop();
        return 1;
    }

    // 等待测试完成
    std::this_thread::sleep_for(std::chrono::seconds(3));

    scheduler.stop();

    if (g_test_passed) {
        LogInfo("=== ALL TESTS PASSED ===");
        return 0;
    } else {
        LogError("=== INTEGRATION TEST FAILED ===");
        return 1;
    }
}
