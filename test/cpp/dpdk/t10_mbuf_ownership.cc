#include "check.h"
#include <galay/cpp/galay-dpdk/core/eal.h>
#include <galay/cpp/galay-dpdk/core/poll_loop.h>
#include "examples/cpp/dpdk/ring_fixture.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <sys/mman.h>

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

    // R1-16: Pre-check > UINT16_MAX headroom/length and > UINT_MAX bulk count, plus bulk alloc/free roundtrip.
    {
        constexpr size_t kOverU16 = static_cast<size_t>(std::numeric_limits<uint16_t>::max()) + 1;
        const auto over_hr = dpdk::Mempool::allocate_from(pool->native_handle(), kOverU16, 0, 0, 0);
        CHECK(!over_hr && over_hr.error().code() == dpdk::DpdkErrorCode::kMbufBounds);
        const auto over_len = dpdk::Mempool::allocate_from(pool->native_handle(), 0, kOverU16, 0, 0);
        CHECK(!over_len && over_len.error().code() == dpdk::DpdkErrorCode::kMbufBounds);

        std::array<rte_mbuf*, 4> bulk{};
        const auto bulk_over_hr = dpdk::Mempool::allocate_bulk_from(pool->native_handle(), bulk, kOverU16, 0, 0);
        CHECK(!bulk_over_hr && bulk_over_hr.error().code() == dpdk::DpdkErrorCode::kMbufBounds);
        const auto bulk_over_len = dpdk::Mempool::allocate_bulk_from(pool->native_handle(), bulk, 0, kOverU16, 0);
        CHECK(!bulk_over_len && bulk_over_len.error().code() == dpdk::DpdkErrorCode::kMbufBounds);
        CHECK(pool->available() == 63);

        CHECK(dpdk::Mempool::allocate_bulk_from(pool->native_handle(), bulk, 64, 32, 0).has_value());
        CHECK(pool->available() == 59);
        dpdk::Mempool::free_bulk(bulk);
        CHECK(pool->available() == 63);

        if constexpr (sizeof(size_t) > sizeof(unsigned)) {
            const size_t over_uint_count = static_cast<size_t>(std::numeric_limits<unsigned>::max()) + 2;
            const size_t map_bytes = over_uint_count * sizeof(rte_mbuf*);
            void* reserved = ::mmap(nullptr, map_bytes, PROT_NONE,
                                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            CHECK(reserved != MAP_FAILED);
            std::span<rte_mbuf*> oversized{static_cast<rte_mbuf**>(reserved), over_uint_count};
            const auto over_bulk = dpdk::Mempool::allocate_bulk_from(pool->native_handle(), oversized, 0, 0, 0);
            CHECK(!over_bulk && over_bulk.error().code() == dpdk::DpdkErrorCode::kParamInvalid);
            CHECK(over_bulk.error().rte_errno_value() == EINVAL);
            CHECK(::munmap(reserved, map_bytes) == 0);
            CHECK(pool->available() == 63);
        }
    }

    CHECK(pool->close());
    CHECK(eal->close());
    return 0;
}
