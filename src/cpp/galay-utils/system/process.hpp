/**
 * @file process.hpp
 * @brief 进程管理工具
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 提供跨平台的进程管理功能，包括进程 ID 获取、子进程创建、
 *          进程等待、命令执行、守护进程化等。支持 Windows 和 POSIX 平台。
 */

#ifndef GALAY_UTILS_PROCESS_HPP
#define GALAY_UTILS_PROCESS_HPP

#include "../common/defn.hpp"
#include "system.hpp"
#include "cpu.hpp"
#include <algorithm>
#include <cerrno>
#include <expected>
#include <string>
#include <vector>
#include <optional>
#include <array>
#include <cstdlib>
#include <cstring>
#include <span>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#include <tlhelp32.h>
#elif defined(__linux__)
#include <sched.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <signal.h>
#include <fcntl.h>
#else
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <signal.h>
#include <fcntl.h>
#endif

namespace galay::utils {

#if defined(_WIN32)
using ProcessId = DWORD; ///< Windows 进程 ID 类型
#else
using ProcessId = pid_t; ///< POSIX 进程 ID 类型
#endif

/**
 * @brief 进程退出状态
 */
struct ExitStatus {
    int code; ///< 退出码
    int signal; ///< 终止信号编号
    bool signaled; ///< 是否被信号终止

    /**
     * @brief 判断是否成功退出
     * @return 未被信号终止且退出码为 0 返回 true
     */
    bool success() const { return !signaled && code == 0; }
};

/**
 * @brief 进程优先级操作错误
 */
enum class ProcessPriorityError {
    kInvalidPriority, ///< 优先级超出支持范围
    kPermissionDenied, ///< 当前进程没有权限修改目标进程优先级
    kNotFound, ///< 目标进程不存在
    kSystemError ///< 其他系统错误
};

/**
 * @brief 获取进程优先级错误描述
 * @param error 错误枚举值
 * @return 静态错误描述字符串
 */
inline constexpr const char* process_priority_error_string(ProcessPriorityError error) noexcept {
    switch (error) {
    case ProcessPriorityError::kInvalidPriority:
        return "invalid priority";
    case ProcessPriorityError::kPermissionDenied:
        return "permission denied";
    case ProcessPriorityError::kNotFound:
        return "process not found";
    case ProcessPriorityError::kSystemError:
        return "system error";
    }
    return "unknown process priority error";
}

/**
 * @brief 进程 CPU 亲和性操作错误
 */
enum class ProcessAffinityError {
    kEmptyCpuSet, ///< CPU 集合为空
    kInvalidCpu, ///< CPU ID 超出当前系统支持范围
    kPermissionDenied, ///< 当前进程没有权限修改目标进程亲和性
    kNotFound, ///< 目标进程不存在
    kUnsupported, ///< 当前平台不支持进程级 CPU 亲和性
    kSystemError ///< 其他系统错误
};

/**
 * @brief 获取进程 CPU 亲和性错误描述
 * @param error 错误枚举值
 * @return 静态错误描述字符串
 */
inline constexpr const char* process_affinity_error_string(ProcessAffinityError error) noexcept {
    switch (error) {
    case ProcessAffinityError::kEmptyCpuSet:
        return "empty cpu set";
    case ProcessAffinityError::kInvalidCpu:
        return "invalid cpu";
    case ProcessAffinityError::kPermissionDenied:
        return "permission denied";
    case ProcessAffinityError::kNotFound:
        return "process not found";
    case ProcessAffinityError::kUnsupported:
        return "unsupported";
    case ProcessAffinityError::kSystemError:
        return "system error";
    }
    return "unknown process affinity error";
}

/**
 * @brief 进程管理工具类
 * @details 提供跨平台的进程 ID 获取、子进程创建、进程等待、命令执行和守护进程化等静态方法。
 */
class Process {
public:
    /**
     * @brief 获取当前进程 ID
     * @return 当前进程 ID
     */
    static ProcessId current_id() {
#if defined(_WIN32)
        return GetCurrentProcessId();
#else
        return getpid();
#endif
    }

    /**
     * @brief 获取父进程 ID
     * @return 父进程 ID
     */
    static ProcessId parent_id() {
#if defined(_WIN32)
        HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (hSnapshot == INVALID_HANDLE_VALUE) {
            return 0;
        }

        PROCESSENTRY32 pe;
        pe.dwSize = sizeof(pe);
        DWORD currentPid = GetCurrentProcessId();
        DWORD parentPid = 0;

        if (Process32First(hSnapshot, &pe)) {
            do {
                if (pe.th32ProcessID == currentPid) {
                    parentPid = pe.th32ParentProcessID;
                    break;
                }
            } while (Process32Next(hSnapshot, &pe));
        }

        CloseHandle(hSnapshot);
        return parentPid;
#else
        return getppid();
#endif
    }

    /**
     * @brief 获取当前进程优先级
     * @return POSIX nice 值语义的优先级，范围为 [-20, 19]；失败返回具体错误
     * @note Windows 平台会把进程 priority class 映射为近似 nice 值。
     */
    [[nodiscard]] static std::expected<int, ProcessPriorityError> priority() {
        return priority(current_id());
    }

    /**
     * @brief 获取指定进程优先级
     * @param pid 目标进程 ID
     * @return POSIX nice 值语义的优先级，范围为 [-20, 19]；失败返回具体错误
     * @note Windows 平台会把进程 priority class 映射为近似 nice 值。
     */
    [[nodiscard]] static std::expected<int, ProcessPriorityError> priority(ProcessId pid) {
#if defined(_WIN32)
        HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!hProcess) {
            return std::unexpected(priority_error_from_windows(GetLastError()));
        }

        DWORD priorityClass = GetPriorityClass(hProcess);
        DWORD priorityError = priorityClass == 0 ? GetLastError() : ERROR_SUCCESS;
        BOOL closeResult = CloseHandle(hProcess);
        if (priorityClass == 0) {
            return std::unexpected(priority_error_from_windows(priorityError));
        }
        if (closeResult == 0) {
            return std::unexpected(ProcessPriorityError::kSystemError);
        }

        switch (priorityClass) {
        case IDLE_PRIORITY_CLASS:
            return 19;
        case BELOW_NORMAL_PRIORITY_CLASS:
            return 10;
        case NORMAL_PRIORITY_CLASS:
            return 0;
        case ABOVE_NORMAL_PRIORITY_CLASS:
            return -5;
        case HIGH_PRIORITY_CLASS:
            return -10;
        case REALTIME_PRIORITY_CLASS:
            return -20;
        default:
            return std::unexpected(ProcessPriorityError::kSystemError);
        }
#else
        errno = 0;
        int value = getpriority(PRIO_PROCESS, static_cast<id_t>(pid));
        if (value == -1 && errno != 0) {
            return std::unexpected(priority_error_from_errno(errno));
        }
        return value;
#endif
    }

    /**
     * @brief 设置当前进程优先级
     * @param value POSIX nice 值语义的优先级，范围为 [-20, 19]；数值越小优先级越高
     * @return 成功返回空 expected，失败返回具体错误
     */
    [[nodiscard]] static std::expected<void, ProcessPriorityError> set_priority(int value) {
        return set_priority(current_id(), value);
    }

    /**
     * @brief 设置指定进程优先级
     * @param pid 目标进程 ID
     * @param value POSIX nice 值语义的优先级，范围为 [-20, 19]；数值越小优先级越高
     * @return 成功返回空 expected，失败返回具体错误
     * @note POSIX 平台降低 nice 值通常需要额外权限；Windows 平台会映射到进程 priority class。
     */
    [[nodiscard]] static std::expected<void, ProcessPriorityError> set_priority(ProcessId pid, int value) {
        if (value < -20 || value > 19) {
            return std::unexpected(ProcessPriorityError::kInvalidPriority);
        }

#if defined(_WIN32)
        HANDLE hProcess = OpenProcess(PROCESS_SET_INFORMATION, FALSE, pid);
        if (!hProcess) {
            return std::unexpected(priority_error_from_windows(GetLastError()));
        }

        DWORD priorityClass = NORMAL_PRIORITY_CLASS;
        if (value <= -15) {
            priorityClass = REALTIME_PRIORITY_CLASS;
        } else if (value <= -10) {
            priorityClass = HIGH_PRIORITY_CLASS;
        } else if (value <= -5) {
            priorityClass = ABOVE_NORMAL_PRIORITY_CLASS;
        } else if (value == 0) {
            priorityClass = NORMAL_PRIORITY_CLASS;
        } else if (value <= 10) {
            priorityClass = BELOW_NORMAL_PRIORITY_CLASS;
        } else {
            priorityClass = IDLE_PRIORITY_CLASS;
        }

        BOOL setResult = SetPriorityClass(hProcess, priorityClass);
        DWORD setError = setResult == 0 ? GetLastError() : ERROR_SUCCESS;
        BOOL closeResult = CloseHandle(hProcess);
        if (setResult == 0) {
            return std::unexpected(priority_error_from_windows(setError));
        }
        if (closeResult == 0) {
            return std::unexpected(ProcessPriorityError::kSystemError);
        }
        return {};
#else
        if (setpriority(PRIO_PROCESS, static_cast<id_t>(pid), value) != 0) {
            return std::unexpected(priority_error_from_errno(errno));
        }
        return {};
#endif
    }

    /**
     * @brief 获取当前进程 CPU 亲和性
     * @return 当前允许运行的零基 CPU ID 列表；失败返回具体错误
     * @note Linux 查询进程主线程（pid）的 mask，不代表所有线程；Windows 查询进程 mask。
     *       不支持的平台返回 Unsupported。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned int>, ProcessAffinityError> cpu_affinity() {
        return cpu_affinity(current_id());
    }

    /**
     * @brief 获取指定进程 CPU 亲和性
     * @param pid 目标进程 ID
     * @return 目标进程允许运行的零基 CPU ID 列表；失败返回具体错误
     * @note Linux 使用动态 mask；枚举完整 CPU ID，不能用 CPU::count() 作为 ID 上界。
     */
    [[nodiscard]] static std::expected<std::vector<unsigned int>, ProcessAffinityError>
    cpu_affinity([[maybe_unused]] ProcessId pid) {
#if defined(_WIN32)
        HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!hProcess) {
            return std::unexpected(affinity_error_from_windows(GetLastError()));
        }

        DWORD_PTR processMask = 0;
        DWORD_PTR systemMask = 0;
        BOOL getResult = GetProcessAffinityMask(hProcess, &processMask, &systemMask);
        DWORD getError = getResult == 0 ? GetLastError() : ERROR_SUCCESS;
        BOOL closeResult = CloseHandle(hProcess);
        if (getResult == 0) {
            return std::unexpected(affinity_error_from_windows(getError));
        }
        if (closeResult == 0) {
            return std::unexpected(ProcessAffinityError::kSystemError);
        }

        std::vector<unsigned int> cpus;
        for (unsigned int cpu = 0; cpu < sizeof(DWORD_PTR) * 8U; ++cpu) {
            if ((processMask & (static_cast<DWORD_PTR>(1) << cpu)) != 0) {
                cpus.push_back(cpu);
            }
        }
        return cpus;
#elif defined(__linux__)
        auto cpus = detail::query_cpu_affinity(static_cast<pid_t>(pid));
        if (!cpus) {
            return std::unexpected(affinity_error_from_errno(cpus.error().value()));
        }
        return std::move(*cpus);
#else
        return std::unexpected(ProcessAffinityError::kUnsupported);
#endif
    }

    /**
     * @brief 设置当前进程 CPU 亲和性
     * @param cpus 零基 CPU ID 集合，不能为空
     * @return 成功返回空 expected，失败返回具体错误
     */
    [[nodiscard]] static std::expected<void, ProcessAffinityError>
    set_cpu_affinity(std::span<const unsigned int> cpus) {
        return set_cpu_affinity(current_id(), cpus);
    }

    /**
     * @brief 设置指定进程 CPU 亲和性
     * @param pid 目标进程 ID
     * @param cpus 零基 CPU ID 集合，不能为空
     * @return 成功返回空 expected，失败返回具体错误
     * @note Linux 只设置传入 pid/tid 对应线程的 mask，不遍历已有线程；内核决定
     *       online/cpuset 交集。Windows 设置进程 mask；不支持的平台返回 Unsupported。
     */
    [[nodiscard]] static std::expected<void, ProcessAffinityError>
    set_cpu_affinity([[maybe_unused]] ProcessId pid, std::span<const unsigned int> cpus) {
        auto normalized = normalize_cpu_set(cpus);
        if (!normalized.has_value()) {
            return std::unexpected(normalized.error());
        }

#if defined(_WIN32)
        DWORD_PTR processMask = 0;
        for (unsigned int cpu : *normalized) {
            if (cpu >= sizeof(DWORD_PTR) * 8U) {
                return std::unexpected(ProcessAffinityError::kInvalidCpu);
            }
            processMask |= (static_cast<DWORD_PTR>(1) << cpu);
        }

        HANDLE hProcess = OpenProcess(PROCESS_SET_INFORMATION, FALSE, pid);
        if (!hProcess) {
            return std::unexpected(affinity_error_from_windows(GetLastError()));
        }

        BOOL setResult = SetProcessAffinityMask(hProcess, processMask);
        DWORD setError = setResult == 0 ? GetLastError() : ERROR_SUCCESS;
        BOOL closeResult = CloseHandle(hProcess);
        if (setResult == 0) {
            return std::unexpected(affinity_error_from_windows(setError));
        }
        if (closeResult == 0) {
            return std::unexpected(ProcessAffinityError::kSystemError);
        }
        return {};
#elif defined(__linux__)
        const auto set = detail::set_cpu_affinity(static_cast<pid_t>(pid), *normalized);
        if (!set) {
            return std::unexpected(affinity_error_from_errno(set.error().value()));
        }
        return {};
#else
        return std::unexpected(ProcessAffinityError::kUnsupported);
#endif
    }

    /**
     * @brief 等待指定进程结束
     * @param pid 目标进程 ID
     * @param options 等待选项（WNOHANG 等）
     * @return 退出状态，失败返回 std::nullopt
     */
    static std::optional<ExitStatus> wait(ProcessId pid, int options = 0) {
#if defined(_WIN32)
        HANDLE hProcess = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_INFORMATION, FALSE, pid);
        if (!hProcess) {
            return std::nullopt;
        }

        DWORD waitResult = WaitForSingleObject(hProcess, (options & 1) ? 0 : INFINITE);
        if (waitResult == WAIT_TIMEOUT) {
            CloseHandle(hProcess);
            return std::nullopt;
        }

        DWORD exitCode;
        GetExitCodeProcess(hProcess, &exitCode);
        CloseHandle(hProcess);

        return ExitStatus{static_cast<int>(exitCode), 0, false};
#else
        int status = 0;
        pid_t result = 0;
        do {
            result = waitpid(pid, &status, options);
        } while (result < 0 && errno == EINTR);

        if (result <= 0) {
            return std::nullopt;
        }

        ExitStatus exitStatus{0, 0, false};

        if (WIFEXITED(status)) {
            exitStatus.code = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            exitStatus.signaled = true;
            exitStatus.signal = WTERMSIG(status);
        }

        return exitStatus;
#endif
    }

    /**
     * @brief 创建子进程执行指定程序
     * @param path 可执行文件路径
     * @param args 命令行参数列表
     * @return 子进程 ID，失败返回 -1
     */
    static ProcessId spawn(const std::string& path, const std::vector<std::string>& args) {
#if defined(_WIN32)
        std::string cmdLine = "\"" + path + "\"";
        for (const auto& arg : args) {
            cmdLine += " \"" + arg + "\"";
        }

        STARTUPINFOA si = {sizeof(si)};
        PROCESS_INFORMATION pi;

        if (!CreateProcessA(nullptr, const_cast<char*>(cmdLine.c_str()),
                            nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            return static_cast<ProcessId>(-1);
        }

        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return pi.dwProcessId;
#else
        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        argv.push_back(const_cast<char*>(path.c_str()));
        for (const auto& arg : args) {
            argv.push_back(const_cast<char*>(arg.c_str()));
        }
        argv.push_back(nullptr);
        const char* exec_path = path.c_str();
        char* const* exec_argv = argv.data();

        pid_t pid = fork();

        if (pid < 0) {
            return static_cast<ProcessId>(-1);
        }

        if (pid == 0) {
            execv(exec_path, exec_argv);
            _exit(127);
        }

        return pid;
#endif
    }

    /**
     * @brief 执行 shell 命令并等待完成
     * @param command shell 命令字符串
     * @return 退出状态
     */
    static ExitStatus execute(const std::string& command) {
#if defined(_WIN32)
        int result = std::system(command.c_str());
        return ExitStatus{result, 0, false};
#else
        int result = std::system(command.c_str());

        ExitStatus status{0, 0, false};
        if (result == -1) {
            status.code = -1;
        } else if (WIFEXITED(result)) {
            status.code = WEXITSTATUS(result);
        } else if (WIFSIGNALED(result)) {
            status.signaled = true;
            status.signal = WTERMSIG(result);
        }

        return status;
#endif
    }

    /**
     * @brief 执行 shell 命令并捕获标准输出
     * @param command shell 命令字符串
     * @return 退出状态和标准输出内容的键值对
     */
    static std::pair<ExitStatus, std::string> execute_with_output(const std::string& command) {
        std::string output;
        ExitStatus status{0, 0, false};

#if defined(_WIN32)
        FILE* pipe = _popen(command.c_str(), "r");
#else
        FILE* pipe = popen(command.c_str(), "r");
#endif

        if (!pipe) {
            status.code = -1;
            return {status, output};
        }

        std::array<char, 128> buffer;
        while (fgets(buffer.data(), buffer.size(), pipe) != nullptr) {
            output += buffer.data();
        }

#if defined(_WIN32)
        int result = _pclose(pipe);
        status.code = result;
#else
        int result = pclose(pipe);
        if (result == -1) {
            status.code = -1;
        } else if (WIFEXITED(result)) {
            status.code = WEXITSTATUS(result);
        } else if (WIFSIGNALED(result)) {
            status.signaled = true;
            status.signal = WTERMSIG(result);
        }
#endif

        return {status, output};
    }

    /**
     * @brief 向进程发送信号
     * @param pid 目标进程 ID
     * @param signal 信号编号
     * @return 成功返回 true
     */
    static bool kill(ProcessId pid, int signal) {
#if defined(_WIN32)
        HANDLE hProcess = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
        if (!hProcess) {
            return false;
        }

        BOOL result = TerminateProcess(hProcess, static_cast<UINT>(signal));
        CloseHandle(hProcess);
        return result != 0;
#else
        return ::kill(pid, signal) == 0;
#endif
    }

    /**
     * @brief 检查进程是否正在运行
     * @param pid 目标进程 ID
     * @return 正在运行返回 true
     */
    static bool is_running(ProcessId pid) {
#if defined(_WIN32)
        HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!hProcess) {
            return false;
        }

        DWORD exitCode;
        BOOL result = GetExitCodeProcess(hProcess, &exitCode);
        CloseHandle(hProcess);

        return result && exitCode == STILL_ACTIVE;
#else
        if (pid <= 0) {
            return false;
        }
        return ::kill(pid, 0) == 0 || errno == EPERM;
#endif
    }

    /**
     * @brief 将当前进程转为守护进程（仅 POSIX）
     * @return 成功返回 true
     */
    static bool daemonize() {
#if defined(_WIN32)
        return false;
#else
        pid_t pid = fork();
        if (pid < 0) {
            return false;
        }
        if (pid > 0) {
            _exit(0);
        }

        if (setsid() < 0) {
            return false;
        }

        pid = fork();
        if (pid < 0) {
            return false;
        }
        if (pid > 0) {
            _exit(0);
        }

        if (chdir("/") < 0) {
            return false;
        }

        if (close(STDIN_FILENO) != 0 && errno != EBADF) {
            return false;
        }
        if (close(STDOUT_FILENO) != 0 && errno != EBADF) {
            return false;
        }
        if (close(STDERR_FILENO) != 0 && errno != EBADF) {
            return false;
        }

        int fd = open("/dev/null", O_RDWR);
        if (fd < 0) {
            return false;
        }
        const bool redirected =
            dup2(fd, STDIN_FILENO) >= 0 &&
            dup2(fd, STDOUT_FILENO) >= 0 &&
            dup2(fd, STDERR_FILENO) >= 0;
        if (fd > STDERR_FILENO && close(fd) != 0) {
            return false;
        }
        return redirected;
#endif
    }

private:
    static std::expected<std::vector<unsigned int>, ProcessAffinityError>
    normalize_cpu_set(std::span<const unsigned int> cpus) {
        if (cpus.empty()) {
            return std::unexpected(ProcessAffinityError::kEmptyCpuSet);
        }

        std::vector<unsigned int> normalized(cpus.begin(), cpus.end());
        std::sort(normalized.begin(), normalized.end());
        normalized.erase(std::unique(normalized.begin(), normalized.end()), normalized.end());

        return normalized;
    }

#if defined(_WIN32)
    static ProcessPriorityError priority_error_from_windows(DWORD error) {
        switch (error) {
        case ERROR_ACCESS_DENIED:
            return ProcessPriorityError::kPermissionDenied;
        case ERROR_INVALID_PARAMETER:
        case ERROR_NOT_FOUND:
        case ERROR_INVALID_HANDLE:
            return ProcessPriorityError::kNotFound;
        default:
            return ProcessPriorityError::kSystemError;
        }
    }

    static ProcessAffinityError affinity_error_from_windows(DWORD error) {
        switch (error) {
        case ERROR_ACCESS_DENIED:
            return ProcessAffinityError::kPermissionDenied;
        case ERROR_INVALID_PARAMETER:
        case ERROR_NOT_FOUND:
        case ERROR_INVALID_HANDLE:
            return ProcessAffinityError::kNotFound;
        default:
            return ProcessAffinityError::kSystemError;
        }
    }
#else
    static ProcessPriorityError priority_error_from_errno(int error) {
        switch (error) {
        case EACCES:
        case EPERM:
            return ProcessPriorityError::kPermissionDenied;
        case ESRCH:
            return ProcessPriorityError::kNotFound;
        case EINVAL:
            return ProcessPriorityError::kInvalidPriority;
        default:
            return ProcessPriorityError::kSystemError;
        }
    }

    static ProcessAffinityError affinity_error_from_errno(int error) {
        switch (error) {
        case EACCES:
        case EPERM:
            return ProcessAffinityError::kPermissionDenied;
        case ESRCH:
            return ProcessAffinityError::kNotFound;
        case EINVAL:
            return ProcessAffinityError::kInvalidCpu;
        default:
            return ProcessAffinityError::kSystemError;
        }
    }
#endif
};

} // namespace galay::utils

#endif // GALAY_UTILS_PROCESS_HPP
