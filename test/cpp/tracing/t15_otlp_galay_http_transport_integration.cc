#include <galay/cpp/galay-tracing/kernel/otlp_http_exporter.h>
#include <galay/cpp/galay-tracing/kernel/span.h>

#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/core/task.h>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include <galay/cpp/galay-http/server/http_router.h>
#include <galay/cpp/galay-http/server/http_server.h>
#include <galay/cpp/galay-http/utils/http_helper.h>
#include <arpa/inet.h>
#include <atomic>
#include <filesystem>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#endif

#include <cassert>
#include <chrono>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

galay::tracing::TraceContext make_context() {
    return galay::tracing::TraceContext(
        galay::tracing::TraceId::from_hex("4bf92f3577b34da6a3ce929d0e0e4736"),
        galay::tracing::SpanId::from_hex("00f067aa0ba902b7"),
        0x01);
}

galay::tracing::Span make_span(std::string_view name) {
    galay::tracing::Span span(std::string(name), make_context());
    span.end();
    return span;
}

galay::kernel::Task<galay::tracing::ExportResult> export_on_scheduler_thread() {
    auto transport = galay::tracing::make_galay_http_otlp_transport();
    galay::tracing::OtlpHttpExporter exporter({}, transport);
    std::vector<galay::tracing::Span> spans;
    spans.push_back(make_span("scheduler-thread"));

    co_return exporter.export_spans(std::span<const galay::tracing::Span>(spans));
}

void rejects_scheduler_thread_blocking() {
    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    runtime.start();

    auto join = runtime.spawn_io(export_on_scheduler_thread());
    assert(join.has_value());
    auto result = join->join();
    runtime.stop();

    assert(result.has_value());
    assert(result.value() == galay::tracing::ExportResult::kFailure);
}

void rejects_malformed_endpoint() {
    auto transport = galay::tracing::make_galay_http_otlp_transport();
    auto response = transport(galay::tracing::OtlpHttpRequest{
        .endpoint = "ftp://collector.invalid/v1/traces",
        .timeout = std::chrono::milliseconds(10),
        .body = "{}",
    });

    assert(response.status_code == 0);
    assert(!response.error.empty());
}

#ifdef GALAY_SSL_FEATURE_ENABLED
uint16_t pick_free_port() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const uint16_t port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

galay::kernel::Task<std::expected<galay::http::HttpResponse, galay::http::HttpError>>
handle_otlp_traces_request(galay::http::HttpRequest req, std::atomic<int>* received_requests) {
    assert(req.body_str().find("\"resourceSpans\"") != std::string::npos);
    received_requests->fetch_add(1, std::memory_order_relaxed);
    co_return galay::http::Http1_1ResponseBuilder::ok()
        .json("{}")
        .build();
}

void exports_batches_over_persistent_https() {
    const auto certs_dir =
        std::filesystem::path(__FILE__).parent_path().parent_path() / "ssl" / "certs";
    const std::string cert_path = (certs_dir / "server.crt").string();
    const std::string key_path = (certs_dir / "server.key").string();
    const std::string ca_path = (certs_dir / "ca.crt").string();

    const uint16_t port = pick_free_port();
    galay::http::HttpRouter router;
    std::atomic<int> received_requests{0};
    router.add_request_handler<galay::http::HttpMethod::POST>("/v1/traces",
        [&received_requests](galay::http::HttpRequest req) {
            return handle_otlp_traces_request(std::move(req), &received_requests);
        });

    auto server_config = galay::http::HttpsServerBuilder()
        .host("127.0.0.1")
        .port(port)
        .cert_path(cert_path)
        .key_path(key_path)
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build_config();
    galay::http::HttpsServer server(server_config);
    server.start(std::move(router));
    assert(server.is_running());

    galay::tracing::OtlpHttpExporterConfig config;
    config.endpoint = "https://127.0.0.1:" + std::to_string(port) + "/v1/traces";
    config.timeout = std::chrono::milliseconds(3000);
    config.tls_ca_path = ca_path;
    config.tls_verify_peer = false;

    galay::tracing::OtlpHttpExporter exporter(std::move(config));
    std::vector<galay::tracing::Span> batch1;
    batch1.push_back(make_span("https-span-1"));
    assert(exporter.export_spans(std::span<const galay::tracing::Span>(batch1)) ==
           galay::tracing::ExportResult::kSuccess);

    std::vector<galay::tracing::Span> batch2;
    batch2.push_back(make_span("https-span-2"));
    assert(exporter.export_spans(std::span<const galay::tracing::Span>(batch2)) ==
           galay::tracing::ExportResult::kSuccess);

    assert(received_requests.load(std::memory_order_relaxed) == 2);
    assert(exporter.shutdown(std::chrono::milliseconds(500)));
    server.stop();
}
#endif

} // namespace

int main() {
    rejects_scheduler_thread_blocking();
    rejects_malformed_endpoint();
#ifdef GALAY_SSL_FEATURE_ENABLED
    exports_batches_over_persistent_https();
#endif
}
