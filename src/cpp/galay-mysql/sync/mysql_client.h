/**
 * @file mysql_client.h
 * @brief 同步MySQL客户端
 * @author galay-mysql
 * @version 1.0.0
 *
 * @details 基于readv/sendmsg和环形缓冲区的同步MySQL客户端实现，
 *          提供连接、查询、预处理语句、事务、批量操作等功能。
 */

#ifndef GALAY_MYSQL_SYNC_CLIENT_H
#define GALAY_MYSQL_SYNC_CLIENT_H

#include "../base/mysql_config.h"
#include "../base/mysql_error.h"
#include "../base/mysql_value.h"
#include "../protoc/builder.h"
#include "../protoc/mysql_auth.h"
#include "../protoc/mysql_protocol.h"

#include "../../galay-utils/buffer/ring_buffer.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/uio.h>
#include <utility>
#include <vector>

namespace galay::mysql
{

using MysqlResult = std::expected<MysqlResultSet, MysqlError>;
using MysqlVoidResult = std::expected<void, MysqlError>;
using MysqlBatchResult = std::expected<std::vector<MysqlResultSet>, MysqlError>;

/**
 * @brief 同步MySQL客户端
 */
class MysqlClient
{
public:
    MysqlClient();
    ~MysqlClient();

    MysqlClient(const MysqlClient&) = delete;
    MysqlClient& operator=(const MysqlClient&) = delete;
    MysqlClient(MysqlClient&& other) noexcept;
    MysqlClient& operator=(MysqlClient&& other) noexcept;

    // ======================== 连接 ========================

    MysqlVoidResult connect(const MysqlConfig& config);

    MysqlVoidResult connect(const std::string& host, uint16_t port,
                            const std::string& user, const std::string& password,
                            const std::string& database = "");

    // ======================== 查询 ========================

    MysqlResult query(const std::string& sql);
    MysqlBatchResult batch(std::span<const protocol::MysqlCommandView> commands);
    MysqlBatchResult pipeline(std::span<const std::string_view> sqls);

    // ======================== 预处理语句 ========================

    struct PrepareResult {
        uint32_t statement_id;
        uint16_t num_columns;
        uint16_t num_params;
    };

    std::expected<PrepareResult, MysqlError> prepare(const std::string& sql);

    MysqlResult stmt_execute(uint32_t stmt_id,
                             const std::vector<std::optional<std::string>>& params,
                             const std::vector<uint8_t>& param_types = {});

    MysqlVoidResult stmt_close(uint32_t stmt_id);

    // ======================== 事务 ========================

    MysqlVoidResult begin_transaction();
    MysqlVoidResult commit();
    MysqlVoidResult rollback();

    // ======================== 工具 ========================

    MysqlVoidResult ping();
    MysqlVoidResult reset_connection();
    MysqlVoidResult use_database(const std::string& database);

    // ======================== 连接管理 ========================

    void close();
    bool is_connected() const { return m_connected; }
    void set_max_packet_size(size_t max_packet_size) noexcept
    {
        m_max_packet_size = max_packet_size;
        m_encoder.set_max_packet_size(max_packet_size);
    }
    [[nodiscard]] size_t max_packet_size() const noexcept { return m_max_packet_size; }
    [[nodiscard]] uint16_t status_flags() const noexcept { return m_status_flags; }
    [[nodiscard]] bool in_transaction() const noexcept
    {
        return (m_status_flags & protocol::SERVER_STATUS_IN_TRANS) != 0;
    }

private:
    static constexpr size_t kRecvBufferCapacity = 256 * 1024;

    MysqlVoidResult connect_socket(const std::string& host, uint16_t port,
                                   uint32_t timeout_ms,
                                   bool tcp_no_delay = true,
                                   uint32_t read_timeout_ms = 30000,
                                   uint32_t write_timeout_ms = 30000);
    void close_socket() noexcept;
    void reset_inbound_frame_state() noexcept;
    void consume_extracted_packet(size_t ring_consumed) noexcept;
    MysqlVoidResult ensure_clean_inbound_before_command();

    MysqlVoidResult send_all(std::string_view data);
    MysqlVoidResult send_allv(std::span<const struct iovec> iovecs);

    MysqlVoidResult recv_into_ring_buffer();
    std::expected<std::optional<protocol::MysqlParser::PacketView>, MysqlError>
    try_extract_packet_view(size_t& consumed);
    std::expected<protocol::MysqlParser::PacketView, MysqlError>
    recv_packet_view(size_t& consumed);

    MysqlVoidResult receive_single_result_set(bool binary_protocol,
                                              bool discard_rows,
                                              MysqlResultSet& rs);
    MysqlResult receive_result_set(bool binary_protocol = false);
    MysqlVoidResult run_simple_statement(const std::string& sql);

    galay::utils::RingBuffer<galay::utils::RingBufferBackendStrategy::Vector, std::dynamic_extent> m_recv_ring_buffer;
    std::string m_parse_scratch;
    std::string m_large_frame_buf;
    std::vector<std::optional<std::string_view>> m_row_view_scratch;

    size_t m_max_packet_size = protocol::MYSQL_DEFAULT_MAX_PACKET_SIZE;
    size_t m_phys_remaining = 0;
    uint32_t m_server_capabilities = 0;
    uint16_t m_status_flags = protocol::SERVER_STATUS_AUTOCOMMIT;
    int m_socket_fd;
    protocol::MysqlParser m_parser;
    protocol::MysqlEncoder m_encoder;
    uint8_t m_large_seq_id = 0;
    bool m_need_continuation_pkt = false;
    bool m_in_large_frame = false;
    bool m_large_frame_ready = false;
    bool m_connected;
};

} // namespace galay::mysql

#endif // GALAY_MYSQL_SYNC_CLIENT_H
