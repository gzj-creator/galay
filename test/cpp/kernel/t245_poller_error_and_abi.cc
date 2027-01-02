/**
 * @file t245_poller_error_and_abi.cc
 * @brief 验证 common/poller ABI 尺寸/平凡性/Concept 契约、PollErrorFactory 完整错误映射与格式化边界，
 *        以及 IoEngine PollErrorBridge 防 kDisconnectError==0 丢错守卫。
 */

#include <galay/cpp/galay-kernel/common/poller/poller.h>
#include <galay/cpp/galay-kernel/core/io_engine.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <string_view>
#include <type_traits>

using namespace galay::poller;

// 1. 严格 ABI 尺寸与可平凡复制断言
static_assert(sizeof(PollError) == 8, "PollError must be 8 bytes");
static_assert(std::is_trivially_copyable_v<PollError>);
static_assert(sizeof(PollWaitResult) == 16, "PollWaitResult must be 16 bytes");
static_assert(std::is_trivially_copyable_v<PollWaitResult>);
static_assert(sizeof(PollEvent) == 32, "PollEvent must be 32 bytes");
static_assert(std::is_trivially_copyable_v<PollEvent>);
static_assert(sizeof(PollReqToken) == 8, "PollReqToken must be 8 bytes");
static_assert(std::is_trivially_copyable_v<PollReqToken>);
static_assert(sizeof(PollBufPoolLease) == 4 * sizeof(void*), "PollBufPoolLease must be 4 pointers");
static_assert(std::is_trivially_copyable_v<PollBufPoolLease>);
static_assert(PollerConcept<DefaultPoller>, "DefaultPoller must satisfy PollerConcept");
static_assert(std::is_same_v<galay::kernel::IoEngine::PollerType, DefaultPoller>,
              "IoEngine::PollerType must match DefaultPoller regardless of include order");
#if POLLER_HAS_URING
static_assert(CompletionPollerConcept<IoUringPoller>, "IoUringPoller must satisfy CompletionPollerConcept");
#endif
#if POLLER_HAS_EPOLL
static_assert(!CompletionPollerConcept<EpollPoller>, "EpollPoller must stay pure readiness PollerConcept");
#endif
#if POLLER_HAS_KQUEUE
static_assert(!CompletionPollerConcept<KqueuePoller>, "KqueuePoller must stay pure readiness PollerConcept");
#endif

// 固定 PollOp 枚举数值断言（防删除枚举项导致 pack 第 8–15 位整体偏移）
static_assert(static_cast<uint8_t>(PollOp::kNone) == 0);
static_assert(static_cast<uint8_t>(PollOp::kOpen) == 1);
static_assert(static_cast<uint8_t>(PollOp::kWakeup) == 2);
static_assert(static_cast<uint8_t>(PollOp::kWatch) == 3);
static_assert(static_cast<uint8_t>(PollOp::kAccept) == 4);
static_assert(static_cast<uint8_t>(PollOp::kConnect) == 5);
static_assert(static_cast<uint8_t>(PollOp::kRecv) == 6);
static_assert(static_cast<uint8_t>(PollOp::kSend) == 7);
static_assert(static_cast<uint8_t>(PollOp::kRecvFrom) == 10);
static_assert(static_cast<uint8_t>(PollOp::kFileRead) == 12);
static_assert(static_cast<uint8_t>(PollOp::kFileWrite) == 13);
static_assert(static_cast<uint8_t>(PollOp::kVnodeWatch) == 14);
static_assert(static_cast<uint8_t>(PollOp::kCancel) == 15);
static_assert(static_cast<uint8_t>(PollOp::kClose) == 16);
static_assert(static_cast<uint8_t>(PollOp::kPoll) == 17);

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        ++g_failures;
        std::cerr << "[T245] FAIL: " << msg << '\n';
    }
}

void test_error_factory_and_mapping() {
    const auto ok = PollErrorFactory::ok();
    check(ok.ok() && !static_cast<bool>(ok) && ok.code == PollErrorCode::kOk && ok.sys_code == 0,
          "ok() properties");

    struct ErrCase {
        int err_no;
        PollErrorCode expected;
    };
    const ErrCase cases[] = {
        {0, PollErrorCode::kOk},
        {EAGAIN, PollErrorCode::kAgain},
        {EINTR, PollErrorCode::kInterrupted},
        {ENOMEM, PollErrorCode::kNoMemory},
        {EBADF, PollErrorCode::kBadFd},
        {ENOENT, PollErrorCode::kNotFound},
        {EEXIST, PollErrorCode::kAlreadyExists},
        {EPERM, PollErrorCode::kPermission},
        {EACCES, PollErrorCode::kPermission},
        {EPIPE, PollErrorCode::kDisconnected},
        {ECONNRESET, PollErrorCode::kDisconnected},
        {ECONNREFUSED, PollErrorCode::kDisconnected},
        {ETIMEDOUT, PollErrorCode::kTimeout},
        {ENOBUFS, PollErrorCode::kBufferExhausted},
        {ECANCELED, PollErrorCode::kCancelled},
        {EOPNOTSUPP, PollErrorCode::kUnsupported},
        {EINVAL, PollErrorCode::kInvalidArg},
        {ESHUTDOWN, PollErrorCode::kClosed},
        {EBUSY, PollErrorCode::kBusy},
        {EMFILE, PollErrorCode::kNoMemory},
        {ENFILE, PollErrorCode::kNoMemory},
    };
    for (const auto& c : cases) {
        const auto err = PollErrorFactory::from_errno(c.err_no, PollOp::kSend);
        check(err.code == c.expected, "from_errno code mismatch");
        check(err.sys_code == c.err_no, "from_errno sys_code mismatch");
        if (c.err_no != 0) {
            check(err.op == PollOp::kSend, "from_errno op mismatch");
            check(PollErrorFactory::to_errno(err) == c.err_no, "to_errno roundtrip");
            const auto uring_err = PollErrorFactory::from_uring_res(-c.err_no, PollOp::kRecv);
            check(uring_err.code == c.expected && uring_err.sys_code == c.err_no &&
                  uring_err.op == PollOp::kRecv, "from_uring_res mismatch");
            const auto kq_err = PollErrorFactory::from_kqueue_data(c.err_no, PollOp::kWatch);
            check(kq_err.code == c.expected && kq_err.sys_code == c.err_no, "from_kqueue_data mismatch");
        }
        const uint64_t packed = PollErrorFactory::pack(err);
        const auto unpacked = PollErrorFactory::unpack(packed);
        check(unpacked == err, "pack/unpack roundtrip");
    }

    // 确认默认 PollerConfig 空 sqpoll_cpus 零初始容量且非 0 sys_code 缺失时的兜底 to_errno
    PollerConfig default_cfg{};
    check(default_cfg.wait_mode == PollWaitMode::kDefault &&
          default_cfg.sqpoll_cpus.empty() && default_cfg.sqpoll_cpus.capacity() == 0,
          "default PollerConfig zero allocation");
    check(PollErrorFactory::to_errno(PollErrorFactory::from_code(PollErrorCode::kQueueFull, PollOp::kAccept)) == EAGAIN,
          "kQueueFull fallback errno");
    check(PollErrorFactory::to_errno(PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kClose)) == ESHUTDOWN,
          "kClosed fallback errno");
    const uint64_t packed_poll = PollErrorFactory::pack(
        PollErrorFactory::from_code(PollErrorCode::kInvalidArg, PollOp::kPoll, EINVAL));
    check(((packed_poll >> 8) & 0xFFu) == 17u, "PollOp::kPoll packed bits 8..15 stay 17");
}

void test_format_to_boundaries() {
    const auto err = PollErrorFactory::from_errno(ECONNRESET, PollOp::kRecv);

    // cap == 0 或 nullptr 不越界
    check(std::string_view(err.format_to(nullptr, 0)).empty(), "format_to null/0");
    char tiny[1] = {'X'};
    check(std::string_view(err.format_to(tiny, 0)).empty() && tiny[0] == 'X', "format_to cap 0 untouched");
    check(std::string_view(err.format_to(tiny, 1)).empty() && tiny[0] == '\0', "format_to cap 1 null-terminated");

    // 小缓冲区截断并保证 NUL 结尾
    char small[8];
    std::memset(small, 0x5A, sizeof(small));
    const std::string_view sv_small(err.format_to(small, sizeof(small)));
    check(sv_small.size() == sizeof(small) - 1 && small[sizeof(small) - 1] == '\0',
          "format_to truncation NUL guarantee");

    // 充足缓冲区包含 op、code 和 errno
    char full[128];
    const std::string_view sv(err.format_to(full, sizeof(full)));
    check(!sv.empty() && sv.size() < sizeof(full) && full[sv.size()] == '\0', "format_to full NUL");
    check(sv.find("kRecv") != std::string_view::npos &&
          sv.find("kDisconnected") != std::string_view::npos &&
          sv.find("errno=") != std::string_view::npos,
          "format_to content fields");

    // PollReqToken 打包/解包
    const auto tok = PollReqToken::make(42u, 7u);
    check(tok.valid() && tok.slot_id() == 42u && tok.generation() == 7u, "PollReqToken roundtrip");
    check(!PollReqToken{}.valid(), "default PollReqToken invalid");
}

void test_poll_error_bridge_kdisconnect_guard() {
    using galay::kernel::detail::PollErrorBridge;
    using galay::kernel::kDisconnectError;

    static_assert(static_cast<uint32_t>(kDisconnectError) == 0,
                  "test assumes kDisconnectError == 0 invariant");

    // 对所有非 ok 的 PollError（特别是 sys_code == 0 的 kClosed / kDisconnected），
    // store_poller_error 绝不能把 raw 存成 0 导致 load_backend_error 丢错！
    const PollError zero_sys_errors[] = {
        PollErrorFactory::from_code(PollErrorCode::kClosed, PollOp::kPoll, 0),
        PollErrorFactory::from_code(PollErrorCode::kDisconnected, PollOp::kSend, 0),
        PollErrorFactory::from_code(PollErrorCode::kNoMemory, PollOp::kOpen, 0),
        PollErrorFactory::from_code(PollErrorCode::kQueueFull, PollOp::kAccept, 0),
        PollErrorFactory::from_code(PollErrorCode::kSystemError, PollOp::kPoll, 0),
    };
    for (const auto& pe : zero_sys_errors) {
        std::atomic<uint64_t> slot{0};
        PollErrorBridge::store_poller_error(slot, pe);
        check(slot.load(std::memory_order_acquire) != 0,
              "PollErrorBridge must never encode non-ok PollError as 0");
    }

    // ok() 不应写入非零错误
    std::atomic<uint64_t> ok_slot{0};
    PollErrorBridge::store_poller_error(ok_slot, PollErrorFactory::ok());
    check(ok_slot.load(std::memory_order_acquire) == 0, "ok() leaves backend error slot 0");

    // 确认 sys_code 保留
    const auto ioe = PollErrorBridge::to_io_error(PollErrorFactory::from_errno(EBADF, PollOp::kWatch));
    check((ioe.code() >> 32) == static_cast<uint32_t>(EBADF), "to_io_error preserves sys_code");
}

}  // namespace

int main() {
    test_error_factory_and_mapping();
    test_format_to_boundaries();
    test_poll_error_bridge_kdisconnect_guard();
    if (g_failures != 0) {
        std::cerr << "T245 FAIL count=" << g_failures << '\n';
        return 1;
    }
    std::cout << "T245-PollerErrorAndAbi PASS\n";
    return 0;
}
