/**
 * @file t18_v2_http_client_listen.cc
 * @brief v2 HTTP client SSE listen lifecycle and independent request coverage.
 */

#include <galay/cpp/galay-kernel/common/sleep.hpp>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-mcp/v2/client/client.h>
#include <galay/cpp/galay-mcp/v2/server/http_server.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <thread>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;

uint16_t pick_port()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    if (::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1) {
        ::close(fd);
        return 0;
    }
    address.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return 0;
    }
    socklen_t length = sizeof(address);
    const bool ok = ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0;
    const auto port = static_cast<uint16_t>(ntohs(address.sin_port));
    ::close(fd);
    return ok ? port : 0;
}

galay::kernel::Task<void> run_listener(
    galay::mcp::v2::McpHttpClient* client,
    galay::mcp::v2::SubscriptionFilter filter,
    std::expected<galay::mcp::v2::SubscriptionFilter, galay::mcp::McpError>* listenResult,
    std::atomic<int>* callbacks,
    std::atomic<bool>* callbackOwned,
    std::atomic<bool>* listenerDone)
{
    co_await client->listen(
        std::move(filter),
        [callbacks, callbackOwned](std::string message) {
            callbackOwned->store(!message.empty(), std::memory_order_release);
            const auto count = callbacks->fetch_add(1, std::memory_order_acq_rel) + 1;
            return count < 2;
        },
        *listenResult);
    listenerDone->store(true, std::memory_order_release);
}

galay::kernel::Task<void> run_client_checks(
    galay::kernel::Runtime* runtime,
    galay::mcp::v2::McpHttpClient* client,
    std::expected<galay::mcp::v2::SubscriptionFilter, galay::mcp::McpError>* listenResult,
    std::atomic<int>* callbacks,
    std::atomic<bool>* callbackOwned,
    std::atomic<bool>* discoverOk,
    std::atomic<bool>* listenerDone,
    std::atomic<bool>* taskDone)
{
    galay::mcp::v2::SubscriptionFilter filter;
    filter.toolsListChanged = true;
    auto listenTask = run_listener(client, std::move(filter), listenResult,
                                  callbacks, callbackOwned, listenerDone);

    if (!galay::kernel::schedule_task(client->owner(), std::move(listenTask))) {
        taskDone->store(true, std::memory_order_release);
        co_return;
    }

    const auto firstEventDeadline = std::chrono::steady_clock::now() + 3s;
    while (callbacks->load(std::memory_order_acquire) == 0 &&
           std::chrono::steady_clock::now() < firstEventDeadline) {
        co_await galay::kernel::sleep(2ms);
    }
    if (callbacks->load(std::memory_order_acquire) == 0) {
        taskDone->store(true, std::memory_order_release);
        co_return;
    }

    std::expected<galay::mcp::v2::DiscoverResult, galay::mcp::McpError> discover;
    co_await client->discover(discover);
    if (!discover) {
        taskDone->store(true, std::memory_order_release);
        co_return;
    }
    discoverOk->store(true, std::memory_order_release);

    const auto callbackDeadline = std::chrono::steady_clock::now() + 3s;
    while (callbacks->load(std::memory_order_acquire) < 2 &&
           std::chrono::steady_clock::now() < callbackDeadline) {
        co_await galay::kernel::sleep(2ms);
    }
    while (!listenerDone->load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < callbackDeadline) {
        co_await galay::kernel::sleep(2ms);
    }
    auto closing = client->close();
    if (!closing) {
        discoverOk->store(false, std::memory_order_release);
    } else {
        const auto closed = co_await std::move(*closing);
        if (!closed || !*closed) discoverOk->store(false, std::memory_order_release);
    }
    taskDone->store(true, std::memory_order_release);
    co_return;
}

} // namespace

int main()
{
    const auto port = pick_port();
    if (port == 0) {
        std::cerr << "failed to pick v2 client test port\n";
        return 1;
    }

    galay::mcp::v2::McpHttpServer server("127.0.0.1", port, 2, 1);
    if (!server.add_tool("echo", "Echo", "{}",
                   [](const json::Json&,
                      std::expected<std::string, galay::mcp::McpError>& result)
                        -> galay::kernel::Task<void> {
                        result = "ok";
                        co_return;
                    })) return 1;
    std::thread serverThread([&server] { server.start(); });
    const auto ready_deadline = std::chrono::steady_clock::now() + 5s;
    while (!server.is_running() && std::chrono::steady_clock::now() < ready_deadline) {
        std::this_thread::sleep_for(1ms);
    }
    if (!server.is_running()) {
        server.stop();
        serverThread.join();
        std::cerr << "v2 HTTP server failed to start\n";
        return 1;
    }

    galay::kernel::Runtime runtime =
        galay::kernel::RuntimeBuilder().io_scheduler_count(2).parallel_scheduler_count(0).build();
    if (!runtime.start()) { server.stop(); serverThread.join(); return 1; }
    galay::mcp::v2::McpHttpClient client(
        runtime, "http://127.0.0.1:" + std::to_string(port) + "/mcp");

    std::expected<galay::mcp::v2::SubscriptionFilter, galay::mcp::McpError> listenResult =
        std::unexpected(galay::mcp::McpError::invalid_response("pending acknowledgement"));
    std::atomic<int> callbacks{0};
    std::atomic<bool> callbackOwned{false};
    std::atomic<bool> discoverOk{false};
    std::atomic<bool> listenerDone{false};
    std::atomic<bool> taskDone{false};

    auto handle = runtime.spawn_io(run_client_checks(
        &runtime, &client, &listenResult, &callbacks, &callbackOwned,
        &discoverOk, &listenerDone, &taskDone));
    if (!handle) {
        std::cerr << "failed to schedule v2 client checks\n";
        server.stop();
        serverThread.join();
        runtime.stop();
        return 1;
    }

    const auto deadline = std::chrono::steady_clock::now() + 7s;
    while (!taskDone.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        const auto sent = server.notify_tools_list_changed();
        if (!sent) break;
        std::this_thread::sleep_for(10ms);
    }
    const bool ok = taskDone.load(std::memory_order_acquire) &&
                    listenerDone.load(std::memory_order_acquire) &&
                    listenResult.has_value() &&
                    listenResult->toolsListChanged &&
                    !listenResult->resourcesListChanged &&
                    callbacks.load() == 2 &&
                    callbackOwned.load(std::memory_order_acquire) &&
                    discoverOk.load(std::memory_order_acquire) &&
                    listenerDone.load(std::memory_order_acquire);
    server.stop();
    serverThread.join();
    const auto joined = handle->join();
    runtime.stop();
    if (!joined) return 1;

    if (!ok) {
        std::cerr << "listen=" << listenResult.has_value()
                  << " callbacks=" << callbacks.load()
                  << " discover=" << discoverOk.load()
                  << " listener_done=" << listenerDone.load()
                  << " done=" << taskDone.load();
        if (!listenResult.has_value()) {
            std::cerr << " error=" << listenResult.error().message()
                      << " details=" << listenResult.error().details();
        }
        std::cerr << '\n';
        std::cerr << "v2 client listen did not acknowledge, callback, and cancel cleanly\n";
        return 1;
    }

    // Verify McpHttpClient closes socket and reconnects when response carries Connection: close
    {
        const int listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listenFd < 0) return 1;
        int reuse = 1;
        if (::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
            ::close(listenFd);
            return 1;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0;
        if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1 ||
            ::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(listenFd, 4) != 0) {
            ::close(listenFd);
            return 1;
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(listenFd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            ::close(listenFd);
            return 1;
        }
        const auto closePort = static_cast<uint16_t>(ntohs(addr.sin_port));

        std::atomic<int> acceptedCount{0};
        std::atomic<bool> rawSendOk{true};
        std::thread rawServer([listenFd, &acceptedCount, &rawSendOk] {
            for (int reqIdx = 1; reqIdx <= 2; ++reqIdx) {
                const int cfd = ::accept(listenFd, nullptr, nullptr);
                if (cfd < 0) break;
                acceptedCount.fetch_add(1, std::memory_order_acq_rel);
                timeval tv{2, 0};
                if (::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
                    rawSendOk.store(false, std::memory_order_release);
                    ::close(cfd);
                    break;
                }
                std::string rawReq;
                char buf[2048];
                std::size_t headerEnd = std::string::npos;
                while ((headerEnd = rawReq.find("\r\n\r\n")) == std::string::npos) {
                    const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    rawReq.append(buf, static_cast<std::size_t>(n));
                }
                if (headerEnd != std::string::npos) {
                    std::size_t contentLen = 0;
                    const auto clPos = rawReq.find("Content-Length:");
                    if (clPos != std::string::npos && clPos < headerEnd) {
                        contentLen = static_cast<std::size_t>(
                            std::strtoull(rawReq.c_str() + clPos + 15, nullptr, 10));
                    }
                    const std::size_t totalExpected = headerEnd + 4 + contentLen;
                    while (rawReq.size() < totalExpected) {
                        const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                        if (n <= 0) break;
                        rawReq.append(buf, static_cast<std::size_t>(n));
                    }
                }
                const auto encodedDiscover = galay::mcp::v2::DiscoverResult{}.encode();
                if (!encodedDiscover) {
                    rawSendOk.store(false, std::memory_order_release);
                    ::close(cfd);
                    break;
                }
                const std::string& resultJson = *encodedDiscover;
                const std::string body =
                    std::string(R"({"jsonrpc":"2.0","id":)") + std::to_string(reqIdx) +
                    R"(,"result":)" + resultJson + "}";
                const std::string resp =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json\r\n"
                    "Connection: close\r\n"
                    "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
                std::size_t sentTotal = 0;
                while (sentTotal < resp.size()) {
                    const ssize_t sentN = ::send(cfd, resp.data() + sentTotal, resp.size() - sentTotal, 0);
                    if (sentN <= 0) {
                        rawSendOk.store(false, std::memory_order_release);
                        break;
                    }
                    sentTotal += static_cast<std::size_t>(sentN);
                }
                ::shutdown(cfd, SHUT_WR);
                ::close(cfd);
            }
            ::close(listenFd);
        });

        galay::kernel::Runtime rt2 =
            galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
        if (!rt2.start()) {
            ::shutdown(listenFd, SHUT_RDWR);
            rawServer.join();
            return 1;
        }
        galay::mcp::v2::McpHttpClient closeClient(
            rt2, "http://127.0.0.1:" + std::to_string(closePort) + "/mcp");
        std::atomic<bool> twoDiscoversOk{false};
        auto j2 = rt2.spawn_io(
            [](galay::mcp::v2::McpHttpClient* client_ptr,
               std::atomic<bool>* ok_ptr) -> galay::kernel::Task<void> {
                std::expected<galay::mcp::v2::DiscoverResult, galay::mcp::McpError> d1;
                std::expected<galay::mcp::v2::DiscoverResult, galay::mcp::McpError> d2;
                co_await client_ptr->discover(d1);
                co_await client_ptr->discover(d2);
                ok_ptr->store(d1.has_value() && d2.has_value(), std::memory_order_release);
                co_return;
            }(&closeClient, &twoDiscoversOk));
        bool joined2Ok = false;
        if (j2) {
            joined2Ok = j2->join().has_value();
        }
        rt2.stop();
        rawServer.join();
        if (!joined2Ok || !rawSendOk.load(std::memory_order_acquire) ||
            !twoDiscoversOk.load(std::memory_order_acquire) || acceptedCount.load() != 2) {
            std::cerr << "v2 McpHttpClient did not reconnect after Connection: close response\n";
            return 1;
        }
    }

    std::cout << "T18-V2HttpClientListen PASS\n";
    return 0;
}
