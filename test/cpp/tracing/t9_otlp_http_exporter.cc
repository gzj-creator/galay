#include <galay/cpp/galay-tracing/kernel/otlp_http_exporter.h>
#include <galay/cpp/galay-tracing/log/logger.h>
#include <serde/json/json.hpp>
#include <thread>

#include <cassert>
#include <chrono>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(GALAY_TRACING_ENABLE_OTLP_HTTP) && (defined(__unix__) || defined(__APPLE__))
#include <arpa/inet.h>
#include <cstdint>
#include <filesystem>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#ifdef GALAY_SSL_FEATURE_ENABLED
#include <openssl/ssl.h>
#endif
#endif

namespace {

static_assert(std::is_same_v<
    decltype(std::declval<galay::tracing::OtlpHttpRequest>().method),
    std::string_view>);

static_assert(std::is_same_v<
    decltype(std::declval<galay::tracing::OtlpHttpRequest>().endpoint),
    std::string_view>);

static_assert(std::is_same_v<
    decltype(std::declval<galay::tracing::OtlpHttpRequest>().headers),
    std::span<const galay::tracing::OtlpHttpHeader>>);

galay::tracing::TraceContext make_context() {
    auto context = galay::tracing::TraceContext(
        galay::tracing::TraceId::from_hex("4bf92f3577b34da6a3ce929d0e0e4736"),
        galay::tracing::SpanId::from_hex("00f067aa0ba902b7"),
        0x01,
        "vendor=value");
    context.set_parent_span_id(galay::tracing::SpanId::from_hex("1111111111111111"));
    return context;
}

galay::tracing::Span make_span(std::string_view name) {
    galay::tracing::Span span(std::string(name), make_context());
    span.end();
    return span;
}

bool has_header(const galay::tracing::OtlpHttpRequest& request, std::string_view name, std::string_view value) {
    for (const auto& header : request.headers) {
        if (header.name == name && header.value == value) {
            return true;
        }
    }
    return false;
}

void configurable_endpoint_headers_and_body_are_sent() {
    auto config = galay::tracing::OtlpHttpExporterConfig{
        .endpoint = "http://collector.example:4318/v1/traces",
        .timeout = std::chrono::milliseconds(250),
        .headers = {{"authorization", "Bearer token"}},
    };

    bool captured = false;
    auto transport = [&](galay::tracing::OtlpHttpRequest request) {
        captured = true;
        assert(request.method == "POST");
        assert(request.endpoint == config.endpoint);
        assert(request.timeout == config.timeout);
        assert(has_header(request, "content-type", "application/json"));
        assert(has_header(request, "authorization", "Bearer token"));
        assert(request.body.find("\"resourceSpans\"") != std::string::npos);
        assert(request.body.find("\"scopeSpans\"") != std::string::npos);
        assert(request.body.find("\"traceId\":\"4bf92f3577b34da6a3ce929d0e0e4736\"") != std::string::npos);
        assert(request.body.find("\"spanId\":\"00f067aa0ba902b7\"") != std::string::npos);
        assert(request.body.find("\"parentSpanId\":\"1111111111111111\"") != std::string::npos);
        assert(request.body.find("\"traceState\":\"vendor=value\"") != std::string::npos);
        assert(request.body.find("\"name\":\"span \\\"quoted\\\"\"") != std::string::npos);
        return galay::tracing::OtlpHttpResponse{.status_code = 200};
    };

    galay::tracing::OtlpHttpExporter exporter(config, transport);
    std::vector<galay::tracing::Span> spans;
    spans.push_back(make_span("span \"quoted\""));

    assert(exporter.export_spans(std::span<const galay::tracing::Span>(spans)) == galay::tracing::ExportResult::kSuccess);

    assert(captured);
}

void empty_batch_does_not_send_request() {
    bool called = false;
    auto transport = [&](galay::tracing::OtlpHttpRequest) {
        called = true;
        return galay::tracing::OtlpHttpResponse{.status_code = 200};
    };

    galay::tracing::OtlpHttpExporter exporter({}, transport);

    assert(exporter.export_spans({}) == galay::tracing::ExportResult::kSuccess);
    assert(!called);
}

void non_success_status_fails_export() {
    auto transport = [](galay::tracing::OtlpHttpRequest) {
        return galay::tracing::OtlpHttpResponse{.status_code = 503, .body = "unavailable"};
    };

    galay::tracing::OtlpHttpExporter exporter({}, transport);
    std::vector<galay::tracing::Span> spans;
    spans.push_back(make_span("failing"));

    assert(exporter.export_spans(std::span<const galay::tracing::Span>(spans)) == galay::tracing::ExportResult::kFailure);
}

void multiple_spans_are_encoded_into_one_request() {
    std::size_t calls = 0;
    auto transport = [&](galay::tracing::OtlpHttpRequest request) {
        ++calls;
        assert(request.body.find("\"spanId\":\"00f067aa0ba902b7\"") != std::string::npos);
        assert(request.body.find("\"spanId\":\"00f067aa0ba902b8\"") != std::string::npos);
        return galay::tracing::OtlpHttpResponse{.status_code = 200};
    };

    galay::tracing::OtlpHttpExporter exporter({}, transport);
    std::vector<galay::tracing::Span> spans;
    spans.push_back(make_span("first"));
    spans.push_back(make_span("second"));

    spans[1] = galay::tracing::Span("second", galay::tracing::TraceContext(
        galay::tracing::TraceId::from_hex("4bf92f3577b34da6a3ce929d0e0e4736"),
        galay::tracing::SpanId::from_hex("00f067aa0ba902b8"),
        0x01));
    spans[1].end();

    assert(exporter.export_spans(std::span<const galay::tracing::Span>(spans)) == galay::tracing::ExportResult::kSuccess);
    assert(calls == 1);
}

void semantic_span_fields_are_encoded() {
    bool captured = false;
    auto transport = [&](galay::tracing::OtlpHttpRequest request) {
        captured = true;
        const auto body = json::parse(request.body);
        assert(body);
        const auto span = (*body)["resourceSpans"].at(0)["scopeSpans"].at(0)["spans"].at(0);
        assert(span["kind"].as_int64() == 3);
        assert(span["status"]["code"].as_int64() == 2);
        assert(span["status"]["message"].as_string() == "timeout");
        assert(request.body.find("\"attributes\"") != std::string::npos);
        assert(request.body.find("\"key\":\"http.method\",\"value\":{\"stringValue\":\"GET\"}") != std::string::npos);
        assert(request.body.find("\"key\":\"http.status_code\",\"value\":{\"intValue\":\"503\"}") != std::string::npos);
        assert(request.body.find("\"key\":\"retry\",\"value\":{\"boolValue\":true}") != std::string::npos);
        assert(request.body.find("\"key\":\"latency_ms\",\"value\":{\"doubleValue\":12.5}") != std::string::npos);
        return galay::tracing::OtlpHttpResponse{.status_code = 200};
    };

    galay::tracing::Span span("client", make_context());
    span.set_kind(galay::tracing::SpanKind::kClient);
    span.set_status(galay::tracing::SpanStatusCode::kError, "timeout");
    assert(span.set_attribute("http.method", "GET"));
    assert(span.set_attribute("http.status_code", 503));
    assert(span.set_attribute("retry", true));
    assert(span.set_attribute("latency_ms", 12.5));
    span.end();

    galay::tracing::OtlpHttpExporter exporter({}, transport);
    std::vector<galay::tracing::Span> spans;
    spans.push_back(std::move(span));

    assert(exporter.export_spans(std::span<const galay::tracing::Span>(spans)) == galay::tracing::ExportResult::kSuccess);
    assert(captured);
}

void resource_and_scope_metadata_are_encoded() {
    auto config = galay::tracing::OtlpHttpExporterConfig{
        .resource_attributes = {
            galay::tracing::span_attribute("service.name", "order-service"),
            galay::tracing::span_attribute("deployment.environment", "test"),
        },
        .scope = {
            .name = "order-handler",
            .version = "1.2.3",
        },
    };

    bool captured = false;
    auto transport = [&](galay::tracing::OtlpHttpRequest request) {
        captured = true;
        assert(request.body.find("\"resource\":{\"attributes\"") != std::string::npos);
        assert(request.body.find("\"key\":\"service.name\",\"value\":{\"stringValue\":\"order-service\"}") != std::string::npos);
        assert(request.body.find("\"key\":\"deployment.environment\",\"value\":{\"stringValue\":\"test\"}") != std::string::npos);
        assert(request.body.find("\"scope\":{\"name\":\"order-handler\",\"version\":\"1.2.3\"}") != std::string::npos);
        return galay::tracing::OtlpHttpResponse{.status_code = 200};
    };

    galay::tracing::OtlpHttpExporter exporter(config, transport);
    std::vector<galay::tracing::Span> spans;
    spans.push_back(make_span("resource"));

    assert(exporter.export_spans(std::span<const galay::tracing::Span>(spans)) == galay::tracing::ExportResult::kSuccess);
    assert(captured);
}

void throwing_transport_returns_failure() {
    auto transport = [](galay::tracing::OtlpHttpRequest) -> galay::tracing::OtlpHttpResponse {
        throw std::runtime_error("transport boom");
    };

    galay::tracing::OtlpHttpExporter exporter({}, transport);
    std::vector<galay::tracing::Span> spans;
    spans.push_back(make_span("throwing-transport"));

    assert(exporter.export_spans(std::span<const galay::tracing::Span>(spans)) ==
           galay::tracing::ExportResult::kFailure);
}

void non_finite_double_attributes_emit_valid_json() {
    bool captured = false;
    auto transport = [&](galay::tracing::OtlpHttpRequest request) {
        captured = true;
        assert(request.body.find(":nan") == std::string::npos);
        assert(request.body.find(":inf") == std::string::npos);
        assert(request.body.find(":-inf") == std::string::npos);
        assert(request.body.find("\"key\":\"nan_val\",\"value\":{\"doubleValue\":0}") != std::string::npos);
        assert(request.body.find("\"key\":\"pos_inf\",\"value\":{\"doubleValue\":0}") != std::string::npos);
        assert(request.body.find("\"key\":\"neg_inf\",\"value\":{\"doubleValue\":0}") != std::string::npos);
        return galay::tracing::OtlpHttpResponse{.status_code = 200};
    };

    galay::tracing::Span span("non-finite", make_context());
    assert(span.set_attribute("nan_val", std::numeric_limits<double>::quiet_NaN()));
    assert(span.set_attribute("pos_inf", std::numeric_limits<double>::infinity()));
    assert(span.set_attribute("neg_inf", -std::numeric_limits<double>::infinity()));
    span.end();

    galay::tracing::OtlpHttpExporter exporter({}, transport);
    std::vector<galay::tracing::Span> spans;
    spans.push_back(std::move(span));

    assert(exporter.export_spans(std::span<const galay::tracing::Span>(spans)) ==
           galay::tracing::ExportResult::kSuccess);
    assert(captured);
}

#if defined(GALAY_TRACING_ENABLE_OTLP_HTTP) && (defined(__unix__) || defined(__APPLE__))
struct LoopbackListener {
    int fd{-1};
    uint16_t port{0};

    LoopbackListener() {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        int reuse = 1;
        assert(::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0;
        assert(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
        assert(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        assert(::listen(fd, 4) == 0);
        socklen_t len = sizeof(addr);
        assert(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port = ntohs(addr.sin_port);
    }

    ~LoopbackListener() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
};

void builtin_transport_enforces_single_request_deadline() {
    // 1. Expired (0ms) timeout budget fails immediately without hanging.
    {
        LoopbackListener listener;
        auto transport = galay::tracing::make_galay_http_otlp_transport();
        const auto start = std::chrono::steady_clock::now();
        const auto resp = transport(galay::tracing::OtlpHttpRequest{
            .endpoint = "http://127.0.0.1:" + std::to_string(listener.port) + "/v1/traces",
            .timeout = std::chrono::milliseconds(0),
            .body = "{}",
        });
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        assert(resp.status_code == 0);
        assert(!resp.error.empty());
        assert(elapsed < std::chrono::milliseconds(150));
    }

#ifdef GALAY_SSL_FEATURE_ENABLED
    // 2. HTTPS connect + TLS handshake + HTTP POST share one 220ms deadline instead of 3 x 220ms:
    //    TLS handshake takes ~130ms (< 220ms) and HTTP response takes ~150ms (< 220ms),
    //    so total ~280ms > 220ms MUST time out under a single shared deadline.
    {
        const auto certs_dir =
            std::filesystem::path(__FILE__).parent_path().parent_path() / "ssl" / "certs";
        const std::string cert_path = (certs_dir / "server.crt").string();
        const std::string key_path = (certs_dir / "server.key").string();
        if (std::filesystem::exists(cert_path) && std::filesystem::exists(key_path)) {
            LoopbackListener listener;
            std::thread slow_tls_server([&]() {
                const int conn = ::accept(listener.fd, nullptr, nullptr);
                if (conn < 0) {
                    return;
                }
#ifdef SO_NOSIGPIPE
                // The timed-out client can close before the delayed TLS response.
                const int enabled = 1;
                const int configured = ::setsockopt(conn, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
                assert(configured == 0);
#endif
                SSL_CTX* ctx = ::SSL_CTX_new(::TLS_server_method());
                if (ctx != nullptr) {
                    if (::SSL_CTX_use_certificate_file(ctx, cert_path.c_str(), SSL_FILETYPE_PEM) == 1 &&
                        ::SSL_CTX_use_PrivateKey_file(ctx, key_path.c_str(), SSL_FILETYPE_PEM) == 1) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(130));
                        SSL* ssl = ::SSL_new(ctx);
                        if (ssl != nullptr) {
                            ::SSL_set_fd(ssl, conn);
                            if (::SSL_accept(ssl) == 1) {
                                char req_buf[1024];
                                if (::SSL_read(ssl, req_buf, sizeof(req_buf)) > 0) {
                                    std::this_thread::sleep_for(std::chrono::milliseconds(150));
                                    constexpr char kHttpOk[] =
                                        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}";
                                    if (::SSL_write(ssl, kHttpOk, sizeof(kHttpOk) - 1) <= 0) {
                                        ::SSL_shutdown(ssl);
                                    }
                                }
                            }
                            ::SSL_free(ssl);
                        }
                    }
                    ::SSL_CTX_free(ctx);
                }
                ::close(conn);
            });

            galay::tracing::OtlpHttpExporterConfig cfg;
            cfg.endpoint = "https://127.0.0.1:" + std::to_string(listener.port) + "/v1/traces";
            cfg.timeout = std::chrono::milliseconds(220);
            cfg.tls_verify_peer = false;

            galay::tracing::OtlpHttpExporter exporter(std::move(cfg));
            std::vector<galay::tracing::Span> spans;
            spans.push_back(make_span("deadline-budget"));

            const auto start = std::chrono::steady_clock::now();
            const auto export_res = exporter.export_spans(std::span<const galay::tracing::Span>(spans));
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start);
            assert(exporter.shutdown(std::chrono::milliseconds(200)));
            slow_tls_server.join();

            assert(export_res == galay::tracing::ExportResult::kFailure);
            assert(elapsed < std::chrono::milliseconds(450));
        }
    }
#endif
}

void builtin_transport_validates_and_normalizes_endpoint_url() {
    auto transport = galay::tracing::make_galay_http_otlp_transport();

    // 1. Reject CR/LF and ASCII control characters in URL.
    {
        const auto crlf_resp = transport(galay::tracing::OtlpHttpRequest{
            .endpoint = "http://127.0.0.1:4318/v1/traces\r\nX-Injected: 1",
            .timeout = std::chrono::milliseconds(100),
            .body = "{}",
        });
        assert(crlf_resp.status_code == 0);
        assert(!crlf_resp.error.empty());

        const std::string ctrl_url = std::string("http://127.0.0.1:4318/v1/traces") + '\x01';
        const auto ctrl_resp = transport(galay::tracing::OtlpHttpRequest{
            .endpoint = ctrl_url,
            .timeout = std::chrono::milliseconds(100),
            .body = "{}",
        });
        assert(ctrl_resp.status_code == 0);
        assert(!ctrl_resp.error.empty());

        for (const char* space_url : {
                 "http://127.0.0.1:4318/v1/traces bad",
                 "http://127.0.0.1 :4318/v1/traces",
                 "http://127.0.0.1:4318/v1/traces?k=v 1",
             }) {
            const auto space_resp = transport(galay::tracing::OtlpHttpRequest{
                .endpoint = space_url,
                .timeout = std::chrono::milliseconds(100),
                .body = "{}",
            });
            assert(space_resp.status_code == 0);
            assert(!space_resp.error.empty());
        }
    }

    // 2. Reject unbracketed multi-colon authority.
    {
        const auto resp = transport(galay::tracing::OtlpHttpRequest{
            .endpoint = "http://a:b:c/v1/traces",
            .timeout = std::chrono::milliseconds(100),
            .body = "{}",
        });
        assert(resp.status_code == 0);
        assert(!resp.error.empty());
    }

    // 3. Slashless query + fragment normalizes to "/?k=v" and strips "#frag".
    {
        LoopbackListener listener;
        std::string captured_request;
        std::thread server([&]() {
            const int conn = ::accept(listener.fd, nullptr, nullptr);
            if (conn < 0) {
                return;
            }
            char buf[2048];
            const ssize_t n = ::recv(conn, buf, sizeof(buf), 0);
            if (n > 0) {
                captured_request.assign(buf, static_cast<std::size_t>(n));
            }
            constexpr char kHttpOk[] =
                "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}";
            (void)::send(conn, kHttpOk, sizeof(kHttpOk) - 1, 0);
            ::close(conn);
        });

        const std::string url = "http://127.0.0.1:" + std::to_string(listener.port) + "?k=v#frag";
        const auto resp = transport(galay::tracing::OtlpHttpRequest{
            .endpoint = url,
            .timeout = std::chrono::milliseconds(2000),
            .body = "{}",
        });
        server.join();

        assert(resp.status_code == 200);
        assert(captured_request.find("POST /?k=v HTTP/1.1") != std::string::npos);
        assert(captured_request.find("#frag") == std::string::npos);
    }
}

void builtin_transport_direct_invocation_returns_error_without_throwing() {
    auto transport = galay::tracing::make_galay_http_otlp_transport();
    for (const galay::tracing::OtlpHttpRequest& req : {
             galay::tracing::OtlpHttpRequest{
                 .endpoint = "",
                 .timeout = std::chrono::milliseconds(50),
                 .body = "{}",
             },
             galay::tracing::OtlpHttpRequest{
                 .endpoint = "ftp://127.0.0.1:4318/v1/traces",
                 .timeout = std::chrono::milliseconds(50),
                 .body = "{}",
             },
             galay::tracing::OtlpHttpRequest{
                 .endpoint = "http://127.0.0.1:4318/v1/traces",
                 .timeout = std::chrono::milliseconds(0),
                 .body = "{}",
             },
             galay::tracing::OtlpHttpRequest{
                 .endpoint = "http://127.0.0.1:4318/v1/traces",
                 .timeout = std::chrono::milliseconds(-10),
                 .body = "{}",
             },
         }) {
        const auto resp = transport(req);
        assert(resp.status_code == 0);
        assert(!resp.error.empty());
    }
}
#endif

} // namespace

namespace {

class CountingProbeSink final : public galay::tracing::LogSink {
public:
    void write(const galay::tracing::LogRecord&) override {}
};

void p1_logger_clear_sinks_and_concurrent_exporter_regressions() {
    // P1-82: Logger::clear_sinks() must release old SinkSnapshot references immediately
    {
        galay::tracing::Logger logger;
        std::weak_ptr<galay::tracing::LogSink> weak_sink;
        {
            auto sink = std::make_shared<CountingProbeSink>();
            weak_sink = sink;
            logger.add_sink(std::move(sink));
        }
        assert(!weak_sink.expired());
        logger.clear_sinks();
        assert(weak_sink.expired());
    }

    // P1-81 (part 1): Concurrent export_spans() on custom transport exercises atomic m_body_capacity_hint race-freely
    {
        galay::tracing::OtlpHttpExporterConfig cfg;
        galay::tracing::OtlpHttpExporter exporter(
            cfg,
            [](galay::tracing::OtlpHttpRequest) {
                return galay::tracing::OtlpHttpResponse{.status_code = 200};
            });
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&exporter, t]() {
                for (int i = 0; i < 20; ++i) {
                    std::vector<galay::tracing::Span> batch;
                    batch.push_back(make_span("concurrent-" + std::to_string(t) + "-" + std::to_string(i)));
                    assert(exporter.export_spans(batch) == galay::tracing::ExportResult::kSuccess);
                }
            });
        }
        for (auto& w : workers) {
            w.join();
        }
        assert(exporter.shutdown(std::chrono::milliseconds(50)));
        std::vector<galay::tracing::Span> post_shutdown_batch;
        post_shutdown_batch.push_back(make_span("after-shutdown"));
        assert(exporter.export_spans(post_shutdown_batch) == galay::tracing::ExportResult::kFailure);
    }

#if defined(GALAY_TRACING_ENABLE_OTLP_HTTP) && (defined(__unix__) || defined(__APPLE__))
    // P1-81 (part 2): shutdown(timeout) must honor timeout budget instead of blocking behind in-flight send()
    {
        const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(listen_fd >= 0);
        int reuse = 1;
        (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        assert(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        assert(::listen(listen_fd, 4) == 0);
        socklen_t len = sizeof(addr);
        assert(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        const uint16_t port = ntohs(addr.sin_port);

        std::atomic<bool> accepted{false};
        std::atomic<bool> release_server{false};
        std::thread blackhole([&]() {
            const int cfd = ::accept(listen_fd, nullptr, nullptr);
            if (cfd >= 0) {
                accepted.store(true, std::memory_order_release);
                while (!release_server.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                ::close(cfd);
            }
            ::close(listen_fd);
        });

        galay::tracing::OtlpHttpExporterConfig cfg;
        cfg.endpoint = "http://127.0.0.1:" + std::to_string(port) + "/v1/traces";
        cfg.timeout = std::chrono::milliseconds(800);
        galay::tracing::OtlpHttpExporter exporter(std::move(cfg));

        std::thread sender([&]() {
            std::vector<galay::tracing::Span> batch;
            batch.push_back(make_span("in-flight-export"));
            (void)exporter.export_spans(batch);
        });

        const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!accepted.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < wait_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        assert(accepted.load(std::memory_order_acquire));

        const auto shutdown_start = std::chrono::steady_clock::now();
        const bool clean = exporter.shutdown(std::chrono::milliseconds(40));
        const auto shutdown_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - shutdown_start);
        assert(!clean);
        assert(shutdown_elapsed < std::chrono::milliseconds(300));

        release_server.store(true, std::memory_order_release);
        sender.join();
        blackhole.join();
        // After timed-out shutdown(40ms) returned false, a retry shutdown(500ms) must actually tear down and succeed!
        assert(exporter.shutdown(std::chrono::milliseconds(500)));
    }
#endif
}

} // namespace

int main() {
    configurable_endpoint_headers_and_body_are_sent();
    empty_batch_does_not_send_request();
    non_success_status_fails_export();
    multiple_spans_are_encoded_into_one_request();
    semantic_span_fields_are_encoded();
    resource_and_scope_metadata_are_encoded();
    throwing_transport_returns_failure();
    non_finite_double_attributes_emit_valid_json();
#if defined(GALAY_TRACING_ENABLE_OTLP_HTTP) && (defined(__unix__) || defined(__APPLE__))
    builtin_transport_enforces_single_request_deadline();
    builtin_transport_validates_and_normalizes_endpoint_url();
    builtin_transport_direct_invocation_returns_error_without_throwing();
#endif
    p1_logger_clear_sinks_and_concurrent_exporter_regressions();
}
