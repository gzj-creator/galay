#include "ws_client.h"

#ifdef GALAY_SSL_FEATURE_ENABLED
namespace galay::websocket
{

galay::kernel::Task<std::expected<void, WsError>> WssClient::connect(std::string url) {
    std::optional<WsError> preflight_error;
    if (!m_ssl_context_ready) {
        preflight_error = m_ssl_init_error.has_value()
            ? WsError(*m_ssl_init_error)
            : WsError(kWsConnectionError, "WssClient TLS context initialization failed");
    }
    return connect_common(
        std::move(url),
        true,
        [ctx = &m_ssl_ctx](galay::kernel::IPType ip_type) -> galay::ssl::SslSocket* {
            try {
                return new galay::ssl::SslSocket(ctx, ip_type);
            } catch (...) {
                return nullptr;
            }
        },
        std::move(preflight_error));
}

} // namespace galay::websocket
#endif
