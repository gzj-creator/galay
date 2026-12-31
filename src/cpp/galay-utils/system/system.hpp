#ifndef GALAY_UTILS_SYSTEM_HPP
#define GALAY_UTILS_SYSTEM_HPP

#include "../common/defn.hpp"
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include <optional>
#include <fstream>

#if defined(GALAY_PLATFORM_MACOS) || defined(GALAY_PLATFORM_LINUX) || defined(__APPLE__) || defined(__linux__)
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <dirent.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#elif defined(_WIN32)
#include <windows.h>
#include <direct.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#endif

namespace galay::utils {

/**
 * @file system.hpp
 * @brief 系统工具类
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 提供跨平台的系统工具函数，包括文件操作、网络地址解析和系统信息查询。
 *          时间相关能力位于 system/time.hpp，环境变量管理位于 system/env.hpp。
 */

/**
 * @brief 系统工具类
 * @details 提供文件、网络和系统信息等静态工具方法。
 */
class System {
public:
    // File functions

    static std::optional<std::string> read_file(const std::string& path) {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file) {
            return std::nullopt;
        }

        // 获取文件大小
        std::streamsize size = file.tellg();
        if (size < 0) {
            return std::nullopt;
        }

        file.seekg(0, std::ios::beg);

        std::string content;
        content.resize(static_cast<size_t>(size));

        if (file.read(content.data(), size)) {
            return content;
        }

        return std::nullopt;
    }

    static bool write_file(const std::string& path, const std::string& content, bool append = false) {
        std::ios_base::openmode mode = std::ios::binary;
        if (append) {
            mode |= std::ios::app;
        } else {
            mode |= std::ios::trunc;
        }

        std::ofstream file(path, mode);
        if (!file) {
            return false;
        }

        file.write(content.data(), content.size());
        return file.good();
    }

    static std::optional<std::string> read_file_mmap(const std::string& path) {
#if defined(_WIN32)
        HANDLE hFile = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            return std::nullopt;
        }

        LARGE_INTEGER file_size;
        if (!GetFileSizeEx(hFile, &file_size)) {
            CloseHandle(hFile);
            return std::nullopt;
        }

        if (file_size.QuadPart == 0) {
            CloseHandle(hFile);
            return std::string();
        }

        HANDLE hMapping = CreateFileMappingA(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!hMapping) {
            CloseHandle(hFile);
            return std::nullopt;
        }

        void* data = MapViewOfFile(hMapping, FILE_MAP_READ, 0, 0, 0);
        if (!data) {
            CloseHandle(hMapping);
            CloseHandle(hFile);
            return std::nullopt;
        }

        std::string result(static_cast<const char*>(data), file_size.QuadPart);

        UnmapViewOfFile(data);
        CloseHandle(hMapping);
        CloseHandle(hFile);

        return result;
#else
        int fd = open(path.c_str(), O_RDONLY);
        if (fd < 0) {
            return std::nullopt;
        }

        struct stat st;
        if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
            if (close(fd) != 0) {
                // Read-only cleanup path; primary stat failure already returns nullopt.
            }
            return std::nullopt;
        }

        if (st.st_size == 0) {
            if (close(fd) != 0) {
                // Empty file already confirmed; descriptor is no longer used.
            }
            return std::string();
        }

        const auto length = static_cast<size_t>(st.st_size);
        void* data = mmap(nullptr, length, PROT_READ, MAP_PRIVATE, fd, 0);
        if (data == MAP_FAILED) {
            if (close(fd) != 0) {
                // Read-only cleanup path; primary mmap failure already returns nullopt.
            }
            return std::nullopt;
        }

        struct MmapGuard {
            void* ptr;
            size_t len;
            int fd;
            ~MmapGuard() noexcept {
                if (ptr != nullptr && ptr != MAP_FAILED) {
                    (void)munmap(ptr, len);
                }
                if (fd >= 0) {
                    (void)close(fd);
                }
            }
        } guard{data, length, fd};

        return std::string(static_cast<const char*>(data), length);
#endif
    }

    static bool file_exists(const std::string& path) {
#if defined(_WIN32)
        DWORD attrs = GetFileAttributesA(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES;
#else
        struct stat st;
        return stat(path.c_str(), &st) == 0;
#endif
    }

    static bool is_directory(const std::string& path) {
#if defined(_WIN32)
        DWORD attrs = GetFileAttributesA(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
#else
        struct stat st;
        return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
    }

    static int64_t file_size(const std::string& path) {
#if defined(_WIN32)
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fad)) {
            return -1;
        }
        LARGE_INTEGER size;
        size.HighPart = fad.nFileSizeHigh;
        size.LowPart = fad.nFileSizeLow;
        return size.QuadPart;
#else
        struct stat st;
        if (stat(path.c_str(), &st) != 0) {
            return -1;
        }
        return st.st_size;
#endif
    }

    static bool create_directory(const std::string& path) {
#if defined(_WIN32)
        return CreateDirectoryA(path.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
#else
        std::string current;
        for (size_t i = 0; i < path.length(); ++i) {
            current += path[i];
            if (path[i] == '/' || i == path.length() - 1) {
                if (!current.empty() && current != "/") {
                    if (mkdir(current.c_str(), 0755) != 0 && errno != EEXIST) {
                        return false;
                    }
                }
            }
        }
        return true;
#endif
    }

    static bool remove(const std::string& path) {
#if defined(_WIN32)
        if (is_directory(path)) {
            return RemoveDirectoryA(path.c_str()) != 0;
        }
        return DeleteFileA(path.c_str()) != 0;
#else
        return ::remove(path.c_str()) == 0;
#endif
    }

    static std::vector<std::string> list_directory(const std::string& path) {
        std::vector<std::string> result;

#if defined(_WIN32)
        WIN32_FIND_DATAA findData;
        std::string searchPath = path + "\\*";
        HANDLE hFind = FindFirstFileA(searchPath.c_str(), &findData);

        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                std::string name = findData.cFileName;
                if (name != "." && name != "..") {
                    result.push_back(name);
                }
            } while (FindNextFileA(hFind, &findData));
            FindClose(hFind);
        }
#else
        DIR* dir = opendir(path.c_str());
        if (dir) {
            struct DirGuard {
                DIR* handle;
                ~DirGuard() noexcept {
                    if (handle != nullptr) {
                        (void)closedir(handle);
                    }
                }
            } dir_guard{dir};
            struct dirent* entry;
            while ((entry = readdir(dir)) != nullptr) {
                std::string name = entry->d_name;
                if (name != "." && name != "..") {
                    result.push_back(name);
                }
            }
        }
#endif

        return result;
    }

    // Network functions

    static std::string resolve_host_ipv4(const std::string& hostname) {
        if (hostname.empty()) {
            return "";
        }
        struct addrinfo hints{}, *result = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;

        if (getaddrinfo(hostname.c_str(), nullptr, &hints, &result) != 0 || result == nullptr) {
            return "";
        }

        char ip[INET_ADDRSTRLEN]{};
        const auto* addr = reinterpret_cast<const struct sockaddr_in*>(result->ai_addr);
        const char* converted = (addr != nullptr)
            ? inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip))
            : nullptr;

        freeaddrinfo(result);
        return converted != nullptr ? std::string(ip) : std::string();
    }

    static std::string resolve_host_ipv6(const std::string& hostname) {
        if (hostname.empty()) {
            return "";
        }
        struct addrinfo hints{}, *result = nullptr;
        hints.ai_family = AF_INET6;
        hints.ai_socktype = SOCK_STREAM;

        if (getaddrinfo(hostname.c_str(), nullptr, &hints, &result) != 0 || result == nullptr) {
            return "";
        }

        char ip[INET6_ADDRSTRLEN]{};
        const auto* addr = reinterpret_cast<const struct sockaddr_in6*>(result->ai_addr);
        const char* converted = (addr != nullptr)
            ? inet_ntop(AF_INET6, &addr->sin6_addr, ip, sizeof(ip))
            : nullptr;

        freeaddrinfo(result);
        return converted != nullptr ? std::string(ip) : std::string();
    }

    /// 地址类型枚举
    enum class AddressType { Invalid, IPv4, IPv6, Domain };

    /**
     * @brief 检查地址类型
     * @param address 待检查的地址字符串
     * @return 地址类型枚举值
     */
    static AddressType check_address_type(std::string_view address) {
        if (address.empty() || address.find('\0') != std::string_view::npos) {
            return AddressType::Invalid;
        }

        if (address.size() < INET6_ADDRSTRLEN) {
            char ip_buf[INET6_ADDRSTRLEN];
            std::memcpy(ip_buf, address.data(), address.size());
            ip_buf[address.size()] = '\0';

            struct in_addr ipv4{};
            if (inet_pton(AF_INET, ip_buf, &ipv4) == 1) {
                return AddressType::IPv4;
            }

            struct in6_addr ipv6{};
            if (inet_pton(AF_INET6, ip_buf, &ipv6) == 1) {
                return AddressType::IPv6;
            }
        }

        std::string_view sv = address;
        if (sv.ends_with('.')) {
            sv.remove_suffix(1);
        }
        if (sv.empty() || sv.size() > 253) {
            return AddressType::Invalid;
        }

        constexpr auto is_ascii_alpha = [](char ch) noexcept {
            return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
        };
        constexpr auto is_ascii_digit = [](char ch) noexcept {
            return ch >= '0' && ch <= '9';
        };
        constexpr auto is_ascii_alnum = [is_ascii_alpha, is_ascii_digit](char ch) noexcept {
            return is_ascii_alpha(ch) || is_ascii_digit(ch);
        };

        std::string_view last_label;
        size_t start = 0;
        while (true) {
            const size_t dot = sv.find('.', start);
            const std::string_view label = (dot == std::string_view::npos)
                ? sv.substr(start)
                : sv.substr(start, dot - start);

            if (label.empty() || label.size() > 63) {
                return AddressType::Invalid;
            }
            if (!is_ascii_alnum(label.front()) || !is_ascii_alnum(label.back())) {
                return AddressType::Invalid;
            }
            for (char ch : label) {
                if (!is_ascii_alnum(ch) && ch != '-') {
                    return AddressType::Invalid;
                }
            }

            last_label = label;
            if (dot == std::string_view::npos) {
                break;
            }
            start = dot + 1;
        }

        bool all_digits = true;
        for (char ch : last_label) {
            if (!is_ascii_digit(ch)) {
                all_digits = false;
                break;
            }
        }
        if (all_digits) {
            return AddressType::Invalid;
        }

        return AddressType::Domain;
    }

    // System info

    static std::string hostname() {
        char buffer[256]{};
#if defined(_WIN32)
        DWORD size = sizeof(buffer);
        if (GetComputerNameA(buffer, &size)) {
            return std::string(buffer);
        }
#else
        if (gethostname(buffer, sizeof(buffer) - 1) == 0) {
            buffer[sizeof(buffer) - 1] = '\0';
            return std::string(buffer);
        }
#endif
        return "";
    }

    static std::string current_dir() {
#if defined(_WIN32)
        char buffer[MAX_PATH];
        if (_getcwd(buffer, sizeof(buffer))) {
            return std::string(buffer);
        }
#else
        char buffer[PATH_MAX];
        if (getcwd(buffer, sizeof(buffer))) {
            return std::string(buffer);
        }
#endif
        return "";
    }

    static bool change_dir(const std::string& path) {
#if defined(_WIN32)
        return _chdir(path.c_str()) == 0;
#else
        return chdir(path.c_str()) == 0;
#endif
    }

    static std::string executable_path() {
#if defined(__APPLE__)
        char buffer[PATH_MAX];
        uint32_t size = sizeof(buffer);
        if (_NSGetExecutablePath(buffer, &size) == 0) {
            char realPath[PATH_MAX];
            if (realpath(buffer, realPath)) {
                return std::string(realPath);
            }
            return std::string(buffer);
        }
#elif defined(__linux__)
        char buffer[PATH_MAX];
        ssize_t len = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
        if (len != -1) {
            buffer[len] = '\0';
            return std::string(buffer);
        }
#elif defined(_WIN32)
        char buffer[MAX_PATH];
        DWORD len = GetModuleFileNameA(nullptr, buffer, sizeof(buffer));
        if (len > 0 && len < sizeof(buffer)) {
            return std::string(buffer);
        }
#endif
        return "";
    }
};

} // namespace galay::utils

#endif // GALAY_UTILS_SYSTEM_HPP
