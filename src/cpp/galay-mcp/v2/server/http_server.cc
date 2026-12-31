#include "http_server.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <new>
#include <poll.h>
#include <string>
#include <sys/socket.h>

namespace galay::mcp::v2 {

namespace {

std::expected<json::Json, McpError> object_params(const ParsedRequest& request)
{
    if (!request.request.params.is_object()) {
        return std::unexpected(McpError::invalid_params("params must be an object"));
    }
    return request.request.params;
}

std::expected<std::string, McpError> required(const json::Json& object, const char* key)
{
    auto value = json::decode_member<std::string>(object, key);
    if (!value) {
        return std::unexpected(McpError::invalid_params(
            std::string("missing or invalid ") + key));
    }
    return std::string(*value);
}

std::expected<json::Json, McpError> request_arguments(const json::Json& object)
{
    auto value = json::decode<ArgumentsFields>(object);
    if (!value) return std::unexpected(McpError::invalid_params(value.error()));
    return std::move(value->arguments);
}

bool header_value_matches(std::string_view expected,
                          std::string_view actual,
                          std::string_view type)
{
    if (type != "integer") return expected == actual;
    int64_t expectedValue = 0;
    const auto expectedResult = std::from_chars(
        expected.data(), expected.data() + expected.size(), expectedValue);
    if (expectedResult.ec != std::errc{} ||
        expectedResult.ptr != expected.data() + expected.size()) {
        return false;
    }
    int64_t actualValue = 0;
    const auto actualResult = std::from_chars(
        actual.data(), actual.data() + actual.size(), actualValue);
    return actualResult.ec == std::errc{} &&
           actualResult.ptr == actual.data() + actual.size() &&
           actualValue == expectedValue;
}

std::expected<std::string, McpError> prompt_result(std::string_view fields)
{
    if (parse_result(fields).has_value()) {
        return std::string(fields);
    }
    auto value = json::merge_objects(fields, {{"resultType", json::RawValue{"\"complete\""}}});
    if (!value) {
        return std::unexpected(McpError::internal_error(value.error()));
    }
    return std::move(*value);
}

std::string infallible_error_envelope(const std::optional<RequestId>& id)
{
    if (id.has_value()) {
        if (const auto* num = std::get_if<std::int64_t>(&*id)) {
            return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(*num) +
                   ",\"error\":{\"code\":-32603,\"message\":\"Internal error\"}}";
        }
        if (const auto* str = std::get_if<std::string>(&*id)) {
            auto serialized_id = json::serialize(*str);
            if (serialized_id) {
                return "{\"jsonrpc\":\"2.0\",\"id\":" + *serialized_id +
                       ",\"error\":{\"code\":-32603,\"message\":\"Internal error\"}}";
            }
        }
    }
    return R"({"jsonrpc":"2.0","id":null,"error":{"code":-32603,"message":"Internal error"}})";
}

} // namespace

McpHttpServer::McpHttpServer(std::string host,
                             int port,
                             std::size_t ioSchedulers,
                             std::size_t parallelSchedulers,
                             bool tcpNoDelay)
    : m_httpServer(http::HttpServerBuilder<>().host(std::move(host))
                       .port(static_cast<uint16_t>(port))
                       .backlog(128).io_scheduler_count(ioSchedulers)
                       .parallel_scheduler_count(parallelSchedulers)
                       .tcp_no_delay(tcpNoDelay).build_config())
{
    rebuild_cached_payloads();
}

McpHttpServer::~McpHttpServer() { stop(); }

void McpHttpServer::rebuild_cached_payloads()
{
    DiscoverResult discover{};
    discover.serverInfo = Implementation{.name = m_serverName, .version = m_serverVersion};
    discover.capabilities.tools = !m_tools.empty();
    discover.capabilities.resources = !m_resources.empty();
    discover.capabilities.prompts = !m_prompts.empty();
    discover.capabilities.toolsListChanged = !m_tools.empty();
    discover.capabilities.resourcesListChanged = !m_resources.empty();
    discover.capabilities.resourceSubscriptions = !m_resources.empty();
    discover.capabilities.promptsListChanged = !m_prompts.empty();
    m_cachedDiscoverJson = discover.encode();

    auto build_list_cache = [](std::string_view field_name,
                               const auto& entries) -> std::expected<std::string, McpError> {
        ListResult list{};
        list.field = std::string(field_name);
        list.items.reserve(entries.size());
        for (const auto& [unused, entry] : entries) {
            if (!entry.encoded_json) {
                return std::unexpected(entry.encoded_json.error());
            }
            list.items.push_back(*entry.encoded_json);
        }
        return list.encode();
    };

    m_cachedToolsListJson = build_list_cache("tools", m_tools);
    m_cachedResourcesListJson = build_list_cache("resources", m_resources);
    m_cachedPromptsListJson = build_list_cache("prompts", m_prompts);
}

template<typename Update>
std::expected<void, McpError> McpHttpServer::configure(Update update)
{
    auto expected = LifecycleState::kStopped;
    if (!m_lifecycle.compare_exchange_strong(expected, LifecycleState::kConfiguring,
                                              std::memory_order_acq_rel)) {
        return std::unexpected(McpError::invalid_request(
            "HTTP server configuration requires an idle, stopped server"));
    }
    struct ResetState {
        std::atomic<LifecycleState>& state;
        ~ResetState() { state.store(LifecycleState::kStopped, std::memory_order_release); }
    } reset{m_lifecycle};
    update();
    return {};
}

std::expected<void, McpError> McpHttpServer::set_server_info(std::string name, std::string version)
{
    return configure([&] {
        m_serverName = std::move(name);
        m_serverVersion = std::move(version);
        rebuild_cached_payloads();
    });
}

std::expected<void, McpError> McpHttpServer::set_production_policy(McpProductionPolicy policy)
{
    return configure([&] {
        m_policy = std::move(policy);
    });
}

std::expected<void, McpError> McpHttpServer::add_tool(
    std::string name,
    std::string description,
    std::string inputSchema,
    ToolHandler handler)
{
    return configure([&] {
        Tool tool_def{};
        tool_def.name = std::move(name);
        tool_def.description = std::move(description);
        tool_def.inputSchema = std::move(inputSchema);
        auto encoded = tool_def.encode();
        auto annotations = tool_header_annotations(tool_def);
        std::string key = tool_def.name;
        m_tools.insert_or_assign(
            std::move(key),
            ToolEntry{
                std::move(tool_def),
                std::move(encoded),
                std::move(annotations),
                std::move(handler)});
        rebuild_cached_payloads();
    });
}

std::expected<void, McpError> McpHttpServer::add_resource(
    std::string uri,
    std::string name,
    std::string description,
    std::string mimeType,
    ResourceReader reader)
{
    return configure([&] {
        Resource res_def{};
        res_def.uri = std::move(uri);
        res_def.name = std::move(name);
        res_def.description = std::move(description);
        res_def.mimeType = std::move(mimeType);
        auto encoded = res_def.encode();
        std::string key = res_def.uri;
        m_resources.insert_or_assign(
            std::move(key),
            ResourceEntry{std::move(res_def), std::move(encoded), std::move(reader)});
        rebuild_cached_payloads();
    });
}

std::expected<void, McpError> McpHttpServer::add_prompt(
    std::string name,
    std::string description,
    std::vector<PromptArgument> arguments,
    PromptGetter getter)
{
    return configure([&] {
        Prompt prompt_def{};
        prompt_def.name = std::move(name);
        prompt_def.description = std::move(description);
        prompt_def.arguments = std::move(arguments);
        auto encoded = prompt_def.encode();
        std::string key = prompt_def.name;
        m_prompts.insert_or_assign(
            std::move(key),
            PromptEntry{std::move(prompt_def), std::move(encoded), std::move(getter)});
        rebuild_cached_payloads();
    });
}

McpHttpServer::Operation McpHttpServer::Operation::acquire(
    std::atomic<std::size_t>& count) noexcept
{
    auto active = count.load(std::memory_order_acquire);
    while ((active & kAdmissionClosed) == 0) {
        if (count.compare_exchange_weak(active, active + 1,
                                        std::memory_order_acq_rel,
                                        std::memory_order_acquire)) {
            return Operation{&count};
        }
    }
    return Operation{nullptr};
}

McpHttpServer::Operation McpHttpServer::Operation::acquire_bounded(
    std::atomic<std::size_t>& count,
    std::size_t max_active,
    AcquireStatus& status) noexcept
{
    auto active = count.load(std::memory_order_acquire);
    while (true) {
        if ((active & kAdmissionClosed) != 0) {
            status = AcquireStatus::kClosed;
            return Operation{nullptr};
        }
        if (max_active > 0 && active >= max_active) {
            status = AcquireStatus::kLimitExceeded;
            return Operation{nullptr};
        }
        if (count.compare_exchange_weak(active, active + 1,
                                        std::memory_order_acq_rel,
                                        std::memory_order_acquire)) {
            status = AcquireStatus::kAcquired;
            return Operation{&count};
        }
    }
}

McpHttpServer::Operation::~Operation()
{
    if (m_count != nullptr) {
        m_count->fetch_sub(1, std::memory_order_release);
        m_count->notify_all();
    }
}

std::expected<void, McpError> McpHttpServer::notify_tools_list_changed()
{
    return submit(Command{CommandKind::Tools});
}

std::expected<void, McpError> McpHttpServer::notify_resources_list_changed()
{
    return submit(Command{CommandKind::Resources});
}

std::expected<void, McpError> McpHttpServer::notify_prompts_list_changed()
{
    return submit(Command{CommandKind::Prompts});
}

std::expected<void, McpError> McpHttpServer::notify_resource_updated(std::string uri)
{
    return submit(Command{CommandKind::Resource, std::move(uri)});
}

std::expected<void, McpError> McpHttpServer::submit(Command command)
{
    auto operation = Operation::acquire(m_admission);
    if (!operation) return std::unexpected(McpError::connection_closed("HTTP server is not accepting commands"));
    if (!m_commands.send(std::move(command))) {
        return std::unexpected(McpError::overload("HTTP owner command queue allocation failed"));
    }
    wake_owner();
    return {};
}

std::expected<void, McpError> McpHttpServer::submit_registration(std::shared_ptr<Subscription> subscription)
{
    auto operation = Operation::acquire(m_admission);
    if (!operation) return std::unexpected(McpError::connection_closed("HTTP server is not accepting commands"));
    if (!m_registrations.send(std::move(subscription))) {
        return std::unexpected(McpError::overload("HTTP owner registration queue allocation failed"));
    }
    wake_owner();
    return {};
}

void McpHttpServer::wake_owner() noexcept
{
    m_wakeSequence.fetch_add(1, std::memory_order_release);
    m_wakeSequence.notify_one();
}

bool McpHttpServer::process_commands()
{
    std::size_t processed = 0;
    while (processed != 256) {
        if (auto state = m_registrations.try_recv()) {
            ++processed;
            auto* subscription = state->get();
            if (subscription->finished.load(std::memory_order_acquire)) {
                continue;
            }
            subscription->next = std::move(m_subscriptions);
            m_subscriptions = std::move(*state);
            if (!subscription->registered.notify(true)) {
                subscription->events.close();
                subscription->finished.store(true, std::memory_order_release);
            } else {
                index_subscription(subscription);
            }
            continue;
        }
        if (!m_pendingNotification) {
            m_pendingNotification = m_commands.try_recv();
            if (!m_pendingNotification) break;
            continue;
        }
        ++processed;
        publish(m_pendingNotification->kind, m_pendingNotification->uri);
        m_pendingNotification.reset();
    }
    return processed != 0;
}

void McpHttpServer::index_subscription(Subscription* subscription)
{
    if (subscription == nullptr) {
        return;
    }
    const auto& filter = subscription->filter;
    if (filter.toolsListChanged) {
        m_toolsSubscribers.push_back(subscription);
    }
    if (filter.resourcesListChanged) {
        m_resourcesSubscribers.push_back(subscription);
    }
    if (filter.promptsListChanged) {
        m_promptsSubscribers.push_back(subscription);
    }
    for (const auto& uri : filter.resourceSubscriptions) {
        auto& bucket = m_resourceUriSubscribers[uri];
        if (std::find(bucket.begin(), bucket.end(), subscription) == bucket.end()) {
            bucket.push_back(subscription);
        }
    }
}

void McpHttpServer::unindex_subscription(Subscription* subscription) noexcept
{
    if (subscription == nullptr) {
        return;
    }
    const auto& filter = subscription->filter;
    if (filter.toolsListChanged) {
        std::erase(m_toolsSubscribers, subscription);
    }
    if (filter.resourcesListChanged) {
        std::erase(m_resourcesSubscribers, subscription);
    }
    if (filter.promptsListChanged) {
        std::erase(m_promptsSubscribers, subscription);
    }
    for (const auto& uri : filter.resourceSubscriptions) {
        if (auto it = m_resourceUriSubscribers.find(uri); it != m_resourceUriSubscribers.end()) {
            std::erase(it->second, subscription);
            if (it->second.empty()) {
                m_resourceUriSubscribers.erase(it);
            }
        }
    }
}

void McpHttpServer::publish(CommandKind notification, const std::string& uri)
{
    const std::vector<Subscription*>* targets = nullptr;
    std::string_view method;
    switch (notification) {
    case CommandKind::Tools:
        targets = &m_toolsSubscribers;
        method = NotificationMethods::TOOLS_LIST_CHANGED;
        break;
    case CommandKind::Resources:
        targets = &m_resourcesSubscribers;
        method = NotificationMethods::RESOURCES_LIST_CHANGED;
        break;
    case CommandKind::Prompts:
        targets = &m_promptsSubscribers;
        method = NotificationMethods::PROMPTS_LIST_CHANGED;
        break;
    case CommandKind::Resource: {
        const auto it = m_resourceUriSubscribers.find(uri);
        if (it == m_resourceUriSubscribers.end()) {
            return;
        }
        targets = &it->second;
        method = NotificationMethods::RESOURCES_UPDATED;
        break;
    }
    }
    if (targets == nullptr || targets->empty()) {
        return;
    }

    std::string prefix;
    std::string suffix;
    bool fast_template_ready = false;
    if (notification == CommandKind::Resource) {
        if (auto encoded_uri = json::serialize(uri); encoded_uri.has_value()) {
            prefix.reserve(96 + method.size());
            prefix += "{\"jsonrpc\":\"2.0\",\"method\":\"";
            prefix += method;
            prefix += "\",\"params\":{\"_meta\":{\"io.modelcontextprotocol/subscriptionId\":";
            suffix.reserve(12 + encoded_uri->size());
            suffix += "},\"uri\":";
            suffix += *encoded_uri;
            suffix += "}}";
            fast_template_ready = true;
        }
    } else {
        prefix.reserve(96 + method.size());
        prefix += "{\"jsonrpc\":\"2.0\",\"method\":\"";
        prefix += method;
        prefix += "\",\"params\":{\"_meta\":{\"io.modelcontextprotocol/subscriptionId\":";
        suffix = "}}}";
        fast_template_ready = true;
    }

    for (auto* subscription : *targets) {
        if (subscription == nullptr ||
            subscription->finished.load(std::memory_order_acquire) ||
            subscription->overflowed.load(std::memory_order_acquire)) {
            continue;
        }

        std::string payload;
        if (fast_template_ready && subscription->encoded_id.has_value()) {
            payload.reserve(prefix.size() + subscription->encoded_id->size() + suffix.size());
            payload.append(prefix);
            payload.append(*subscription->encoded_id);
            payload.append(suffix);
        } else {
            auto message = make_subscription_notification(
                method,
                subscription->id,
                notification == CommandKind::Resource
                    ? std::optional<std::string_view>(uri)
                    : std::nullopt);
            if (!message) {
                continue;
            }
            payload = std::move(*message);
        }

        if (!subscription->events.try_send(std::move(payload))) {
            // Slow SSE subscriber buffer overflow: abort socket synchronized with conn.close() so FD reuse cannot hit unrelated sockets.
            if (subscription->abort_socket_fd()) {
                subscription->overflowed.store(true, std::memory_order_release);
                subscription->events.close();
            }
        }
    }
}

McpHttpServer::HttpResult McpHttpServer::result_or_error(
    const RequestId& id,
    const std::expected<std::string, McpError>& payload) const
{
    if (!payload) {
        return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", payload.error().details(), 500);
    }
    auto encoded = make_result_response(id, *payload);
    if (!encoded) {
        return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", encoded.error().details(), 500);
    }
    return HttpResult{200, std::move(*encoded)};
}

McpHttpServer::HttpResult McpHttpServer::error(const std::optional<RequestId>& id,
                                               int code,
                                               std::string_view message,
                                               std::optional<std::string_view> data,
                                               int status) const
{
    auto encoded = make_error_response(id, code, message, data);
    if (!encoded) {
        return HttpResult{500, infallible_error_envelope(id)};
    }
    return HttpResult{status, std::move(*encoded)};
}

McpHttpServer::HttpResult McpHttpServer::error(const std::optional<RequestId>& id,
                                               const McpError& value,
                                               int status) const
{
    return error(id,
                 value.to_json_rpc_error_code(),
                 value.message(),
                 value.details().empty()
                     ? std::nullopt
                     : std::optional<std::string_view>(value.details()),
                 status);
}

std::expected<std::string, McpError> McpHttpServer::header_name(
    http::HttpRequest& request,
    const ParsedRequest& parsed) const
{
    const auto* method = request.header().header_pairs().get_value_ptr("Mcp-Method");
    if (method == nullptr || method->empty() || *method != parsed.request.method) {
        return std::unexpected(McpError::protocol_error("Mcp-Method header mismatch"));
    }
    if (parsed.request.method != Methods::TOOLS_CALL &&
        parsed.request.method != Methods::RESOURCES_READ &&
        parsed.request.method != Methods::PROMPTS_GET) {
        return std::string{};
    }
    const auto* raw_name = request.header().header_pairs().get_value_ptr("Mcp-Name");
    auto name = decode_header_value(raw_name != nullptr ? std::string_view(*raw_name) : std::string_view{});
    if (!name || name->empty()) {
        return std::unexpected(McpError::protocol_error("missing Mcp-Name header"));
    }
    return name.value();
}

std::expected<void, McpError> McpHttpServer::validate_headers(
    http::HttpRequest& request,
    const ParsedRequest& parsed) const
{
    const auto& headers = request.header().header_pairs();
    const auto* accept = headers.get_value_ptr("Accept");
    if (accept == nullptr ||
        accept->find("application/json") == std::string::npos ||
        accept->find("text/event-stream") == std::string::npos) {
        return std::unexpected(McpError::protocol_error("Accept must include JSON and SSE"));
    }
    const auto* version = headers.get_value_ptr("MCP-Protocol-Version");
    if (version == nullptr || version->empty() || *version != parsed.request.meta.protocolVersion) {
        return std::unexpected(McpError::protocol_error("MCP-Protocol-Version header mismatch"));
    }
    auto name = header_name(request, parsed);
    if (!name) return std::unexpected(name.error());
    if (name->empty()) return {};

    auto params = object_params(parsed);
    if (!params) return std::unexpected(params.error());
    const char* key = parsed.request.method == Methods::RESOURCES_READ ? "uri" : "name";
    auto bodyName = required(params.value(), key);
    if (!bodyName || bodyName.value() != name.value()) {
        return std::unexpected(McpError::protocol_error("Mcp-Name header mismatch"));
    }
    if (parsed.request.method != Methods::TOOLS_CALL) return {};

    auto arguments = request_arguments(params.value());
    if (!arguments) return std::unexpected(arguments.error());
    auto it = m_tools.find(name.value());
    if (it == m_tools.end()) return {};
    if (!it->second.header_annotations) {
        return std::unexpected(it->second.header_annotations.error());
    }

    for (const auto& annotation : *it->second.header_annotations) {
        auto bodyValue = argument_header_value(*arguments, annotation);
        if (!bodyValue) return std::unexpected(bodyValue.error());
        const std::string headerName = "Mcp-Param-" + annotation.name;
        const bool hasHeader = headers.has_key(headerName);
        if (!bodyValue.value()) {
            if (hasHeader) {
                return std::unexpected(McpError::protocol_error(
                    "unexpected " + headerName + " header"));
            }
            continue;
        }
        if (!hasHeader) {
            return std::unexpected(McpError::protocol_error(
                "missing " + headerName + " header"));
        }
        auto headerValue = decode_header_value(headers.get_value(headerName));
        if (!headerValue || !header_value_matches(*bodyValue.value(),
                                                  headerValue.value(),
                                                  annotation.type)) {
            return std::unexpected(McpError::protocol_error(
                headerName + " header mismatch"));
        }
    }
    return {};
}

galay::kernel::Task<McpHttpServer::HttpResult> McpHttpServer::dispatch(
    const ParsedRequest& parsed)
{
    if (parsed.request.meta.protocolVersion != MCP_VERSION) {
        auto unsupported = make_unsupported_protocol_version_response(
            parsed.request.id, parsed.request.meta.protocolVersion, {MCP_VERSION});
        if (!unsupported) {
            co_return error(parsed.request.id, ErrorCodes::INTERNAL_ERROR, "Internal error", std::nullopt, 500);
        }
        co_return HttpResult{400, std::move(*unsupported)};
    }
    auto params = object_params(parsed);
    if (!params) co_return error(parsed.request.id, params.error());

    const RequestId& id = parsed.request.id;
    const json::Json object = params.value();

    if (parsed.request.method == Methods::SERVER_DISCOVER) {
        co_return result_or_error(id, m_cachedDiscoverJson);
    }

    if (parsed.request.method == Methods::TOOLS_LIST) {
        co_return result_or_error(id, m_cachedToolsListJson);
    }
    if (parsed.request.method == Methods::RESOURCES_LIST) {
        co_return result_or_error(id, m_cachedResourcesListJson);
    }
    if (parsed.request.method == Methods::PROMPTS_LIST) {
        co_return result_or_error(id, m_cachedPromptsListJson);
    }

    if (parsed.request.method == Methods::TOOLS_CALL) {
        auto name = required(object, "name");
        if (!name) co_return error(id, name.error());
        auto arguments = request_arguments(object);
        if (!arguments) co_return error(id, arguments.error());
        auto it = m_tools.find(name.value());
        if (it == m_tools.end()) co_return error(id, ErrorCodes::METHOD_NOT_FOUND, "Method not found", name.value(), 404);
        if (!it->second.handler) co_return error(id, ErrorCodes::INTERNAL_ERROR, "Tool handler not configured", name.value(), 500);
        std::expected<std::string, McpError> value;
        if (!(co_await it->second.handler(arguments.value(), value))) {
            co_return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", std::nullopt, 500);
        }
        if (!value) co_return error(id, value.error());
        auto call_result = ToolCallResult::text(std::move(*value));
        if (!call_result) co_return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", call_result.error().details(), 500);
        co_return result_or_error(id, call_result->encode());
    }

    if (parsed.request.method == Methods::RESOURCES_READ) {
        auto uri = required(object, "uri");
        if (!uri) co_return error(id, uri.error());
        auto it = m_resources.find(uri.value());
        if (it == m_resources.end()) co_return error(id, ErrorCodes::INVALID_PARAMS, "Resource not found", uri.value());
        if (!it->second.reader) co_return error(id, ErrorCodes::INTERNAL_ERROR, "Resource reader not configured", uri.value(), 500);
        std::expected<std::string, McpError> value;
        if (!(co_await it->second.reader(uri.value(), value))) {
            co_return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", std::nullopt, 500);
        }
        if (!value) co_return error(id, value.error());
        auto read_result = ReadResourceResult::text(uri.value(), std::move(*value), it->second.resource.mimeType);
        if (!read_result) co_return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", read_result.error().details(), 500);
        co_return result_or_error(id, read_result->encode());
    }

    if (parsed.request.method == Methods::PROMPTS_GET) {
        auto name = required(object, "name");
        if (!name) co_return error(id, name.error());
        auto arguments = request_arguments(object);
        if (!arguments) co_return error(id, arguments.error());
        auto it = m_prompts.find(name.value());
        if (it == m_prompts.end()) co_return error(id, ErrorCodes::METHOD_NOT_FOUND, "Method not found", name.value(), 404);
        if (!it->second.getter) co_return error(id, ErrorCodes::INTERNAL_ERROR, "Prompt getter not configured", name.value(), 500);
        std::expected<std::string, McpError> value;
        if (!(co_await it->second.getter(name.value(), arguments.value(), value))) {
            co_return error(id, ErrorCodes::INTERNAL_ERROR, "Internal error", std::nullopt, 500);
        }
        if (!value) co_return error(id, value.error());
        co_return result_or_error(id, prompt_result(*value));
    }

    co_return error(id, ErrorCodes::METHOD_NOT_FOUND, "Method not found", parsed.request.method, 404);
}

SubscriptionFilter McpHttpServer::accepted_filter(
    const SubscriptionFilter& requested) const
{
    SubscriptionFilter accepted;
    accepted.toolsListChanged = requested.toolsListChanged && !m_tools.empty();
    accepted.promptsListChanged = requested.promptsListChanged && !m_prompts.empty();
    accepted.resourcesListChanged = requested.resourcesListChanged && !m_resources.empty();
    if (!m_resources.empty()) {
        for (const auto& uri : requested.resourceSubscriptions) {
            if (m_resources.contains(uri)) {
                accepted.resourceSubscriptions.push_back(uri);
            }
        }
    }
    return accepted;
}

void McpHttpServer::reap_subscriptions()
{
    auto* link = &m_subscriptions;
    while (auto* subscription = link->get()) {
        if (!subscription->finished.load(std::memory_order_acquire)) {
            link = &subscription->next;
            continue;
        }
        unindex_subscription(subscription);
        auto finished = std::move(*link);
        *link = std::move(finished->next);
    }
}

McpHttpServer::SubscriptionGuard::~SubscriptionGuard() noexcept
{
    subscription.detach_socket_fd();
    subscription.events.close();
    subscription.finished.store(true, std::memory_order_release);
    server.wake_owner();
}

void McpHttpServer::Subscription::attach_socket_fd(int fd) noexcept
{
    while (socket_lock.test_and_set(std::memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
    }
    socket_fd = fd;
    socket_lock.clear(std::memory_order_release);
}

void McpHttpServer::Subscription::detach_socket_fd() noexcept
{
    while (socket_lock.test_and_set(std::memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
    }
    socket_fd = -1;
    socket_lock.clear(std::memory_order_release);
}

bool McpHttpServer::Subscription::abort_socket_fd() noexcept
{
    while (socket_lock.test_and_set(std::memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
    }
    const int fd = socket_fd;
    if (fd >= 0) {
        (void)::shutdown(fd, SHUT_RDWR);
    }
    socket_lock.clear(std::memory_order_release);
    return fd >= 0;
}

void McpHttpServer::close_subscriptions()
{
    for (auto* subscription = m_subscriptions.get(); subscription; subscription = subscription->next.get()) {
        subscription->events.close();
    }
}

void McpHttpServer::shutdown_subscription_sockets() noexcept
{
    for (auto* subscription = m_subscriptions.get(); subscription; subscription = subscription->next.get()) {
        subscription->events.close();
        // Wake any wedged SSE socket write/read during server shutdown while synchronized against conn.close().
        (void)subscription->abort_socket_fd();
    }
}

galay::kernel::Task<void> McpHttpServer::listen(
    http::HttpConn& conn,
    const ParsedRequest& request,
    bool keep_alive)
{
    auto params = object_params(request);
    if (!params) {
        detail::log_task_status(
            co_await send_response(
                conn, error(request.request.id, params.error()), keep_alive, !keep_alive),
            "send_response");
        co_return;
    }
    auto requested = json::decode_member<SubscriptionFilter>(*params, "notifications")
        .transform_error([](const std::string& message) { return McpError::invalid_params(message); });
    if (!requested) {
        detail::log_task_status(
            co_await send_response(
                conn, error(request.request.id, requested.error()), keep_alive, !keep_alive),
            "send_response");
        co_return;
    }

    AcquireStatus sub_status = AcquireStatus::kAcquired;
    auto operation = Operation::acquire_bounded(
        m_activeSubscriptions,
        m_policy.transport.max_subscriptions,
        sub_status);
    if (!operation) {
        const McpError err = (sub_status == AcquireStatus::kLimitExceeded)
            ? McpError::overload("Too many active subscriptions")
            : McpError::connection_closed("HTTP server is not accepting subscriptions");
        detail::log_task_status(
            co_await send_response(
                conn,
                error(request.request.id, err, 503),
                false,
                true),
            "send_response");
        co_return;
    }
    std::shared_ptr<Subscription> subscription;
    try {
        subscription = std::make_shared<Subscription>(
            request.request.id, accepted_filter(requested.value()));
    } catch (...) {
        subscription.reset();
    }
    if (!subscription) {
        detail::log_task_status(
            co_await send_response(
                conn,
                error(request.request.id,
                      McpError::overload("subscription allocation failed"),
                      503),
                false,
                true),
            "send_response");
        co_return;
    }
    auto submitted = submit_registration(subscription);
    if (!submitted) {
        detail::log_task_status(
            co_await send_response(
                conn,
                error(request.request.id, submitted.error(), 503),
                false,
                true),
            "send_response");
        co_return;
    }
    SubscriptionGuard cleanup{*this, *subscription};
    subscription->attach_socket_fd(conn.get_socket().handle().fd);
    const auto registered = co_await subscription->registered.wait();
    if (!registered || !*registered) {
        subscription->detach_socket_fd();
        detail::log_task_status(
            co_await send_response(
                conn,
                error(request.request.id,
                      McpError::connection_closed("HTTP subscription registration failed"),
                      503),
                false,
                true),
            "send_response");
        co_return;
    }

    const auto sse_write_timeout = m_policy.timeouts.request_timeout_enabled()
        ? m_policy.timeouts.request_timeout
        : std::chrono::milliseconds(5000);

    http::HttpResponseHeader header;
    header.version() = http::HttpVersion::HttpVersion_1_1;
    header.code() = http::HttpStatusCode::OK_200;
    const bool headers_ok =
        header.header_pairs().add_header_pair("Content-Type", "text/event-stream") == http::kNoError &&
        header.header_pairs().add_header_pair("Cache-Control", "no-cache") == http::kNoError &&
        header.header_pairs().add_header_pair("Transfer-Encoding", "chunked") == http::kNoError &&
        header.header_pairs().add_header_pair("Connection", "close") == http::kNoError &&
        header.header_pairs().add_header_pair("X-Accel-Buffering", "no") == http::kNoError;
    auto writer = conn.get_writer();

    do {
        if (!headers_ok) break;
        auto ack_json = make_subscription_acknowledged_notification(subscription->id, subscription->filter);
        if (!ack_json) break;
        auto sendHeader = co_await writer.send_header(std::move(header)).timeout(sse_write_timeout);
        if (!sendHeader || !sendHeader.value()) break;
        const auto acknowledged = encode_sse_event(*ack_json);
        auto sendAcknowledged = co_await writer.send_chunk(acknowledged).timeout(sse_write_timeout);
        if (!sendAcknowledged || !sendAcknowledged.value()) break;

        while (true) {
            auto event = co_await subscription->events.recv().timeout(std::chrono::seconds(15));
            if (!event) {
                if (galay::kernel::IOError::contains(
                        event.error().code(), galay::kernel::kTimeout)) {
                    auto keepAlive = co_await writer.send_chunk(": keep-alive\n\n").timeout(sse_write_timeout);
                    if (keepAlive && keepAlive.value()) continue;
                }
                break;
            }
            auto encoded = encode_sse_event(event.value());
            auto sent = co_await writer.send_chunk(encoded).timeout(sse_write_timeout);
            if (!sent || !sent.value()) {
                subscription->events.close();
                break;
            }
        }

        if (m_running.load(std::memory_order_acquire) ||
            subscription->overflowed.load(std::memory_order_acquire)) {
            break;
        }
        auto complete_json = make_subscription_complete_response(subscription->id);
        if (!complete_json) break;
        auto complete = encode_sse_event(*complete_json);
        auto completeSent = co_await writer.send_chunk(complete).timeout(sse_write_timeout);
        if (completeSent && completeSent.value()) {
            auto finalSent = co_await writer.send_chunk(std::string{}, true).timeout(sse_write_timeout);
            if (!finalSent || !*finalSent) subscription->events.close();
        }
    } while (false);

    subscription->detach_socket_fd();
    auto closeResult = co_await conn.close();
    if (!closeResult) {
        MCP_LOG_DEBUG("[v2_http_server]", "SSE connection close failed error={}",
                      closeResult.error().message());
    }
}

galay::kernel::Task<void> McpHttpServer::send_response(
    http::HttpConn& conn,
    const HttpResult& result,
    bool keep_alive,
    bool close_after_send,
    const detail::HttpConnectionLease* lease)
{
    detail::log_task_status(
        co_await detail::send_http_json(
            conn, result.status, m_serverName, m_serverVersion,
            result.body, keep_alive, close_after_send,
            &m_connections, lease),
        "send_http_json");
}

galay::kernel::Task<void> McpHttpServer::process(http::HttpConn& conn,
                                                 http::HttpRequest& request)
{
    const detail::HttpConnectionLease lease = m_connections.begin_request(conn);
    const bool keep_alive_limit_reached =
        m_policy.transport.max_keep_alive_requests > 0 &&
        lease.keep_alive_requests >= m_policy.transport.max_keep_alive_requests;
    const bool keep_alive_exceeded =
        detail::is_keep_alive_exceeded(lease.keep_alive_requests, m_policy.transport);
    const bool keep_alive =
        detail::should_keep_alive(request, keep_alive_limit_reached, lease.peer.is_valid());
    const bool close_after_send =
        !keep_alive || keep_alive_exceeded || !lease.peer.is_valid();

    auto finish_and_send = [&](const HttpResult& res) -> galay::kernel::Task<void> {
        m_connections.finish_request(lease, keep_alive);
        return send_response(conn, res, keep_alive, close_after_send, &lease);
    };

    if (!detail::is_valid_local_origin(request)) {
        detail::log_task_status(
            co_await finish_and_send(
                error(std::nullopt, ErrorCodes::INVALID_REQUEST, "Invalid Origin", std::nullopt, 403)),
            "finish_and_send");
        co_return;
    }
    if (auto auth = detail::validate_http_auth(m_policy.http_auth, request); !auth) {
        detail::log_task_status(
            co_await finish_and_send(
                error(std::nullopt, ErrorCodes::INVALID_REQUEST, auth.error().message(), std::nullopt, 401)),
            "finish_and_send");
        co_return;
    }
    if (keep_alive_exceeded) {
        detail::log_task_status(
            co_await finish_and_send(
                error(std::nullopt,
                      ErrorCodes::INVALID_REQUEST,
                      "Keep-alive request limit exceeded",
                      std::nullopt,
                      400)),
            "finish_and_send");
        co_return;
    }
    if (request.body_str().size() > m_policy.transport.max_http_body_bytes) {
        detail::log_task_status(
            co_await finish_and_send(
                error(std::nullopt, ErrorCodes::INVALID_REQUEST, "Payload too large", std::nullopt, 400)),
            "finish_and_send");
        co_return;
    }
    auto inFlight = detail::InFlightLease::try_acquire(
        m_inFlightRequests, m_policy.transport.max_in_flight_requests);
    if (!inFlight) {
        detail::log_task_status(
            co_await finish_and_send(
                error(std::nullopt, McpError::overload("Too many in-flight requests"), 503)),
            "finish_and_send");
        co_return;
    }

    auto inbound = parse_inbound_message(request.body_str());
    if (!inbound) {
        detail::log_task_status(
            co_await finish_and_send(error(inbound.error().id, inbound.error().error)),
            "finish_and_send");
        co_return;
    }
    if (inbound->kind == InboundKind::Notification) {
        const auto* hdr_method = request.header().header_pairs().get_value_ptr("Mcp-Method");
        if (hdr_method != nullptr && !hdr_method->empty() && *hdr_method != inbound->notification.method) {
            detail::log_task_status(
                co_await finish_and_send(
                    error(std::nullopt, ErrorCodes::HEADER_MISMATCH, "Header mismatch", "Mcp-Method header mismatch", 400)),
                "finish_and_send");
            co_return;
        }
        detail::log_task_status(
            co_await finish_and_send(HttpResult{202, std::string{}}),
            "finish_and_send");
        co_return;
    }

    const ParsedRequest& parsed = inbound->request;
    if (auto headerValidation = validate_headers(request, parsed); !headerValidation) {
        detail::log_task_status(
            co_await finish_and_send(error(parsed.request.id,
                ErrorCodes::HEADER_MISMATCH, "Header mismatch",
                headerValidation.error().details(), 400)),
            "finish_and_send");
        co_return;
    }
    if (parsed.request.meta.protocolVersion != MCP_VERSION) {
        auto unsupported = make_unsupported_protocol_version_response(
            parsed.request.id,
            parsed.request.meta.protocolVersion,
            {MCP_VERSION});
        HttpResult res = unsupported
            ? HttpResult{400, std::move(*unsupported)}
            : error(parsed.request.id, ErrorCodes::INTERNAL_ERROR, "Internal error", std::nullopt, 500);
        detail::log_task_status(co_await finish_and_send(res), "finish_and_send");
        co_return;
    }
    if (parsed.request.method == Methods::SUBSCRIPTIONS_LISTEN) {
        inFlight.release();
        m_connections.finish_request(lease, false);
        detail::log_task_status(
            co_await listen(conn, parsed, keep_alive),
            "listen");
        co_return;
    }
    auto dispatched = co_await dispatch(parsed);
    HttpResult result = dispatched
        ? std::move(dispatched.value())
        : error(parsed.request.id, ErrorCodes::INTERNAL_ERROR, "Internal error", std::nullopt, 500);
    if (result.body.size() > m_policy.transport.max_response_bytes) {
        result = error(parsed.request.id, ErrorCodes::INVALID_REQUEST, "Payload too large", std::nullopt, 400);
    }
    detail::log_task_status(co_await finish_and_send(result), "finish_and_send");
}

galay::kernel::Task<void> McpHttpServer::handle_post_route(http::HttpConn& conn,
                                                           http::HttpRequest request)
{
    auto proc_status = co_await process(conn, request);
    if (!proc_status) {
        MCP_LOG_ERROR("[v2_http_server]", "POST /mcp handler task failed error={}",
                      proc_status.error().message());
    }
    co_return;
}

void McpHttpServer::start()
{
    auto expected = LifecycleState::kStopped;
    if (!m_lifecycle.compare_exchange_strong(
            expected, LifecycleState::kStarting,
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        return;
    }
    http::HttpServerPolicy httpPolicy;
    detail::apply_http_server_policy(httpPolicy, m_policy, true);
    m_httpServer.set_policy(std::move(httpPolicy));

    http::HttpRouter router;
    auto* server = this;
    router.add_handler<http::HttpMethod::POST>("/mcp",
        [server](http::HttpConn& conn, http::HttpRequest request) -> galay::kernel::Task<void> {
            return server->handle_post_route(conn, std::move(request));
        });
    m_httpServer.start(std::move(router));
    if (!m_httpServer.is_running()) {
        m_httpServer.stop();
        m_connections.clear();
        m_lifecycle.store(LifecycleState::kStopped, std::memory_order_release);
        m_lifecycle.notify_all();
        return;
    }
    m_activeSubscriptions.store(0, std::memory_order_release);
    m_admission.store(0, std::memory_order_release);
    m_running.store(true, std::memory_order_release);
    m_lifecycle.store(LifecycleState::kRunning, std::memory_order_release);
    m_lifecycle.notify_all();
    while (m_lifecycle.load(std::memory_order_acquire) == LifecycleState::kRunning) {
        const auto sequence = m_wakeSequence.load(std::memory_order_acquire);
        const bool processed = process_commands();
        reap_subscriptions();
        if (!processed && m_lifecycle.load(std::memory_order_acquire) == LifecycleState::kRunning) {
            m_wakeSequence.wait(sequence, std::memory_order_acquire);
        }
    }
    m_running.store(false, std::memory_order_release);
    auto closed_subs =
        m_activeSubscriptions.fetch_or(kAdmissionClosed, std::memory_order_acq_rel) | kAdmissionClosed;
    auto active =
        m_admission.fetch_or(kAdmissionClosed, std::memory_order_acq_rel) | kAdmissionClosed;
    while (active != kAdmissionClosed) {
        m_admission.wait(active, std::memory_order_acquire);
        active = m_admission.load(std::memory_order_acquire);
    }
    while (process_commands()) { reap_subscriptions(); }
    close_subscriptions();
    const auto shutdown_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
    bool sockets_shutdown = false;
    while (m_subscriptions != nullptr) {
        const auto sequence = m_wakeSequence.load(std::memory_order_acquire);
        reap_subscriptions();
        if (m_subscriptions == nullptr) {
            break;
        }
        if (!sockets_shutdown && std::chrono::steady_clock::now() >= shutdown_deadline) {
            shutdown_subscription_sockets();
            sockets_shutdown = true;
            continue;
        }
        if (sockets_shutdown) {
            m_wakeSequence.wait(sequence, std::memory_order_acquire);
        } else {
            // Brief non-blocking yield while healthy subscribers flush complete + final chunk.
            (void)::poll(nullptr, 0, 5);
        }
    }
    if (closed_subs != kAdmissionClosed) {
        closed_subs = m_activeSubscriptions.load(std::memory_order_acquire);
        while (closed_subs != kAdmissionClosed) {
            m_activeSubscriptions.wait(closed_subs, std::memory_order_acquire);
            closed_subs = m_activeSubscriptions.load(std::memory_order_acquire);
        }
    }
    m_httpServer.stop();
    m_connections.clear();
    m_lifecycle.store(LifecycleState::kStopped, std::memory_order_release);
    m_lifecycle.notify_all();
}

void McpHttpServer::stop()
{
    auto state = m_lifecycle.load(std::memory_order_acquire);
    while (state == LifecycleState::kStarting) {
        m_lifecycle.wait(state, std::memory_order_acquire);
        state = m_lifecycle.load(std::memory_order_acquire);
    }
    if (state == LifecycleState::kRunning &&
        m_lifecycle.compare_exchange_strong(state, LifecycleState::kStopping,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
        m_lifecycle.notify_all();
        wake_owner();
        state = LifecycleState::kStopping;
    }
    while (state == LifecycleState::kStopping) {
        m_lifecycle.wait(state, std::memory_order_acquire);
        state = m_lifecycle.load(std::memory_order_acquire);
    }
}

bool McpHttpServer::is_running() const noexcept { return m_running.load(); }

} // namespace galay::mcp::v2
