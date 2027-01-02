#include "uring_poller.h"

#if POLLER_HAS_URING

#include <sched.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>

namespace galay::poller {

namespace {

constexpr int kSendNoSignalFlag =
#ifdef MSG_NOSIGNAL
    MSG_NOSIGNAL;
#else
    0x4000;
#endif

inline uint32_t next_gen(uint32_t g) noexcept {
    return g == UINT32_MAX ? 1u : (g + 1u);
}

inline bool kernel_at_least(unsigned req_major, unsigned req_minor) noexcept {
    utsname info{};
    if (::uname(&info) != 0) {
        return false;
    }
    const std::string_view rel(info.release);
    const size_t dot1 = rel.find('.');
    if (dot1 == std::string_view::npos) {
        return false;
    }
    const size_t dot2 = rel.find('.', dot1 + 1);
    const size_t minor_len = (dot2 == std::string_view::npos ? rel.size() : dot2) - (dot1 + 1);
    unsigned major = 0;
    unsigned minor = 0;
    const auto r1 = std::from_chars(rel.data(), rel.data() + dot1, major);
    const auto r2 = std::from_chars(rel.data() + dot1 + 1, rel.data() + dot1 + 1 + minor_len, minor);
    if (r1.ec != std::errc{} || r2.ec != std::errc{}) {
        return false;
    }
    return major > req_major || (major == req_major && minor >= req_minor);
}

inline unsigned poll_mask_to_linux(uint8_t mask) noexcept {
    unsigned out = 0;
    if (mask & kPollRead)  out |= POLLIN | POLLRDHUP;
    if (mask & kPollWrite) out |= POLLOUT;
    return out;
}

}  // namespace

uint64_t IoUringPoller::allocate_thread_tag() noexcept {
    static std::atomic<uint64_t> g_next_tag{1};
    return g_next_tag.fetch_add(1, std::memory_order_relaxed);
}

// ==================== UringBufPool 冷路径实现 ====================

IoUringPoller::UringBufPool* IoUringPoller::UringBufPool::create(
    io_uring* target_ring, uint16_t count, uint16_t group_id,
    uint32_t single_size, PollError& out_err) noexcept
{
    if (count == 0 || single_size == 0) {
        out_err = PollErrorFactory::from_code(PollErrorCode::kInvalidArg, PollOp::kOpen, EINVAL);
        return nullptr;
    }
    uint32_t pow2 = std::bit_ceil(static_cast<uint32_t>(count));
    if (pow2 > 32768u) {
        pow2 = 32768u;
    }
    const uint16_t ring_entries = static_cast<uint16_t>(pow2);

    auto* pool = new (std::nothrow) UringBufPool();
    if (pool == nullptr) {
        out_err = PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kOpen, ENOMEM);
        return nullptr;
    }
    pool->ring = target_ring;
    pool->owner_tag = current_thread_tag();
    pool->entries = ring_entries;
    pool->bgid = group_id;
    pool->buf_size = single_size;
    pool->mask = io_uring_buf_ring_mask(ring_entries);

    int ret = 0;
    pool->buf_ring = io_uring_setup_buf_ring(target_ring, ring_entries, group_id, 0, &ret);
    if (pool->buf_ring == nullptr || ret < 0) {
        out_err = ret < 0 ? PollErrorFactory::from_uring_res(ret, PollOp::kOpen)
                          : PollErrorFactory::from_last_errno(PollOp::kOpen);
        delete pool;
        return nullptr;
    }
    io_uring_buf_ring_init(pool->buf_ring);

    const size_t total_bytes = static_cast<size_t>(ring_entries) * static_cast<size_t>(single_size);
    const size_t align = total_bytes >= (2u * 1024u * 1024u) ? (2u * 1024u * 1024u) : 4096u;
    void* raw = nullptr;
    if (::posix_memalign(&raw, align, total_bytes) != 0 || raw == nullptr) {
        raw = nullptr;
        if (align > 4096u && ::posix_memalign(&raw, 4096u, total_bytes) != 0) {
            raw = nullptr;
        }
    }
#ifdef MADV_HUGEPAGE
    if (raw != nullptr && total_bytes >= (2u * 1024u * 1024u)) {
        (void)::madvise(raw, total_bytes, MADV_HUGEPAGE);
    }
#endif
    pool->slab = static_cast<uint8_t*>(raw);
    pool->remote_next = new (std::nothrow) uint32_t[ring_entries];
    if (pool->slab == nullptr || pool->remote_next == nullptr) {
        (void)io_uring_free_buf_ring(target_ring, pool->buf_ring, ring_entries, group_id);
        pool->buf_ring = nullptr;
        pool->destroy_storage();
        delete pool;
        out_err = PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kOpen, ENOMEM);
        return nullptr;
    }

    for (uint16_t bid = 0; bid < ring_entries; ++bid) {
        pool->remote_next[bid] = kRemoteEnd;
        io_uring_buf_ring_add(pool->buf_ring,
                              pool->slab + static_cast<size_t>(bid) * single_size,
                              static_cast<unsigned>(single_size),
                              bid,
                              pool->mask,
                              bid);
    }
    pool->remote_head.store(kRemoteEnd, std::memory_order_relaxed);
    io_uring_buf_ring_advance(pool->buf_ring, ring_entries);
    out_err = PollErrorFactory::ok();
    return pool;
}

void IoUringPoller::UringBufPool::destroy_storage() noexcept {
    delete[] remote_next;
    remote_next = nullptr;
    if (slab != nullptr) {
        std::free(slab);
        slab = nullptr;
    }
}

void IoUringPoller::UringBufPool::retain() noexcept {
    ref_count.fetch_add(1, std::memory_order_relaxed);
}

void IoUringPoller::UringBufPool::release_ref() noexcept {
    if (ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        destroy_storage();
        delete this;
    }
}

void IoUringPoller::UringBufPool::recycle_remote(uint16_t bid) noexcept {
    if (bid >= entries || !active.load(std::memory_order_acquire) || remote_next == nullptr) {
        return;
    }
    uint32_t head = remote_head.load(std::memory_order_relaxed);
    do {
        if (head == kRemoteClosed) {
            return;
        }
        remote_next[bid] = head;
    } while (!remote_head.compare_exchange_weak(
        head, static_cast<uint32_t>(bid),
        std::memory_order_release, std::memory_order_relaxed));
}

void IoUringPoller::UringBufPool::recycle(uint16_t bid) noexcept {
    if (bid >= entries || !active.load(std::memory_order_acquire)) {
        return;
    }
    if (current_thread_tag() == owner_tag) {
        recycle_local(bid);
        return;
    }
    recycle_remote(bid);
}

void IoUringPoller::UringBufPool::drain_remote() noexcept {
    if (remote_next == nullptr) {
        return;
    }
    uint32_t cur = remote_head.load(std::memory_order_relaxed);
    if (cur == kRemoteEnd || cur == kRemoteClosed) {
        return;
    }
    cur = remote_head.exchange(kRemoteEnd, std::memory_order_acq_rel);
    if (cur == kRemoteClosed) {
        remote_head.store(kRemoteClosed, std::memory_order_release);
        return;
    }
    while (cur != kRemoteEnd && cur != kRemoteClosed) {
        const uint32_t next = remote_next[cur];
        remote_next[cur] = kRemoteEnd;
        recycle_local(static_cast<uint16_t>(cur));
        cur = next;
    }
}

void IoUringPoller::UringBufPool::flush() noexcept {
    if (!active.load(std::memory_order_relaxed) || buf_ring == nullptr) {
        return;
    }
    drain_remote();
    if (pending_advance > 0) {
        io_uring_buf_ring_advance(buf_ring, pending_advance);
        pending_advance = 0;
    }
}

void IoUringPoller::UringBufPool::shutdown_and_detach() noexcept {
    active.store(false, std::memory_order_release);
    remote_head.store(kRemoteClosed, std::memory_order_release);
    pending_advance = 0;
    if (buf_ring != nullptr && ring != nullptr) {
        (void)io_uring_free_buf_ring(ring, buf_ring, entries, bgid);
        buf_ring = nullptr;
    }
    ring = nullptr;
    release_ref();
}

PollBufPoolLease IoUringPoller::UringBufPool::make_lease() noexcept {
    return PollBufPoolLease{
        .control = this,
        .retain_fn = [](void* p) noexcept { static_cast<UringBufPool*>(p)->retain(); },
        .release_pool_fn = [](void* p) noexcept { static_cast<UringBufPool*>(p)->release_ref(); },
        .recycle_buf_fn = [](void* p, uint32_t tok) noexcept {
            uint16_t gid = 0;
            uint16_t bid = 0;
            if (detail::decode_buf_token(tok, gid, bid)) {
                auto* pool = static_cast<UringBufPool*>(p);
                if (pool->bgid == gid) {
                    pool->recycle(bid);
                }
            }
        },
    };
}

// ==================== 请求槽与生命周期管理 ====================

IoUringPoller::IoUringPoller() noexcept {
    init_inline_slots();
}

IoUringPoller::~IoUringPoller() noexcept {
    close();
    delete[] m_slot_table;
    m_slot_table = nullptr;
    while (m_slot_blocks != nullptr) {
        SlotBlock* next = m_slot_blocks->next;
        delete m_slot_blocks;
        m_slot_blocks = next;
    }
}

void IoUringPoller::init_inline_slots() noexcept {
    m_slot_count = static_cast<uint32_t>(kInlineSlotCount);
    m_free_slots = nullptr;
    for (size_t i = kInlineSlotCount; i > 0; --i) {
        UringReqSlot& s = m_inline_slots[i - 1];
        s.slot_id = static_cast<uint32_t>(i - 1);
        s.generation = 1;
        s.state_bits = 0;
        s.next_free = m_free_slots;
        m_free_slots = &s;
    }
}

bool IoUringPoller::grow_req_slots() noexcept {
    const uint32_t new_total = m_slot_count + static_cast<uint32_t>(SlotBlock::kBlockSize);
    if (new_total > m_slot_cap) {
        const uint32_t new_cap = m_slot_cap == 0
            ? std::max<uint32_t>(128u, new_total)
            : std::max<uint32_t>(new_total, m_slot_cap * 2u);
        auto** next = new (std::nothrow) UringReqSlot*[new_cap];
        if (next == nullptr) {
            return false;
        }
        if (m_slot_table == nullptr) {
            for (size_t i = 0; i < kInlineSlotCount; ++i) {
                next[i] = &m_inline_slots[i];
            }
        } else {
            std::memcpy(next, m_slot_table, m_slot_count * sizeof(UringReqSlot*));
            delete[] m_slot_table;
        }
        m_slot_table = next;
        m_slot_cap = new_cap;
    }
    auto* blk = new (std::nothrow) SlotBlock();
    if (blk == nullptr) {
        return false;
    }
    blk->next = m_slot_blocks;
    m_slot_blocks = blk;
    for (size_t i = 0; i < SlotBlock::kBlockSize; ++i) {
        UringReqSlot& s = blk->slots[i];
        s.slot_id = m_slot_count++;
        s.generation = 1;
        s.state_bits = 0;
        m_slot_table[s.slot_id] = &s;
        s.next_free = m_free_slots;
        m_free_slots = &s;
    }
    return true;
}

void IoUringPoller::bind_fd_owner(FdEntry* entry, void* user_data) noexcept {
    if (entry == nullptr) {
        return;
    }
    if (is_owner_detached(*entry)) {
        entry->generation = next_gen(entry->generation);
        entry->slot_gen[0] = next_gen(entry->slot_gen[0]);
        entry->slot_gen[1] = next_gen(entry->slot_gen[1]);
    }
    entry->user_data = user_data;
    entry->flags = user_data != nullptr ? kFdFlagHasUserData : uint8_t{0};
}

IoUringPoller::UringReqSlot* IoUringPoller::acquire_req_slot(int fd, uint8_t fd_slot,
                                                             FdEntry* entry,
                                                             PollOp op, uint32_t flags,
                                                             void* user_data) noexcept {
    if (m_free_slots == nullptr && !grow_req_slots()) [[unlikely]] {
        return nullptr;
    }
    UringReqSlot* s = m_free_slots;
    m_free_slots = s->next_free;
    s->next_free = nullptr;
    s->state_bits = kSlotInUse;
    s->watch_mask = 0;
    s->fd = fd;
    s->fd_slot = fd_slot;
    s->fd_entry = entry;
    s->fd_gen = entry != nullptr ? entry->generation : 0u;
    s->slot_gen = entry != nullptr ? entry->slot_gen[fd_slot] : 0u;
    s->user_data = user_data;
    s->sqe_ptr = nullptr;
    s->submit_epoch = m_submit_epoch;
    s->op = op;
    s->flags = flags;
    s->result_value = 0;
    s->result_flags = 0;
    s->out_addr = nullptr;
    s->out_addr_len = nullptr;
    s->addr_len = 0;
    return s;
}

IoUringPoller::UringReqSlot* IoUringPoller::find_req_slot(PollReqToken token) noexcept {
    if (!token.valid()) {
        return nullptr;
    }
    UringReqSlot* s = slot_by_id(token.slot_id());
    if (s == nullptr || !s->has_state(kSlotInUse) || s->generation != token.generation()) {
        return nullptr;
    }
    return s;
}

void IoUringPoller::recycle_req_slot(UringReqSlot* s) noexcept {
    if (s == nullptr || !s->has_state(kSlotInUse)) {
        return;
    }
    s->out_addr = nullptr;
    s->out_addr_len = nullptr;
    s->result_value = 0;
    s->result_flags = 0;
    s->submit_epoch = 0;
    s->flags = 0;
    recycle_req_slot_fast(s);
}

int IoUringPoller::try_init_ring(unsigned queue_depth, unsigned flags,
                                 bool sqpoll, uint32_t sqpoll_idle_ms,
                                 int32_t sqpoll_cpu) noexcept {
    io_uring_params params{};
    params.flags = flags;
    if (sqpoll) {
        params.sq_thread_idle = sqpoll_idle_ms > 0 ? sqpoll_idle_ms : 1000u;
        if (sqpoll_cpu >= 0) {
            params.flags |= IORING_SETUP_SQ_AFF;
            params.sq_thread_cpu = static_cast<uint32_t>(sqpoll_cpu);
        }
    }

    const int ret = io_uring_queue_init_params(queue_depth, &m_ring, &params);
    if (ret < 0) {
        return ret;
    }

#if POLLER_URING_HAS_REG_WAIT
    if ((params.flags & IORING_SETUP_R_DISABLED) != 0) {
        const long sys_page = ::sysconf(_SC_PAGESIZE);
        const size_t page_bytes = sys_page > 0 ? static_cast<size_t>(sys_page) : 4096u;
        void* raw_reg = nullptr;
        if (::posix_memalign(&raw_reg, page_bytes, page_bytes) == 0 && raw_reg != nullptr) {
            std::memset(raw_reg, 0, page_bytes);
            io_uring_region_desc rd{};
            rd.user_addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(raw_reg));
            rd.size = page_bytes;
            rd.flags = IORING_MEM_REGION_TYPE_USER;
            io_uring_mem_region_reg mr{};
            mr.region_uptr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&rd));
            mr.flags = IORING_MEM_REGION_REG_WAIT_ARG;
            if (io_uring_register_region(&m_ring, &mr) == 0) {
                m_reg_wait = static_cast<io_uring_reg_wait*>(raw_reg);
                m_reg_wait_enabled = true;
            } else {
                std::free(raw_reg);
            }
        }
    }
#endif

#ifdef IORING_SETUP_R_DISABLED
    if ((params.flags & IORING_SETUP_R_DISABLED) != 0) {
        const int en_ret = io_uring_enable_rings(&m_ring);
        if (en_ret < 0) {
            io_uring_queue_exit(&m_ring);
#if POLLER_URING_HAS_REG_WAIT
            if (m_reg_wait != nullptr) {
                std::free(m_reg_wait);
                m_reg_wait = nullptr;
            }
#endif
            m_reg_wait_enabled = false;
            return en_ret;
        }
    }
#endif
    return 0;
}

PollError IoUringPoller::open(const PollerConfig& cfg) noexcept {
    if (m_ring_initialized || m_event_fd >= 0) {
        close();
    }
    detail::copy_config_scalars(m_config, cfg);
    m_busy_spin_ns = detail::resolve_busy_spin_ns(cfg.wait_mode, cfg.busy_spin_ns);
    m_last_error.store(0, std::memory_order_release);
    m_wake.clear_pending();

    m_event_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (m_event_fd < 0) {
        return record_error(PollErrorFactory::from_last_errno(PollOp::kOpen));
    }

    const unsigned queue_depth = std::max<uint32_t>(cfg.queue_depth, 2u);
    if (!m_deferred_cqes.reserve(std::max<size_t>(static_cast<size_t>(queue_depth) * 2u, 128u))) {
        (void)::close(m_event_fd);
        m_event_fd = -1;
        m_busy_spin_ns = 0;
        return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kOpen, ENOMEM));
    }

    const bool use_sqpoll = detail::wait_mode_uses_sqpoll(cfg.wait_mode);
    int init_ret = -EINVAL;

    if (use_sqpoll) {
        const unsigned sqpoll_flag_candidates[] = {
#if defined(IORING_SETUP_NO_SQARRAY) && defined(IORING_SETUP_SINGLE_ISSUER) && defined(IORING_SETUP_R_DISABLED)
            IORING_SETUP_SQPOLL | IORING_SETUP_NO_SQARRAY | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_R_DISABLED,
#endif
#if defined(IORING_SETUP_NO_SQARRAY) && defined(IORING_SETUP_SINGLE_ISSUER)
            IORING_SETUP_SQPOLL | IORING_SETUP_NO_SQARRAY | IORING_SETUP_SINGLE_ISSUER,
#endif
#if defined(IORING_SETUP_NO_SQARRAY)
            IORING_SETUP_SQPOLL | IORING_SETUP_NO_SQARRAY,
#endif
#if defined(IORING_SETUP_SINGLE_ISSUER)
            IORING_SETUP_SQPOLL | IORING_SETUP_SINGLE_ISSUER,
#endif
            IORING_SETUP_SQPOLL,
        };

        auto try_cpu = [&](int32_t cpu) noexcept -> bool {
            for (unsigned fl : sqpoll_flag_candidates) {
                unsigned cur_depth = queue_depth;
                for (;;) {
                    init_ret = try_init_ring(cur_depth, fl, true, cfg.sqpoll_idle_ms, cpu);
                    if (init_ret >= 0) {
                        m_sqpoll_cpu = cpu;
                        return true;
                    }
                    if (init_ret != -ENOMEM || cur_depth <= 16u) {
                        break;
                    }
                    cur_depth = std::max<unsigned>(16u, cur_depth >> 1);
                }
            }
            return false;
        };

        bool opened = false;
        if (cfg.sqpoll_cpus.empty()) {
            opened = try_cpu(-1);
        } else if (cfg.sqpoll_cpus.size() == 1) {
            opened = try_cpu(static_cast<int32_t>(cfg.sqpoll_cpus[0]));
        } else {
            const int cur_cpu = ::sched_getcpu();
            for (const unsigned cand : cfg.sqpoll_cpus) {
                if (static_cast<int>(cand) != cur_cpu && try_cpu(static_cast<int32_t>(cand))) {
                    opened = true;
                    break;
                }
            }
            if (!opened && cur_cpu >= 0) {
                for (const unsigned cand : cfg.sqpoll_cpus) {
                    if (static_cast<int>(cand) == cur_cpu && try_cpu(static_cast<int32_t>(cand))) {
                        opened = true;
                        break;
                    }
                }
            }
        }

        if (!opened) {
            (void)::close(m_event_fd);
            m_event_fd = -1;
            m_busy_spin_ns = 0;
            return record_error(PollErrorFactory::from_uring_res(init_ret, PollOp::kOpen));
        }
        m_sqpoll_enabled = true;
    } else {
        const unsigned default_flag_candidates[] = {
#if defined(IORING_SETUP_R_DISABLED) && defined(IORING_SETUP_NO_SQARRAY) && defined(IORING_SETUP_SINGLE_ISSUER) && defined(IORING_SETUP_DEFER_TASKRUN)
            IORING_SETUP_R_DISABLED | IORING_SETUP_NO_SQARRAY | IORING_SETUP_SINGLE_ISSUER |
                IORING_SETUP_COOP_TASKRUN | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG,
#endif
#if defined(IORING_SETUP_NO_SQARRAY) && defined(IORING_SETUP_SINGLE_ISSUER) && defined(IORING_SETUP_DEFER_TASKRUN)
            IORING_SETUP_NO_SQARRAY | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_COOP_TASKRUN |
                IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG,
#endif
#if defined(IORING_SETUP_SINGLE_ISSUER) && defined(IORING_SETUP_DEFER_TASKRUN)
            IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_COOP_TASKRUN |
                IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG,
#endif
#if defined(IORING_SETUP_SINGLE_ISSUER)
            IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_COOP_TASKRUN,
#endif
            IORING_SETUP_COOP_TASKRUN,
            0u,
        };
        for (unsigned fl : default_flag_candidates) {
            unsigned cur_depth = queue_depth;
            for (;;) {
                init_ret = try_init_ring(cur_depth, fl, false, 0, -1);
                if (init_ret >= 0) {
                    break;
                }
                if (init_ret != -ENOMEM || cur_depth <= 16u) {
                    break;
                }
                cur_depth = std::max<unsigned>(16u, cur_depth >> 1);
            }
            if (init_ret >= 0) {
                break;
            }
        }
        if (init_ret < 0) {
            (void)::close(m_event_fd);
            m_event_fd = -1;
            m_busy_spin_ns = 0;
            return record_error(PollErrorFactory::from_uring_res(init_ret, PollOp::kOpen));
        }
    }

    m_ring_initialized = true;
    m_submit_epoch = 1;
    m_ring_fd_registered = (io_uring_register_ring_fd(&m_ring) == 1);

    if (m_config.recv_buf_count > 0 && m_config.recv_buf_size > 0) {
        PollError pool_err{};
        uint16_t buf_count = m_config.recv_buf_count;
        for (;;) {
            m_recv_pool = UringBufPool::create(&m_ring, buf_count,
                                               kRecvBufGroup, m_config.recv_buf_size, pool_err);
            if (m_recv_pool != nullptr || pool_err.sys_code != ENOMEM || buf_count <= 16u) {
                break;
            }
            buf_count = static_cast<uint16_t>(std::max<uint32_t>(16u, buf_count >> 1));
        }
        if (m_recv_pool == nullptr) {
            close();
            return record_error(pool_err);
        }
    }

    bool recvmsg_opcode = false;
    if (io_uring_probe* probe = io_uring_get_probe_ring(&m_ring); probe != nullptr) {
        m_send_zc_supported = io_uring_opcode_supported(probe, IORING_OP_SEND_ZC) != 0;
        recvmsg_opcode = io_uring_opcode_supported(probe, IORING_OP_RECVMSG) != 0;
        io_uring_free_probe(probe);
    }
#if IO_URING_VERSION_MAJOR > 2 || (IO_URING_VERSION_MAJOR == 2 && IO_URING_VERSION_MINOR >= 2)
    m_recvmsg_multishot_supported = recvmsg_opcode && kernel_at_least(6, 0);
#else
    m_recvmsg_multishot_supported = false;
#endif
    m_recvmsg_multishot_confirmed = false;
    m_capabilities = kStaticCaps |
                     (m_send_zc_supported ? kCapSendZeroCopy : 0u) |
                     (m_recvmsg_multishot_supported ? kCapMultishotRecvMsg : 0u) |
                     (m_sqpoll_enabled ? kCapSqPoll : 0u) |
                     (m_reg_wait_enabled ? kCapRegisteredWait : 0u);
    return PollErrorFactory::ok();
}

void IoUringPoller::release_owner_resources() noexcept {
    if (m_recvfrom_pool != nullptr) {
        m_recvfrom_pool->shutdown_and_detach();
        m_recvfrom_pool = nullptr;
    }
    if (m_recv_pool != nullptr) {
        m_recv_pool->shutdown_and_detach();
        m_recv_pool = nullptr;
    }
    if (m_ring_initialized && m_ring_fd_registered) {
        (void)io_uring_unregister_ring_fd(&m_ring);
        m_ring_fd_registered = false;
    }
}

void IoUringPoller::close() noexcept {
    release_owner_resources();
    if (m_ring_initialized) {
        io_uring_queue_exit(&m_ring);
        m_ring_initialized = false;
    }
    m_ring_fd_registered = false;
#if POLLER_URING_HAS_REG_WAIT
    if (m_reg_wait != nullptr) {
        std::free(m_reg_wait);
        m_reg_wait = nullptr;
    }
#endif
    m_reg_wait_enabled = false;

    if (m_event_fd >= 0) {
        (void)::close(m_event_fd);
        m_event_fd = -1;
    }

    m_deferred_cqes.clear();

    for (size_t i = 0; i < kInlineSlotCount; ++i) {
        if (m_inline_slots[i].has_state(kSlotInUse)) {
            recycle_req_slot(&m_inline_slots[i]);
        }
    }
    for (SlotBlock* b = m_slot_blocks; b != nullptr; b = b->next) {
        for (size_t i = 0; i < SlotBlock::kBlockSize; ++i) {
            if (b->slots[i].has_state(kSlotInUse)) {
                recycle_req_slot(&b->slots[i]);
            }
        }
    }

    m_fd_table.clear();
    m_wake_read_armed = false;
    m_sqpoll_enabled = false;
    m_sqpoll_cpu = -1;
    m_busy_spin_ns = 0;
    m_send_zc_supported = false;
    m_recvmsg_multishot_supported = false;
    m_recvmsg_multishot_confirmed = false;
    m_capabilities = kStaticCaps;
    m_wake.clear_pending();
}

PollError IoUringPoller::notify() noexcept {
    if (m_event_fd < 0) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kWakeup));
    }
    if (!m_wake.try_acquire_wake()) {
        return PollErrorFactory::ok();
    }
    const uint64_t val = 1;
    if (::write(m_event_fd, &val, sizeof(val)) < 0) {
        const int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK) {
            return PollErrorFactory::ok();
        }
        m_wake.clear_pending();
        return record_error(PollErrorFactory::from_errno(err, PollOp::kWakeup));
    }
    return PollErrorFactory::ok();
}

PollError IoUringPoller::force_notify() noexcept {
    if (m_event_fd < 0) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kWakeup));
    }
    const bool newly_marked = m_wake.try_acquire_wake();
    const uint64_t val = 1;
    if (::write(m_event_fd, &val, sizeof(val)) < 0) {
        const int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK) {
            return PollErrorFactory::ok();
        }
        if (newly_marked) {
            m_wake.clear_pending();
        }
        return record_error(PollErrorFactory::from_errno(err, PollOp::kWakeup));
    }
    return PollErrorFactory::ok();
}

void IoUringPoller::flush_buffer_pools() noexcept {
    if (m_recv_pool != nullptr) m_recv_pool->flush();
    if (m_recvfrom_pool != nullptr) m_recvfrom_pool->flush();
}

int IoUringPoller::submit_ring_internal() noexcept {
    flush_buffer_pools();
    ++m_submit_epoch;
    return io_uring_submit(&m_ring);
}

io_uring_sqe* IoUringPoller::acquire_sqe() noexcept {
    if (!m_ring_initialized) {
        return nullptr;
    }
    if (io_uring_sqe* sqe = io_uring_get_sqe(&m_ring); sqe != nullptr) [[likely]] {
        return sqe;
    }
    if (submit_ring_internal() < 0) {
        return nullptr;
    }
    if (io_uring_sqe* sqe = io_uring_get_sqe(&m_ring); sqe != nullptr) {
        return sqe;
    }
    if (m_sqpoll_enabled) {
        (void)io_uring_sqring_wait(&m_ring);
        return io_uring_get_sqe(&m_ring);
    }
    return nullptr;
}

int IoUringPoller::wait_for_cqe(__kernel_timespec* timeout, io_uring_cqe** out_cqe) noexcept {
    if (!has_unflushed_sqes() && (!m_sqpoll_enabled || !sq_need_wakeup())) {
        return io_uring_wait_cqe_timeout(&m_ring, out_cqe, timeout);
    }
    ++m_submit_epoch;
    const int ret = io_uring_submit_and_wait_timeout(&m_ring, out_cqe, 1, timeout, nullptr);
    if (ret == -EBUSY) {
        return io_uring_wait_cqe_timeout(&m_ring, out_cqe, timeout);
    }
    return ret;
}

bool IoUringPoller::pop_next_cqe(io_uring_cqe& out_cqe) noexcept {
    io_uring_cqe* cqe = nullptr;
    if (io_uring_peek_cqe(&m_ring, &cqe) == 0 && cqe != nullptr) {
        out_cqe = *cqe;
        io_uring_cqe_seen(&m_ring, cqe);
        return true;
    }
    return false;
}

void IoUringPoller::ensure_wake_read_armed() noexcept {
    if (m_wake_read_armed || !is_open()) {
        return;
    }
    io_uring_sqe* sqe = acquire_sqe();
    if (sqe == nullptr) {
        return;
    }
    io_uring_prep_read(sqe, m_event_fd, &m_eventfd_buf, sizeof(m_eventfd_buf), 0);
    io_uring_sqe_set_data64(sqe, static_cast<uint64_t>(kWakeUserData));
    m_wake_read_armed = true;
}

void** IoUringPoller::user_data_slot(int fd) noexcept {
    FdEntry* entry = m_fd_table.ensure(fd);
    return entry != nullptr ? &entry->user_data : nullptr;
}

PollError IoUringPoller::watch(int fd, uint8_t mask, uint32_t flags, void* user_data) noexcept {
    if (!is_open()) return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kWatch));
    if (fd < 0) return record_error(PollErrorFactory::from_code(PollErrorCode::kBadFd, PollOp::kWatch, EBADF));
    const uint8_t io_mask = static_cast<uint8_t>(mask & (kPollRead | kPollWrite));
    const unsigned poll_mask = poll_mask_to_linux(io_mask);
    if (poll_mask == 0) {
        return unwatch(fd, kPollRead | kPollWrite);
    }

    FdEntry* entry = m_fd_table.ensure(fd);
    if (entry == nullptr) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kWatch, ENOMEM));
    }

    const uint8_t fd_slot = (io_mask & kPollRead) != 0 ? uint8_t{0} : uint8_t{1};
    if (has_active_borrowed_slot(*entry, fd_slot) ||
        (io_mask == (kPollRead | kPollWrite) && has_active_borrowed_slot(*entry, 1))) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kBusy, PollOp::kWatch, EBUSY));
    }

    UringReqSlot* slot = acquire_req_slot(fd, fd_slot, nullptr, PollOp::kWatch, flags, user_data);
    if (slot == nullptr) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kWatch, ENOMEM));
    }

    auto cancel_prev_watch = [&](uint8_t s) noexcept -> PollError {
        if (entry->active_slot[s] == kNoSlot) return PollErrorFactory::ok();
        UringReqSlot* prev = slot_by_id(entry->active_slot[s]);
        if (prev != nullptr && prev->has_state(kSlotInUse) && prev->op == PollOp::kWatch) {
            return cancel_slot_internal(prev);
        }
        return PollErrorFactory::ok();
    };
    if (const PollError cerr = cancel_prev_watch(fd_slot); !cerr.ok()) {
        recycle_req_slot(slot);
        return cerr;
    }
    if (io_mask == (kPollRead | kPollWrite)) {
        if (const PollError cerr = cancel_prev_watch(1); !cerr.ok()) {
            recycle_req_slot(slot);
            return cerr;
        }
    }

    io_uring_sqe* sqe = acquire_sqe();
    if (sqe == nullptr) {
        recycle_req_slot(slot);
        return record_error(PollErrorFactory::from_code(PollErrorCode::kQueueFull, PollOp::kWatch, EAGAIN));
    }

    bind_fd_owner(entry, user_data);
    entry->slot_gen[fd_slot] = next_gen(entry->slot_gen[fd_slot]);
    slot->fd_entry = entry;
    slot->fd_gen = entry->generation;
    slot->slot_gen = entry->slot_gen[fd_slot];
    slot->watch_mask = io_mask;

    if ((flags & kPollMultishot) != 0) {
        io_uring_prep_poll_multishot(sqe, fd, poll_mask);
        slot->set_state(kSlotPersistent);
    } else {
        io_uring_prep_poll_add(sqe, fd, poll_mask);
    }
    io_uring_sqe_set_data(sqe, slot);
    slot->sqe_ptr = sqe;
    slot->submit_epoch = m_submit_epoch;
    entry->active_slot[fd_slot] = slot->slot_id;
    if ((flags & kPollImmediate) != 0) {
        return flush();
    }
    return PollErrorFactory::ok();
}

PollError IoUringPoller::unwatch(int fd, uint8_t mask) noexcept {
    return cancel(fd, mask);
}

// ==================== 7 个原生 Proactor SQE 提交接口（失败零副作用） ====================

PollError IoUringPoller::prepare_sqe_submission(
    int fd, uint8_t fd_slot, PollOp op, uint32_t flags, void* user_data, bool raw_sqe,
    FdEntry*& out_entry, UringReqSlot*& out_slot, io_uring_sqe*& out_sqe) noexcept
{
    if (!is_open()) return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, op));
    if (fd < 0) return record_error(PollErrorFactory::from_code(PollErrorCode::kBadFd, op, EBADF));
    out_entry = m_fd_table.ensure(fd);
    if (out_entry == nullptr) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, op, ENOMEM));
    }
    if (has_active_borrowed_slot(*out_entry, fd_slot)) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kBusy, op, EBUSY));
    }
    out_slot = acquire_req_slot(fd, fd_slot, nullptr, op, flags, user_data);
    if (out_slot == nullptr) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, op, ENOMEM));
    }
    out_sqe = raw_sqe ? io_uring_get_sqe(&m_ring) : acquire_sqe();
    if (out_sqe == nullptr) {
        recycle_req_slot(out_slot);
        out_slot = nullptr;
        return record_error(PollErrorFactory::from_code(PollErrorCode::kQueueFull, op, EAGAIN));
    }
    return PollErrorFactory::ok();
}

void IoUringPoller::commit_sqe_submission(
    FdEntry* entry, uint8_t fd_slot, UringReqSlot* slot, io_uring_sqe* sqe,
    void* user_data, bool bump_slot_gen, PollReqToken* out_token) noexcept
{
    bind_fd_owner(entry, user_data);
    if (bump_slot_gen) {
        entry->slot_gen[fd_slot] = next_gen(entry->slot_gen[fd_slot]);
    }
    slot->fd_entry = entry;
    slot->fd_gen = entry->generation;
    slot->slot_gen = entry->slot_gen[fd_slot];
    io_uring_sqe_set_data(sqe, slot);
    slot->sqe_ptr = sqe;
    slot->submit_epoch = m_submit_epoch;
    entry->active_slot[fd_slot] = slot->slot_id;
    if (out_token != nullptr) {
        *out_token = PollReqToken::make(slot->slot_id, slot->generation);
    }
}

PollError IoUringPoller::submit_accept(int fd, sockaddr* addr, socklen_t* addr_len,
                                       uint32_t flags, void* user_data,
                                       PollReqToken* out_token) noexcept {
    const bool multishot = (flags & kPollMultishot) != 0;
    FdEntry* entry = nullptr;
    UringReqSlot* slot = nullptr;
    io_uring_sqe* sqe = nullptr;
    if (const PollError err = prepare_sqe_submission(
            fd, 0, PollOp::kAccept, flags, user_data, multishot, entry, slot, sqe); !err.ok()) {
        return err;
    }
    if (multishot) {
        io_uring_prep_multishot_accept(sqe, fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        slot->set_state(kSlotPersistent);
    } else {
        sockaddr* kernel_addr = nullptr;
        socklen_t* kernel_len = nullptr;
        if (addr != nullptr && addr_len != nullptr) {
            slot->out_addr = addr;
            slot->out_addr_len = addr_len;
            slot->addr_len = sizeof(slot->addr_storage);
            std::memset(&slot->addr_storage, 0, sizeof(slot->addr_storage));
            kernel_addr = reinterpret_cast<sockaddr*>(&slot->addr_storage);
            kernel_len = &slot->addr_len;
        }
        io_uring_prep_accept(sqe, fd, kernel_addr, kernel_len, SOCK_NONBLOCK | SOCK_CLOEXEC);
    }
    commit_sqe_submission(entry, 0, slot, sqe, user_data, multishot, out_token);
    return PollErrorFactory::ok();
}

PollError IoUringPoller::submit_connect(int fd, const sockaddr* addr, socklen_t addr_len,
                                        void* user_data, PollReqToken* out_token) noexcept {
    if (!is_open()) return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kConnect));
    if (fd < 0 || addr == nullptr || addr_len == 0) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kInvalidArg, PollOp::kConnect, EINVAL));
    }
    FdEntry* entry = nullptr;
    UringReqSlot* slot = nullptr;
    io_uring_sqe* sqe = nullptr;
    if (const PollError err = prepare_sqe_submission(
            fd, 1, PollOp::kConnect, 0, user_data, false, entry, slot, sqe); !err.ok()) {
        return err;
    }
    slot->addr_len = std::min<socklen_t>(addr_len, sizeof(slot->addr_storage));
    std::memcpy(&slot->addr_storage, addr, slot->addr_len);
    io_uring_prep_connect(sqe, fd, reinterpret_cast<const sockaddr*>(&slot->addr_storage), slot->addr_len);
    commit_sqe_submission(entry, 1, slot, sqe, user_data, false, out_token);
    return PollErrorFactory::ok();
}

PollError IoUringPoller::submit_recv_multishot(int fd, size_t len, uint32_t flags,
                                               void* user_data, PollReqToken* out_token) noexcept {
    if (!is_open()) return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kRecv));
    if (fd < 0) return record_error(PollErrorFactory::from_code(PollErrorCode::kBadFd, PollOp::kRecv, EBADF));
    if (m_recv_pool == nullptr) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kUnsupported, PollOp::kRecv, EOPNOTSUPP));
    }
    const uint32_t slot_flags = (len == 0)
        ? (flags | kPollMultishot | kPollProvidedBuf)
        : (flags | kPollProvidedBuf);
    FdEntry* entry = nullptr;
    UringReqSlot* slot = nullptr;
    io_uring_sqe* sqe = nullptr;
    if (const PollError err = prepare_sqe_submission(
            fd, 0, PollOp::kRecv, slot_flags, user_data, false, entry, slot, sqe); !err.ok()) {
        return err;
    }
    if (len != 0) {
        io_uring_prep_recv(sqe, fd, nullptr, detail::clamp_rw_len(len), 0);
        sqe->ioprio |= IORING_RECVSEND_POLL_FIRST;
    } else {
        io_uring_prep_recv_multishot(sqe, fd, nullptr, 0, 0);
        if ((flags & kPollRecvPollFirst) != 0) sqe->ioprio |= IORING_RECVSEND_POLL_FIRST;
        slot->set_state(kSlotPersistent);
    }
    sqe->flags |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = kRecvBufGroup;
    commit_sqe_submission(entry, 0, slot, sqe, user_data, true, out_token);
    return PollErrorFactory::ok();
}

PollError IoUringPoller::submit_send(int fd, const void* buf, size_t len, int msg_flags,
                                     uint32_t flags, void* user_data,
                                     PollReqToken* out_token) noexcept {
    if (!is_open()) return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kSend));
    if (fd < 0) return record_error(PollErrorFactory::from_code(PollErrorCode::kBadFd, PollOp::kSend, EBADF));
    if (buf == nullptr && len > 0) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kInvalidArg, PollOp::kSend, EINVAL));
    }
    const size_t clamped = detail::clamp_rw_len(len);
    const bool owned_copy = (flags & kPollSendOwnedCopy) != 0;
    if (owned_copy && clamped > m_config.staged_send_limit) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kInvalidArg, PollOp::kSend, EINVAL));
    }
    FdEntry* entry = m_fd_table.ensure(fd);
    if (entry == nullptr) return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kSend, ENOMEM));
    if (has_active_borrowed_slot(*entry, 1)) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kBusy, PollOp::kSend, EBUSY));
    }
    UringReqSlot* slot = acquire_req_slot(fd, 1, nullptr, PollOp::kSend, flags, user_data);
    if (slot == nullptr) return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kSend, ENOMEM));

    const void* send_ptr = buf;
    if (owned_copy && clamped > 0) {
        if (clamped > slot->staged_cap) {
            const size_t cap = std::bit_ceil(clamped);
            auto* next = new (std::nothrow) uint8_t[cap];
            if (next == nullptr) {
                recycle_req_slot(slot);
                return record_error(PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kSend, ENOMEM));
            }
            delete[] slot->staged_buf;
            slot->staged_buf = next;
            slot->staged_cap = static_cast<uint32_t>(cap);
        }
        std::memcpy(slot->staged_buf, buf, clamped);
        send_ptr = slot->staged_buf;
    }

    io_uring_sqe* sqe = acquire_sqe();
    if (sqe == nullptr) {
        recycle_req_slot(slot);
        return record_error(PollErrorFactory::from_code(PollErrorCode::kQueueFull, PollOp::kSend, EAGAIN));
    }

    const int effective_flags = msg_flags | kSendNoSignalFlag;
    const bool use_zc = m_send_zc_supported &&
                        ((flags & kPollSendZeroCopy) != 0) &&
                        clamped >= m_config.send_zc_threshold;
    if (use_zc) {
        io_uring_prep_send_zc(sqe, fd, send_ptr, clamped, effective_flags, IORING_SEND_ZC_REPORT_USAGE);
        slot->set_state(kSlotNotifyExpected);
    } else {
        io_uring_prep_send(sqe, fd, send_ptr, clamped, effective_flags);
    }
    if (!owned_copy) slot->set_state(kSlotBorrowedDma);
    commit_sqe_submission(entry, 1, slot, sqe, user_data, false, out_token);
    return PollErrorFactory::ok();
}

PollError IoUringPoller::ensure_recvfrom_pool() noexcept {
    if (m_recvfrom_pool != nullptr) return PollErrorFactory::ok();
    PollError err{};
    uint16_t buf_count = m_config.recvfrom_buf_count;
    for (;;) {
        m_recvfrom_pool = UringBufPool::create(&m_ring, buf_count,
                                               kRecvFromBufGroup, m_config.recvfrom_buf_size, err);
        if (m_recvfrom_pool != nullptr || err.sys_code != ENOMEM || buf_count <= 8u) {
            break;
        }
        buf_count = static_cast<uint16_t>(std::max<uint32_t>(8u, buf_count >> 1));
    }
    return m_recvfrom_pool == nullptr ? record_error(err) : PollErrorFactory::ok();
}

PollError IoUringPoller::submit_recvfrom_multishot(int fd, void* user_data,
                                                   PollReqToken* out_token) noexcept {
    if (!is_open()) return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kRecvFrom));
    if (fd < 0) return record_error(PollErrorFactory::from_code(PollErrorCode::kBadFd, PollOp::kRecvFrom, EBADF));
    if (!m_recvmsg_multishot_supported) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kUnsupported, PollOp::kRecvFrom, EOPNOTSUPP));
    }
#if IO_URING_VERSION_MAJOR > 2 || (IO_URING_VERSION_MAJOR == 2 && IO_URING_VERSION_MINOR >= 2)
    if (FdEntry* pre = find_fd_entry(fd); pre != nullptr && has_active_borrowed_slot(*pre, 0)) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kBusy, PollOp::kRecvFrom, EBUSY));
    }
    if (const PollError err = ensure_recvfrom_pool(); !err.ok()) return err;
    FdEntry* entry = nullptr;
    UringReqSlot* slot = nullptr;
    io_uring_sqe* sqe = nullptr;
    if (const PollError err = prepare_sqe_submission(
            fd, 0, PollOp::kRecvFrom, kPollMultishot | kPollProvidedBuf,
            user_data, false, entry, slot, sqe); !err.ok()) {
        return err;
    }
    std::memset(&slot->msg_hdr, 0, sizeof(slot->msg_hdr));
    slot->msg_hdr.msg_namelen = sizeof(sockaddr_storage);
    io_uring_prep_recvmsg_multishot(sqe, fd, &slot->msg_hdr, 0);
    sqe->flags |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = kRecvFromBufGroup;
    slot->set_state(kSlotPersistent);
    commit_sqe_submission(entry, 0, slot, sqe, user_data, true, out_token);
    return PollErrorFactory::ok();
#else
    return record_error(PollErrorFactory::from_code(PollErrorCode::kUnsupported, PollOp::kRecvFrom, EOPNOTSUPP));
#endif
}

PollError IoUringPoller::submit_file_read(int fd, void* buf, size_t len, int64_t offset,
                                          void* user_data, PollReqToken* out_token) noexcept {
    if (!is_open()) return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kFileRead));
    if (fd < 0 || (buf == nullptr && len > 0) || offset < 0) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kInvalidArg, PollOp::kFileRead, EINVAL));
    }
    FdEntry* entry = nullptr;
    UringReqSlot* slot = nullptr;
    io_uring_sqe* sqe = nullptr;
    if (const PollError err = prepare_sqe_submission(
            fd, 0, PollOp::kFileRead, 0, user_data, false, entry, slot, sqe); !err.ok()) {
        return err;
    }
    slot->set_state(kSlotBorrowedDma);
    io_uring_prep_read(sqe, fd, buf, static_cast<unsigned>(detail::clamp_rw_len(len)),
                       static_cast<uint64_t>(offset));
    commit_sqe_submission(entry, 0, slot, sqe, user_data, false, out_token);
    return PollErrorFactory::ok();
}

PollError IoUringPoller::submit_file_write(int fd, const void* buf, size_t len, int64_t offset,
                                           void* user_data, PollReqToken* out_token) noexcept {
    if (!is_open()) return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kFileWrite));
    if (fd < 0 || (buf == nullptr && len > 0) || offset < 0) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kInvalidArg, PollOp::kFileWrite, EINVAL));
    }
    FdEntry* entry = nullptr;
    UringReqSlot* slot = nullptr;
    io_uring_sqe* sqe = nullptr;
    if (const PollError err = prepare_sqe_submission(
            fd, 1, PollOp::kFileWrite, 0, user_data, false, entry, slot, sqe); !err.ok()) {
        return err;
    }
    slot->set_state(kSlotBorrowedDma);
    io_uring_prep_write(sqe, fd, buf, static_cast<unsigned>(detail::clamp_rw_len(len)),
                        static_cast<uint64_t>(offset));
    commit_sqe_submission(entry, 1, slot, sqe, user_data, false, out_token);
    return PollErrorFactory::ok();
}

// ==================== 缓冲池租约、UDP 解码、取消与冷路径完成处理 ====================

PollBufPoolLease IoUringPoller::buffer_pool_lease(uint32_t buf_token) noexcept {
    uint16_t bgid = 0;
    uint16_t bid = 0;
    if (!detail::decode_buf_token(buf_token, bgid, bid)) {
        return {};
    }
    if (bgid == kRecvBufGroup && m_recv_pool != nullptr) {
        return m_recv_pool->make_lease();
    }
    if (bgid == kRecvFromBufGroup && m_recvfrom_pool != nullptr) {
        return m_recvfrom_pool->make_lease();
    }
    return {};
}

PollError IoUringPoller::decode_datagram(const PollEvent& ev,
                                         PollDatagramView* out_dgram) const noexcept {
#if IO_URING_VERSION_MAJOR > 2 || (IO_URING_VERSION_MAJOR == 2 && IO_URING_VERSION_MINOR >= 2)
    if (out_dgram == nullptr || ev.buffer == nullptr ||
        (ev.flags & kEventHasBuffer) == 0 || ev.value < 0) {
        return PollErrorFactory::from_code(PollErrorCode::kInvalidArg, PollOp::kRecvFrom, EINVAL);
    }
    msghdr tmpl{};
    tmpl.msg_namelen = sizeof(sockaddr_storage);
    io_uring_recvmsg_out* hdr = io_uring_recvmsg_validate(
        const_cast<uint8_t*>(ev.buffer), ev.value, &tmpl);
    if (hdr == nullptr) {
        return PollErrorFactory::from_code(PollErrorCode::kInvalidArg, PollOp::kRecvFrom, EINVAL);
    }
    out_dgram->addr = static_cast<const sockaddr*>(io_uring_recvmsg_name(hdr));
    out_dgram->addr_len = static_cast<socklen_t>(
        std::min<uint32_t>(hdr->namelen, static_cast<uint32_t>(sizeof(sockaddr_storage))));
    out_dgram->payload = static_cast<const uint8_t*>(io_uring_recvmsg_payload(hdr, &tmpl));
    out_dgram->length = io_uring_recvmsg_payload_length(hdr, ev.value, &tmpl);
    out_dgram->truncated = (hdr->flags & MSG_TRUNC) != 0;
    return PollErrorFactory::ok();
#else
    (void)ev;
    (void)out_dgram;
    return PollErrorFactory::from_code(PollErrorCode::kUnsupported, PollOp::kRecvFrom, EOPNOTSUPP);
#endif
}

PollError IoUringPoller::drain_borrowed_dma_slot(UringReqSlot* target) noexcept {
    if (target == nullptr || !target->has_state(kSlotInUse)) {
        return PollErrorFactory::ok();
    }
    const uint32_t target_gen = target->generation;

    // 1. 排空前先检查目标 CQE 是否已在暂存队列中（例如前一次借用排空捕获了本请求完成）
    const size_t deferred_n = m_deferred_cqes.count;
    for (size_t i = 0; i < deferred_n; ++i) {
        const io_uring_cqe queued = m_deferred_cqes.pop_front();
        if (static_cast<uintptr_t>(queued.user_data) == reinterpret_cast<uintptr_t>(target)) {
            PollEvent ignored{};
            (void)process_cqe_to_event(queued, ignored);
        } else {
            (void)m_deferred_cqes.push(queued);
        }
    }

    PollError drain_err = PollErrorFactory::ok();
    bool wake_seen = false;
    while (target->has_state(kSlotInUse) && target->generation == target_gen) {
        if (io_uring_cq_ready(&m_ring) == 0) {
            io_uring_cqe* wait_cqe = nullptr;
            const int wret = io_uring_wait_cqe(&m_ring, &wait_cqe);
            if (wret == -EINTR) {
                continue;
            }
            if (wret < 0 || wait_cqe == nullptr) {
                drain_err = record_error(
                    PollErrorFactory::from_uring_res(wret < 0 ? wret : -EIO, PollOp::kCancel));
                break;
            }
        }

        io_uring_cqe local{};
        while (pop_next_cqe(local)) {
            const uintptr_t raw = static_cast<uintptr_t>(local.user_data);
            if (raw == 0) {
                continue;
            }
            if (raw == kWakeUserData) {
                wake_seen = true;
                m_wake_read_armed = false;
                m_wake.clear_pending();
            } else if (raw == reinterpret_cast<uintptr_t>(target)) {
                PollEvent ignored{};
                (void)process_cqe_to_event(local, ignored);
            } else if (!m_deferred_cqes.push(local)) {
                drain_err = record_error(
                    PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kCancel, ENOMEM));
                break;
            }
        }
        flush_buffer_pools();
        if (!drain_err.ok()) {
            break;
        }
    }
    if (wake_seen) {
        ensure_wake_read_armed();
        (void)force_notify();
    }
    return drain_err;
}

PollError IoUringPoller::cancel_slot_internal(UringReqSlot* target) noexcept {
    if (target == nullptr || !target->has_state(kSlotInUse)) {
        return PollErrorFactory::ok();
    }
    if (!m_ring_initialized) {
        recycle_req_slot(target);
        return PollErrorFactory::ok();
    }

    // 1. 非 SQPOLL 下同提交纪元尚未入核的一次性 SQE：原位清零改写为无 user_data 的 NOP 并立即回收槽位，
    //    杜绝内部 NOP (res==0) 混入业务完成或误触发过期 accept 关闭 fd 0。
    if (!m_sqpoll_enabled && !target->has_state(kSlotPersistent) && target->sqe_ptr != nullptr) {
        if (target->submit_epoch == m_submit_epoch) {
            const unsigned mask = m_ring.sq.ring_mask;
            for (unsigned idx = m_ring.sq.sqe_head; idx != m_ring.sq.sqe_tail; ++idx) {
                if (&m_ring.sq.sqes[idx & mask] == target->sqe_ptr) {
                    *target->sqe_ptr = {};
                    io_uring_prep_nop(target->sqe_ptr);
                    io_uring_sqe_set_data(target->sqe_ptr, nullptr);
                    recycle_req_slot(target);
                    return PollErrorFactory::ok();
                }
            }
        }
        target->sqe_ptr = nullptr;
    }

    const bool must_drain_dma =
        !target->has_state(kSlotPersistent) &&
        (target->has_state(kSlotBorrowedDma) || target->has_state(kSlotNotifyExpected));
    if ((must_drain_dma || (target->has_state(kSlotPersistent) && target->submit_epoch == m_submit_epoch)) &&
        has_unflushed_sqes()) {
        const int flush_ret = submit_ring_internal();
        if (flush_ret < 0) {
            return record_error(PollErrorFactory::from_uring_res(flush_ret, PollOp::kCancel));
        }
    }

    io_uring_sqe* sqe = acquire_sqe();
    if (sqe == nullptr) {
        return record_error(PollErrorFactory::from_code(PollErrorCode::kQueueFull, PollOp::kCancel, EAGAIN));
    }

    if (!target->has_state(kSlotPersistent)) {
        target->set_state(kSlotCancelled);
    }
    io_uring_prep_cancel64(sqe, reinterpret_cast<uint64_t>(target), 0);
    io_uring_sqe_set_data(sqe, nullptr);

    if (must_drain_dma) {
        const int sub_ret = submit_ring_internal();
        if (sub_ret < 0) {
            return record_error(PollErrorFactory::from_uring_res(sub_ret, PollOp::kCancel));
        }
        return drain_borrowed_dma_slot(target);
    }
    return PollErrorFactory::ok();
}

PollError IoUringPoller::cancel(int fd, uint8_t mask) noexcept {
    if (!is_open()) return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kCancel));
    if (fd < 0) return record_error(PollErrorFactory::from_code(PollErrorCode::kBadFd, PollOp::kCancel, EBADF));
    FdEntry* entry = find_fd_entry(fd);
    if (entry == nullptr) {
        return PollErrorFactory::ok();
    }

    PollError first_err = PollErrorFactory::ok();
    for (uint8_t s = 0; s < 2; ++s) {
        const bool match = (s == 0 && (mask & kPollRead) != 0) || (s == 1 && (mask & kPollWrite) != 0);
        if (!match) continue;
        UringReqSlot* slot = slot_by_id(entry->active_slot[s]);
        if (slot != nullptr && slot->has_state(kSlotInUse)) {
            const PollError err = cancel_slot_internal(slot);
            if (!err.ok() && first_err.ok()) {
                first_err = err;
            }
        }
    }
    return first_err;
}

PollError IoUringPoller::cancel_request(PollReqToken token) noexcept {
    if (!is_open()) return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kCancel));
    UringReqSlot* slot = find_req_slot(token);
    if (slot == nullptr) {
        return PollErrorFactory::from_code(PollErrorCode::kNotFound, PollOp::kCancel, ENOENT);
    }
    return cancel_slot_internal(slot);
}

PollError IoUringPoller::close_fd(int fd) noexcept {
    if (fd < 0) {
        return PollErrorFactory::ok();
    }

    PollError cancel_err = PollErrorFactory::ok();
    if (FdEntry* entry = find_fd_entry(fd); entry != nullptr) {
        for (uint8_t s = 0; s < 2; ++s) {
            UringReqSlot* slot = slot_by_id(entry->active_slot[s]);
            if (slot == nullptr || !slot->has_state(kSlotInUse)) continue;
            if ((!m_sqpoll_enabled && slot->op == PollOp::kSend &&
                 slot->submit_epoch == m_submit_epoch && slot->sqe_ptr != nullptr) ||
                (!slot->has_state(kSlotPersistent) &&
                 (slot->has_state(kSlotBorrowedDma) || slot->has_state(kSlotNotifyExpected)))) {
                const PollError err = cancel_slot_internal(slot);
                if (!err.ok() && cancel_err.ok()) {
                    cancel_err = err;
                }
            } else {
                slot->set_state(kSlotCancelled);
            }
            if (!slot->has_state(kSlotInUse) || slot->has_state(kSlotCancelled)) {
                entry->active_slot[s] = kNoSlot;
            }
        }
        if (cancel_err.ok()) {
            entry->user_data = nullptr;
            entry->flags = 0;
            entry->generation = next_gen(entry->generation);
            entry->slot_gen[0] = next_gen(entry->slot_gen[0]);
            entry->slot_gen[1] = next_gen(entry->slot_gen[1]);
        }
    }
    if (!cancel_err.ok()) {
        return cancel_err;
    }

    constexpr unsigned kCloseSqes = 2;
    int sub_ret = 0;
    if (m_ring_initialized && io_uring_sq_space_left(&m_ring) < kCloseSqes) {
        sub_ret = submit_ring_internal();
        if (m_sqpoll_enabled && io_uring_sq_space_left(&m_ring) < kCloseSqes) {
            (void)io_uring_sqring_wait(&m_ring);
        }
    }
    if (sub_ret >= 0 && m_ring_initialized && io_uring_sq_space_left(&m_ring) >= kCloseSqes) {
        io_uring_sqe* cancel_sqe = io_uring_get_sqe(&m_ring);
        io_uring_sqe* close_sqe = io_uring_get_sqe(&m_ring);
        io_uring_prep_cancel_fd(cancel_sqe, fd, IORING_ASYNC_CANCEL_ALL);
        io_uring_sqe_set_data(cancel_sqe, nullptr);
        io_uring_prep_close(close_sqe, fd);
        io_uring_sqe_set_data(close_sqe, nullptr);
        return PollErrorFactory::ok();
    }
    if (::close(fd) != 0) {
        return record_error(PollErrorFactory::from_last_errno(PollOp::kClose));
    }
    return PollErrorFactory::ok();
}

PollError IoUringPoller::flush() noexcept {
    if (!is_open()) return record_error(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kPoll));
    if (!has_unflushed_sqes() && (!m_sqpoll_enabled || !sq_need_wakeup())) {
        flush_buffer_pools();
        return PollErrorFactory::ok();
    }
    const int ret = submit_ring_internal();
    if (ret < 0) {
        return record_error(PollErrorFactory::from_uring_res(ret, PollOp::kPoll));
    }
    return PollErrorFactory::ok();
}

bool IoUringPoller::process_cqe_to_event(const io_uring_cqe& raw_cqe, PollEvent& out) noexcept {
    auto* slot = reinterpret_cast<UringReqSlot*>(static_cast<uintptr_t>(raw_cqe.user_data));
    if (slot == nullptr || !slot->has_state(kSlotInUse)) {
        return false;
    }

    const bool is_notif = (raw_cqe.flags & IORING_CQE_F_NOTIF) != 0;
    const bool has_more = (raw_cqe.flags & IORING_CQE_F_MORE) != 0;
    int32_t eff_res = raw_cqe.res;
    uint32_t eff_flags = raw_cqe.flags;

    bool should_recycle = true;
    if (is_notif) {
        slot->set_state(kSlotNotifyReceived);
        if (!slot->has_state(kSlotResultCompleted)) {
            return false;
        }
        eff_res = slot->result_value;
        eff_flags = slot->result_flags;
    } else if (slot->has_state(kSlotPersistent)) {
        if (has_more) {
            should_recycle = false;
        } else {
            slot->clear_state(kSlotPersistent);
        }
    } else if (slot->has_state(kSlotNotifyExpected)) {
        slot->result_value = raw_cqe.res;
        slot->result_flags = raw_cqe.flags & ~IORING_CQE_F_NOTIF;
        slot->set_state(kSlotResultCompleted);
        if (!slot->has_state(kSlotNotifyReceived) && has_more) {
            return false;
        }
    }

    const bool stale =
        slot->has_state(kSlotCancelled) ||
        (slot->fd_entry != nullptr &&
         (is_owner_detached(*slot->fd_entry) ||
          slot->fd_entry->generation != slot->fd_gen ||
          slot->fd_entry->slot_gen[slot->fd_slot] != slot->slot_gen));

    if (stale) {
        if (!is_notif) {
            if (slot->op == PollOp::kAccept && eff_res >= 0) {
                (void)::close(eff_res);
            } else if ((eff_flags & IORING_CQE_F_BUFFER) != 0) {
                const uint16_t bid = static_cast<uint16_t>(eff_flags >> IORING_CQE_BUFFER_SHIFT);
                if (slot->op == PollOp::kRecv && m_recv_pool != nullptr) {
                    m_recv_pool->recycle(bid);
                } else if (slot->op == PollOp::kRecvFrom && m_recvfrom_pool != nullptr) {
                    m_recvfrom_pool->recycle(bid);
                }
            }
        }
        if (should_recycle) {
            recycle_req_slot(slot);
        }
        return false;
    }

    out = {};
    out.user_data = slot->user_data;
    out.fd = slot->fd;
    out.op = slot->op;
    if (has_more && !is_notif && !slot->has_state(kSlotNotifyExpected)) {
        out.flags |= kEventMore;
    }

    if (eff_res >= 0) {
        if (slot->op == PollOp::kWatch) {
            out.mask = linux_poll_to_mask_inline(eff_res, slot->watch_mask);
            out.value = 0;
        } else {
            out.value = eff_res;
            if (slot->op == PollOp::kAccept && slot->out_addr != nullptr && slot->out_addr_len != nullptr) {
                const socklen_t copy_len = std::min<socklen_t>(*slot->out_addr_len, slot->addr_len);
                if (copy_len > 0) {
                    std::memcpy(slot->out_addr, &slot->addr_storage, copy_len);
                }
                *slot->out_addr_len = slot->addr_len;
            } else if ((eff_flags & IORING_CQE_F_BUFFER) != 0) {
                const uint16_t bid = static_cast<uint16_t>(eff_flags >> IORING_CQE_BUFFER_SHIFT);
                if (slot->op == PollOp::kRecv && m_recv_pool != nullptr) {
                    if (eff_res > 0) {
                        out.buffer = m_recv_pool->data(bid);
                        out.buf_token = detail::encode_buf_token(kRecvBufGroup, bid);
                        out.flags |= kEventHasBuffer;
                    } else {
                        m_recv_pool->recycle(bid);
                    }
                } else if (slot->op == PollOp::kRecvFrom && m_recvfrom_pool != nullptr) {
                    m_recvmsg_multishot_confirmed = true;
                    out.buffer = m_recvfrom_pool->data(bid);
                    out.buf_token = detail::encode_buf_token(kRecvFromBufGroup, bid);
                    out.flags |= kEventHasBuffer;
                }
            }
        }
    } else {
        if (slot->op == PollOp::kWatch) {
            out.mask = linux_poll_to_mask_inline(eff_res, slot->watch_mask);
        }
        if ((eff_flags & IORING_CQE_F_BUFFER) != 0) {
            const uint16_t bid = static_cast<uint16_t>(eff_flags >> IORING_CQE_BUFFER_SHIFT);
            if (slot->op == PollOp::kRecv && m_recv_pool != nullptr) {
                m_recv_pool->recycle(bid);
            } else if (slot->op == PollOp::kRecvFrom && m_recvfrom_pool != nullptr) {
                m_recvfrom_pool->recycle(bid);
            }
        }
        const int err_no = -eff_res;
        out.error_code = PollErrorFactory::map_errno(err_no);
        out.value = eff_res;
        if (err_no == ENOBUFS) {
            out.flags |= kEventBufferExhausted;
        } else if (err_no == ECANCELED) {
            out.flags |= kEventCancelled;
        }
        if (slot->op == PollOp::kRecvFrom && (slot->flags & kPollMultishot) != 0 &&
            (err_no == EOPNOTSUPP || (err_no == EINVAL && !m_recvmsg_multishot_confirmed))) {
            m_recvmsg_multishot_supported = false;
            m_capabilities &= ~kCapMultishotRecvMsg;
        }
    }

    if (should_recycle) {
        recycle_req_slot(slot);
    }
    return true;
}

}  // namespace galay::poller

#endif  // POLLER_HAS_URING
