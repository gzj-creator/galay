/**
 * @file t15_v2_protocol.cc
 * @brief 锁定 MCP 2026-07-28 的无会话元数据、发现与结果边界。
 */

#include <galay/cpp/galay-mcp/v2/common/protocol.h>
#include <galay/cpp/galay-mcp/v2/common/http_headers.h>

#include <iostream>
#include <string>
#include <string_view>
#include <variant>

using namespace galay::mcp;

namespace {

bool require(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        return false;
    }
    return true;
}

} // namespace

int main()
{
    const auto tool_encoded = v2::ToolCallResult{}.encode();
    const auto resource_encoded = v2::ReadResourceResult{}.encode();
    const auto empty_prompt_encoded = v2::GetPromptResult{}.encode();
    if (!require(tool_encoded.has_value() && resource_encoded.has_value() && empty_prompt_encoded.has_value(),
                 "empty v2 results failed to encode")) {
        return 1;
    }
    const auto tool_result = json::deserialize<json::Object>(*tool_encoded);
    const auto resource_result = json::deserialize<json::Object>(*resource_encoded);
    const auto empty_prompt_result = json::deserialize<json::Object>(*empty_prompt_encoded);
    if (!require(tool_result && tool_result->contains("content") &&
                     tool_result->at("content").text == "[]" && !tool_result->contains("ttlMs") &&
                     resource_result && resource_result->contains("contents") &&
                     resource_result->at("contents").text == "[]" && resource_result->contains("ttlMs") &&
                     empty_prompt_result && empty_prompt_result->contains("messages") &&
                     empty_prompt_result->at("messages").text == "[]" && !empty_prompt_result->contains("ttlMs"),
                 "empty v2 results lost required arrays or gained unrelated cache fields")) {
        return 1;
    }
    static_assert(std::string_view(v2::MCP_VERSION) == "2026-07-28");
    static_assert(v2::ErrorCodes::HEADER_MISMATCH == -32020);
    static_assert(v2::ErrorCodes::MISSING_REQUIRED_CLIENT_CAPABILITY == -32021);
    static_assert(v2::ErrorCodes::UNSUPPORTED_PROTOCOL_VERSION == -32022);
    if (!require(json::deserialize<v2::ArgumentsFields>("{}").has_value() &&
                     !json::deserialize<v2::ArgumentsFields>(R"({"arguments":null})") &&
                     !json::deserialize<v2::ArgumentsFields>(R"({"arguments":[]})"),
                 "v2 arguments did not distinguish absence from null or an array")) {
        return 1;
    }

    v2::Tool null_annotation;
    null_annotation.inputSchema = R"({"type":"object","properties":{"value":{"type":"string","x-mcp-header":null}}})";
    if (!require(!v2::tool_header_annotations(null_annotation),
                 "null header annotation was accepted")) {
        return 1;
    }

    v2::RequestMeta meta;
    meta.protocolVersion = v2::MCP_VERSION;
    meta.clientCapabilities = "{}";
    meta.clientInfo = v2::Implementation{.name = "protocol-test", .version = "1.0.0"};

    auto discover_params = v2::make_request_params(meta);
    if (!require(discover_params.has_value(), "make_request_params failed")) {
        return 1;
    }
    v2::JsonRpcRequest discover;
    discover.id = 7;
    discover.method = v2::Methods::SERVER_DISCOVER;
    discover.params = std::move(*discover_params);

    const auto request_wire = json::serialize(discover);
    if (!require(request_wire && v2::parse_request(*request_wire).has_value(),
                 "direct serde serialization lost the JSON-RPC envelope")) {
        return 1;
    }

    const auto discover_encoded = discover.encode();
    if (!require(discover_encoded.has_value(), "discover.encode() failed")) {
        return 1;
    }
    auto parsed = v2::parse_request(*discover_encoded);
    if (!require(parsed.has_value(), "valid v2 discover request was rejected")) {
        return 1;
    }
    if (!require(parsed->request.meta.protocolVersion == v2::MCP_VERSION,
                 "protocol version was not parsed from per-request _meta")) {
        return 1;
    }
    if (!require(parsed->request.meta.clientCapabilities == "{}",
                 "client capabilities were not parsed from per-request _meta")) {
        return 1;
    }

    discover.id = std::string("discover-8");
    const auto string_encoded = discover.encode();
    if (!require(string_encoded.has_value(), "discover string id encode failed")) {
        return 1;
    }
    auto stringId = v2::parse_request(*string_encoded);
    if (!require(stringId.has_value() &&
                     std::get<std::string>(stringId->request.id) == "discover-8",
                 "string request id was not preserved")) {
        return 1;
    }

    auto missingMeta = v2::parse_request(
        R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
    if (!require(!missingMeta.has_value(), "request without required v2 _meta was accepted")) {
        return 1;
    }

    auto malformedCapabilities = v2::parse_request(
        R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":[]}}})");
    if (!require(!malformedCapabilities.has_value(),
                 "non-object per-request client capabilities were accepted")) {
        return 1;
    }

    auto mergedParams = v2::make_request_params(meta, R"({"name":"echo","arguments":{"text":"hi"}})");
    if (!require(mergedParams.has_value() &&
                     mergedParams->find("\"name\":\"echo\"") != std::string::npos &&
                     mergedParams->find("\"_meta\"") != std::string::npos,
                 "business request fields were not merged with v2 _meta")) {
        return 1;
    }
    if (!require(!v2::make_request_params(meta, "[]").has_value(),
                 "non-object business request fields were accepted")) {
        return 1;
    }
    if (!require(!v2::make_request_params(meta, R"({"_meta":{}})"),
                 "business fields overwrote reserved request metadata")) {
        return 1;
    }

    auto unsupported = v2::make_unsupported_protocol_version_response(
        9, "1900-01-01", {v2::MCP_VERSION});
    if (!require(unsupported.has_value() &&
                     unsupported->find("\"code\":-32022") != std::string::npos &&
                     unsupported->find("\"supported\":[\"2026-07-28\"]") != std::string::npos,
                 "unsupported-version response does not match the v2 schema")) {
        return 1;
    }

    v2::DiscoverResult discovery;
    discovery.supportedVersions = {v2::MCP_VERSION};
    discovery.capabilities.tools = true;
    discovery.capabilities.resources = true;
    discovery.ttlMs = 30000;
    discovery.cacheScope = v2::CacheScope::Public;
    discovery.serverInfo = v2::Implementation{.name = "test-server", .version = "2.0.0"};

    const auto discoveryEncoded = discovery.encode();
    if (!require(discoveryEncoded.has_value(), "discovery.encode() failed")) {
        return 1;
    }
    const auto& discoveryJson = *discoveryEncoded;
    if (!require(discoveryJson.find("\"resultType\":\"complete\"") != std::string::npos &&
                     discoveryJson.find("\"ttlMs\":30000") != std::string::npos &&
                     discoveryJson.find("\"cacheScope\":\"public\"") != std::string::npos &&
                     discoveryJson.find("\"supportedVersions\":[\"2026-07-28\"]") != std::string::npos,
                 "discover result is missing required v2 fields")) {
        return 1;
    }

    auto discoveryDocument = json::parse(discoveryJson);
    if (!require(discoveryDocument.has_value(), "discover result JSON was malformed")) {
        return 1;
    }
    auto parsedDiscovery = v2::DiscoverResult::decode(discoveryDocument.value());
    if (!require(parsedDiscovery.has_value() && parsedDiscovery->capabilities.tools &&
                     parsedDiscovery->capabilities.resources &&
                     parsedDiscovery->cacheScope == v2::CacheScope::Public &&
                     parsedDiscovery->serverInfo.has_value(),
                 "discover result did not round trip")) {
        return 1;
    }

    v2::Tool tool;
    tool.name = "echo";
    tool.title = "Echo";
    tool.description = "Echo text";
    tool.inputSchema = R"({"type":"object","properties":{"text":{"type":"string"}}})";
    tool.outputSchema = R"({"type":"object"})";
    auto toolEncoded = tool.encode();
    if (!require(toolEncoded.has_value(), "tool.encode() failed")) return 1;
    auto toolDocument = json::parse(*toolEncoded);
    auto parsedTool = toolDocument
        ? v2::Tool::decode(toolDocument.value())
        : std::expected<v2::Tool, McpError>(std::unexpected(McpError::parse_error(toolDocument.error())));
    if (!require(parsedTool.has_value() && parsedTool->name == "echo" &&
                     parsedTool->outputSchema.has_value(),
                 "v2 tool metadata did not round trip")) {
        return 1;
    }

    auto invalidToolDocument = json::parse(
        R"({"name":"bad","inputSchema":{"type":"string"}})");
    if (!require(invalidToolDocument.has_value() &&
                     !v2::Tool::decode(invalidToolDocument.value()).has_value(),
                 "tool inputSchema without object root was accepted")) {
        return 1;
    }

    v2::Resource resource;
    resource.uri = "mem://hello";
    resource.name = "hello";
    resource.mimeType = "text/plain";
    resource.size = 5;
    auto resourceEncoded = resource.encode();
    if (!require(resourceEncoded.has_value(), "resource.encode() failed")) return 1;
    auto resourceDocument = json::parse(*resourceEncoded);
    auto parsedResource = resourceDocument
        ? v2::Resource::decode(resourceDocument.value())
        : std::expected<v2::Resource, McpError>(std::unexpected(McpError::parse_error(resourceDocument.error())));
    if (!require(parsedResource.has_value() && parsedResource->size == 5,
                 "v2 resource metadata did not round trip")) {
        return 1;
    }

    v2::Prompt prompt;
    prompt.name = "review";
    prompt.arguments.push_back(v2::PromptArgument{
        .name = "code", .description = "Code to review", .required = true});
    auto promptEncoded = prompt.encode();
    if (!require(promptEncoded.has_value(), "prompt.encode() failed")) return 1;
    auto promptDocument = json::parse(*promptEncoded);
    auto parsedPrompt = promptDocument
        ? v2::Prompt::decode(promptDocument.value())
        : std::expected<v2::Prompt, McpError>(std::unexpected(McpError::parse_error(promptDocument.error())));
    if (!require(parsedPrompt.has_value() && parsedPrompt->arguments.size() == 1 &&
                     parsedPrompt->arguments.front().required,
                 "v2 prompt metadata did not round trip")) {
        return 1;
    }

    v2::SubscriptionFilter filter;
    filter.toolsListChanged = true;
    filter.promptsListChanged = true;
    filter.resourcesListChanged = true;
    filter.resourceSubscriptions = {"mem://hello", "mem://config"};
    auto filterEncoded = filter.encode();
    if (!require(filterEncoded.has_value(), "filter.encode() failed")) return 1;
    auto filterDocument = json::parse(*filterEncoded);
    auto parsedFilter = filterDocument
        ? v2::SubscriptionFilter::decode(filterDocument.value())
        : std::expected<v2::SubscriptionFilter, McpError>(
              std::unexpected(McpError::parse_error(filterDocument.error())));
    if (!require(parsedFilter.has_value() && parsedFilter->toolsListChanged &&
                     parsedFilter->promptsListChanged &&
                     parsedFilter->resourcesListChanged &&
                     parsedFilter->resourceSubscriptions.size() == 2,
                 "subscription filter did not round trip")) {
        return 1;
    }
    auto malformedFilter = json::parse(
        R"({"toolsListChanged":"yes","resourceSubscriptions":[7]})");
    if (!require(malformedFilter.has_value() &&
                     !v2::SubscriptionFilter::decode(malformedFilter.value()).has_value(),
                 "malformed subscription filter was accepted")) {
        return 1;
    }
    const auto acknowledgedRes = v2::make_subscription_acknowledged_notification(
        std::string("listen-1"), filter);
    if (!require(acknowledgedRes.has_value(), "make_subscription_acknowledged_notification failed")) return 1;
    const auto& acknowledged = *acknowledgedRes;
    if (!require(acknowledged.find(
                     "\"method\":\"notifications/subscriptions/acknowledged\"") !=
                     std::string::npos &&
                     acknowledged.find(
                         "\"io.modelcontextprotocol/subscriptionId\":\"listen-1\"") !=
                     std::string::npos &&
                     acknowledged.find("\"toolsListChanged\":true") != std::string::npos,
                 "subscription acknowledgement is missing its filter or id")) {
        return 1;
    }
    const auto resourceUpdatedRes = v2::make_subscription_notification(
        v2::NotificationMethods::RESOURCES_UPDATED,
        int64_t{7},
        std::optional<std::string_view>("mem://hello"));
    if (!require(resourceUpdatedRes.has_value(), "make_subscription_notification failed")) return 1;
    const auto& resourceUpdated = *resourceUpdatedRes;
    if (!require(resourceUpdated.find("\"uri\":\"mem://hello\"") !=
                         std::string::npos &&
                     resourceUpdated.find(
                         "\"io.modelcontextprotocol/subscriptionId\":7") !=
                         std::string::npos,
                 "resource update notification is missing its uri or subscription id")) {
        return 1;
    }
    const auto listenCompleteRes = v2::make_subscription_complete_response(
        std::string("listen-1"));
    if (!require(listenCompleteRes.has_value(), "make_subscription_complete_response failed")) return 1;
    const auto& listenComplete = *listenCompleteRes;
    if (!require(listenComplete.find("\"resultType\":\"complete\"") !=
                         std::string::npos &&
                     listenComplete.find(
                         "\"io.modelcontextprotocol/subscriptionId\":\"listen-1\"") !=
                         std::string::npos,
                 "subscription completion response is missing its id")) {
        return 1;
    }
    const auto sseEvent = v2::encode_sse_event(acknowledged);
    const auto parsedSse = v2::parse_sse_event(sseEvent);
    const auto parsedComment = v2::parse_sse_event(": keep-alive\n\n");
    if (!require(sseEvent.starts_with("data: ") && sseEvent.ends_with("\n\n") &&
                     parsedSse.has_value() && parsedSse->has_value() &&
                     parsedSse->value() == acknowledged && parsedComment.has_value() &&
                     !parsedComment->has_value(),
                 "SSE event codec did not preserve the JSON-RPC message")) {
        return 1;
    }

    v2::ListResult list;
    list.field = "tools";
    list.items = {R"({"name":"echo","inputSchema":{"type":"object"}})"};
    list.ttlMs = 1000;
    list.cacheScope = v2::CacheScope::Private;
    const auto listEncoded = list.encode();
    if (!require(listEncoded.has_value(), "list.encode() failed")) return 1;
    const auto& listJson = *listEncoded;
    if (!require(listJson.find("\"resultType\":\"complete\"") != std::string::npos &&
                     listJson.find("\"cacheScope\":\"private\"") != std::string::npos,
                 "cacheable list result is missing required v2 fields")) {
        return 1;
    }

    auto complete = v2::parse_result(R"({"resultType":"complete","content":[]})");
    auto inputRequired = v2::parse_result(
        R"({"resultType":"input_required","requestState":"opaque"})");
    auto missingResultType = v2::parse_result(R"({"content":[]})");
    if (!require(complete.has_value() && complete->result.type == v2::ResultType::Complete,
                 "complete result was not parsed")) {
        return 1;
    }
    if (!require(inputRequired.has_value() &&
                     inputRequired->result.type == v2::ResultType::InputRequired,
                 "input-required result was not parsed")) {
        return 1;
    }
    if (!require(!missingResultType.has_value(),
                 "v2 result without required resultType was accepted")) {
        return 1;
    }

    auto callResult = v2::ToolCallResult::text("hello");
    if (!require(callResult.has_value(), "ToolCallResult::text failed")) return 1;
    callResult->structuredContent = R"({"echo":"hello"})";
    const auto callResultEncoded = callResult->encode();
    if (!require(callResultEncoded.has_value(), "callResult->encode() failed")) return 1;
    const auto callResponse = v2::make_result_response(std::string("call-1"), *callResultEncoded);
    if (!require(callResponse.has_value(), "make_result_response failed")) return 1;
    auto parsedCallResponse = v2::parse_response(*callResponse);
    if (!require(parsedCallResponse.has_value() && parsedCallResponse->response.hasResult &&
                     !parsedCallResponse->response.hasError &&
                     std::get<std::string>(parsedCallResponse->response.id) == "call-1",
                 "successful v2 response was not parsed")) {
        return 1;
    }

    const auto errRespWire = v2::make_error_response(int64_t{3}, v2::ErrorCodes::INVALID_PARAMS, "bad params");
    if (!require(errRespWire.has_value(), "make_error_response failed")) return 1;
    auto parsedErrorResponse = v2::parse_response(*errRespWire);
    if (!require(parsedErrorResponse.has_value() &&
                     !parsedErrorResponse->response.hasResult &&
                     parsedErrorResponse->response.hasError,
                 "v2 error response was not parsed")) {
        return 1;
    }
    if (!require(!v2::parse_response(
                      R"({"jsonrpc":"2.0","id":1,"result":{"content":[]}})")
                      .has_value(),
                 "successful v2 response without resultType was accepted")) {
        return 1;
    }

    v2::Tool type_argument;
    type_argument.inputSchema =
        R"({"type":"object","properties":{"type":{"type":"string","x-mcp-header":"Kind"},"other":{"type":["integer","null"]}}})";
    const auto type_headers = v2::tool_header_annotations(type_argument);
    if (!require(type_headers && type_headers->size() == 1 &&
                     type_headers->front().name == "Kind" &&
                     type_headers->front().path == std::vector<std::string>{"type"},
                 "a parameter named type prevented header annotation discovery")) {
        return 1;
    }
    type_argument.inputSchema =
        R"({"type":"object","properties":{"type":{"type":["integer","null"],"x-mcp-header":"Kind"}}})";
    if (!require(!v2::tool_header_annotations(type_argument),
                 "header annotation with a non-string schema type was accepted")) {
        return 1;
    }

    v2::Tool headerTool;
    headerTool.name = "header-tool";
    headerTool.inputSchema = R"({"type":"object","properties":{"region":{"type":"string","x-mcp-header":"Region"},"count":{"type":"integer","x-mcp-header":"Count"},"enabled":{"type":"boolean","x-mcp-header":"Enabled"}}})";
    auto annotations = v2::tool_header_annotations(headerTool);
    if (!require(annotations.has_value() && annotations->size() == 3,
                 "valid x-mcp-header annotations were rejected")) {
        return 1;
    }
    auto argumentsDocument = json::parse(
        R"({"region":"us west","count":42,"enabled":true})");
    if (!require(argumentsDocument.has_value(), "header argument JSON was malformed")) {
        return 1;
    }
    for (const auto& annotation : annotations.value()) {
        auto value = v2::argument_header_value(argumentsDocument.value(), annotation);
        if (!require(value.has_value() && value->has_value(),
                     "annotated argument was not extracted")) {
            return 1;
        }
        if (annotation.name == "Region" && !require(value.value() == "us west",
                                                      "string header argument mismatch")) {
            return 1;
        }
        if (annotation.name == "Count" && !require(value.value() == "42",
                                                     "integer header argument mismatch")) {
            return 1;
        }
        if (annotation.name == "Enabled" && !require(value.value() == "true",
                                                       "boolean header argument mismatch")) {
            return 1;
        }
    }
    const std::string encoded = v2::encode_header_value(" leading value ");
    auto decoded = v2::decode_header_value(encoded);
    if (!require(decoded.has_value() && decoded.value() == " leading value ",
                 "mirrored header value encoding did not round trip")) {
        return 1;
    }
    v2::Tool invalidHeaderTool;
    invalidHeaderTool.name = "invalid-header-tool";
    invalidHeaderTool.inputSchema = R"({"type":"object","properties":{"items":{"type":"array","items":{"type":"string","x-mcp-header":"Bad"}}}})";
    if (!require(!v2::tool_header_annotations(invalidHeaderTool).has_value(),
                 "array-reachable x-mcp-header annotation was accepted")) {
        return 1;
    }

    const auto readResult = v2::ReadResourceResult::text("mem://hello", "hello", "text/plain");
    if (!require(readResult.has_value(), "ReadResourceResult::text failed")) return 1;
    const auto readEncoded = readResult->encode();
    if (!require(readEncoded.has_value(), "readResult->encode() failed")) return 1;
    const auto& readJson = *readEncoded;
    if (!require(readJson.find("\"resultType\":\"complete\"") != std::string::npos &&
                     readJson.find("\"uri\":\"mem://hello\"") != std::string::npos &&
                     readJson.find("\"text\":\"hello\"") != std::string::npos,
                 "v2 resource read result is missing required fields")) {
        return 1;
    }

    v2::GetPromptResult prompt_result;
    prompt_result.messages = {R"({"role":"user","content":{"type":"text","text":"Review"}})"};
    const auto promptResultEncoded = prompt_result.encode();
    if (!require(promptResultEncoded.has_value() &&
                     promptResultEncoded->find("\"resultType\":\"complete\"") != std::string::npos,
                 "v2 prompt result is missing resultType")) {
        return 1;
    }

    std::cout << "T15-V2Protocol PASS\n";
    return 0;
}
