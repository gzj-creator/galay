#include <cassert>
#include <chrono>
#include <coroutine>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

import galay.utils;
import galay.kernel;
import galay.ssl;
import galay.http;
import galay.doc;
import galay.websocket;
import galay.http2;
import galay.redis;
import galay.etcd;
import galay.mysql;
import galay.postgres;
import galay.mongo;
import galay.rpc;
import galay.rpc.etcd;
import galay.mcp;
import galay.tracing;
import json;
import toml;

template<class Builder>
concept HasDocument = requires(const Builder& builder) { builder.export_openapi(); };

galay::kernel::Task<galay::http::HttpResponseResult> native_response(galay::http::HttpRequest)
{
    co_return galay::http::HttpResponse{};
}

int main()
{
    const auto page_size = galay::utils::Memory::page_size();
    assert(page_size && *page_size > 0);
    {
        static_assert(galay::poller::PollerConcept<galay::poller::DefaultPoller>);
        static_assert(std::is_same_v<galay::poller::DefaultPoller, galay::kernel::IoEngine::PollerType>);
        galay::poller::DefaultPoller imported_poller;
        assert(imported_poller.open().ok());
        assert(imported_poller.is_open());
        imported_poller.close();
        assert(!imported_poller.is_open());
    }
    auto ws = galay::websocket::WsClientBuilder().build();
    auto wss = galay::websocket::WssClientBuilder().build();
    assert(ws.get_socket() == nullptr && wss.get_socket() == nullptr);
    auto pending_wss = wss.connect("wss://localhost/");
    assert(pending_wss.is_valid());
    galay::http::HttpRequest request;
    auto config = galay::redis::ConnectionPoolConfig::create("127.0.0.1", 1, 0, 1);
    galay::redis::RedisConnectionPool pool(nullptr, config);
    auto initialized = pool.initialize().timeout(std::chrono::milliseconds(1));
    assert(initialized.await_ready());
    assert(initialized.await_resume().has_value());
    pool.shutdown();

    static_assert(std::is_move_constructible_v<galay::redis::RedissPoolInitializeAwaitable>);
    static_assert(!std::is_move_constructible_v<galay::kernel::IOController>);
    static_assert(sizeof(galay::mysql::MysqlConfig) > 0);
    static_assert(sizeof(galay::postgres::PostgresConfig) > 0);
    static_assert(sizeof(galay::mongo::MongoConfig) > 0);
    static_assert(sizeof(galay::mongo::protocol::MongoCommandBuilder) > 0);
    static_assert(sizeof(galay::mcp::v2::JsonRpcError) > 0);
    static_assert(sizeof(galay::mcp::v2::McpHttpClient) > 0);
    static_assert(sizeof(galay::tracing::TraceId) > 0);
    static_assert(sizeof(galay::api::DocsConfig) > 0);
    static_assert(sizeof(galay::api::ApiInfo) > 0);
    static_assert(sizeof(galay::api::Operation) > 0);
    static_assert(sizeof(galay::api::EndpointSpec) > 0);
    static_assert(sizeof(galay::api::Schema) > 0);
    static_assert(sizeof(galay::api::InputBinding<galay::api::NoInput>) > 0);
    const auto doc_path = galay::api::inspect_path("/v1/items/:id");
    assert(doc_path.has_value() && doc_path->openapi_path == "/v1/items/{id}");
    const auto doc_schema = galay::api::schema_for<int>(galay::api::SchemaUse::output);
    assert(doc_schema.has_value());
    const auto doc_schema_json = galay::api::schema_json(*doc_schema);
    assert(doc_schema_json.has_value());

    static_assert(!HasDocument<galay::http::HttpServerBuilder<>>);
    static_assert(HasDocument<galay::http::HttpServerBuilder<true>>);
    static_assert(!HasDocument<galay::http2::H2cServerBuilder<>>);
    static_assert(HasDocument<galay::http2::H2cServerBuilder<true>>);
    galay::http::HttpServerBuilder<> http;
    const auto registered = http.add_request_handler<galay::http::HttpMethod::GET>("/native", native_response);
    assert(registered.has_value());
    const auto duplicate = http.add_request_handler<galay::http::HttpMethod::GET>("/native", native_response);
    assert(!duplicate && duplicate.error().code == galay::api::ApiErrorCode::kRouteConflict);
    galay::http2::H2cServerBuilder<> h2c;
    const auto h2_registered = h2c.add_request_handler<galay::http::HttpMethod::GET>("/native", native_response);
    assert(h2_registered.has_value());

    // R1-02 / R1-11 / R1-97: exercise moodycamel::details::thread_id() across galay.utils & galay.http2 modules
    assert(galay::utils::System::check_address_type("localhost") == galay::utils::System::AddressType::Domain);
    galay::utils::ThreadPool thread_pool(1);
    auto move_fut = thread_pool.add_task([p = std::make_unique<int>(42)]() { return *p; });
    assert(move_fut.has_value() && move_fut->get() == 42);
    thread_pool.stop();

    galay::http2::Http2StreamPool h2_stream_pool(4);
    auto h2_stream = h2_stream_pool.acquire(1);
    assert(h2_stream != nullptr);
    h2_stream.reset();
    assert(h2_stream_pool.available() == 1);

    // R1-44: verify galay.tracing module exports LogWriter, Context*Logger, set_default_log_writer,
    // *_with_context_at, GalayHttpOtlpTransportConfig, and base_log::*
    static_assert(galay::tracing::LogWriter<galay::tracing::Logger>);
    static_assert(sizeof(galay::tracing::GalayHttpOtlpTransportConfig) > 0);
    static_assert(sizeof(galay::tracing::ContextLogger<galay::tracing::Logger>) > 0);
    static_assert(sizeof(galay::tracing::ContextEventLogger<galay::tracing::Logger>) > 0);
    {
        galay::tracing::Logger tracing_logger(galay::tracing::LogLevel::kOff);
        galay::tracing::set_default_log_writer(&tracing_logger);
        const auto loc = galay::tracing::SourceLocation::current();
        galay::tracing::log_at<galay::tracing::LogLevel::kInfo>(loc, "mod {}", 1);
        galay::tracing::log_with_context_at<galay::tracing::LogLevel::kInfo>(loc, std::nullopt, "mod {}", 2);
        galay::tracing::log_trace_with_context_at(loc, std::nullopt, "t");
        galay::tracing::log_debug_with_context_at(loc, std::nullopt, "d");
        galay::tracing::log_info_with_context_at(loc, std::nullopt, "i");
        galay::tracing::log_warn_with_context_at(loc, std::nullopt, "w");
        galay::tracing::log_error_with_context_at(loc, std::nullopt, "e");
        galay::tracing::set_default_log_writer(nullptr);
        galay::tracing::base_log::set(nullptr);
        assert(galay::tracing::base_log::get() == nullptr);
    }
}
