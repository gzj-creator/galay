#include "check.h"
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include "examples/cpp/dpdk/ring_fixture.h"

namespace dpdk = galay::dpdk;

int main() {
    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    CHECK(eal);
    auto pool = dpdk::Mempool::create({.capacity = 127});
    CHECK(pool);
    auto rings = dpdk::example::RingPair::create();
    CHECK(rings);
    const auto rss = dpdk::Port::start({.port_id = rings->local(), .queue_count = 2}, *pool);
    CHECK(!rss && rss.error().code() == dpdk::DpdkErrorCode::kRssConfigFailed);
    CHECK(rss.error().rte_errno_value() == ENOTSUP);
    const auto checksum = dpdk::Port::start({.port_id = rings->local(), .tx_offloads = RTE_ETH_TX_OFFLOAD_TCP_CKSUM}, *pool);
    CHECK(!checksum && checksum.error().code() == dpdk::DpdkErrorCode::kUnsupportedOffload);
    auto single = dpdk::Port::start({.port_id = rings->local()}, *pool);
    CHECK(single && single->rss_reta().empty() && single->close());
    return 0;
}
