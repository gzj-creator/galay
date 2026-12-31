/** @file segment.cc
 *  @brief TCP 段选项编码、truesize 载荷引用管理与头部分离编码实现。
 */
#include "segment.h"
#include <galay/cpp/galay-net/common/binary.h>
#include <galay/cpp/galay-net/common/checksum.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <new>
#include <vector>

namespace galay::tcp {
namespace {

struct OwnedBytes {
    std::vector<std::byte> bytes;
    std::atomic<size_t> refs{1};
};

TcpPayload adopt_owned_bytes(OwnedBytes* owned) noexcept {
    const auto size = static_cast<uint32_t>(owned->bytes.size());
    return TcpPayload::adopt(owned->bytes, owned, [](void* owner) noexcept {
        static_cast<OwnedBytes*>(owner)->refs.fetch_add(1, std::memory_order_relaxed);
    }, [](void* owner) noexcept {
        auto* buffer = static_cast<OwnedBytes*>(owner);
        if (buffer->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete buffer;
        }
    }, size);
}

constexpr size_t kSmallPayloadCapacity = 256;
constexpr uint32_t kEmptySmallIndex = 0xffffffffU;
constexpr uint32_t kBlocksPerSlab = 64;
constexpr uint32_t kMaxSmallSlabs = 1024;
constexpr size_t kTlsCacheCapacity = 64;
constexpr size_t kBatchTransferCount = 32;

struct alignas(64) SmallBytesBlock {
    std::atomic<size_t> refs{1};
    std::atomic<uint32_t> next_leader{kEmptySmallIndex};
    uint32_t pool_index = kEmptySmallIndex;
    uint32_t next_in_batch = kEmptySmallIndex;
    std::array<std::byte, kSmallPayloadCapacity> data{};
};

class SmallPayloadPool {
public:
    static SmallPayloadPool& instance() noexcept {
        static auto* pool = new SmallPayloadPool();
        return *pool;
    }

    SmallBytesBlock* block_at(uint32_t idx) const noexcept {
        const uint32_t slab_idx = idx / kBlocksPerSlab;
        const uint32_t offset = idx % kBlocksPerSlab;
        SmallBytesBlock* slab = m_slabs[slab_idx].load(std::memory_order_acquire);
        return slab + offset;
    }

    void push_batch(std::span<const uint32_t> indices) noexcept {
        if (indices.empty()) {
            return;
        }
        const uint32_t leader_idx = indices[0];
        SmallBytesBlock* prev = block_at(leader_idx);
        for (size_t i = 1; i < indices.size(); ++i) {
            prev->next_in_batch = indices[i];
            prev = block_at(indices[i]);
        }
        prev->next_in_batch = kEmptySmallIndex;

        SmallBytesBlock* leader = block_at(leader_idx);
        uint64_t cur = m_free_head.load(std::memory_order_relaxed);
        for (;;) {
            const uint32_t cur_idx = static_cast<uint32_t>(cur & 0xffffffffULL);
            const uint32_t next_tag = static_cast<uint32_t>(cur >> 32) + 1u;
            leader->next_leader.store(cur_idx, std::memory_order_relaxed);
            const uint64_t desired = (static_cast<uint64_t>(next_tag) << 32) | leader_idx;
            if (m_free_head.compare_exchange_weak(
                    cur, desired, std::memory_order_release, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    uint32_t pop_batch_leader() noexcept {
        uint64_t cur = m_free_head.load(std::memory_order_acquire);
        for (;;) {
            const uint32_t cur_idx = static_cast<uint32_t>(cur & 0xffffffffULL);
            if (cur_idx == kEmptySmallIndex) {
                return kEmptySmallIndex;
            }
            const uint32_t next_idx = block_at(cur_idx)->next_leader.load(std::memory_order_relaxed);
            const uint32_t next_tag = static_cast<uint32_t>(cur >> 32) + 1u;
            const uint64_t desired = (static_cast<uint64_t>(next_tag) << 32) | next_idx;
            if (m_free_head.compare_exchange_weak(
                    cur, desired, std::memory_order_acquire, std::memory_order_acquire)) {
                return cur_idx;
            }
        }
    }

    SmallBytesBlock* allocate_slab_and_fill(std::span<uint32_t, kTlsCacheCapacity> cache_slots,
                                            size_t& cache_count) noexcept {
        uint32_t slab_idx = m_slab_count.load(std::memory_order_relaxed);
        for (;;) {
            if (slab_idx >= kMaxSmallSlabs) {
                return nullptr;
            }
            if (m_slab_count.compare_exchange_weak(
                    slab_idx, slab_idx + 1, std::memory_order_relaxed, std::memory_order_relaxed)) {
                break;
            }
        }
        auto* slab = new (std::nothrow) SmallBytesBlock[kBlocksPerSlab];
        if (!slab) {
            return nullptr;
        }
        const uint32_t base = slab_idx * kBlocksPerSlab;
        for (uint32_t i = 0; i < kBlocksPerSlab; ++i) {
            slab[i].pool_index = base + i;
        }
        m_slabs[slab_idx].store(slab, std::memory_order_release);

        std::array<uint32_t, kBatchTransferCount> global_batch{};
        for (uint32_t i = 0; i < kBatchTransferCount; ++i) {
            global_batch[i] = base + kBatchTransferCount + i;
        }
        push_batch(global_batch);

        for (uint32_t i = 1; i < kBatchTransferCount; ++i) {
            cache_slots[cache_count++] = base + i;
        }
        slab[0].refs.store(1, std::memory_order_relaxed);
        slab[0].next_in_batch = kEmptySmallIndex;
        return &slab[0];
    }

private:
    std::array<std::atomic<SmallBytesBlock*>, kMaxSmallSlabs> m_slabs{};
    std::atomic<uint32_t> m_slab_count{0};
    std::atomic<uint64_t> m_free_head{static_cast<uint64_t>(kEmptySmallIndex)};
};

struct TlsSmallCache {
    std::array<uint32_t, kTlsCacheCapacity> slots{};
    size_t count = 0;

    ~TlsSmallCache() {
        if (count > 0) {
            SmallPayloadPool::instance().push_batch(std::span{slots}.first(count));
            count = 0;
        }
    }
};

thread_local TlsSmallCache g_tls_small_cache{};

void retain_small_block(void* owner) noexcept {
    static_cast<SmallBytesBlock*>(owner)->refs.fetch_add(1, std::memory_order_relaxed);
}

void release_small_block(void* owner) noexcept {
    auto* block = static_cast<SmallBytesBlock*>(owner);
    if (block->refs.fetch_sub(1, std::memory_order_acq_rel) != 1) {
        return;
    }
    auto& cache = g_tls_small_cache;
    if (cache.count == kTlsCacheCapacity) {
        SmallPayloadPool::instance().push_batch(
            std::span{cache.slots}.subspan(kTlsCacheCapacity - kBatchTransferCount, kBatchTransferCount));
        cache.count -= kBatchTransferCount;
    }
    cache.slots[cache.count++] = block->pool_index;
}

SmallBytesBlock* acquire_small_block() noexcept {
    auto& cache = g_tls_small_cache;
    auto& pool = SmallPayloadPool::instance();
    if (cache.count == 0) {
        const uint32_t leader_idx = pool.pop_batch_leader();
        if (leader_idx == kEmptySmallIndex) {
            return pool.allocate_slab_and_fill(cache.slots, cache.count);
        }
        uint32_t cur = pool.block_at(leader_idx)->next_in_batch;
        pool.block_at(leader_idx)->next_in_batch = kEmptySmallIndex;
        while (cur != kEmptySmallIndex && cache.count < kTlsCacheCapacity) {
            SmallBytesBlock* member = pool.block_at(cur);
            const uint32_t next = member->next_in_batch;
            member->next_in_batch = kEmptySmallIndex;
            cache.slots[cache.count++] = cur;
            cur = next;
        }
        SmallBytesBlock* leader = pool.block_at(leader_idx);
        leader->refs.store(1, std::memory_order_relaxed);
        return leader;
    }
    const uint32_t idx = cache.slots[--cache.count];
    SmallBytesBlock* block = pool.block_at(idx);
    block->refs.store(1, std::memory_order_relaxed);
    return block;
}

size_t encode_options(const TcpSegment& segment, std::span<std::byte, 40> out) noexcept {
    size_t offset = 0;
    if (segment.flags.syn) {
        if (segment.maximum_segment_size) {
            net::write_be16(out, offset, 0x0204);
            net::write_be16(out, offset + 2, *segment.maximum_segment_size);
            offset += 4;
        }
        if (segment.sack_permitted) {
            net::write_be16(out, offset, 0x0402);
            offset += 2;
        }
    }
    if (segment.timestamp) {
        if (!segment.flags.syn) {
            net::write_be16(out, offset, 0x0101);
            offset += 2;
        }
        net::write_be16(out, offset, 0x080a);
        net::write_be32(out, offset + 2, segment.timestamp->first);
        net::write_be32(out, offset + 6, segment.timestamp->second);
        offset += 10;
    }
    if (segment.flags.syn && segment.window_scale) {
        out[offset++] = std::byte{1};
        net::write_be16(out, offset, 0x0303);
        out[offset + 2] = static_cast<std::byte>(*segment.window_scale);
        offset += 3;
    }
    if (!segment.flags.syn && segment.sack_count) {
        const size_t count = std::min<size_t>(segment.sack_count, segment.timestamp ? 3 : 4);
        net::write_be16(out, offset, 0x0101);
        out[offset + 2] = std::byte{5};
        out[offset + 3] = static_cast<std::byte>(2 + count * 8);
        offset += 4;
        for (size_t index = 0; index < count; ++index) {
            net::write_be32(out, offset, segment.sack[index].first);
            net::write_be32(out, offset + 4, segment.sack[index].second);
            offset += 8;
        }
    }
    return (offset + 3) & ~size_t{3};
}

} // namespace

TcpPayload::TcpPayload(const TcpPayload& other) {
    if (!other.m_scatter_spans.empty()) {
        *this = copy_spans(other.m_scatter_spans, other.m_scatter_size);
        return;
    }
    m_bytes = other.m_bytes;
    m_owner = other.m_owner;
    m_retain = other.m_retain;
    m_release = other.m_release;
    m_truesize = other.m_truesize;
    if (m_owner) {
        m_retain(m_owner);
    }
}

TcpPayload& TcpPayload::operator=(const TcpPayload& other) {
    if (this != &other) {
        *this = TcpPayload{other};
    }
    return *this;
}

TcpPayload::TcpPayload(TcpPayload&& other) noexcept
    : m_bytes(std::exchange(other.m_bytes, {})),
      m_scatter_spans(std::exchange(other.m_scatter_spans, {})),
      m_scatter_size(std::exchange(other.m_scatter_size, 0)),
      m_owner(std::exchange(other.m_owner, nullptr)),
      m_retain(other.m_retain), m_release(other.m_release),
      m_truesize(std::exchange(other.m_truesize, 0)) {}

TcpPayload& TcpPayload::operator=(TcpPayload&& other) noexcept {
    if (this != &other) {
        if (m_owner) {
            m_release(m_owner);
        }
        m_bytes = std::exchange(other.m_bytes, {});
        m_scatter_spans = std::exchange(other.m_scatter_spans, {});
        m_scatter_size = std::exchange(other.m_scatter_size, 0);
        m_owner = std::exchange(other.m_owner, nullptr);
        m_retain = other.m_retain;
        m_release = other.m_release;
        m_truesize = std::exchange(other.m_truesize, 0);
    }
    return *this;
}

TcpPayload::~TcpPayload() {
    if (m_owner) {
        m_release(m_owner);
    }
}

TcpPayload TcpPayload::borrow(std::span<const std::byte> bytes) noexcept {
    return adopt(bytes, nullptr, nullptr, nullptr, static_cast<uint32_t>(bytes.size()));
}

TcpPayload TcpPayload::borrow_spans(std::span<const std::span<const std::byte>> spans) noexcept {
    TcpPayload result;
    for (const auto part : spans) {
        result.m_scatter_size += part.size();
    }
    if (result.m_scatter_size != 0) {
        result.m_scatter_spans = spans;
        result.m_truesize = static_cast<uint32_t>(result.m_scatter_size);
    }
    return result;
}

TcpPayload TcpPayload::adopt(std::span<const std::byte> bytes, void* owner, Ref retain, Ref release,
                             uint32_t truesize) noexcept {
    TcpPayload result;
    result.m_bytes = bytes;
    result.m_owner = owner;
    result.m_retain = retain;
    result.m_release = release;
    result.m_truesize = truesize ? truesize : static_cast<uint32_t>(bytes.size());
    return result;
}

TcpPayload TcpPayload::copy(std::span<const std::byte> bytes) {
    if (bytes.empty()) {
        return {};
    }
    if (bytes.size() <= kSmallPayloadCapacity) {
        if (SmallBytesBlock* block = acquire_small_block()) {
            std::memcpy(block->data.data(), bytes.data(), bytes.size());
            return TcpPayload::adopt(std::span<const std::byte>{block->data.data(), bytes.size()},
                                     block, &retain_small_block, &release_small_block,
                                     static_cast<uint32_t>(bytes.size()));
        }
    }
    return adopt_owned_bytes(new OwnedBytes{{bytes.begin(), bytes.end()}});
}

TcpPayload TcpPayload::copy_spans(std::span<const std::span<const std::byte>> spans, size_t total_size) {
    if (total_size == 0 || spans.empty()) {
        return {};
    }
    if (spans.size() == 1) {
        return copy(spans.front().first(std::min(total_size, spans.front().size())));
    }
    if (total_size <= kSmallPayloadCapacity) {
        if (SmallBytesBlock* block = acquire_small_block()) {
            size_t written = 0;
            for (const auto sp : spans) {
                const size_t take = std::min(sp.size(), total_size - written);
                if (take > 0) {
                    std::memcpy(block->data.data() + written, sp.data(), take);
                    written += take;
                }
                if (written == total_size) {
                    break;
                }
            }
            return TcpPayload::adopt(std::span<const std::byte>{block->data.data(), written},
                                     block, &retain_small_block, &release_small_block,
                                     static_cast<uint32_t>(written));
        }
    }
    std::vector<std::byte> combined(total_size);
    size_t written = 0;
    for (const auto sp : spans) {
        const size_t take = std::min(sp.size(), total_size - written);
        if (take > 0) {
            std::memcpy(combined.data() + written, sp.data(), take);
            written += take;
        }
        if (written == total_size) {
            break;
        }
    }
    combined.resize(written);
    return adopt_owned_bytes(new OwnedBytes{std::move(combined)});
}

TcpPayload TcpPayload::from_vector(std::vector<std::byte>&& bytes) {
    if (bytes.empty()) {
        return {};
    }
    return adopt_owned_bytes(new OwnedBytes{std::move(bytes)});
}

TcpPayload TcpPayload::slice(size_t offset, size_t count) const {
    TcpPayload result{*this};
    result.m_bytes = result.m_bytes.subspan(offset, count);
    if (!m_owner || m_truesize <= m_bytes.size()) {
        result.m_truesize = static_cast<uint32_t>(result.m_bytes.size());
    }
    return result;
}

TcpSegment decode_segment(const net::Ipv4View& ip, const TcpView& wire, TcpPayload payload) noexcept {
    TcpSegment result{
        .flow = {ip.destination(), ip.source(), wire.destination_port(), wire.source_port()},
        .sequence = wire.sequence(), .acknowledgement = wire.acknowledgement(), .window = wire.window(),
        .flags = wire.flags(), .maximum_segment_size = wire.flags().syn ? wire.maximum_segment_size() : std::nullopt,
        .window_scale = wire.flags().syn ? wire.window_scale() : std::nullopt, .timestamp = wire.timestamp(),
        .sack_permitted = wire.flags().syn && wire.sack_permitted(), .payload = std::move(payload),
    };
    result.sack_count = static_cast<uint8_t>(wire.sack_blocks(result.sack));
    return result;
}

size_t segment_header_length(const TcpSegment& segment) noexcept {
    size_t length = 0;
    if (segment.flags.syn) {
        length = (segment.maximum_segment_size ? 4 : 0) + (segment.sack_permitted ? 2 : 0) +
                 (segment.timestamp ? 10 : 0) + (segment.window_scale ? 4 : 0);
    } else {
        length = (segment.timestamp ? 12 : 0) + (segment.sack_count ?
            4 + 8 * std::min<size_t>(segment.sack_count, segment.timestamp ? 3 : 4) : 0);
    }
    return TcpView::kMinHeaderLength + ((length + 3) & ~size_t{3});
}

std::expected<size_t, net::ParseError> encode_segment_header(std::span<std::byte> header_out,
                                                        const TcpSegment& segment,
                                                        TcpChecksumMode mode) noexcept {
    std::array<std::byte, 40> options{};
    const auto option_size = encode_options(segment, options);
    const auto prefix = TcpView::kMinHeaderLength + option_size;
    if (header_out.size() < prefix) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kTruncated, static_cast<uint32_t>(header_out.size())});
    }
    uint32_t payload_sum = 0;
    if (mode == TcpChecksumMode::kSoftware) {
        if (segment.payload.is_scattered()) {
            net::ChecksumAccumulator acc;
            for (const auto sp : segment.payload.scatter_spans()) {
                acc.add(sp);
            }
            payload_sum = acc.sum();
        } else {
            payload_sum = net::internet_checksum_sum(segment.payload.bytes());
        }
    }
    const TcpSpec spec{
        .source_port = segment.flow.local_port,
        .destination_port = segment.flow.remote_port,
        .sequence = segment.sequence,
        .acknowledgement = segment.acknowledgement,
        .flags = segment.flags,
        .window = segment.window,
        .options = std::span{options}.first(option_size),
    };
    return write_tcp_header(header_out.first(prefix), spec, segment.payload.size(), payload_sum,
                            segment.flow.local_address, segment.flow.remote_address, mode);
}

std::expected<size_t, net::ParseError> encode_segment(std::span<std::byte> out, const TcpSegment& segment,
                                                 bool skip_checksum) noexcept {
    std::array<std::byte, 40> options{};
    const auto option_size = encode_options(segment, options);
    const auto prefix = TcpView::kMinHeaderLength + option_size;
    const size_t payload_len = segment.payload.size();
    if (out.size() < prefix || out.size() - prefix != payload_len) {
        return std::unexpected(net::ParseError{net::ParseErrorCode::kBadTotalLength, static_cast<uint32_t>(out.size())});
    }
    if (segment.payload.is_scattered()) {
        size_t written = 0;
        for (const auto sp : segment.payload.scatter_spans()) {
            if (!sp.empty()) {
                std::memcpy(out.data() + prefix + written, sp.data(), sp.size());
                written += sp.size();
            }
        }
    } else {
        const auto bytes = segment.payload.bytes();
        if (!bytes.empty()) {
            std::memcpy(out.data() + prefix, bytes.data(), bytes.size());
        }
    }
    const TcpSpec spec{
        .source_port = segment.flow.local_port,
        .destination_port = segment.flow.remote_port,
        .sequence = segment.sequence,
        .acknowledgement = segment.acknowledgement,
        .flags = segment.flags,
        .window = segment.window,
        .options = std::span{options}.first(option_size),
    };
    const auto mode = (skip_checksum && segment.gso_mss >= 536) ? TcpChecksumMode::kHardwareTso
                    : (skip_checksum ? TcpChecksumMode::kHardwareChecksum : TcpChecksumMode::kSoftware);
    const std::span<const std::byte> written_payload{out.data() + prefix, payload_len};
    const uint32_t payload_sum =
        mode == TcpChecksumMode::kSoftware ? net::internet_checksum_sum(written_payload) : 0;
    const auto written = write_tcp_header(out.first(prefix), spec, payload_len, payload_sum,
                                          segment.flow.local_address, segment.flow.remote_address, mode);
    if (!written) {
        return std::unexpected(written.error());
    }
    return out.size();
}

} // namespace galay::tcp
