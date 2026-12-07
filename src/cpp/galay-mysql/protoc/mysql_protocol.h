/**
 * @file mysql_protocol.h
 * @brief MySQL协议解析器与编码器
 * @author galay-mysql
 * @version 1.0.0
 *
 * @details 定义了MySQL协议的辅助读写函数（长度编码整数/字符串、固定长度整数等）、
 *          协议解析器(MysqlParser)和协议编码器(MysqlEncoder)。
 *          解析器支持解析握手包、OK包、ERR包、EOF包、列定义包、行数据等。
 *          编码器支持编码认证响应、查询命令、预处理语句命令等，并支持 16MB 多包拆分。
 */

#ifndef GALAY_MYSQL_PROTOCOL_H
#define GALAY_MYSQL_PROTOCOL_H

#include "mysql_packet.h"
#include "mysql_auth.h"
#include "../base/mysql_config.h"
#include "../base/mysql_value.h"
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace galay::mysql::protocol
{

// ======================== 辅助函数 ========================

std::expected<uint64_t, ParseError> read_len_enc_int(const char* data, size_t len, size_t& consumed);
std::expected<std::string, ParseError> read_len_enc_string(const char* data, size_t len, size_t& consumed);
std::expected<std::string_view, ParseError> read_len_enc_string_view(const char* data, size_t len, size_t& consumed);
std::expected<std::string, ParseError> read_null_term_string(const char* data, size_t len, size_t& consumed);

uint16_t read_uint16(const char* data);
uint32_t read_uint24(const char* data);
uint32_t read_uint32(const char* data);
uint64_t read_uint64(const char* data);

void write_uint16(std::string& buf, uint16_t val);
void write_uint24(std::string& buf, uint32_t val);
void write_uint32(std::string& buf, uint32_t val);
void write_uint64(std::string& buf, uint64_t val);
void write_len_enc_int(std::string& buf, uint64_t val);
void write_len_enc_string(std::string& buf, std::string_view str);

/**
 * @brief 将逻辑负载按 MySQL 0xFFFFFF（16MB-1）分片规则封装为一个或多个线协议数据包
 * @param payload 逻辑消息负载
 * @param sequence_id 起始序列号
 * @param max_packet_size 最大允许逻辑负载字节数
 * @return 编码后的线协议字节串；超出 max_packet_size 时返回空串
 */
std::string wrap_mysql_payload(std::string_view payload,
                               uint8_t sequence_id = 0,
                               size_t max_packet_size = MYSQL_DEFAULT_MAX_PACKET_SIZE);

// ======================== 解析器 ========================

class MysqlParser
{
public:
    MysqlParser() = default;

    std::expected<PacketHeader, ParseError> parse_header(const char* data, size_t len);
    std::expected<HandshakeV10, ParseError> parse_handshake(const char* data, size_t len);
    std::expected<AuthSwitchRequest, ParseError> parse_auth_switch_request(const char* data, size_t len);
    ResponseType identify_response(uint8_t first_byte, size_t payload_len);

    std::expected<OkPacket, ParseError> parse_ok(const char* data, size_t len, uint32_t capabilities);
    std::expected<ErrPacket, ParseError> parse_err(const char* data, size_t len, uint32_t capabilities);
    std::expected<EofPacket, ParseError> parse_eof(const char* data, size_t len);
    std::expected<ColumnDefinitionPacket, ParseError> parse_column_definition(const char* data, size_t len);

    std::expected<std::vector<std::optional<std::string>>, ParseError>
    parse_text_row(const char* data, size_t len, size_t column_count);

    /**
     * @brief 零分配解析文本协议行数据到可复用的借用视图容器
     */
    ParseError parse_text_row_view_into(const char* data,
                                        size_t len,
                                        size_t column_count,
                                        std::vector<std::optional<std::string_view>>& out);

    std::expected<std::vector<std::optional<std::string_view>>, ParseError>
    parse_text_row_view(const char* data, size_t len, size_t column_count);

    /**
     * @brief 将文本协议行直接写入 MysqlResultSet 的连续内存池
     */
    ParseError parse_text_row_into_result(const char* data,
                                          size_t len,
                                          size_t column_count,
                                          MysqlResultSet& result);

    std::expected<std::vector<std::optional<std::string>>, ParseError>
    parse_binary_row(const char* data, size_t len, const std::vector<MysqlField>& fields);

    /**
     * @brief 将二进制协议行直接写入 MysqlResultSet 的连续内存池
     */
    ParseError parse_binary_row_into_result(const char* data,
                                            size_t len,
                                            const std::vector<MysqlField>& fields,
                                            MysqlResultSet& result);

    std::expected<StmtPrepareOkPacket, ParseError> parse_stmt_prepare_ok(const char* data, size_t len);

    struct PacketView {
        const char* payload;     ///< payload数据指针
        size_t payload_len;      ///< payload长度（支持多包重组后超过 16MB 的逻辑包）
        uint8_t sequence_id;     ///< 序列号
    };
    std::expected<PacketView, ParseError> extract_packet(const char* data, size_t len, size_t& consumed);
};

// ======================== 编码器 ========================

class MysqlEncoder
{
public:
    MysqlEncoder() = default;

    void set_max_packet_size(size_t max_packet_size) noexcept { m_max_packet_size = max_packet_size; }
    [[nodiscard]] size_t max_packet_size() const noexcept { return m_max_packet_size; }

    std::string encode_raw_packet(std::string_view payload, uint8_t sequence_id = 0);

    std::string encode_ssl_request(uint32_t capabilities,
                                   uint32_t max_packet_size,
                                   uint8_t charset,
                                   uint8_t sequence_id = 1);

    std::string encode_handshake_response(const HandshakeResponse41& resp, uint8_t sequence_id);
    std::string encode_query(std::string_view sql, uint8_t sequence_id = 0);
    std::string encode_stmt_prepare(std::string_view sql, uint8_t sequence_id = 0);

    std::string encode_stmt_execute(uint32_t stmt_id,
                                    std::span<const std::optional<std::string>> params,
                                    std::span<const uint8_t> param_types,
                                    uint8_t sequence_id = 0);
    std::string encode_stmt_execute(uint32_t stmt_id,
                                    std::span<const std::optional<std::string_view>> params,
                                    std::span<const uint8_t> param_types,
                                    uint8_t sequence_id = 0);

    std::string encode_stmt_close(uint32_t stmt_id, uint8_t sequence_id = 0);
    std::string encode_quit(uint8_t sequence_id = 0);
    std::string encode_ping(uint8_t sequence_id = 0);
    std::string encode_init_db(std::string_view database, uint8_t sequence_id = 0);
    std::string encode_reset_connection(uint8_t sequence_id = 0);

    /**
     * @brief 直接编码单字节命令 + 可选负载（支持 16MB 多包拆分）
     */
    std::string encode_simple_command(CommandType cmd, std::string_view payload, uint8_t sequence_id = 0);

private:
    std::string wrap_packet(std::string_view payload, uint8_t sequence_id);

    size_t m_max_packet_size = MYSQL_DEFAULT_MAX_PACKET_SIZE;
};

} // namespace galay::mysql::protocol

#endif // GALAY_MYSQL_PROTOCOL_H
