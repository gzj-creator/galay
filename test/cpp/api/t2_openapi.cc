#include <galay/cpp/galay-doc/openapi.h>
#include <galay/cpp/galay-doc/schema.h>
#include <serde/json/json.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

using namespace galay::api;
using galay::http::HttpMethod;

bool expect(bool condition, std::string_view name) {
    if (!condition) std::cerr << "FAIL: " << name << '\n';
    return condition;
}

template<class T>
bool error_is(const ApiResult<T>& result, ApiErrorCode code, std::string_view name) {
    return expect(!result && result.error().code == code && !result.error().message.empty(), name);
}

Schema scalar(std::string type) {
    Schema schema;
    schema.type = std::move(type);
    return schema;
}

EndpointSpec endpoint(HttpMethod method, std::string path, std::string id) {
    EndpointSpec spec;
    spec.method = method;
    spec.path = std::move(path);
    spec.operation.id = std::move(id);
    return spec;
}

Parameter path_parameter(std::string name, std::string field = "id") {
    return Parameter{.source = ParameterSource::path, .name = std::move(name),
                     .field_name = std::move(field), .schema = scalar("integer")};
}

} // namespace

int main() {
    bool passed = true;
    const auto root = inspect_path("/");
    const auto path = inspect_path("/users/:user_id/notes/:note");
    passed &= expect(root && root->openapi_path == "/" && root->parameters.empty(), "root route");
    passed &= expect(path && path->openapi_path == "/users/{user_id}/notes/{note}" &&
                     path->shape == "/users/{}/notes/{}" &&
                     path->parameters == std::vector<std::string>{"user_id", "note"}, "path conversion and shape");
    for (const auto bad : {"", "users", "/users/", "//users", "/users//notes", "/users/*", "/users/**",
                           "/users/:", "/users/:1bad", "/users/:bad-name", "/:id/:id", "/users?x=1",
                           "/users#fragment", "/users/{id}", "/bad path", "/bad\\path", "/\xFF"}) {
        passed &= error_is(inspect_path(bad), ApiErrorCode::kInvalidPath, bad);
    }
    for (const auto bad : {"/.", "/..", "/users/./notes", "/users/../notes"}) {
        passed &= error_is(inspect_path(bad), ApiErrorCode::kInvalidPath, "URI dot segment rejected");
    }
    passed &= error_is(inspect_path(std::string("/a\0b", 4)), ApiErrorCode::kInvalidPath, "embedded NUL in path");
    passed &= error_is(inspect_path("/" + std::string(2048, 'x')), ApiErrorCode::kInvalidPath, "router path limit");

    auto get = endpoint(HttpMethod::GET, "/users/:id", "getUser");
    get.parameters.push_back(path_parameter("id"));
    get.parameters.push_back(Parameter{.source = ParameterSource::query, .name = "verbose", .field_name = "verbose",
                                       .required = false, .schema = scalar("boolean")});
    get.parameters.back().schema.nullable = true;
    get.response_body = scalar("string");
    passed &= expect(validate_endpoint(get, {}).has_value(), "valid endpoint");
    const std::array existing{get};
    auto post = endpoint(HttpMethod::POST, "/users/:id", "postUser");
    post.parameters.push_back(path_parameter("id"));
    passed &= expect(validate_endpoint(post, existing).has_value(), "same spelling different method allowed");
    auto shape_conflict = endpoint(HttpMethod::POST, "/users/:user", "otherUser");
    shape_conflict.parameters.push_back(path_parameter("user"));
    passed &= error_is(validate_endpoint(shape_conflict, existing), ApiErrorCode::kRouteConflict,
                       "same shape different names rejected across methods");
    auto duplicate = get;
    duplicate.operation.id = "otherOperation";
    passed &= error_is(validate_endpoint(duplicate, existing), ApiErrorCode::kRouteConflict, "same method and path rejected");
    auto duplicate_id = endpoint(HttpMethod::POST, "/elsewhere", "getUser");
    passed &= error_is(validate_endpoint(duplicate_id, existing), ApiErrorCode::kDuplicateOperation, "duplicate operationId");
    auto ambiguous = endpoint(HttpMethod::GET, "/:group/lookup", "lookup");
    ambiguous.parameters.push_back(path_parameter("group", "group"));
    passed &= error_is(validate_endpoint(ambiguous, existing), ApiErrorCode::kRouteConflict, "overlapping incomparable routes rejected");
    auto concrete = endpoint(HttpMethod::GET, "/users/me", "self");
    passed &= expect(validate_endpoint(concrete, existing).has_value(), "concrete route may specialize templated route");

    auto invalid = get;
    invalid.operation.id.clear();
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidMetadata, "empty operationId");
    for (const auto method : {HttpMethod::CONNECT, HttpMethod::PRI, HttpMethod::UNKNOWN, static_cast<HttpMethod>(99)}) {
        invalid = get;
        invalid.method = method;
        passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidMetadata, "unsupported REST method");
    }
    invalid = get;
    invalid.parameters.erase(invalid.parameters.begin());
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "missing path source");
    invalid = get;
    invalid.parameters.front().name = "wrong";
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "unmatched path source");
    invalid = get;
    invalid.parameters.front().required = false;
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "optional path source");
    invalid = get;
    invalid.parameters.front().schema.nullable = true;
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "nullable path source");
    invalid = get;
    invalid.parameters.push_back(invalid.parameters.back());
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "duplicate query source");
    invalid = get;
    invalid.parameters.back().field_name = "id";
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "same DTO field from two sources");
    invalid = get;
    invalid.parameters.back().source = static_cast<ParameterSource>(99);
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "unknown parameter source");
    invalid = get;
    invalid.parameters.back().name = std::string("bad\0name", 8);
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "control character in parameter source");
    invalid = get;
    invalid.parameters.back().schema = scalar("object");
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "complex query parameter rejected");
    invalid = get;
    invalid.body_required = true;
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "body_required without body");
    invalid = get;
    invalid.request_body = scalar("object");
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "GET body prohibited");
    invalid.method = HttpMethod::HEAD;
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "HEAD body prohibited");
    invalid = post;
    invalid.request_body = scalar("object");
    invalid.request_body->properties.emplace("id", scalar("integer"));
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidBinding, "body field duplicates path field");

    invalid = get;
    invalid.operation.success_status = 400;
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidMetadata, "success must be 2xx");
    for (const auto status : {204, 205}) {
        invalid = get;
        invalid.operation.success_status = status;
        passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidMetadata, "body forbidden for 204/205");
        invalid.response_body.reset();
        passed &= expect(validate_endpoint(invalid, {}).has_value(), "204/205 without body accepted");
    }
    invalid = get;
    invalid.operation.errors = {{404, "Not found"}, {404, "Duplicate"}};
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidMetadata, "duplicate error status");
    invalid.operation.errors = {{302, "Not an error"}};
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidMetadata, "invalid business status");
    invalid = get;
    invalid.operation.summary = "\xFF";
    passed &= error_is(validate_endpoint(invalid, {}), ApiErrorCode::kInvalidMetadata, "invalid UTF-8 operation metadata");

    auto no_input = endpoint(HttpMethod::GET, "/health", "health");
    no_input.operation.errors = {{503, "Unavailable"}};
    auto create = endpoint(HttpMethod::POST, "/users", "createUser");
    create.operation.summary = "Create \"user\"\nnow";
    create.operation.tags = {"users"};
    create.operation.success_status = 201;
    create.operation.errors = {{409, "Conflict"}};
    create.request_body = scalar("object");
    create.request_body->properties.emplace("name", scalar("string"));
    create.request_body->required = {"name"};
    create.body_required = true;
    create.response_body = scalar("string");
    auto head = endpoint(HttpMethod::HEAD, "/users/:id", "headUser");
    head.parameters.push_back(path_parameter("id"));
    head.response_body = scalar("string");
    head.operation.errors = {{404, "Not found"}, {403, "Forbidden"}};
    auto deleted = endpoint(HttpMethod::DELETE, "/users/:id", "deleteUser");
    deleted.parameters.push_back(path_parameter("id"));
    deleted.operation.success_status = 204;
    std::vector endpoints{get, no_input, create, head, deleted};
    const ApiInfo info{"Example \"API\"", "1.0", "Line one\nLine two"};
    const auto document = render_openapi(info, endpoints);
    passed &= expect(document.has_value(), "render valid OpenAPI document");
    std::reverse(endpoints.begin(), endpoints.end());
    const auto reversed = render_openapi(info, endpoints);
    passed &= expect(document && reversed && *document == *reversed, "deterministic endpoint ordering");
    if (document) {
        const auto parsed = json::parse(*document);
        passed &= expect(parsed.has_value(), "OpenAPI output parses");
        if (parsed) {
            const auto version = (*parsed)["openapi"].as_string();
            const auto title = (*parsed)["info"]["title"].as_string();
            passed &= expect(version && *version == "3.1.0" && title && *title == info.title, "version and correct string escaping");
            const auto paths = (*parsed)["paths"];
            const auto get_responses = paths["/users/{id}"]["get"]["responses"];
            passed &= expect(get_responses.contains("200") && get_responses.contains("400") &&
                             get_responses.contains("500") && !get_responses.contains("415"), "parameter framework errors only");
            const auto health_responses = paths["/health"]["get"]["responses"];
            passed &= expect(health_responses.size() == 4 && health_responses.contains("200") && health_responses.contains("503") &&
                             health_responses.contains("500") && health_responses.contains("400") && !health_responses.contains("415"),
                             "no input can reject unexpected body or malformed query, but never media type");
            const auto create_responses = paths["/users"]["post"]["responses"];
            passed &= expect(create_responses.size() == 5 && create_responses.contains("201") && create_responses.contains("409") &&
                             create_responses.contains("400") && create_responses.contains("415") && create_responses.contains("500"),
                             "declared business plus actual body framework errors");
            const auto request_required = paths["/users"]["post"]["requestBody"]["required"].as_bool();
            passed &= expect(request_required && *request_required, "request body required");
            const auto error_schema = create_responses["400"]["content"]["application/json"]["schema"];
            passed &= expect(error_schema["properties"].contains("code") && error_schema["properties"].contains("message") &&
                             error_schema["required"].size() == 2, "error JSON matches code/message runtime contract");
            const auto head_responses = paths["/users/{id}"]["head"]["responses"];
            const auto checked = head_responses.for_each_member([&](std::string_view, const json::Json& response) -> json::result<void> {
                passed &= expect(!response.contains("content"), "HEAD omits all success and error content");
                return {};
            });
            passed &= expect(checked.has_value(), "HEAD response iteration");
            passed &= expect(!paths["/users/{id}"]["delete"]["responses"]["204"].contains("content"), "204 response has no content");
            passed &= expect(!parsed->contains("components"), "schemas are inline without inferred public component names");
        }
    }
    const std::array duplicate_endpoints{get, get};
    passed &= expect(!render_openapi(info, duplicate_endpoints), "render revalidates all endpoints");
    passed &= error_is(render_openapi(ApiInfo{"\xFF", "1.0", ""}, {}), ApiErrorCode::kInvalidMetadata, "invalid info UTF-8");
    passed &= error_is(render_openapi(ApiInfo{"", "1.0", ""}, {}), ApiErrorCode::kInvalidMetadata, "empty API title");
    const auto empty_document = render_openapi(info, {});
    passed &= expect(empty_document.has_value(), "empty API document");

    {
        auto hdr_cookie = endpoint(HttpMethod::GET, "/session", "getSession");
        hdr_cookie.parameters.push_back(Parameter{
            .source = ParameterSource::header, .name = "X-Trace-Id", .field_name = "trace_id",
            .required = true, .schema = scalar("string")});
        hdr_cookie.parameters.push_back(Parameter{
            .source = ParameterSource::cookie, .name = "sid", .field_name = "session_id",
            .required = false, .schema = scalar("string")});
        passed &= expect(validate_endpoint(hdr_cookie, {}).has_value(), "header/cookie endpoint validated");

        auto dup_header = hdr_cookie;
        dup_header.parameters.push_back(Parameter{
            .source = ParameterSource::header, .name = "x-trace-id", .field_name = "trace_dup",
            .required = false, .schema = scalar("string")});
        passed &= error_is(validate_endpoint(dup_header, {}), ApiErrorCode::kInvalidBinding,
                           "case-insensitive duplicate header rejected in OpenAPI validation");

        auto bad_header = hdr_cookie;
        bad_header.parameters[0].name = "X:Bad";
        passed &= error_is(validate_endpoint(bad_header, {}), ApiErrorCode::kInvalidBinding,
                           "invalid header token rejected in OpenAPI validation");

        const std::array hc_endpoints{hdr_cookie};
        const auto rendered = render_openapi(info, hc_endpoints);
        passed &= expect(rendered.has_value(), "header/cookie OpenAPI rendered");
        if (rendered) {
            const auto parsed = json::parse(*rendered);
            passed &= expect(parsed.has_value(), "header/cookie OpenAPI valid JSON");
            if (parsed) {
                const auto params = (*parsed)["paths"]["/session"]["get"]["parameters"];
                passed &= expect(params.size() == 2 &&
                                 params[0]["in"].as_string() == std::string_view{"header"} &&
                                 params[0]["name"].as_string() == std::string_view{"X-Trace-Id"} &&
                                 params[1]["in"].as_string() == std::string_view{"cookie"} &&
                                 params[1]["name"].as_string() == std::string_view{"sid"},
                                 "OpenAPI renders in=header and in=cookie parameters");
            }
        }
    }

    {
        // Exercise O(N) pre-inspected render_openapi over multi-segment literal + parameterized routes
        // and zero-alloc string_view ambiguous_paths scanning.
        std::vector<EndpointSpec> batch;
        batch.reserve(64);
        for (int idx = 0; idx < 32; ++idx) {
            const std::string suffix = std::to_string(idx);
            batch.push_back(endpoint(HttpMethod::GET, "/v1/catalog/section_" + suffix + "/items",
                                     "listSection" + suffix));
            auto parameterized = endpoint(HttpMethod::GET,
                                          "/v1/catalog/section_" + suffix + "/items/:item_id",
                                          "getSectionItem" + suffix);
            parameterized.parameters.push_back(path_parameter("item_id"));
            batch.push_back(std::move(parameterized));
        }
        const auto batch_rendered = render_openapi(info, batch);
        passed &= expect(batch_rendered.has_value(), "render_openapi succeeds across 64 pre-inspected endpoints");

        auto deep_a = endpoint(HttpMethod::GET, "/:tenant/projects/:project_id/summary", "tenantProjectSummary");
        deep_a.parameters.push_back(path_parameter("tenant", "tenant"));
        deep_a.parameters.push_back(path_parameter("project_id", "project_id"));
        auto deep_b = endpoint(HttpMethod::POST, "/acme/:resource/latest/summary", "acmeLatestSummary");
        deep_b.parameters.push_back(path_parameter("resource", "resource"));
        const std::array deep_ambiguous{deep_a, deep_b};
        passed &= error_is(render_openapi(info, deep_ambiguous), ApiErrorCode::kRouteConflict,
                           "multi-segment ambiguous_paths detected in render_openapi");

        auto shape_mismatch = batch[1];
        shape_mismatch.method = HttpMethod::DELETE;
        shape_mismatch.path = "/v1/catalog/section_0/items/:other_id";
        shape_mismatch.operation.id = "deleteSectionItem0";
        shape_mismatch.parameters = {path_parameter("other_id")};
        batch.push_back(std::move(shape_mismatch));
        passed &= error_is(render_openapi(info, batch), ApiErrorCode::kRouteConflict,
                           "render_openapi rejects shape parameter rename conflict");
    }

    {
        // DOC-007: cross-variant duplicate enum values and lossless >2^53 / 64-bit integer vs double comparison
        Schema dup_int = scalar("integer");
        dup_int.enum_values = {std::int64_t{1}, std::uint64_t{1}};
        passed &= error_is(schema_json(dup_int), ApiErrorCode::kInvalidSchema,
                           "DOC-007 duplicate int64/uint64 enum rejected");

        for (const auto& values : std::vector<std::vector<SchemaValue>>{
                {std::int64_t{1}, double{1.0}},
                {std::int64_t{0}, double{-0.0}},
                {std::uint64_t{9007199254740992ULL}, double{9007199254740992.0}},
                {std::int64_t{INT64_MIN}, double{-9223372036854775808.0}}}) {
            Schema dup_num = scalar("number");
            dup_num.enum_values = values;
            passed &= error_is(schema_json(dup_num), ApiErrorCode::kInvalidSchema,
                               "DOC-007 cross-variant duplicate numeric enum rejected in schema_json");
            auto dup_ep = endpoint(HttpMethod::GET, "/dup-enum", "dupEnum");
            dup_ep.response_body = dup_num;
            passed &= error_is(validate_endpoint(dup_ep, {}), ApiErrorCode::kInvalidSchema,
                               "DOC-007 cross-variant duplicate numeric enum rejected in validate_endpoint");
            const std::array dup_eps{dup_ep};
            passed &= error_is(render_openapi(info, dup_eps), ApiErrorCode::kInvalidSchema,
                               "DOC-007 cross-variant duplicate numeric enum rejected in render_openapi");
        }

        Schema distinct_gt_2p53 = scalar("number");
        distinct_gt_2p53.enum_values = {std::uint64_t{9007199254740993ULL}, double{9007199254740992.0}};
        passed &= expect(schema_json(distinct_gt_2p53).has_value(),
                         "DOC-007 2^53+1 uint64 and 2^53 double are distinct enum values");

        Schema reversed_gt_2p53 = scalar("number");
        reversed_gt_2p53.minimum = std::uint64_t{9007199254740993ULL};
        reversed_gt_2p53.maximum = double{9007199254740992.0};
        passed &= error_is(schema_json(reversed_gt_2p53), ApiErrorCode::kInvalidSchema,
                           "DOC-007 minimum 2^53+1 > maximum 2^53.0 rejected");

        Schema ordered_gt_2p53 = scalar("number");
        ordered_gt_2p53.minimum = double{9007199254740992.0};
        ordered_gt_2p53.maximum = std::uint64_t{9007199254740993ULL};
        passed &= expect(schema_json(ordered_gt_2p53).has_value(),
                         "DOC-007 minimum 2^53.0 < maximum 2^53+1 accepted");

        Schema reversed_u64_max = scalar("number");
        reversed_u64_max.minimum = double{18446744073709551616.0};
        reversed_u64_max.maximum = std::uint64_t{UINT64_MAX};
        passed &= error_is(schema_json(reversed_u64_max), ApiErrorCode::kInvalidSchema,
                           "DOC-007 minimum 0x1p64 > maximum UINT64_MAX rejected");

        Schema reversed_i64_max = scalar("number");
        reversed_i64_max.minimum = static_cast<double>(INT64_MAX);
        reversed_i64_max.maximum = std::int64_t{INT64_MAX};
        passed &= error_is(schema_json(reversed_i64_max), ApiErrorCode::kInvalidSchema,
                           "DOC-007 minimum double(INT64_MAX) (0x1p63) > maximum INT64_MAX rejected");

        Schema reversed_i64_min = scalar("number");
        reversed_i64_min.minimum = std::int64_t{INT64_MIN + 1};
        reversed_i64_min.maximum = double{-9223372036854775808.0};
        passed &= error_is(schema_json(reversed_i64_min), ApiErrorCode::kInvalidSchema,
                           "DOC-007 minimum INT64_MIN+1 > maximum -0x1p63 rejected");

        Schema enum_above_double_max = scalar("number");
        enum_above_double_max.maximum = double{9007199254740992.0};
        enum_above_double_max.enum_values = {std::uint64_t{9007199254740993ULL}};
        passed &= error_is(schema_json(enum_above_double_max), ApiErrorCode::kInvalidSchema,
                           "DOC-007 uint64 2^53+1 enum above double 2^53 maximum rejected");

        Schema enum_below_double_min = scalar("number");
        enum_below_double_min.minimum = double{18446744073709551616.0};
        enum_below_double_min.enum_values = {std::uint64_t{UINT64_MAX}};
        passed &= error_is(schema_json(enum_below_double_min), ApiErrorCode::kInvalidSchema,
                           "DOC-007 UINT64_MAX enum below 0x1p64 minimum rejected");

        Schema enum_above_i64_max = scalar("number");
        enum_above_i64_max.maximum = std::int64_t{INT64_MAX};
        enum_above_i64_max.enum_values = {static_cast<double>(INT64_MAX)};
        passed &= error_is(schema_json(enum_above_i64_max), ApiErrorCode::kInvalidSchema,
                           "DOC-007 double(INT64_MAX) enum above INT64_MAX maximum rejected");

        Schema bool_schema = scalar("boolean");
        bool_schema.enum_values = {true, false};
        passed &= expect(schema_json(bool_schema).has_value(), "DOC-007 distinct bool enum values accepted");
        bool_schema.enum_values = {true, std::int64_t{1}};
        passed &= error_is(schema_json(bool_schema), ApiErrorCode::kInvalidSchema,
                           "DOC-007 bool schema rejects numeric enum variant");

        Schema str_schema = scalar("string");
        str_schema.enum_values = {std::string{"1"}, std::string{"1.0"}};
        passed &= expect(schema_json(str_schema).has_value(),
                         "DOC-007 string enum compares lexically rather than numerically");
    }

    if (passed) std::cout << "api OpenAPI contract passed\n";
    return passed ? 0 : 1;
}
