#include "check.h"

#include <galay/cpp/galay-dpdk/core/app.h>
#include <galay/cpp/galay-dpdk/stack/udp_receiver.h>
#include <galay/cpp/galay-utils/system/cpu.hpp>

#include <new>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <rte_ethdev.h>
#include <sched.h>

namespace {

namespace dpdk = galay::dpdk;
namespace net = galay::net;
namespace stack = dpdk::stack;
namespace udp = galay::udp;

enum class Scenario { kReceive, kExactFilter, kTxPending, kStartupError, kRetainedMbuf };

constexpr net::Ipv4Address kLocal{192, 0, 2, 1};
constexpr net::Ipv4Address kPeer{192, 0, 2, 2};
constexpr net::Ipv4Address kOtherPeer{192, 0, 2, 3};
constexpr net::Ipv4Address kGroup{239, 1, 2, 3};
constexpr net::Ipv4Address kOtherGroup{225, 129, 2, 3};
constexpr net::MacAddress kGroupMac{1, 0, 0x5e, 1, 2, 3};
constexpr net::MacAddress kWrongGroupMac{1, 0, 0x5e, 1, 2, 4};
constexpr net::MacAddress kPeerMac{2, 0, 0, 0, 0, 2};
constexpr uint16_t kPort = 9999;
constexpr uint16_t kOtherPort = 10000;
constexpr std::array kSubscriptions{
    stack::UdpSubscription{.destination = kGroup, .port = kPort, .source = kPeer},
    stack::UdpSubscription{.destination = kGroup, .port = kPort, .source = kPeer},
    stack::UdpSubscription{.destination = kLocal, .port = kPort, .source = std::nullopt},
};

struct State {
    std::stop_source stop;
    Scenario scenario;
    int cpu;
    bool constructed_on_cpu = false;
    bool started = false;
    bool destroyed_on_cpu = false;
    bool invalid_delivery = false;
    unsigned unicast = 0;
    unsigned multicast = 0;
    dpdk::Mbuf retained;
};

struct UdpHandler {
    State& state;

    void on_udp(const stack::UdpDatagram& datagram) {
        if (const auto payload = datagram.udp.payload(); payload.size() != 1 || payload.front() != std::byte{42}) {
            state.invalid_delivery = true;
        } else if (datagram.ingress.ip.destination() == kLocal) {
            ++state.unicast;
        } else if (datagram.ingress.ip.destination() == kGroup && datagram.ingress.ip.source() == kPeer &&
                   datagram.ingress.destination_mac == kGroupMac && datagram.udp.destination_port() == kPort) {
            ++state.multicast;
        } else {
            state.invalid_delivery = true;
        }
    }
};

std::expected<void, dpdk::DpdkError> inject(dpdk::QueueContext& context, net::MacAddress mac,
                                           net::Ipv4Address source, net::Ipv4Address destination,
                                           uint16_t port = kPort, bool corrupt = false, bool fragment = false) {
    constexpr size_t kL2 = net::EthernetView::kHeaderLength;
    constexpr size_t kL3 = net::Ipv4View::kMinHeaderLength;
    constexpr size_t kL4 = udp::UdpView::kHeaderLength;
    auto packet = context.allocate(0, kL2 + kL3 + kL4 + 1);
    if (!packet) {
        return std::unexpected(packet.error());
    }
    auto frame = packet->data();
    frame.back() = std::byte{42};
    if (!udp::write_udp(frame.subspan(kL2 + kL3), {1111, port}, source, destination, false) ||
        !net::write_ipv4(frame.subspan(kL2), {.source = source, .destination = destination,
                         .protocol = net::kIpProtocolUdp, .more_fragments = fragment}, false) ||
        !net::write_ethernet(frame, mac, kPeerMac, net::kEtherTypeIpv4)) {
        return std::unexpected(dpdk::DpdkError{dpdk::DpdkErrorCode::kPacketEncodeFailed, EINVAL});
    }
    if (corrupt) {
        frame.back() ^= std::byte{1};
    }
    return context.send(std::move(*packet));
}

class Application {
public:
    explicit Application(State& state) noexcept
        : m_state(state), m_handler{state},
          m_receiver({.local_address = kLocal, .subscriptions = kSubscriptions,
                      .multicast_mode = state.scenario == Scenario::kExactFilter
                          ? stack::UdpMulticastMode::kExactMacFilter : stack::UdpMulticastMode::kPreconfigured}, m_handler) {
        m_state.constructed_on_cpu = sched_getcpu() == m_state.cpu;
    }

    ~Application() {
        m_state.destroyed_on_cpu = sched_getcpu() == m_state.cpu;
        // net_ring 是回环虚拟端口，测试主动取走 PMD 已接管的包后再关闭端口。
        if (m_context != nullptr) {
            std::array<dpdk::Mbuf, 32> packets;
            while (m_context->receive(packets) != 0) {}
        }
    }

    std::expected<void, dpdk::DpdkError> on_start(dpdk::Port& port, dpdk::QueueContext& context) {
        m_state.started = true;
        if (m_state.scenario == Scenario::kStartupError) {
            return std::unexpected(dpdk::DpdkError{dpdk::DpdkErrorCode::kParamInvalid, EINVAL});
        }
        if (m_state.scenario == Scenario::kRetainedMbuf) {
            auto packet = context.allocate(0, 64);
            if (!packet) {
                return std::unexpected(packet.error());
            }
            packet->data().front() = std::byte{42};
            m_state.retained = std::move(*packet);
            if (!m_state.stop.request_stop()) {
                return std::unexpected(dpdk::DpdkError{dpdk::DpdkErrorCode::kParamInvalid, EALREADY});
            }
            return {};
        }
        auto started = m_receiver.on_start(port, context);
        if (!started) {
            return std::unexpected(started.error());
        }
        m_context = &context;
        if (m_state.scenario == Scenario::kTxPending) {
            return fill_tx(context);
        }
        const auto local_mac = port.mac_address();
        if (!local_mac) {
            return std::unexpected(local_mac.error());
        }
        auto queued = inject(context, kGroupMac, kPeer, kGroup)
            .and_then([&] { return inject(context, *local_mac, kPeer, kLocal); })
            .and_then([&] { return inject(context, kGroupMac, kPeer, kOtherGroup); })
            .and_then([&] { return inject(context, kGroupMac, kOtherPeer, kGroup); })
            .and_then([&] { return inject(context, kGroupMac, kPeer, kGroup, kOtherPort); })
            .and_then([&] { return inject(context, *local_mac, kPeer, kGroup); })
            .and_then([&] { return inject(context, kWrongGroupMac, kPeer, kGroup); })
            .and_then([&] { return inject(context, kGroupMac, kPeer, kGroup, kPort, true); })
            .and_then([&] { return inject(context, kGroupMac, kPeer, kGroup, kPort, false, true); });
        if (!queued) {
            return std::unexpected(queued.error());
        }
        if (context.flush().pending != 0) {
            return std::unexpected(dpdk::DpdkError{dpdk::DpdkErrorCode::kTxQueueFull, ENOBUFS});
        }
        return {};
    }

    void on_packets(dpdk::QueueContext& context, std::span<dpdk::Mbuf> packets) {
        m_receiver.on_packets(context, packets);
        if (!m_state.stop.request_stop()) {
            m_state.invalid_delivery = true;
        }
    }

private:
    std::expected<void, dpdk::DpdkError> fill_tx(dpdk::QueueContext& context) {
        auto packet = context.allocate(0, 64);
        if (!packet) {
            return std::unexpected(packet.error());
        }
        for (size_t attempt = 0; attempt < 8192; ++attempt) {
            // 为每次原生提交持有独立引用，单个测试 mbuf 即可填满虚拟 TX ring。
            auto entry = packet->retain();
            auto* raw = entry.raw();
            if (rte_eth_tx_burst(context.port_id(), context.queue_id(), &raw, 1) == 0) {
                auto sent = context.send(std::move(*packet));
                if (!sent) {
                    return std::unexpected(sent.error());
                }
                if (!m_state.stop.request_stop()) {
                    return std::unexpected(dpdk::DpdkError{dpdk::DpdkErrorCode::kParamInvalid, EALREADY});
                }
                return {};
            }
            // PMD 已接管本次引用。
            if (entry.release() == nullptr) {
                return std::unexpected(dpdk::DpdkError{dpdk::DpdkErrorCode::kParamInvalid, EINVAL});
            }
        }
        return std::unexpected(dpdk::DpdkError{dpdk::DpdkErrorCode::kParamInvalid, EOVERFLOW});
    }

    State& m_state;
    UdpHandler m_handler;
    stack::UdpReceiver<UdpHandler> m_receiver;
    dpdk::QueueContext* m_context = nullptr;
};

struct ThrowingAppState {
    int cpu = -1;
    bool constructed_on_cpu = false;
    bool started = false;
    bool destroyed_on_cpu = false;
};

class ThrowingApplication {
public:
    explicit ThrowingApplication(ThrowingAppState& state) noexcept : m_state(state) {
        m_state.constructed_on_cpu = (sched_getcpu() == m_state.cpu);
    }

    ~ThrowingApplication() {
        m_state.destroyed_on_cpu = (sched_getcpu() == m_state.cpu);
    }

    std::expected<void, dpdk::DpdkError> on_start(dpdk::Port&, dpdk::QueueContext&) {
        m_state.started = true;
        throw std::bad_alloc{};
    }

    void on_packets(dpdk::QueueContext&, std::span<dpdk::Mbuf>) {}

private:
    ThrowingAppState& m_state;
};

} // namespace

int main(int argc, char** argv) {
    const std::string_view argument = argc > 1 ? argv[1] : "receive";
    CHECK(argc <= 2 && (argument == "receive" || argument == "exact-filter" || argument == "tx-pending" ||
                         argument == "startup-error" || argument == "retained-mbuf"));
    Scenario scenario = Scenario::kReceive;
    if (argument == "exact-filter") {
        scenario = Scenario::kExactFilter;
    } else if (argument == "tx-pending") {
        scenario = Scenario::kTxPending;
    } else if (argument == "startup-error") {
        scenario = Scenario::kStartupError;
    } else if (argument == "retained-mbuf") {
        scenario = Scenario::kRetainedMbuf;
    }
    rte_cpuset_t original_cpus;
    CHECK(rte_thread_get_affinity_by_id(rte_thread_self(), &original_cpus) == 0);
    const int original_cpu = sched_getcpu();
    CHECK(original_cpu >= 0 && original_cpu < CPU_SETSIZE);
    // 允许时使用不同于进入测试时的 CPU，验证实际绑核及原 mask 恢复。
    int cpu = original_cpu;
    for (int index = 0; index < CPU_SETSIZE; ++index) {
        if (index != original_cpu && CPU_ISSET(index, &original_cpus)) {
            cpu = index;
            break;
        }
    }
    // DPDK-R1-06: Before parent initializes EAL, verify in an isolated child process that std::bad_alloc thrown
    // after full AppResources startup is converted to kResourceAllocFailed (ENOMEM) and cleanly rolls back
    // Port, Mempool, PollThread CPU claim, EAL, and original thread CPU affinity mask.
    if (scenario == Scenario::kReceive) {
        const pid_t child = ::fork();
        CHECK(child >= 0);
        if (child == 0) {
            ThrowingAppState throw_state{.cpu = cpu};
            std::stop_source child_stop;
            const dpdk::AppConfig child_cfg{
                .eal = {{"--no-huge", "--no-pci", "--no-shconf", "--iova-mode=va", "--no-telemetry",
                         "--log-level=warning", "--vdev=net_ring_oom0"}},
                .port = {},
                .pool = {.name = "galay_udp_app_oom", .capacity = 63, .cache_size = 0},
                .cpu = cpu,
            };
            const auto oom_res = dpdk::run_app<ThrowingApplication>(child_cfg, child_stop.get_token(), throw_state);
            rte_cpuset_t child_after{};
            const bool affinity_ok =
                (rte_thread_get_affinity_by_id(rte_thread_self(), &child_after) == 0) &&
                CPU_EQUAL(&original_cpus, &child_after);
            const bool ok =
                !oom_res &&
                oom_res.error().code() == dpdk::DpdkErrorCode::kResourceAllocFailed &&
                oom_res.error().rte_errno_value() == ENOMEM &&
                throw_state.constructed_on_cpu &&
                throw_state.started &&
                throw_state.destroyed_on_cpu &&
                affinity_ok &&
                !galay::utils::CPU::is_claimed(static_cast<unsigned>(cpu)) &&
                rte_eth_dev_is_valid_port(0) == 0;
            ::_exit(ok ? 0 : 1);
        }
        int wstatus = 0;
        CHECK(::waitpid(child, &wstatus, 0) == child);
        CHECK(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    }

    State state{.stop = {}, .scenario = scenario, .cpu = cpu, .retained = {}};
    std::stop_source pre_stopped;
    CHECK(pre_stopped.request_stop());
    CHECK(dpdk::run_app<Application>({}, pre_stopped.get_token(), state));
    CHECK(!state.constructed_on_cpu && !state.started);
    CHECK(!dpdk::run_app<Application>({}, state.stop.get_token(), state));
    {
        dpdk::AppConfig bad_mtu{.eal = {}, .port = {.mtu = 500}, .pool = {}, .cpu = cpu};
        const auto bad = dpdk::run_app<Application>(bad_mtu, state.stop.get_token(), state);
        CHECK(!bad && bad.error().code() == dpdk::DpdkErrorCode::kMtuInvalid);
        dpdk::AppConfig bad_pool{.eal = {}, .port = {}, .pool = {.name = "", .capacity = 127}, .cpu = cpu};
        const auto empty_name = dpdk::run_app<Application>(bad_pool, state.stop.get_token(), state);
        CHECK(!empty_name && empty_name.error().code() == dpdk::DpdkErrorCode::kParamInvalid);
    }
    const dpdk::AppConfig config{
        .eal = {{"--no-huge", "--no-pci", "--no-shconf", "--iova-mode=va", "--no-telemetry", "--log-level=warning",
                 "--vdev=net_ring0"}},
        .port = {},
        .pool = {.name = "galay_udp_app", .capacity = 127, .cache_size = 0},
        .cpu = cpu,
    };
    const auto result = dpdk::run_app<Application>(config, state.stop.get_token(), state);
    rte_cpuset_t actual_cpus;
    CHECK(rte_thread_get_affinity_by_id(rte_thread_self(), &actual_cpus) == 0);
    CHECK(CPU_EQUAL(&original_cpus, &actual_cpus));
    CHECK(state.constructed_on_cpu && state.started && state.destroyed_on_cpu);
    if (scenario == Scenario::kExactFilter) {
        CHECK(!result && result.error().code() == dpdk::DpdkErrorCode::kMulticastFilterFailed &&
              result.error().rte_errno_value() == ENOTSUP);
    } else if (scenario == Scenario::kTxPending) {
        CHECK(!result && result.error().code() == dpdk::DpdkErrorCode::kTxPendingOnStop &&
              result.error().rte_errno_value() == ENOBUFS);
    } else if (scenario == Scenario::kStartupError) {
        CHECK(!result && result.error().code() == dpdk::DpdkErrorCode::kParamInvalid &&
              result.error().rte_errno_value() == EINVAL);
    } else if (scenario == Scenario::kRetainedMbuf) {
        CHECK(!result && result.error().code() == dpdk::DpdkErrorCode::kMempoolInUse &&
              result.error().rte_errno_value() == EBUSY);
        CHECK(state.retained && state.retained.data().front() == std::byte{42});
        state.retained = {};
    } else {
        if (!result) {
            CHECK(std::fprintf(stderr, "%s\n", result.error().message().c_str()) >= 0);
        }
        CHECK(result && state.unicast == 1 && state.multicast == 1 && !state.invalid_delivery);
    }
    return 0;
}
