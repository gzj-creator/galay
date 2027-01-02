/**
 * @file io_controller.hpp
 * @brief IO 事件控制器与底层 Poller 绑定状态管理
 * @author galay-kernel
 * @version 2.0.0
 */

#ifndef GALAY_KERNEL_IOCONTROLLER_HPP
#define GALAY_KERNEL_IOCONTROLLER_HPP

#include "../common/defn.hpp"
#include "../common/error.h"
#include "../common/host.hpp"
#include "../common/poller/poller_defs.h"

#include <atomic>
#include <cstdint>

#ifdef USE_IOURING
#include <algorithm>
#include <cstring>
#include <expected>
#include <new>
#include <optional>
#include <sys/uio.h>
#include <utility>
#endif

namespace galay::kernel
{

class Scheduler;
struct AcceptAwaitable;
struct RecvAwaitable;
struct SendAwaitable;
struct ConnectAwaitable;
struct RecvFromAwaitable;
struct SendToAwaitable;
struct FileReadAwaitable;
struct FileWriteAwaitable;
struct FileWatchAwaitable;
#ifdef USE_KQUEUE
struct KqueueVnodeWatchState;
#endif
struct ReadvAwaitable;
struct WritevAwaitable;
struct SendFileAwaitable;
struct SequenceAwaitableBase;

struct IOController;

namespace detail {

inline uint64_t next_io_controller_instance_id() noexcept {
    static std::atomic<uint64_t> g_next_id{1};
    uint64_t id = g_next_id.fetch_add(1, std::memory_order_relaxed);
    if (id == 0) [[unlikely]] {
        id = g_next_id.fetch_add(1, std::memory_order_relaxed);
    }
    return id;
}

#ifdef USE_IOURING
/**
 * @brief 零初始分配、运行期无异常 (nothrow) 的紧凑环形队列。
 */
template <typename T>
class CompactIoQueue
{
public:
    CompactIoQueue() noexcept = default;
    CompactIoQueue(const CompactIoQueue&) = delete;
    CompactIoQueue& operator=(const CompactIoQueue&) = delete;
    CompactIoQueue(CompactIoQueue&&) = delete;
    CompactIoQueue& operator=(CompactIoQueue&&) = delete;

    ~CompactIoQueue() noexcept { destroy_storage(); }

    bool empty() const noexcept { return m_size == 0; }
    size_t size() const noexcept { return m_size; }

    T& front() noexcept { return m_data[m_head]; }
    const T& front() const noexcept { return m_data[m_head]; }

    void pop_front() noexcept {
        if (m_size == 0) return;
        m_data[m_head].~T();
        m_head = (m_head + 1) & (m_capacity - 1);
        --m_size;
    }

    [[nodiscard]] bool try_push_back(const T& value) noexcept {
        if (!ensure_extra_capacity()) return false;
        const uint32_t tail = (m_head + m_size) & (m_capacity - 1);
        new (&m_data[tail]) T(value);
        ++m_size;
        return true;
    }

    [[nodiscard]] bool try_push_back(T&& value) noexcept {
        if (!ensure_extra_capacity()) return false;
        const uint32_t tail = (m_head + m_size) & (m_capacity - 1);
        new (&m_data[tail]) T(std::move(value));
        ++m_size;
        return true;
    }

    void clear() noexcept {
        while (m_size > 0) pop_front();
        m_head = 0;
    }

private:
    bool ensure_extra_capacity() noexcept {
        if (m_size < m_capacity) return true;
        if (m_capacity > (UINT32_MAX >> 1)) return false;
        const uint32_t new_cap = m_capacity == 0 ? 4U : (m_capacity * 2U);
        T* next = static_cast<T*>(::operator new(
            sizeof(T) * new_cap, std::align_val_t{alignof(T)}, std::nothrow));
        if (next == nullptr) return false;
        for (uint32_t i = 0; i < m_size; ++i) {
            const uint32_t idx = (m_head + i) & (m_capacity - 1);
            new (&next[i]) T(std::move(m_data[idx]));
            m_data[idx].~T();
        }
        if (m_data != nullptr) {
            ::operator delete(m_data, std::align_val_t{alignof(T)});
        }
        m_data = next;
        m_capacity = new_cap;
        m_head = 0;
        return true;
    }

    void destroy_storage() noexcept {
        clear();
        if (m_data != nullptr) {
            ::operator delete(m_data, std::align_val_t{alignof(T)});
            m_data = nullptr;
            m_capacity = 0;
        }
    }

    T* m_data = nullptr;
    uint32_t m_capacity = 0;
    uint32_t m_head = 0;
    uint32_t m_size = 0;
};
#endif

}  // namespace detail

#ifdef USE_IOURING
/**
 * @brief recv ready queue 的单个内部 buffer 片段（零 shared_ptr，析构自动归还 lease）
 */
struct ReadyRecvChunk {
    enum class Kind : uint8_t { Buffer, Eof, Error };

    ReadyRecvChunk() noexcept = default;
    ReadyRecvChunk(ReadyRecvChunk&& other) noexcept { move_from(std::move(other)); }
    ReadyRecvChunk& operator=(ReadyRecvChunk&& other) noexcept {
        if (this != &other) {
            release();
            move_from(std::move(other));
        }
        return *this;
    }
    ~ReadyRecvChunk() noexcept { release(); }

    poller::PollBufPoolLease pool_lease{};
    const char* data = nullptr;
    uint32_t buf_token = 0;
    size_t offset = 0;
    size_t length = 0;
    Kind kind = Kind::Buffer;
    std::expected<size_t, IOError> result = size_t{0};

    void release() noexcept {
        if (pool_lease.valid()) {
            pool_lease.recycle_buffer(buf_token);
            pool_lease.release_pool();
        }
        data = nullptr;
        buf_token = 0;
        offset = 0;
        length = 0;
    }

private:
    ReadyRecvChunk(const ReadyRecvChunk&) = delete;
    ReadyRecvChunk& operator=(const ReadyRecvChunk&) = delete;

    void move_from(ReadyRecvChunk&& other) noexcept {
        pool_lease = other.pool_lease;
        data = other.data;
        buf_token = other.buf_token;
        offset = other.offset;
        length = other.length;
        kind = other.kind;
        result = std::move(other.result);

        other.pool_lease = {};
        other.data = nullptr;
        other.buf_token = 0;
        other.offset = 0;
        other.length = 0;
        other.kind = Kind::Buffer;
        other.result = size_t{0};
    }
};

/**
 * @brief recvfrom ready queue 的单个完整数据报（零 shared_ptr，整包原子消费）
 */
struct ReadyRecvDatagram {
    enum class Kind : uint8_t { Buffer, Error };

    ReadyRecvDatagram() noexcept = default;
    ReadyRecvDatagram(ReadyRecvDatagram&& other) noexcept { move_from(std::move(other)); }
    ReadyRecvDatagram& operator=(ReadyRecvDatagram&& other) noexcept {
        if (this != &other) {
            release();
            move_from(std::move(other));
        }
        return *this;
    }
    ~ReadyRecvDatagram() noexcept { release(); }

    sockaddr_storage source{};
    poller::PollBufPoolLease pool_lease{};
    std::expected<size_t, IOError> result = size_t{0};
    const char* data = nullptr;
    size_t length = 0;
    uint32_t buf_token = 0;
    Kind kind = Kind::Buffer;

    void release() noexcept {
        if (pool_lease.valid()) {
            pool_lease.recycle_buffer(buf_token);
            pool_lease.release_pool();
        }
        data = nullptr;
        length = 0;
        buf_token = 0;
    }

private:
    ReadyRecvDatagram(const ReadyRecvDatagram&) = delete;
    ReadyRecvDatagram& operator=(const ReadyRecvDatagram&) = delete;

    void move_from(ReadyRecvDatagram&& other) noexcept {
        source = other.source;
        pool_lease = other.pool_lease;
        result = std::move(other.result);
        data = other.data;
        length = other.length;
        buf_token = other.buf_token;
        kind = other.kind;

        other.pool_lease = {};
        other.data = nullptr;
        other.length = 0;
        other.buf_token = 0;
        other.kind = Kind::Buffer;
        other.result = size_t{0};
    }
};
#endif

struct IOController {
    enum Index : uint8_t { READ = 0, WRITE = 1, SIZE };

    IOController(GHandle handle, bool track_owner_scheduler = false) noexcept
        : m_handle(handle)
        , m_instance_id(detail::next_io_controller_instance_id())
        , m_track_owner_scheduler(track_owner_scheduler) {}

    ~IOController() {
        m_instance_id = 0;
        release_registration_owner_slot();
#ifdef USE_IOURING
        clear_uring_state();
#endif
    }

    IOController(const IOController&) = delete;
    IOController& operator=(const IOController&) = delete;
    IOController(IOController&&) = delete;
    IOController& operator=(IOController&&) = delete;

    void bind_registration_owner_slot(void** owner_slot) noexcept {
        if (m_registration_owner_slot == owner_slot) {
            if (owner_slot != nullptr) *owner_slot = this;
            return;
        }
        release_registration_owner_slot();
        if (owner_slot != nullptr) {
            auto* previous_owner = static_cast<IOController*>(*owner_slot);
            if (previous_owner != nullptr && previous_owner != this) {
                previous_owner->m_registration_owner_slot = nullptr;
            }
            *owner_slot = this;
        }
        m_registration_owner_slot = owner_slot;
    }

    void release_registration_owner_slot() noexcept {
        if (m_registration_owner_slot != nullptr) {
            if (*m_registration_owner_slot == this) {
                *m_registration_owner_slot = nullptr;
            }
            m_registration_owner_slot = nullptr;
        }
    }

    bool has_active_registration() const noexcept {
        if (m_registration_owner_slot != nullptr ||
            m_awaitable[READ] != nullptr ||
            m_awaitable[WRITE] != nullptr ||
            m_sequence_owner[READ] != nullptr ||
            m_sequence_owner[WRITE] != nullptr ||
            m_sequence_interest_mask != 0 ||
            m_sequence_armed_mask != 0 ||
            m_persistent_poll_mask != 0) {
            return true;
        }
#ifdef USE_KQUEUE
        if (m_vnode_watch != nullptr) return true;
#endif
#ifdef USE_IOURING
        if (m_accept_multishot_token.valid() ||
            m_buffer_recv_token.valid() ||
            m_recvfrom_multishot_token.valid() ||
            m_slot_req_tokens[READ].valid() ||
            m_slot_req_tokens[WRITE].valid() ||
            m_uring_multishot_scheduler != nullptr ||
            !m_ready_recvs.empty() ||
            !m_ready_accepts.empty() ||
            !m_ready_recvfrom.empty()) {
            return true;
        }
#endif
        return false;
    }

#ifdef USE_IOURING
    void invalidate_sqe_requests() noexcept {
        release_registration_owner_slot();
        clear_uring_state();
    }

    [[nodiscard]] bool enqueue_accepted_handle(GHandle handle) noexcept {
        return m_ready_accepts.try_push_back(handle);
    }

    std::optional<GHandle> take_accepted_handle() noexcept {
        if (m_ready_accepts.empty()) return std::nullopt;
        const GHandle handle = m_ready_accepts.front();
        m_ready_accepts.pop_front();
        return handle;
    }

    void clear_accepted_handles() noexcept {
        while (!m_ready_accepts.empty()) {
            const GHandle handle = m_ready_accepts.front();
            m_ready_accepts.pop_front();
            if (handle != GHandle::invalid()) galay_close(handle.fd);
        }
    }

    [[nodiscard]] bool enqueue_ready_recv(ReadyRecvChunk&& chunk) noexcept {
        return m_ready_recvs.try_push_back(std::move(chunk));
    }

    bool try_consume_ready_recv(char* buffer,
                                size_t capacity,
                                std::expected<size_t, IOError>& result) noexcept {
        if (m_ready_recvs.empty()) return false;

        size_t total_bytes = 0;
        while (!m_ready_recvs.empty()) {
            auto& chunk = m_ready_recvs.front();
            if (chunk.kind == ReadyRecvChunk::Kind::Error ||
                chunk.kind == ReadyRecvChunk::Kind::Eof) {
                if (total_bytes == 0) {
                    result = chunk.result;
                    m_ready_recvs.pop_front();
                } else {
                    result = total_bytes;
                }
                return true;
            }

            const size_t remaining = capacity > total_bytes ? capacity - total_bytes : 0;
            const size_t bytes = std::min(chunk.length, remaining);
            if (bytes > 0) {
                std::memcpy(buffer + total_bytes, chunk.data + chunk.offset, bytes);
            }
            chunk.offset += bytes;
            chunk.length -= bytes;
            total_bytes += bytes;

            if (chunk.length == 0) {
                m_ready_recvs.pop_front();
            }
            if (total_bytes >= capacity) break;
        }

        result = total_bytes;
        return true;
    }

    bool try_consume_ready_readv(const struct iovec* iovecs,
                                 size_t iov_count,
                                 std::expected<size_t, IOError>& result) noexcept {
        if (m_ready_recvs.empty()) return false;

        size_t total_capacity = 0;
        for (size_t i = 0; i < iov_count; ++i) total_capacity += iovecs[i].iov_len;

        size_t total_bytes = 0;
        size_t iov_index = 0;
        size_t iov_offset = 0;
        while (!m_ready_recvs.empty()) {
            auto& chunk = m_ready_recvs.front();
            if (chunk.kind == ReadyRecvChunk::Kind::Error ||
                chunk.kind == ReadyRecvChunk::Kind::Eof) {
                if (total_bytes == 0) {
                    result = chunk.kind == ReadyRecvChunk::Kind::Eof
                        ? std::unexpected(IOError(kDisconnectError, 0))
                        : chunk.result;
                    m_ready_recvs.pop_front();
                } else {
                    result = total_bytes;
                }
                return true;
            }

            if (total_bytes >= total_capacity) break;

            while (chunk.length > 0 && iov_index < iov_count) {
                const size_t iov_rem = iovecs[iov_index].iov_len - iov_offset;
                if (iov_rem == 0) {
                    ++iov_index;
                    iov_offset = 0;
                    continue;
                }
                const size_t bytes = std::min(chunk.length, iov_rem);
                std::memcpy(static_cast<char*>(iovecs[iov_index].iov_base) + iov_offset,
                            chunk.data + chunk.offset,
                            bytes);
                chunk.offset += bytes;
                chunk.length -= bytes;
                iov_offset += bytes;
                total_bytes += bytes;
                if (iov_offset == iovecs[iov_index].iov_len) {
                    ++iov_index;
                    iov_offset = 0;
                }
            }

            if (chunk.length == 0) {
                m_ready_recvs.pop_front();
            }
            if (total_bytes >= total_capacity) break;
        }

        result = total_bytes;
        return true;
    }

    void clear_ready_recvs() noexcept { m_ready_recvs.clear(); }

    [[nodiscard]] bool enqueue_ready_recv_from(ReadyRecvDatagram&& datagram) noexcept {
        return m_ready_recvfrom.try_push_back(std::move(datagram));
    }

    bool try_consume_ready_recv_from(char* buffer,
                                     size_t capacity,
                                     Host* from,
                                     std::expected<size_t, IOError>& result) noexcept {
        if (m_ready_recvfrom.empty()) return false;
        auto& datagram = m_ready_recvfrom.front();
        if (datagram.kind == ReadyRecvDatagram::Kind::Error) {
            result = datagram.result;
        } else {
            const size_t bytes = std::min(datagram.length, capacity);
            if (bytes > 0) std::memcpy(buffer, datagram.data, bytes);
            if (from != nullptr) *from = Host::from_sock_addr(datagram.source);
            result = bytes;
        }
        m_ready_recvfrom.pop_front();
        return true;
    }

    bool has_ready_recv_from_data() const noexcept {
        return !m_ready_recvfrom.empty() &&
               m_ready_recvfrom.front().kind != ReadyRecvDatagram::Kind::Error;
    }

    void clear_ready_recv_from() noexcept { m_ready_recvfrom.clear(); }
#endif

    bool fill_awaitable(IOEventType type, void* awaitable);
    void remove_awaitable(IOEventType type);

    GHandle m_handle = GHandle::invalid();
    uint64_t m_instance_id = 0;
    IOEventType m_type = IOEventType::INVALID;
    void* m_awaitable[IOController::SIZE] = {nullptr, nullptr};
    SequenceAwaitableBase* m_sequence_owner[IOController::SIZE] = {nullptr, nullptr};
    std::atomic<Scheduler*> m_owner_scheduler{nullptr};
    bool m_track_owner_scheduler = false;
    void** m_registration_owner_slot = nullptr;
    uint8_t m_sequence_interest_mask = 0;
    uint8_t m_sequence_armed_mask = 0;
    uint8_t m_persistent_poll_mask = 0;
    static constexpr uint8_t kInlineUdpReceiveLimit = 32;
    uint8_t m_inline_udp_receives = 0;
#ifdef USE_KQUEUE
    KqueueVnodeWatchState* m_vnode_watch = nullptr;
#endif
#ifdef USE_IOURING
    detail::CompactIoQueue<GHandle> m_ready_accepts;
    detail::CompactIoQueue<ReadyRecvChunk> m_ready_recvs;
    detail::CompactIoQueue<ReadyRecvDatagram> m_ready_recvfrom;
    poller::PollReqToken m_accept_multishot_token{};
    poller::PollReqToken m_buffer_recv_token{};
    poller::PollReqToken m_recvfrom_multishot_token{};
    poller::PollReqToken m_slot_req_tokens[SIZE]{};
    Scheduler* m_uring_multishot_scheduler = nullptr;
    bool m_accept_multishot_armed = false;
    bool m_recvfrom_multishot_armed = false;
    bool m_recv_buffer_exhausted = false;
#endif

    template<typename T>
    T* get_awaitable() { return nullptr; }

#ifdef USE_IOURING
private:
    void clear_uring_state() noexcept {
        clear_accepted_handles();
        clear_ready_recvs();
        clear_ready_recv_from();
        m_accept_multishot_token = {};
        m_buffer_recv_token = {};
        m_recvfrom_multishot_token = {};
        m_slot_req_tokens[READ] = {};
        m_slot_req_tokens[WRITE] = {};
        m_uring_multishot_scheduler = nullptr;
        m_accept_multishot_armed = false;
        m_recvfrom_multishot_armed = false;
        m_recv_buffer_exhausted = false;
    }
#endif
};

template<> inline auto IOController::get_awaitable() -> AcceptAwaitable* { return static_cast<AcceptAwaitable*>(m_awaitable[READ]); }
template<> inline auto IOController::get_awaitable() -> RecvAwaitable* { return static_cast<RecvAwaitable*>(m_awaitable[READ]); }
template<> inline auto IOController::get_awaitable() -> SendAwaitable* { return static_cast<SendAwaitable*>(m_awaitable[WRITE]); }
template<> inline auto IOController::get_awaitable() -> ConnectAwaitable* { return static_cast<ConnectAwaitable*>(m_awaitable[WRITE]); }
template<> inline auto IOController::get_awaitable() -> RecvFromAwaitable* { return static_cast<RecvFromAwaitable*>(m_awaitable[READ]); }
template<> inline auto IOController::get_awaitable() -> SendToAwaitable* { return static_cast<SendToAwaitable*>(m_awaitable[WRITE]); }
template<> inline auto IOController::get_awaitable() -> FileReadAwaitable* { return static_cast<FileReadAwaitable*>(m_awaitable[READ]); }
template<> inline auto IOController::get_awaitable() -> FileWriteAwaitable* { return static_cast<FileWriteAwaitable*>(m_awaitable[WRITE]); }
template<> inline auto IOController::get_awaitable() -> FileWatchAwaitable* { return static_cast<FileWatchAwaitable*>(m_awaitable[READ]); }
template<> inline auto IOController::get_awaitable() -> ReadvAwaitable* { return static_cast<ReadvAwaitable*>(m_awaitable[READ]); }
template<> inline auto IOController::get_awaitable() -> WritevAwaitable* { return static_cast<WritevAwaitable*>(m_awaitable[WRITE]); }
template<> inline auto IOController::get_awaitable() -> SendFileAwaitable* { return static_cast<SendFileAwaitable*>(m_awaitable[WRITE]); }

inline bool IOController::fill_awaitable(IOEventType type, void* awaitable) {
    constexpr uint32_t kReadSlotMask =
        static_cast<uint32_t>(IOEventType::ACCEPT) |
        static_cast<uint32_t>(IOEventType::RECV) |
        static_cast<uint32_t>(IOEventType::READV) |
        static_cast<uint32_t>(IOEventType::FILEREAD) |
        static_cast<uint32_t>(IOEventType::FILEWATCH) |
        static_cast<uint32_t>(IOEventType::RECVFROM) |
        static_cast<uint32_t>(IOEventType::AIO);
    constexpr uint32_t kWriteSlotMask =
        static_cast<uint32_t>(IOEventType::CONNECT) |
        static_cast<uint32_t>(IOEventType::SEND) |
        static_cast<uint32_t>(IOEventType::WRITEV) |
        static_cast<uint32_t>(IOEventType::SENDFILE) |
        static_cast<uint32_t>(IOEventType::FILEWRITE) |
        static_cast<uint32_t>(IOEventType::SENDTO);

    switch (type) {
    case IOEventType::RECV:
    case IOEventType::READV:
    case IOEventType::FILEREAD:
    case IOEventType::FILEWATCH:
    case IOEventType::AIO:
    case IOEventType::ACCEPT:
    case IOEventType::RECVFROM:
        m_type = static_cast<IOEventType>(
            (static_cast<uint32_t>(m_type) & ~kReadSlotMask) |
            static_cast<uint32_t>(type));
        m_awaitable[READ] = awaitable;
        break;
    case IOEventType::SEQUENCE:
        m_type |= type;
#ifdef USE_IOURING
        m_awaitable[READ] = awaitable;
#endif
        break;
    case IOEventType::SEND:
    case IOEventType::WRITEV:
    case IOEventType::SENDFILE:
    case IOEventType::FILEWRITE:
    case IOEventType::SENDTO:
    case IOEventType::CONNECT:
        m_type = static_cast<IOEventType>(
            (static_cast<uint32_t>(m_type) & ~kWriteSlotMask) |
            static_cast<uint32_t>(type));
        m_awaitable[WRITE] = awaitable;
        break;
    default:
        return false;
    }
    return true;
}

inline void IOController::remove_awaitable(IOEventType type) {
    m_type &= ~type;
    switch (type) {
    case IOEventType::RECV:
    case IOEventType::READV:
    case IOEventType::FILEREAD:
    case IOEventType::FILEWATCH:
    case IOEventType::AIO:
    case IOEventType::ACCEPT:
    case IOEventType::RECVFROM:
        m_awaitable[READ] = nullptr;
        break;
    case IOEventType::SEQUENCE:
#ifdef USE_IOURING
        m_awaitable[READ] = nullptr;
#endif
        break;
    case IOEventType::SEND:
    case IOEventType::WRITEV:
    case IOEventType::SENDFILE:
    case IOEventType::FILEWRITE:
    case IOEventType::SENDTO:
    case IOEventType::CONNECT:
        m_awaitable[WRITE] = nullptr;
        break;
    default:
        break;
    }
}

}  // namespace galay::kernel

#endif  // GALAY_KERNEL_IOCONTROLLER_HPP
