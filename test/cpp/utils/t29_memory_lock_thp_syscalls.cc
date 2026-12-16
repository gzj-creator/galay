#if defined(__linux__)
#include <sys/mman.h>
#include <sys/prctl.h>

extern "C" int test_mlockall(int flags);
extern "C" int test_munlockall();
extern "C" int test_prctl(int option, ...);
#define mlockall test_mlockall
#define munlockall test_munlockall
#define prctl test_prctl
#endif

#include <galay/cpp/galay-utils/system/memory.hpp>

#if defined(__linux__)
#undef mlockall
#undef munlockall
#undef prctl
#endif

#include <cstdarg>
#include <iostream>

using galay::utils::Memory;
using galay::utils::MemoryLockFlag;

#if defined(__linux__)
namespace {
int last_mlockall_flags = 0;
int mlockall_error = 0;
unsigned mlockall_calls = 0;
int munlockall_error = 0;
unsigned munlockall_calls = 0;
int thp_disabled_state = 0;
int prctl_error = 0;
} // namespace

extern "C" int test_mlockall(int flags)
{
    ++mlockall_calls;
    if (mlockall_error != 0) {
        errno = mlockall_error;
        return -1;
    }
    last_mlockall_flags = flags;
    return 0;
}

extern "C" int test_munlockall()
{
    ++munlockall_calls;
    if (munlockall_error != 0) {
        errno = munlockall_error;
        return -1;
    }
    last_mlockall_flags = 0;
    return 0;
}

extern "C" int test_prctl(int option, ...)
{
    va_list args;
    va_start(args, option);
    const unsigned long arg2 = va_arg(args, unsigned long);
    const unsigned long arg3 = va_arg(args, unsigned long);
    const unsigned long arg4 = va_arg(args, unsigned long);
    const unsigned long arg5 = va_arg(args, unsigned long);
    va_end(args);

    if (prctl_error != 0) {
        errno = prctl_error;
        return -1;
    }
    if (arg3 != 0UL || arg4 != 0UL || arg5 != 0UL) {
        errno = EINVAL;
        return -1;
    }
    if (option == PR_SET_THP_DISABLE) {
        thp_disabled_state = arg2 != 0UL ? 1 : 0;
        return 0;
    }
    if (option == PR_GET_THP_DISABLE) {
        if (arg2 != 0UL) {
            errno = EINVAL;
            return -1;
        }
        return thp_disabled_state;
    }
    errno = EINVAL;
    return -1;
}
#endif

int main()
{
    for (const auto bad : {MemoryLockFlag::kNone,
                           MemoryLockFlag::kOnFault,
                           static_cast<MemoryLockFlag>(1U << 20)}) {
        const auto res = Memory::lock_all(bad);
        if (res || res.error() != std::errc::invalid_argument) {
            std::cerr << "invalid MemoryLockFlag was not rejected before syscall\n";
            return 1;
        }
    }

#if !defined(__linux__)
    std::cout << "[SKIP] Linux mlockall/prctl ABI wrapper test\n";
    return 0;
#else
    if (!Memory::lock_all(MemoryLockFlag::kCurrent) || last_mlockall_flags != MCL_CURRENT) {
        return 1;
    }
    if (!Memory::lock_all(MemoryLockFlag::kCurrent | MemoryLockFlag::kFuture) ||
        last_mlockall_flags != (MCL_CURRENT | MCL_FUTURE)) {
        return 1;
    }
#if defined(MCL_ONFAULT)
    if (!Memory::lock_all(MemoryLockFlag::kCurrent | MemoryLockFlag::kFuture | MemoryLockFlag::kOnFault) ||
        last_mlockall_flags != (MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)) {
        return 1;
    }
#endif
    if (!Memory::unlock_all() || munlockall_calls != 1) {
        return 1;
    }

    for (const int err : {EPERM, ENOMEM, EINVAL}) {
        mlockall_error = err;
        const auto res = Memory::lock_all(MemoryLockFlag::kCurrent);
        if (res || res.error().value() != err || res.error().category() != std::generic_category()) {
            return 1;
        }
    }
    mlockall_error = 0;

    munlockall_error = EPERM;
    const auto unlock_err = Memory::unlock_all();
    if (unlock_err || unlock_err.error().value() != EPERM) {
        return 1;
    }
    munlockall_error = 0;

    if (!Memory::set_thp_disabled(true) || thp_disabled_state != 1) {
        return 1;
    }
    const auto q1 = Memory::thp_disabled();
    if (!q1 || !*q1) {
        return 1;
    }
    if (!Memory::set_thp_disabled(false) || thp_disabled_state != 0) {
        return 1;
    }
    const auto q2 = Memory::thp_disabled();
    if (!q2 || *q2) {
        return 1;
    }

    prctl_error = EINVAL;
    if (Memory::set_thp_disabled(true) || Memory::thp_disabled()) {
        return 1;
    }

    std::cout << "[PASS] mlockall/munlockall and PR_SET_THP_DISABLE ABI contracts\n";
    return 0;
#endif
}
