#include "check.h"
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_thread.h>
#include "ring_fixture.h"

#include <array>
#include <cerrno>
#include <thread>
#include <utility>
#include <rte_lcore.h>

namespace dpdk = galay::dpdk;

int check_worker_binding(const rte_cpuset_t& allowed, int first_cpu, int last_cpu) {
    const auto self = rte_thread_self();
    CHECK(rte_lcore_id() == LCORE_ID_ANY && rte_thread_set_affinity_by_id(self, &allowed) == 0);
    const auto invalid = dpdk::PollThread::bind(-2);
    CHECK(!invalid && invalid.error().code() == dpdk::DpdkErrorCode::kParamInvalid);
    CHECK(invalid.error().rte_errno_value() == EINVAL && rte_lcore_id() == LCORE_ID_ANY);
    rte_cpuset_t current;
    rte_cpuset_t cached;
    CHECK(rte_thread_get_affinity_by_id(self, &current) == 0 && CPU_EQUAL(&current, &allowed));

    for (const int cpu : std::array{-1, last_cpu}) {
        {
            auto thread = dpdk::PollThread::bind(cpu);
            CHECK(thread && rte_lcore_id() != LCORE_ID_ANY);
            const int expected_cpu = cpu < 0 ? first_cpu : cpu;
            CHECK(rte_thread_get_affinity_by_id(self, &current) == 0);
            CHECK(CPU_COUNT(&current) == 1 && CPU_ISSET(expected_cpu, &current));
            rte_thread_get_affinity(&cached);
            CHECK(CPU_EQUAL(&current, &cached));
            auto binding = std::move(*thread);
            CHECK(thread->close() && rte_lcore_id() != LCORE_ID_ANY);
            if (cpu >= 0) {
                CHECK(binding.close() && binding.close());
            }
        }
        CHECK(rte_lcore_id() == LCORE_ID_ANY);
        CHECK(rte_thread_get_affinity_by_id(self, &current) == 0 && CPU_EQUAL(&current, &allowed));
        rte_thread_get_affinity(&cached);
        CHECK(CPU_EQUAL(&current, &cached));
    }
    return 0;
}

int main() {
    rte_cpuset_t allowed;
    CHECK(rte_thread_get_affinity_by_id(rte_thread_self(), &allowed) == 0);
    int first_cpu = -1;
    int last_cpu = -1;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &allowed)) {
            if (first_cpu < 0) {
                first_cpu = cpu;
            }
            last_cpu = cpu;
        }
    }
    CHECK(first_cpu >= 0);
    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    CHECK(eal);
    const auto main_lcore = rte_lcore_id();
    auto binding = dpdk::PollThread::bind(first_cpu);
    CHECK(binding && main_lcore != LCORE_ID_ANY && rte_lcore_id() == main_lcore);

    bool rejected = false;
    std::thread foreign{[&] {
        const auto closed = binding->close();
        rejected = !closed && closed.error().code() == dpdk::DpdkErrorCode::kParamInvalid &&
                   closed.error().rte_errno_value() == EPERM && rte_lcore_id() == LCORE_ID_ANY;
    }};
    foreign.join();
    CHECK(rejected && binding->close() && rte_lcore_id() == main_lcore);

    int worker_result = 1;
    std::thread worker{[&] { worker_result = check_worker_binding(allowed, first_cpu, last_cpu); }};
    worker.join();
    CHECK(worker_result == 0 && eal->close());
    return 0;
}
