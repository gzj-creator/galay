#include "check.h"
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include "examples/cpp/dpdk/ring_fixture.h"

namespace dpdk = galay::dpdk;

int main() {
    const auto config = dpdk::example::ring_eal_config();
    auto owner = dpdk::Eal::init(config);
    if (!owner) {
        return dpdk::example::example_error(owner.error());
    }
    auto eal = std::move(*owner);
    CHECK(owner->close());
    const auto duplicate = dpdk::Eal::init(config);
    CHECK(!duplicate && duplicate.error().code() == dpdk::DpdkErrorCode::kEalInitFailed);
    CHECK(duplicate.error().rte_errno_value() == EALREADY);
    CHECK(eal.close() && eal.close());
    const auto after_close = dpdk::Eal::init(config);
    CHECK(!after_close && after_close.error().rte_errno_value() == EALREADY);
    return 0;
}
