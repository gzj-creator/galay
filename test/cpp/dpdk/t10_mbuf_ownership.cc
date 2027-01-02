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

    // DPDK-R1-03: Mbuf::chain exclusive refcnt, self/overlap cycle prevention, and nb_segs / pkt_len overflow checks.
    {
        // 1) Shared single-segment head (refcnt > 1) rejected with kParamInvalid (EINVAL), preserving tail ownership.
        {
            auto head = pool->allocate(64, 16);
            auto tail = pool->allocate(64, 24);
            CHECK(head && tail);
            const rte_mbuf* orig_tail = tail->raw();
            auto shared_head = head->retain();
            CHECK(rte_mbuf_refcnt_read(head->raw()) == 2);
            const auto res = head->chain(std::move(*tail));
            CHECK(!res && res.error().code() == dpdk::DpdkErrorCode::kParamInvalid);
            CHECK(res.error().rte_errno_value() == EINVAL);
            CHECK(*tail && tail->raw() == orig_tail && head->segment_count() == 1);
        }
        CHECK(pool->available() == 63);

        // 1b) Multi-segment chain where a non-head segment has refcnt > 1 rejected without double-free.
        {
            auto h1 = pool->allocate(64, 16);
            auto h2 = pool->allocate(64, 16);
            auto tail = pool->allocate(64, 24);
            CHECK(h1 && h2 && tail);
            const rte_mbuf* orig_tail = tail->raw();
            auto shared_seg2 = h2->retain();
            // Restore refcnt to 1 temporarily to build h1->h2, then bump seg2 refcnt to 2 to simulate shared tail segment.
            shared_seg2 = dpdk::Mbuf{};
            CHECK(h1->chain(std::move(*h2)) && h1->segment_count() == 2);
            rte_mbuf* seg2_raw = h1->raw()->next;
            rte_mbuf_refcnt_update(seg2_raw, 1);
            CHECK(rte_mbuf_refcnt_read(h1->raw()) == 1 && rte_mbuf_refcnt_read(seg2_raw) == 2);
            const auto res = h1->chain(std::move(*tail));
            CHECK(!res && res.error().code() == dpdk::DpdkErrorCode::kParamInvalid);
            CHECK(res.error().rte_errno_value() == EINVAL);
            CHECK(*tail && tail->raw() == orig_tail && h1->segment_count() == 2);
            rte_pktmbuf_free_seg(seg2_raw);
        }
        CHECK(pool->available() == 63);

        // 2) Self-chain and overlapping segment chain rejected with kParamInvalid (EINVAL) and zero cycle.
        {
            auto self_pkt = pool->allocate(64, 16);
            CHECK(self_pkt);
            auto self_alias = dpdk::Mbuf::adopt(self_pkt->raw());
            const auto self_res = self_pkt->chain(std::move(self_alias));
            CHECK(!self_res && self_res.error().code() == dpdk::DpdkErrorCode::kParamInvalid);
            CHECK(self_res.error().rte_errno_value() == EINVAL);
            CHECK(self_alias.release() == self_pkt->raw() && self_pkt->segment_count() == 1);

            auto seg_a = pool->allocate(64, 16);
            auto seg_b = pool->allocate(64, 16);
            CHECK(seg_a && seg_b);
            rte_mbuf* b_raw = seg_b->raw();
            CHECK(seg_a->chain(std::move(*seg_b)) && seg_a->segment_count() == 2);
            auto overlap_tail = dpdk::Mbuf::adopt(b_raw);
            const auto overlap_res = seg_a->chain(std::move(overlap_tail));
            CHECK(!overlap_res && overlap_res.error().code() == dpdk::DpdkErrorCode::kParamInvalid);
            CHECK(overlap_res.error().rte_errno_value() == EINVAL);
            CHECK(overlap_tail.release() == b_raw && seg_a->segment_count() == 2 && b_raw->next == nullptr);
        }
        CHECK(pool->available() == 63);

        // 3) nb_segs > RTE_MBUF_MAX_NB_SEGS and pkt_len > UINT32_MAX overflow rejected with kMbufBounds (EOVERFLOW).
        {
            auto head = pool->allocate(64, 16);
            auto tail = pool->allocate(64, 24);
            CHECK(head && tail);
            const rte_mbuf* orig_tail = tail->raw();

            head->raw()->nb_segs = RTE_MBUF_MAX_NB_SEGS;
            const auto seg_over = head->chain(std::move(*tail));
            head->raw()->nb_segs = 1;
            CHECK(!seg_over && seg_over.error().code() == dpdk::DpdkErrorCode::kMbufBounds);
            CHECK(seg_over.error().rte_errno_value() == EOVERFLOW);
            CHECK(*tail && tail->raw() == orig_tail);

            const uint32_t saved_pkt_len = head->raw()->pkt_len;
            head->raw()->pkt_len = std::numeric_limits<uint32_t>::max() - 8;
            const auto len_over = head->chain(std::move(*tail));
            head->raw()->pkt_len = saved_pkt_len;
            CHECK(!len_over && len_over.error().code() == dpdk::DpdkErrorCode::kMbufBounds);
            CHECK(len_over.error().rte_errno_value() == EOVERFLOW);
            CHECK(*tail && tail->raw() == orig_tail);
        }
        CHECK(pool->available() == 63);
    }

    CHECK(pool->close());
    CHECK(eal->close());
    return 0;
}
