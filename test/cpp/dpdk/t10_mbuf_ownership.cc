#include "check.h"
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include "examples/cpp/dpdk/ring_fixture.h"

namespace dpdk = galay::dpdk;

int main() {
    auto eal = dpdk::Eal::init(dpdk::example::ring_eal_config());
    CHECK(eal);
    auto pool = dpdk::Mempool::create({.capacity = 63});
    CHECK(pool && pool->available() == 63);
    {
        auto packet = pool->allocate(200, 8);
        CHECK(packet && pool->available() == 62 && packet->headroom().size() == 200);
        const auto premature_close = pool->close();
        CHECK(!premature_close && premature_close.error().code() == dpdk::DpdkErrorCode::kMempoolInUse);
        auto moved = std::move(*packet);
        CHECK(!*packet && moved.data().size() == 8);
        moved.data().front() = std::byte{42};
        const auto prepend = moved.prepend_span(14);
        CHECK(prepend && prepend->size() == 14 && moved.data().size() == 22);
        CHECK(moved.adjust_head(14) && moved.data().front() == std::byte{42});
        CHECK(!moved.adjust_head(9) && !moved.prepend_span(201) && !moved.trim(9));
        CHECK(moved.trim(1) && moved.data().size() == 7);
        auto* raw = moved.release();
        CHECK(raw && !moved && pool->available() == 62 && raw->pool->cache_size == 15);
        raw->ol_flags = RTE_MBUF_F_RX_IP_CKSUM_NONE | RTE_MBUF_F_RX_L4_CKSUM_BAD;
        auto adopted = dpdk::Mbuf::adopt(raw, 9);
        CHECK(adopted && adopted.queue() == 9 && adopted.data().front() == std::byte{42});
        CHECK(adopted.ip_checksum() == dpdk::ChecksumStatus::kUnverified);
        CHECK(adopted.l4_checksum() == dpdk::ChecksumStatus::kBad);
    }
    CHECK(pool->available() == 63);
    CHECK(!pool->allocate(10000, 1) && pool->available() == 63);
    CHECK(pool->close());
    CHECK(eal->close());
    return 0;
}
