#include <galay/cpp/galay-dpdk/core/app.h>
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/stack/ipv4_router.h>

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <optional>
#include <pthread.h>
#include <rte_errno.h>
#include <rte_ethdev.h>
#include <signal.h>
#include <stop_token>
#include <string_view>
#include <unistd.h>

namespace dpdk = galay::dpdk;
namespace net = galay::net;
namespace stack = dpdk::stack;

namespace {

struct EchoConfig {
    net::Ipv4Address address{};
    uint16_t port = 0;
    unsigned seconds = 0;
};

struct Results {
    dpdk::Stats queue{};
    dpdk::PortHardwareStats before{};
    dpdk::PortHardwareStats after{};
    std::optional<dpdk::DpdkError> hardware_error;
    std::optional<dpdk::DpdkError> echo_error;
    uint64_t echo_received = 0;
    uint64_t echo_queued = 0;
    uint16_t tx_pending = 0;
    bool ready = false;
};

struct EchoHandler {
    Results& results;

    void on_udp(dpdk::QueueContext& context, dpdk::Mbuf& packet, const stack::UdpDatagram& datagram) {
        if (context.tx_is_full()) {
            // 同一 RX burst 混有 ARP/ICMP 应答时先腾出 TX 批次槽位，结果由 reply_udp 检查。
            static_cast<void>(context.flush());
        }
        const auto sent = stack::reply_udp(context, packet, datagram);
        if (sent) {
            ++results.echo_queued;
        } else {
            results.echo_error = sent.error();
        }
    }
};

class EchoApp {
public:
    EchoApp(const EchoConfig& config, Results& results) : m_config(config), m_handler{results} {}

    ~EchoApp() {
        auto& results = m_handler.results;
        if (!results.ready) {
            return;
        }
        results.queue = m_queue->stats();
        results.tx_pending = m_queue->tx_pending();
        results.echo_received = m_router->stats().udp_delivered;
        const auto hardware = m_port->hardware_stats();
        if (hardware) {
            results.after = *hardware;
        } else {
            results.hardware_error = hardware.error();
        }
    }

    std::expected<void, dpdk::DpdkError> on_start(dpdk::Port& port, dpdk::QueueContext& queue) {
        const auto mac = port.mac_address();
        if (!mac) {
            return std::unexpected(mac.error());
        }
        if (const auto binding = m_endpoint.bind(m_config.port, m_handler); !binding) {
            return std::unexpected(binding.error());
        }
        // The router borrows the endpoint for the lifetime of this handler.
        static_cast<void>(m_router.emplace(m_config.address, *mac, rte_get_tsc_hz(), &m_endpoint));
        const auto hardware = port.hardware_stats();
        if (hardware) {
            m_handler.results.before = *hardware;
        } else {
            m_handler.results.hardware_error = hardware.error();
        }
        const auto link = port.link_status();
        if (!link) {
            return std::unexpected(link.error());
        }
        if (!link->link_up) {
            return std::unexpected(dpdk::DpdkError{dpdk::DpdkErrorCode::kLinkDown, ENETDOWN});
        }
        if (std::printf("ready port=%u udp_port=%u socket=%d link_mbps=%u mac=%02x:%02x:%02x:%02x:%02x:%02x "
                        "rx_offloads=%" PRIx64 " tx_offloads=%" PRIx64 "\n",
                        port.id(), m_config.port, port.socket_id(), link->speed_mbps, (*mac)[0], (*mac)[1], (*mac)[2],
                        (*mac)[3], (*mac)[4], (*mac)[5], port.rx_offloads(), port.tx_offloads()) < 0 ||
            std::fflush(stdout) != 0) {
            const int error = errno;
            return std::unexpected(dpdk::DpdkError{dpdk::DpdkErrorCode::kParamInvalid, error});
        }
        m_port = &port;
        m_queue = &queue;
        m_handler.results.ready = true;
        // The process owns the timer. No previously scheduled alarm is needed.
        static_cast<void>(alarm(m_config.seconds));
        return {};
    }

    void on_packets(dpdk::QueueContext& context, std::span<dpdk::Mbuf> packets) {
        m_router->on_packets(context, packets);
    }

    void on_tick(dpdk::QueueContext& context, uint64_t now) {
        m_router->on_tick(context, now);
    }

private:
    const EchoConfig& m_config;
    EchoHandler m_handler;
    dpdk::Port* m_port = nullptr;
    dpdk::QueueContext* m_queue = nullptr;
    stack::UdpEndpoint<EchoHandler> m_endpoint;
    std::optional<stack::Ipv4Router<stack::UdpEndpoint<EchoHandler>>> m_router;
};

std::expected<void, dpdk::DpdkError> run_raw(const dpdk::AppConfig& config, std::stop_token stop,
                                           const EchoConfig& echo, Results& results) {
    if (stop.stop_requested()) {
        return {};
    }
    auto eal = dpdk::Eal::init(config.eal);
    if (!eal) {
        return std::unexpected(eal.error());
    }
    auto thread = dpdk::PollThread::bind(config.cpu);
    if (!thread) {
        return std::unexpected(thread.error());
    }
    auto pool_config = config.pool;
    rte_errno = 0;
    pool_config.socket_id = rte_eth_dev_socket_id(config.port.port_id);
    if (pool_config.socket_id < 0 && rte_errno != 0) {
        return std::unexpected(dpdk::DpdkError{dpdk::DpdkErrorCode::kPortNotFound, rte_errno});
    }
    auto pool = dpdk::Mempool::create(pool_config);
    if (!pool) {
        return std::unexpected(pool.error());
    }
    auto port = dpdk::Port::start(config.port, *pool);
    if (!port) {
        return std::unexpected(port.error());
    }
    {
        auto queue = dpdk::QueueContext::create(*port, 0, config.tx_burst);
        if (!queue) {
            return std::unexpected(queue.error());
        }
        EchoApp app{echo, results};
        if (const auto started = app.on_start(*port, *queue); !started) {
            return started;
        }
        std::atomic<bool> stopping{false};
        std::stop_callback stop_callback{stop, [&stopping]() noexcept {
            stopping.store(true, std::memory_order_relaxed);
        }};
        dpdk::PollLoop loop{app, *queue, {.rx_burst = config.rx_burst, .rx_prefetch = config.rx_prefetch}};
        if (const auto run = loop.run_bound(stopping); !run) {
            return run;
        }
    }
    return port->close()
        .and_then([&] { return pool->close(); })
        .and_then([&] { return thread->close(); })
        .and_then([&] { return eal->close(); });
}

struct StopControl {
    std::stop_source source;
    sigset_t signals{};
    int wait_error = 0;
};

void* wait_for_stop(void* argument) noexcept {
    auto& control = *static_cast<StopControl*>(argument);
    int signal_number = 0;
    control.wait_error = sigwait(&control.signals, &signal_number);
    // A signal or waiter failure should end the benchmark in either case.
    static_cast<void>(control.source.request_stop());
    return nullptr;
}

template <typename Number>
bool parse_number(std::string_view text, Number& value) {
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

int print_error(const char* operation, int error) {
    return std::fprintf(stderr, "%s: %s\n", operation, std::strerror(error)) < 0 ? 2 : 1;
}

bool print_results(const char* mode, const Results& results) {
    const auto& queue = results.queue;
    if (std::printf("mode=%s udp_received=%" PRIu64 " echo_queued=%" PRIu64 " echo_rejected=%" PRIu64
                    " rx_packets=%" PRIu64 " rx_noncontiguous=%" PRIu64 " tx_pmd_accepted=%" PRIu64
                    " tx_pending_at_stop=%u tx_rejected=%" PRIu64 " allocation_failures=%" PRIu64 "\n",
                    mode, results.echo_received, results.echo_queued, results.echo_received - results.echo_queued,
                    queue.rx_packets, queue.rx_noncontiguous, queue.tx_packets, results.tx_pending,
                    queue.tx_rejected, queue.allocation_failures) < 0) {
        return false;
    }
    if (results.echo_error &&
        std::fprintf(stderr, "last_echo_error=%s\n", results.echo_error->message().c_str()) < 0) {
        return false;
    }
    if (results.hardware_error) {
        return std::fprintf(stderr, "hardware_stats_error=%s\n", results.hardware_error->message().c_str()) >= 0;
    }
    return std::printf("hw_rx_missed=%" PRIu64 " hw_rx_nombuf=%" PRIu64
                       " hw_rx_errors=%" PRIu64 " hw_tx_errors=%" PRIu64 "\n",
                       results.after.rx_missed - results.before.rx_missed,
                       results.after.rx_nombuf - results.before.rx_nombuf,
                       results.after.rx_errors - results.before.rx_errors,
                       results.after.tx_errors - results.before.tx_errors) >= 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 8) {
        return std::fprintf(stderr,
            "usage: %s raw|app CPU PORT_ID LOCAL_IPV4 UDP_PORT SECONDS RX_BURST [EAL_ARGS...]\n", argv[0]) < 0 ? 2 : 1;
    }
    dpdk::AppConfig config;
    EchoConfig echo;
    const std::string_view mode = argv[1];
    if ((mode != "raw" && mode != "app") ||
        !parse_number(argv[2], config.cpu) || config.cpu < 0 || config.cpu >= CPU_SETSIZE ||
        !parse_number(argv[3], config.port.port_id) ||
        inet_pton(AF_INET, argv[4], echo.address.data()) != 1 || echo.address[0] == 0 || echo.address[0] >= 224 ||
        !parse_number(argv[5], echo.port) || echo.port == 0 ||
        !parse_number(argv[6], echo.seconds) || echo.seconds == 0 ||
        !parse_number(argv[7], config.rx_burst) || config.rx_burst == 0 ||
        config.rx_burst > dpdk::kMaxBurst || config.rx_burst % 8 != 0) {
        return std::fputs("invalid arguments; RX_BURST must be a positive multiple of 8 up to 256\n", stderr) < 0 ? 2 : 1;
    }
    config.tx_burst = config.rx_burst;
    config.pool.capacity = 8191;
    config.port.link_wait_ms = 5000;
    for (int index = 8; index < argc; ++index) {
        const std::string_view option = argv[index];
        if (option == "--") {
            break;
        }
        if (option.starts_with("--lcores") || option.starts_with("--main-lcore") || option.starts_with("--service-lcores") ||
            (option.size() > 1 && option.front() == '-' && std::string_view{"lcS"}.contains(option[1]))) {
            return std::fputs("the CPU argument sets the EAL lcore mapping\n", stderr) < 0 ? 2 : 1;
        }
    }
    config.eal.arguments.emplace_back("--lcores=0@" + std::to_string(config.cpu));
    config.eal.arguments.insert(config.eal.arguments.end(), argv + 8, argv + argc);

    StopControl control;
    if (sigemptyset(&control.signals) != 0 || sigaddset(&control.signals, SIGALRM) != 0 ||
        sigaddset(&control.signals, SIGINT) != 0 || sigaddset(&control.signals, SIGTERM) != 0) {
        return print_error("construct stop signal set", errno);
    }
    if (const int status = pthread_sigmask(SIG_BLOCK, &control.signals, nullptr); status != 0) {
        return print_error("pthread_sigmask", status);
    }
    pthread_t waiter;
    if (const int status = pthread_create(&waiter, nullptr, wait_for_stop, &control); status != 0) {
        return print_error("pthread_create", status);
    }

    Results results;
    const auto stop = control.source.get_token();
    const auto result = mode == "raw" ? run_raw(config, stop, echo, results)
                                      : dpdk::run_app<EchoApp>(config, stop, echo, results);

    // The remaining timer duration is irrelevant after shutdown.
    static_cast<void>(alarm(0));
    const int signaled = pthread_kill(waiter, SIGALRM);
    if (const int status = pthread_join(waiter, nullptr); status != 0) {
        return print_error("pthread_join", status);
    }
    if (signaled != 0 && signaled != ESRCH) {
        return print_error("pthread_kill", signaled);
    }
    if (control.wait_error != 0) {
        return print_error("sigwait", control.wait_error);
    }
    if (results.ready && !print_results(argv[1], results)) {
        return 2;
    }
    if (!result) {
        return std::fprintf(stderr, "%s\n", result.error().message().c_str()) < 0 ? 2 : 1;
    }
    return 0;
}
