/**
 * @file backtrace.hpp
 * @brief 堆栈跟踪工具
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 提供堆栈跟踪获取、打印和崩溃信号处理功能，
 *          支持 macOS 和 Linux 平台的符号反解。
 */

#ifndef GALAY_UTILS_BACKTRACE_HPP
#define GALAY_UTILS_BACKTRACE_HPP

#include "../common/defn.hpp"
#include "../common/type_name.hpp"
#include <string>
#include <vector>
#include <iostream>
#include <sstream>
#include <cstdlib>
#include <csignal>

#if defined(__APPLE__) || defined(__linux__)
#include <array>
#include <cstring>
#include <dlfcn.h>
#include <execinfo.h>
#include <unistd.h>
#endif

namespace galay::utils {

/**
 * @brief 堆栈跟踪工具类
 * @details 提供堆栈跟踪获取、打印和崩溃信号处理功能。
 */
class BackTrace {
public:
    /**
     * @brief 获取当前调用堆栈
     * @param maxFrames 最大栈帧数（默认 64）
     * @param skipFrames 跳过的栈帧数（默认 1）
     * @return 堆栈字符串向量
     */
    static std::vector<std::string> get_stack_trace(int maxFrames = 64, int skipFrames = 1) {
        std::vector<std::string> result;
        if (maxFrames <= 0) {
            return result;
        }
        if (skipFrames < 0) {
            skipFrames = 0;
        }

#if defined(__APPLE__) || defined(__linux__)
        std::vector<void*> buffer(static_cast<size_t>(maxFrames));
        int numFrames = backtrace(buffer.data(), maxFrames);

        if (numFrames <= skipFrames) {
            return result;
        }

        char** symbols = backtrace_symbols(buffer.data(), numFrames);
        if (!symbols) {
            return result;
        }

        for (int i = skipFrames; i < numFrames; ++i) {
            std::string frame = symbols[i];

#if defined(__APPLE__)
            size_t start = frame.find(" _");
            size_t end = frame.find(" + ");
            if (start != std::string::npos && end != std::string::npos) {
                std::string mangledName = frame.substr(start + 1, end - start - 1);
                std::string demangled = demangle_symbol(mangledName.c_str());
                if (demangled != mangledName) {
                    frame = frame.substr(0, start + 1) + demangled + frame.substr(end);
                }
            }
#elif defined(__linux__)
            size_t start = frame.find('(');
            size_t end = frame.find('+');
            if (start != std::string::npos && end != std::string::npos && end > start) {
                std::string mangledName = frame.substr(start + 1, end - start - 1);
                std::string demangled = demangle_symbol(mangledName.c_str());
                if (demangled != mangledName) {
                    frame = frame.substr(0, start + 1) + demangled + frame.substr(end);
                }
            }
#endif

            result.push_back(frame);
        }

        std::free(symbols);
#endif

        return result;
    }

    /**
     * @brief 打印堆栈跟踪到标准错误流
     * @param maxFrames 最大栈帧数（默认 64）
     * @param skipFrames 跳过的栈帧数（默认 1）
     * @return 无返回值
     */
    static void print_stack_trace(int maxFrames = 64, int skipFrames = 1) {
        auto frames = get_stack_trace(maxFrames, skipFrames + 1);

        std::cerr << "Stack trace (" << frames.size() << " frames):" << std::endl;
        for (size_t i = 0; i < frames.size(); ++i) {
            std::cerr << "  #" << i << " " << frames[i] << std::endl;
        }
    }

    /**
     * @brief 获取堆栈跟踪字符串
     * @param maxFrames 最大栈帧数（默认 64）
     * @param skipFrames 跳过的栈帧数（默认 1）
     * @return 格式化的堆栈跟踪字符串
     */
    static std::string get_stack_trace_string(int maxFrames = 64, int skipFrames = 1) {
        auto frames = get_stack_trace(maxFrames, skipFrames + 1);

        std::ostringstream oss;
        oss << "Stack trace (" << frames.size() << " frames):\n";
        for (size_t i = 0; i < frames.size(); ++i) {
            oss << "  #" << i << " " << frames[i] << "\n";
        }

        return oss.str();
    }

    /**
     * @brief 安装崩溃信号处理器（SIGSEGV、SIGABRT、SIGFPE、SIGILL、SIGBUS）
     * @return 无返回值
     */
    static void install_crash_handlers() {
        std::signal(SIGSEGV, crash_signal_handler);
        std::signal(SIGABRT, crash_signal_handler);
        std::signal(SIGFPE, crash_signal_handler);
        std::signal(SIGILL, crash_signal_handler);
#if defined(SIGBUS)
        std::signal(SIGBUS, crash_signal_handler);
#endif
    }

private:
    static void crash_signal_handler(int signal) {
        const char* signalName = "Unknown\n";
        switch (signal) {
            case SIGSEGV: signalName = "\n=== CRASH DETECTED: SIGSEGV ===\n"; break;
            case SIGABRT: signalName = "\n=== CRASH DETECTED: SIGABRT ===\n"; break;
            case SIGFPE:  signalName = "\n=== CRASH DETECTED: SIGFPE ===\n"; break;
            case SIGILL:  signalName = "\n=== CRASH DETECTED: SIGILL ===\n"; break;
#if defined(SIGBUS)
            case SIGBUS:  signalName = "\n=== CRASH DETECTED: SIGBUS ===\n"; break;
#endif
            default:      signalName = "\n=== CRASH DETECTED ===\n"; break;
        }

#if defined(__APPLE__) || defined(__linux__)
        const ssize_t hdr_written = ::write(STDERR_FILENO, signalName, std::strlen(signalName));
        if (hdr_written < 0) {
            // Async-signal-safe crash handler cannot recover from stderr write failure.
        }
        std::array<void*, 64> frames{};
        const int n = ::backtrace(frames.data(), static_cast<int>(frames.size()));
        if (n > 1) {
            ::backtrace_symbols_fd(frames.data() + 1, n - 1, STDERR_FILENO);
        }
        static constexpr char kFooter[] = "======================\n";
        const ssize_t ftr_written = ::write(STDERR_FILENO, kFooter, sizeof(kFooter) - 1);
        if (ftr_written < 0) {
            // Async-signal-safe crash handler cannot recover from stderr write failure.
        }
#else
        std::cerr << signalName;
#endif

        if (std::signal(signal, SIG_DFL) == SIG_ERR) {
            std::_Exit(128 + signal);
        }
        if (std::raise(signal) != 0) {
            std::_Exit(128 + signal);
        }
    }
};

} // namespace galay::utils

#endif // GALAY_UTILS_BACKTRACE_HPP
