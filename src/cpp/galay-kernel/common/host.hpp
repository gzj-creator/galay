/**
 * @file host.hpp
 * @brief IPv4/IPv6 套接字的网络地址包装器
 * @author galay-kernel
 * @version 1.0.0
 *
 * @details 提供 Host 结构体，将 IPv4 和 IPv6 套接字地址
 * 统一在单一接口之后。支持从 IP/端口字符串、原始
 * sockaddr_in/sockaddr_in6 结构体以及 sockaddr_storage 构造。
 * 用作 galay-kernel 中所有 TCP/UDP 套接字操作的寻址原语。
 */

#ifndef GALAY_KEERNEL_HOST_HPP
#define GALAY_KEERNEL_HOST_HPP

#include "defn.hpp"
#include <bit>
#include <cstring>
#include <string>
#include <string_view>

namespace galay::kernel
{

namespace detail
{
constexpr uint16_t host_be16(uint16_t value) noexcept
{
    if constexpr (std::endian::native == std::endian::little) {
        return static_cast<uint16_t>((value << 8) | (value >> 8));
    } else {
        return value;
    }
}
} // namespace detail

/**
 * @brief IP 协议版本
 */
enum class IPType : uint8_t {
    IPV4 = 0,  ///< IPv4 地址
    IPV6 = 1,  ///< IPv6 地址
    AUTO = 2,  ///< 自动识别 IPv4 / IPv6
};

/**
 * @brief 套接字地址包装器
 * @details 将 IPv4 和 IPv6 地址统一在单一接口之后（28B 紧凑联合体存储），
 *          提供用于系统调用的 sockaddr 指针访问。
 */
struct Host {
    union AddrStorage {
        sockaddr sa;
        sockaddr_in v4;
        sockaddr_in6 v6;
    };

    AddrStorage m_addr{};  ///< 底层紧凑地址存储（28B，覆盖 IPv4/IPv6）
    socklen_t m_addr_len = sizeof(sockaddr_in);  ///< 存储的地址结构的实际长度

    static constexpr socklen_t max_addr_len() noexcept {
        return static_cast<socklen_t>(sizeof(AddrStorage));
    }

    /**
     * @brief 默认构造 IPv4 0.0.0.0:0 地址
     */
    Host() noexcept {
        std::memset(&m_addr, 0, sizeof(m_addr));
        m_addr.sa.sa_family = AF_INET;
        m_addr_len = sizeof(sockaddr_in);
    }

    /**
     * @brief 从协议版本、IP 字符串和端口构造
     * @param proto IPv4、IPv6 或 AUTO
     * @param ip 点分十进制或冒号十六进制 IP 字符串（支持可选 `[...]` 包裹 IPv6）
     * @param port 主机字节序的端口号
     * @note 若协议版本或 IP 字符串非法，Host 会被标记为 invalid，可通过 valid() 查询。
     */
    Host(IPType proto, std::string_view ip, uint16_t port) noexcept {
        std::memset(&m_addr, 0, sizeof(m_addr));
        bool had_brackets = false;
        if (ip.size() >= 2 && ip.front() == '[' && ip.back() == ']') {
            ip.remove_prefix(1);
            ip.remove_suffix(1);
            had_brackets = true;
        }
        if (ip.empty() || ip.size() >= INET6_ADDRSTRLEN) {
            mark_invalid();
            return;
        }

        char buf[INET6_ADDRSTRLEN];
        std::memcpy(buf, ip.data(), ip.size());
        buf[ip.size()] = '\0';

        if (proto == IPType::IPV4) {
            if (had_brackets || inet_pton(AF_INET, buf, &m_addr.v4.sin_addr) != 1) {
                mark_invalid();
                return;
            }
            m_addr.v4.sin_family = AF_INET;
            m_addr.v4.sin_port = detail::host_be16(port);
            m_addr_len = sizeof(sockaddr_in);
        } else if (proto == IPType::IPV6) {
            if (inet_pton(AF_INET6, buf, &m_addr.v6.sin6_addr) != 1) {
                mark_invalid();
                return;
            }
            m_addr.v6.sin6_family = AF_INET6;
            m_addr.v6.sin6_port = detail::host_be16(port);
            m_addr_len = sizeof(sockaddr_in6);
        } else if (proto == IPType::AUTO) {
            if (!had_brackets && inet_pton(AF_INET, buf, &m_addr.v4.sin_addr) == 1) {
                m_addr.v4.sin_family = AF_INET;
                m_addr.v4.sin_port = detail::host_be16(port);
                m_addr_len = sizeof(sockaddr_in);
                return;
            }
            std::memset(&m_addr, 0, sizeof(m_addr));
            if (inet_pton(AF_INET6, buf, &m_addr.v6.sin6_addr) == 1) {
                m_addr.v6.sin6_family = AF_INET6;
                m_addr.v6.sin6_port = detail::host_be16(port);
                m_addr_len = sizeof(sockaddr_in6);
                return;
            }
            mark_invalid();
        } else {
            mark_invalid();
        }
    }

    /**
     * @brief 从 IPv4 sockaddr_in 构造
     * @param addr 原始 IPv4 套接字地址
     */
    Host(const sockaddr_in& addr) noexcept {
        std::memset(&m_addr, 0, sizeof(m_addr));
        std::memcpy(&m_addr.v4, &addr, sizeof(addr));
        m_addr_len = sizeof(sockaddr_in);
    }

    /**
     * @brief 从 IPv6 sockaddr_in6 构造
     * @param addr 原始 IPv6 套接字地址
     */
    Host(const sockaddr_in6& addr) noexcept {
        std::memset(&m_addr, 0, sizeof(m_addr));
        std::memcpy(&m_addr.v6, &addr, sizeof(addr));
        m_addr_len = sizeof(sockaddr_in6);
    }

    /**
     * @brief 从通用 sockaddr 指针与长度构造
     * @param addr 原始 sockaddr 指针
     * @param len 地址字节长度
     * @return 包装给定地址的 Host
     */
    static Host from_sock_addr(const sockaddr* addr, socklen_t len) noexcept {
        Host host;
        if (addr == nullptr) {
            host.mark_invalid();
            return host;
        }
        std::memset(&host.m_addr, 0, sizeof(host.m_addr));
        if (addr->sa_family == AF_INET && len >= static_cast<socklen_t>(sizeof(sockaddr_in))) {
            std::memcpy(&host.m_addr.v4, addr, sizeof(sockaddr_in));
            host.m_addr_len = sizeof(sockaddr_in);
        } else if (addr->sa_family == AF_INET6 && len >= static_cast<socklen_t>(sizeof(sockaddr_in6))) {
            std::memcpy(&host.m_addr.v6, addr, sizeof(sockaddr_in6));
            host.m_addr_len = sizeof(sockaddr_in6);
        } else {
            host.mark_invalid();
        }
        return host;
    }

    /**
     * @brief 从通用 sockaddr_storage 构造
     * @param addr 原始地址存储；通过检查 family 字段确定长度
     * @return 包装给定地址的 Host
     */
    static Host from_sock_addr(const sockaddr_storage& addr) noexcept {
        Host host;
        std::memset(&host.m_addr, 0, sizeof(host.m_addr));
        if (addr.ss_family == AF_INET) {
            std::memcpy(&host.m_addr.v4, &addr, sizeof(sockaddr_in));
            host.m_addr_len = sizeof(sockaddr_in);
        } else if (addr.ss_family == AF_INET6) {
            std::memcpy(&host.m_addr.v6, &addr, sizeof(sockaddr_in6));
            host.m_addr_len = sizeof(sockaddr_in6);
        } else {
            host.mark_invalid();
        }
        return host;
    }

    /**
     * @brief 检查地址是否为合法 IPv4/IPv6。
     * @return 对象有效时返回 true，否则返回 false
     */
    bool valid() const noexcept { return is_ipv4() || is_ipv6(); }
    /**
     * @brief 检查存储的地址是否为 IPv4
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_ipv4() const noexcept { return m_addr.sa.sa_family == AF_INET && m_addr_len == sizeof(sockaddr_in); }
    /**
     * @brief 检查存储的地址是否为 IPv6
     * @return 满足所检查条件时返回 true，否则返回 false
     */
    bool is_ipv6() const noexcept { return m_addr.sa.sa_family == AF_INET6 && m_addr_len == sizeof(sockaddr_in6); }

    /**
     * @brief 获取 IP 地址字符串
     * @return 点分十进制（IPv4）或冒号十六进制（IPv6）字符串
     */
    std::string ip() const {
        if (is_ipv4()) {
            char buf[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &m_addr.v4.sin_addr, buf, sizeof(buf)) == nullptr) {
                return {};
            }
            return buf;
        } else if (is_ipv6()) {
            char buf[INET6_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET6, &m_addr.v6.sin6_addr, buf, sizeof(buf)) == nullptr) {
                return {};
            }
            return buf;
        }
        return {};
    }

    /**
     * @brief 获取主机字节序的端口号
     * @return 端口号
     */
    uint16_t port() const noexcept {
        if (is_ipv4()) {
            return detail::host_be16(m_addr.v4.sin_port);
        } else if (is_ipv6()) {
            return detail::host_be16(m_addr.v6.sin6_port);
        }
        return 0;
    }

    /**
     * @brief 获取用于系统调用的可变 sockaddr 指针
     * @return sockaddr* 指针
     */
    sockaddr* sock_addr() noexcept { return &m_addr.sa; }
    /**
     * @brief 获取常量 sockaddr 指针
     * @return const sockaddr* 指针
     */
    const sockaddr* sock_addr() const noexcept { return &m_addr.sa; }
    /**
     * @brief 获取用于系统调用更新的可变长度指针
     * @return socklen_t* 指针
     */
    socklen_t* addr_len() noexcept { return &m_addr_len; }
    /**
     * @brief 获取当前地址结构长度
     * @return socklen_t 操作结果
     */
    socklen_t addr_len() const noexcept { return m_addr_len; }

private:
    void mark_invalid() noexcept {
        std::memset(&m_addr, 0, sizeof(m_addr));
        m_addr.sa.sa_family = AF_UNSPEC;
        m_addr_len = 0;
    }
};

} // namespace galay::kernel

#endif // GALAY_KEERNEL_HOST_HPP
