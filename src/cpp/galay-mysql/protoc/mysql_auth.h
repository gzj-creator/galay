/**
 * @file mysql_auth.h
 * @brief MySQL认证插件实现
 * @author galay-mysql
 * @version 1.0.0
 *
 * @details 提供MySQL协议中常用的认证算法实现，包括mysql_native_password、
 *          caching_sha2_password的快速认证和全量认证（RSA公钥加密）。
 */

#ifndef GALAY_MYSQL_AUTH_H
#define GALAY_MYSQL_AUTH_H

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace galay::mysql::protocol
{

// Each nonterminal packet advances one stage. The longest supported exchange
// after the handshake is one switch, full auth, a public key and the final result.
enum class AuthStage : uint8_t {
    InitialResponse,
    SwitchedPlugin,
    AwaitPublicKey,
    AwaitFinalResult
};

constexpr bool accepts_auth_continuation(AuthStage stage, uint8_t header,
                                         std::string_view plugin) noexcept
{
    if (header == 0xfe) return stage == AuthStage::InitialResponse;
    return header == 0x01 && plugin == "caching_sha2_password" &&
           (stage == AuthStage::InitialResponse || stage == AuthStage::SwitchedPlugin);
}

/**
 * @brief MySQL认证插件
 */
class AuthPlugin
{
public:
    /**
     * @brief mysql_native_password 认证
     * @details SHA1(password) XOR SHA1(salt + SHA1(SHA1(password)))
     * @param password 明文密码
     * @param salt 服务器发送的salt（20字节）
     * @return 认证数据（20字节）
     */
    static std::string native_password_auth(const std::string& password, const std::string& salt);

    /**
     * @brief caching_sha2_password 认证
     * @details XOR(SHA256(password), SHA256(SHA256(SHA256(password)) + salt))
     * @param password 明文密码
     * @param salt 服务器发送的salt（20字节）
     * @return 认证数据（32字节）
     */
    static std::string caching_sha2_auth(const std::string& password, const std::string& salt);

    /**
     * @brief 根据认证插件名计算认证响应
     * @param plugin_name 认证插件名
     * @param password 明文密码
     * @param salt 服务器发送的 salt
     * @return 认证响应数据，或不支持的插件错误
     */
    static std::expected<std::string, std::string> auth_response_for_plugin(std::string_view plugin_name,
                                                                         const std::string& password,
                                                                         const std::string& salt);

    /**
     * @brief caching_sha2_password 全量认证（RSA 公钥加密）
     * @details password + '\0' 与 handshake salt 异或后，用服务端 RSA 公钥做 OAEP 加密
     * @param password 明文密码
     * @param salt 服务器发送的 salt
     * @param pem_public_key 服务端返回的 PEM 公钥
     * @return 加密后的认证数据
     */
    static std::expected<std::string, std::string> caching_sha2_full_auth(const std::string& password,
                                                                       const std::string& salt,
                                                                       std::string_view pem_public_key);

    /**
     * @brief SHA1哈希
     * @param data 输入数据引用
     * @return 处理后的 std::string 结果
     */
    static std::string sha1(const std::string& data);

    /**
     * @brief SHA256哈希
     * @param data 输入数据引用
     * @return 处理后的 std::string 结果
     */
    static std::string sha256(const std::string& data);

    /**
     * @brief XOR两个等长字符串
     * @param a 第一个输入字符串
     * @param b 第二个输入字符串
     * @return 处理后的 std::string 结果
     */
    static std::string xor_strings(const std::string& a, const std::string& b);
};

} // namespace galay::mysql::protocol

#endif // GALAY_MYSQL_AUTH_H
