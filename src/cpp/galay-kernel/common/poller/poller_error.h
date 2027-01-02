#ifndef GALAY_POLLER_ERROR_H
#define GALAY_POLLER_ERROR_H

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace galay::poller {

/// 统一操作类型标签（显式固定数值，保持 PollErrorFactory::pack 第 8–15 位编码稳定）
enum class PollOp : uint8_t {
    kNone       = 0,
    kOpen       = 1,
    kWakeup     = 2,
    kWatch      = 3,
    kAccept     = 4,
    kConnect    = 5,
    kRecv       = 6,
    kSend       = 7,
    kRecvFrom   = 10,
    kFileRead   = 12,
    kFileWrite  = 13,
    kVnodeWatch = 14,
    kCancel     = 15,
    kClose      = 16,
    kPoll       = 17,
};

/// Poller 跨平台语义错误码（PascalCase + k 前缀）
enum class PollErrorCode : uint8_t {
    kOk              = 0,   ///< 成功（无错误）
    kAgain           = 1,   ///< 暂时不可就绪 / 需重试 (EAGAIN / EWOULDBLOCK)
    kInterrupted     = 2,   ///< 系统调用被信号中断 (EINTR)
    kTimeout         = 3,   ///< 等待超时 (ETIME / ETIMEDOUT)
    kCancelled       = 4,   ///< 请求已取消 (ECANCELED)
    kBufferExhausted = 5,   ///< 内部 provided buffer 耗尽 (ENOBUFS)
    kQueueFull       = 6,   ///< 提交队列已满且无法立即刷出
    kInvalidArg      = 7,   ///< 参数非法 (EINVAL)
    kBadFd           = 8,   ///< 无效或非套接字句柄 (EBADF / ENOTSOCK)
    kNotFound        = 9,   ///< 目标注册或请求不存在 (ENOENT / ESRCH)
    kAlreadyExists   = 10,  ///< 重复注册或连接已建立 (EEXIST / EISCONN / EALREADY)
    kInProgress      = 11,  ///< 异步操作进行中 (EINPROGRESS)
    kBusy            = 12,  ///< 读写槽位冲突或资源忙 (EBUSY)
    kNoMemory        = 13,  ///< 内存或句柄配额耗尽 (ENOMEM / EMFILE / ENFILE / EOVERFLOW)
    kPermission      = 14,  ///< 权限不足或目标 fd 不支持多路复用 (EPERM / EACCES)
    kUnsupported     = 15,  ///< 当前内核或后端不支持该能力 (ENOSYS / EOPNOTSUPP)
    kDisconnected    = 16,  ///< 连接断开 / 重置 / 拒绝 (EPIPE / ECONNRESET / ECONNREFUSED / ENOTCONN)
    kClosed          = 17,  ///< Poller 未打开或已停机关闭 (ESHUTDOWN)
    kIoFailed        = 18,  ///< 底层 I/O 失败 (EIO)
    kSystemError     = 19,  ///< 其他未分类系统错误（详见 sys_code）
};

/// 面向日志与诊断的稳定操作名称映射（零分配）
inline constexpr std::string_view poll_op_name(PollOp op) noexcept {
    switch (op) {
        case PollOp::kNone:       return "kNone";
        case PollOp::kOpen:       return "kOpen";
        case PollOp::kWakeup:     return "kWakeup";
        case PollOp::kWatch:      return "kWatch";
        case PollOp::kAccept:     return "kAccept";
        case PollOp::kConnect:    return "kConnect";
        case PollOp::kRecv:       return "kRecv";
        case PollOp::kSend:       return "kSend";
        case PollOp::kRecvFrom:   return "kRecvFrom";
        case PollOp::kFileRead:   return "kFileRead";
        case PollOp::kFileWrite:  return "kFileWrite";
        case PollOp::kVnodeWatch: return "kVnodeWatch";
        case PollOp::kCancel:     return "kCancel";
        case PollOp::kClose:      return "kClose";
        case PollOp::kPoll:       return "kPoll";
    }
    return "kUnknown";
}

/// 面向日志与诊断的稳定错误码名称映射（零分配）
inline constexpr std::string_view poll_error_name(PollErrorCode code) noexcept {
    switch (code) {
        case PollErrorCode::kOk:              return "kOk";
        case PollErrorCode::kAgain:           return "kAgain";
        case PollErrorCode::kInterrupted:     return "kInterrupted";
        case PollErrorCode::kTimeout:         return "kTimeout";
        case PollErrorCode::kCancelled:       return "kCancelled";
        case PollErrorCode::kBufferExhausted: return "kBufferExhausted";
        case PollErrorCode::kQueueFull:       return "kQueueFull";
        case PollErrorCode::kInvalidArg:      return "kInvalidArg";
        case PollErrorCode::kBadFd:           return "kBadFd";
        case PollErrorCode::kNotFound:        return "kNotFound";
        case PollErrorCode::kAlreadyExists:   return "kAlreadyExists";
        case PollErrorCode::kInProgress:      return "kInProgress";
        case PollErrorCode::kBusy:            return "kBusy";
        case PollErrorCode::kNoMemory:        return "kNoMemory";
        case PollErrorCode::kPermission:      return "kPermission";
        case PollErrorCode::kUnsupported:     return "kUnsupported";
        case PollErrorCode::kDisconnected:    return "kDisconnected";
        case PollErrorCode::kClosed:          return "kClosed";
        case PollErrorCode::kIoFailed:        return "kIoFailed";
        case PollErrorCode::kSystemError:     return "kSystemError";
    }
    return "kSystemError";
}

namespace detail {

inline size_t append_sv(char* dst, size_t cap, size_t pos, std::string_view sv) noexcept {
    if (pos >= cap) {
        return pos;
    }
    const size_t avail = cap - pos;
    const size_t n = sv.size() < avail ? sv.size() : avail;
    for (size_t i = 0; i < n; ++i) {
        dst[pos + i] = sv[i];
    }
    return pos + n;
}

inline size_t append_i32(char* dst, size_t cap, size_t pos, int32_t value) noexcept {
    if (pos >= cap) {
        return pos;
    }
    char digits[16];
    size_t len = 0;
    uint32_t mag = 0;
    if (value < 0) {
        pos = append_sv(dst, cap, pos, "-");
        mag = static_cast<uint32_t>(-static_cast<int64_t>(value));
    } else {
        mag = static_cast<uint32_t>(value);
    }
    if (mag == 0) {
        digits[len++] = '0';
    } else {
        while (mag > 0) {
            digits[len++] = static_cast<char>('0' + (mag % 10u));
            mag /= 10u;
        }
    }
    while (len > 0 && pos < cap) {
        dst[pos++] = digits[--len];
    }
    return pos;
}

}  // namespace detail

/// 8 字节单寄存器错误值对象（trivially copyable，x86-64/ARM64 单寄存器返回）
struct PollError {
    PollErrorCode code     = PollErrorCode::kOk;  ///< 归一化跨平台错误码 (1B)
    PollOp        op       = PollOp::kNone;       ///< 出错操作类型 (1B)
    uint16_t      flags    = 0;                   ///< 扩展标志位 (2B)
    int32_t       sys_code = 0;                   ///< 原始系统正错误码（如 errno，无系统码时为 0）(4B)

    constexpr bool ok() const noexcept { return code == PollErrorCode::kOk; }
    constexpr explicit operator bool() const noexcept { return !ok(); }
    constexpr bool is(PollErrorCode target) const noexcept { return code == target; }
    constexpr bool is_transient() const noexcept {
        return code == PollErrorCode::kAgain || code == PollErrorCode::kInterrupted;
    }
    constexpr std::string_view name() const noexcept { return poll_error_name(code); }

    constexpr bool operator==(const PollError& other) const noexcept {
        return code == other.code && op == other.op &&
               flags == other.flags && sys_code == other.sys_code;
    }
    constexpr bool operator!=(const PollError& other) const noexcept {
        return !(*this == other);
    }

    /// 零堆分配格式化到调用方栈缓冲（如 "kInvalidArg(op=kWatch, errno=22)"），始终保证 '\0' 结尾
    const char* format_to(char* buffer, size_t capacity) const noexcept {
        if (buffer == nullptr || capacity == 0) {
            return "";
        }
        const size_t limit = capacity - 1;
        size_t pos = 0;
        pos = detail::append_sv(buffer, limit, pos, poll_error_name(code));
        pos = detail::append_sv(buffer, limit, pos, "(op=");
        pos = detail::append_sv(buffer, limit, pos, poll_op_name(op));
        if (sys_code != 0) {
            pos = detail::append_sv(buffer, limit, pos, ", errno=");
            pos = detail::append_i32(buffer, limit, pos, sys_code);
        }
        pos = detail::append_sv(buffer, limit, pos, ")");
        buffer[pos] = '\0';
        return buffer;
    }
};
static_assert(sizeof(PollError) == 8, "PollError must fit in one 64-bit register");

/// Poller 错误码静态转换工厂
struct PollErrorFactory {
    static constexpr PollError ok() noexcept { return {}; }

    static constexpr PollErrorCode map_errno(int err_num) noexcept {
        if (err_num == 0) {
            return PollErrorCode::kOk;
        }
        const int64_t abs64 = err_num < 0 ? -static_cast<int64_t>(err_num)
                                          : static_cast<int64_t>(err_num);
        if (abs64 > INT32_MAX) {
            return PollErrorCode::kSystemError;
        }
        switch (static_cast<int>(abs64)) {
            case EAGAIN:
#if defined(EWOULDBLOCK) && (EWOULDBLOCK != EAGAIN)
            case EWOULDBLOCK:
#endif
                return PollErrorCode::kAgain;
            case EINTR:
                return PollErrorCode::kInterrupted;
#ifdef ETIME
            case ETIME:
#endif
            case ETIMEDOUT:
                return PollErrorCode::kTimeout;
            case ECANCELED:
                return PollErrorCode::kCancelled;
            case ENOBUFS:
                return PollErrorCode::kBufferExhausted;
            case EINVAL:
                return PollErrorCode::kInvalidArg;
            case EBADF:
            case ENOTSOCK:
                return PollErrorCode::kBadFd;
            case ENOENT:
            case ESRCH:
                return PollErrorCode::kNotFound;
            case EEXIST:
            case EISCONN:
            case EALREADY:
                return PollErrorCode::kAlreadyExists;
            case EINPROGRESS:
                return PollErrorCode::kInProgress;
            case EBUSY:
                return PollErrorCode::kBusy;
            case ENOMEM:
            case EMFILE:
            case ENFILE:
            case EOVERFLOW:
                return PollErrorCode::kNoMemory;
            case EPERM:
            case EACCES:
                return PollErrorCode::kPermission;
            case ENOSYS:
            case EOPNOTSUPP:
#if defined(ENOTSUP) && (ENOTSUP != EOPNOTSUPP)
            case ENOTSUP:
#endif
                return PollErrorCode::kUnsupported;
            case EPIPE:
            case ECONNRESET:
            case ECONNREFUSED:
            case ENOTCONN:
            case ECONNABORTED:
            case ENETRESET:
            case EHOSTUNREACH:
            case ENETUNREACH:
                return PollErrorCode::kDisconnected;
            case ESHUTDOWN:
                return PollErrorCode::kClosed;
            case EIO:
                return PollErrorCode::kIoFailed;
            default:
                return PollErrorCode::kSystemError;
        }
    }

    static constexpr int default_errno_for(PollErrorCode code) noexcept {
        switch (code) {
            case PollErrorCode::kOk:              return 0;
            case PollErrorCode::kAgain:           return EAGAIN;
            case PollErrorCode::kInterrupted:     return EINTR;
            case PollErrorCode::kTimeout:         return ETIMEDOUT;
            case PollErrorCode::kCancelled:       return ECANCELED;
            case PollErrorCode::kBufferExhausted: return ENOBUFS;
            case PollErrorCode::kQueueFull:       return EAGAIN;
            case PollErrorCode::kInvalidArg:      return EINVAL;
            case PollErrorCode::kBadFd:           return EBADF;
            case PollErrorCode::kNotFound:        return ENOENT;
            case PollErrorCode::kAlreadyExists:   return EEXIST;
            case PollErrorCode::kInProgress:      return EINPROGRESS;
            case PollErrorCode::kBusy:            return EBUSY;
            case PollErrorCode::kNoMemory:        return ENOMEM;
            case PollErrorCode::kPermission:      return EPERM;
            case PollErrorCode::kUnsupported:     return EOPNOTSUPP;
            case PollErrorCode::kDisconnected:    return ECONNRESET;
            case PollErrorCode::kClosed:          return ESHUTDOWN;
            case PollErrorCode::kIoFailed:        return EIO;
            case PollErrorCode::kSystemError:     return EIO;
        }
        return EIO;
    }

    static constexpr int to_errno(const PollError& err) noexcept {
        if (err.ok()) {
            return 0;
        }
        return err.sys_code > 0 ? err.sys_code : default_errno_for(err.code);
    }

    static constexpr PollError from_code(PollErrorCode code,
                                         PollOp op = PollOp::kNone,
                                         int32_t sys_code = 0) noexcept {
        if (code == PollErrorCode::kOk) {
            return ok();
        }
        int32_t normalized_sys = sys_code;
        if (normalized_sys < 0) {
            const int64_t abs64 = -static_cast<int64_t>(normalized_sys);
            normalized_sys = abs64 <= INT32_MAX ? static_cast<int32_t>(abs64) : EIO;
        }
        if (normalized_sys == 0) {
            normalized_sys = default_errno_for(code);
        }
        return PollError{
            .code     = code,
            .op       = op,
            .flags    = 0,
            .sys_code = normalized_sys,
        };
    }

    static constexpr PollError from_errno(int err_num, PollOp op = PollOp::kNone) noexcept {
        if (err_num == 0) {
            return ok();
        }
        const int64_t abs64 = err_num < 0 ? -static_cast<int64_t>(err_num)
                                          : static_cast<int64_t>(err_num);
        const int32_t sys = abs64 <= INT32_MAX ? static_cast<int32_t>(abs64) : EIO;
        return PollError{
            .code     = map_errno(sys),
            .op       = op,
            .flags    = 0,
            .sys_code = sys,
        };
    }

    static PollError from_last_errno(PollOp op = PollOp::kNone) noexcept {
        return from_errno(errno, op);
    }

    static constexpr PollError from_uring_res(int res, PollOp op = PollOp::kNone) noexcept {
        if (res >= 0) {
            return ok();
        }
        return from_errno(res, op);
    }

    static constexpr PollError from_kqueue_data(intptr_t data, PollOp op = PollOp::kNone) noexcept {
        if (data == 0) {
            return ok();
        }
        const int64_t abs64 = data < 0 ? -static_cast<int64_t>(data)
                                       : static_cast<int64_t>(data);
        const int sys = abs64 <= INT32_MAX ? static_cast<int>(abs64) : EIO;
        return from_errno(sys, op);
    }

    static constexpr uint64_t pack(const PollError& err) noexcept {
        return (static_cast<uint64_t>(static_cast<uint32_t>(err.sys_code)) << 32) |
               (static_cast<uint64_t>(err.flags) << 16) |
               (static_cast<uint64_t>(err.op) << 8) |
               static_cast<uint64_t>(err.code);
    }

    static constexpr PollError unpack(uint64_t packed) noexcept {
        return PollError{
            .code     = static_cast<PollErrorCode>(packed & 0xFFu),
            .op       = static_cast<PollOp>((packed >> 8) & 0xFFu),
            .flags    = static_cast<uint16_t>((packed >> 16) & 0xFFFFu),
            .sys_code = static_cast<int32_t>(static_cast<uint32_t>(packed >> 32)),
        };
    }
};

/// 轮询状态附加位
enum PollWaitFlags : uint16_t {
    kPollWaitFlagNone = 0,
    kPollWaitWokeUp   = 1u << 0,  ///< 本轮轮询消费了跨线程唤醒句柄
    kPollWaitHasMore  = 1u << 1,  ///< 底层仍有未排空的暂存就绪/延迟事件
};

/// poll_each() 返回结构（16 字节，双寄存器按值返回）
struct PollWaitResult {
    uint32_t  count      = 0;                 ///< 本次产出的有效业务事件数
    uint16_t  wait_flags = kPollWaitFlagNone; ///< PollWaitFlags
    uint16_t  reserved   = 0;
    PollError error{};                        ///< EINTR / ETIME 已归一化为 ok() + count=0

    constexpr bool ok() const noexcept { return error.ok(); }
    constexpr bool woke_up() const noexcept { return (wait_flags & kPollWaitWokeUp) != 0; }
    constexpr bool has_more() const noexcept { return (wait_flags & kPollWaitHasMore) != 0; }
};
static_assert(sizeof(PollWaitResult) == 16, "PollWaitResult must fit in two 64-bit registers");

}  // namespace galay::poller

#endif  // GALAY_POLLER_ERROR_H
