#ifndef GALAY_HTTP_WRITER_SETTING_H
#define GALAY_HTTP_WRITER_SETTING_H

#include "../protoc/http_base.h"
#include <cstddef>

namespace galay::http
{

/**
 * @brief HTTP写入器配置类
 * @details 用于配置HttpWriter的各种参数
 */
class HttpWriterSetting
{
public:
    HttpWriterSetting() = default;
    ~HttpWriterSetting() = default;

    /**
     * @brief 设置发送超时时间
     * @param timeout_ms 超时时间（毫秒）
     * @return 无返回值
     */
    void set_send_timeout(int timeout_ms) {
        m_send_timeout_ms = timeout_ms;
    }

    /**
     * @brief 获取发送超时时间
     * @return 超时时间（毫秒）
     */
    int get_send_timeout() const {
        return m_send_timeout_ms;
    }

    /**
     * @brief 设置 writev 聚合阈值（仅 AsyncTcpSocket）
     * @param threshold 阈值
     * @return 无返回值
     * @details 当 header+body 总长度 <= threshold 时，改为单缓冲 send；
     *          设为 0 表示始终使用 writev。
     */
    void set_writev_coalesce_threshold(size_t threshold) {
        m_writev_coalesce_threshold = threshold;
    }

    /**
     * @brief 获取 writev 聚合阈值（字节）
     * @return writev 聚合阈值，单位为字节
     */
    size_t get_writev_coalesce_threshold() const {
        return m_writev_coalesce_threshold;
    }

private:
    size_t m_writev_coalesce_threshold = 4096;
    int m_send_timeout_ms = DEFAULT_HTTP_SEND_TIME_MS;
};

} // namespace galay::http

#endif // GALAY_HTTP_WRITER_SETTING_H
