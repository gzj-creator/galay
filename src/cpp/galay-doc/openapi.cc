#include "openapi.h"
#include "schema.h"
#include <serde/json/stream.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <utility>

namespace galay::api {
namespace {

using Writer = json::stream::StreamWriter;

ApiError failure(ApiErrorCode code, std::string message) {
    return {code, std::move(message), 500};
}

ApiResult<void> text_metadata(std::string_view value, ApiErrorCode code = ApiErrorCode::kInvalidMetadata) {
    return schema_detail::validate_text(value, code);
}

int compare_int_double(std::int64_t a, double b) noexcept {
    constexpr double kMinI64 = -9223372036854775808.0;     // -2^63 (exact INT64_MIN)
    constexpr double kMaxI64Plus1 = 9223372036854775808.0; // +2^63 (exact INT64_MAX + 1)
    if (b < kMinI64) return 1;
    if (b >= kMaxI64Plus1) return -1;
    const double floored = std::floor(b);
    const auto bi = static_cast<std::int64_t>(floored);
    if (a < bi) return -1;
    if (a > bi) return 1;
    return b > floored ? -1 : 0;
}

int compare_uint_double(std::uint64_t a, double b) noexcept {
    constexpr double kMaxU64Plus1 = 18446744073709551616.0; // +2^64 (exact UINT64_MAX + 1)
    if (b < 0.0) return 1;
    if (b >= kMaxU64Plus1) return -1;
    const double floored = std::floor(b);
    const auto bu = static_cast<std::uint64_t>(floored);
    if (a < bu) return -1;
    if (a > bu) return 1;
    return b > floored ? -1 : 0;
}

int numeric_compare(const SchemaNumber& left, const SchemaNumber& right) noexcept {
    return std::visit([](auto a, auto b) noexcept -> int {
        using A = std::remove_cvref_t<decltype(a)>;
        using B = std::remove_cvref_t<decltype(b)>;
        if constexpr (std::is_integral_v<A> && std::is_integral_v<B>) {
            if (std::cmp_less(a, b)) return -1;
            if (std::cmp_greater(a, b)) return 1;
            return 0;
        } else if constexpr (std::same_as<A, double> && std::same_as<B, double>) {
            if (a < b) return -1;
            if (a > b) return 1;
            return 0;
        } else if constexpr (std::same_as<A, std::int64_t> && std::same_as<B, double>) {
            return compare_int_double(a, b);
        } else if constexpr (std::same_as<A, double> && std::same_as<B, std::int64_t>) {
            return -compare_int_double(b, a);
        } else if constexpr (std::same_as<A, std::uint64_t> && std::same_as<B, double>) {
            return compare_uint_double(a, b);
        } else {
            return -compare_uint_double(b, a);
        }
    }, left, right);
}

bool numeric_less(const SchemaNumber& left, const SchemaNumber& right) noexcept {
    return numeric_compare(left, right) < 0;
}

bool enum_values_equal(const SchemaValue& left, const SchemaValue& right) noexcept {
    return std::visit([](const auto& a, const auto& b) noexcept -> bool {
        using A = std::remove_cvref_t<decltype(a)>;
        using B = std::remove_cvref_t<decltype(b)>;
        if constexpr (std::same_as<A, std::string> && std::same_as<B, std::string>) {
            return a == b;
        } else if constexpr (std::same_as<A, bool> && std::same_as<B, bool>) {
            return a == b;
        } else if constexpr (!std::same_as<A, std::string> && !std::same_as<A, bool> &&
                             !std::same_as<B, std::string> && !std::same_as<B, bool>) {
            return numeric_compare(SchemaNumber{a}, SchemaNumber{b}) == 0;
        } else {
            return false;
        }
    }, left, right);
}

bool finite_number(const SchemaNumber& number) {
    return std::visit([](auto value) { return std::isfinite(static_cast<long double>(value)); }, number);
}

ApiResult<void> check_schema(const Schema& schema, std::vector<const Schema*>& parents) {
    if (parents.size() >= 128 || std::find(parents.begin(), parents.end(), &schema) != parents.end()) {
        return std::unexpected(failure(ApiErrorCode::kInvalidSchema, "recursive or excessively nested inline schema"));
    }
    const auto invalid = [](std::string message) -> ApiResult<void> {
        return std::unexpected(failure(ApiErrorCode::kInvalidSchema, std::move(message)));
    };
    const bool any = schema.any_value;
    const bool numeric = !any && (schema.type == "integer" || schema.type == "number");
    const bool string = !any && schema.type == "string";
    const bool array = !any && schema.type == "array";
    const bool object = !any && schema.type == "object";
    if (any) {
        if (!schema.type.empty() || !schema.format.empty() || !schema.enum_values.empty()) {
            return invalid("any-value schema cannot declare an explicit type, format or enum");
        }
    } else if (!numeric && !string && !array && !object && schema.type != "boolean" && schema.type != "null") {
        return invalid("schema type is unsupported or empty");
    }
    if (auto checked = text_metadata(schema.format, ApiErrorCode::kInvalidSchema); !checked) return checked;
    if (auto checked = text_metadata(schema.description, ApiErrorCode::kInvalidSchema); !checked) return checked;
    if ((schema.minimum || schema.maximum) && !numeric) return invalid("numeric bounds require a numeric schema");
    if ((schema.minimum && !finite_number(*schema.minimum)) || (schema.maximum && !finite_number(*schema.maximum))) {
        return invalid("schema numeric bounds must be finite");
    }
    if (schema.minimum && schema.maximum && numeric_less(*schema.maximum, *schema.minimum)) {
        return invalid("schema minimum exceeds maximum");
    }
    if ((schema.min_length || schema.max_length) && !string) return invalid("length bounds require a string schema");
    if (schema.min_length && schema.max_length && *schema.min_length > *schema.max_length) {
        return invalid("schema minLength exceeds maxLength");
    }
    if ((schema.min_items || schema.max_items || schema.items) && !array) return invalid("items require an array schema");
    if (array && !schema.items) return invalid("array schema requires items");
    if (schema.min_items && schema.max_items && *schema.min_items > *schema.max_items) {
        return invalid("schema minItems exceeds maxItems");
    }
    if ((!schema.properties.empty() || !schema.required.empty() || schema.additional_properties ||
         schema.allow_additional_properties || schema.min_properties || schema.max_properties) && !object) {
        return invalid("properties require an object schema");
    }
    if (schema.min_properties && schema.max_properties && *schema.min_properties > *schema.max_properties) {
        return invalid("schema minProperties exceeds maxProperties");
    }
    std::set<std::string_view> required;
    for (const auto& name : schema.required) {
        if (!schema.properties.contains(name)) return invalid("required field is absent from properties: " + name);
        const auto [position, inserted] = required.insert(name);
        if (!inserted) return invalid("duplicate required field: " + std::string(*position));
    }
    for (std::size_t i = 0; i < schema.enum_values.size(); ++i) {
        const auto& value = schema.enum_values[i];
        auto checked = std::visit([&](const auto& entry) -> ApiResult<void> {
            using T = std::remove_cvref_t<decltype(entry)>;
            if constexpr (std::same_as<T, std::string>) {
                if (!string) return invalid("string enum value requires a string schema");
                if (auto valid = text_metadata(entry, ApiErrorCode::kInvalidSchema); !valid) return valid;
                struct Probe { std::string value; };
                const auto descriptor = reflect::make_field("enum", &Probe::value,
                    reflect::field_options<std::string>{.min_length = schema.min_length, .max_length = schema.max_length});
                if (auto valid = reflect::validate_field(descriptor, entry); !valid) return invalid(valid.error());
            } else if constexpr (std::same_as<T, bool>) {
                if (schema.type != "boolean") return invalid("boolean enum value requires a boolean schema");
            } else {
                if (!numeric || (schema.type == "integer" && std::same_as<T, double>)) {
                    return invalid("enum value does not match schema numeric type");
                }
                const SchemaNumber number{entry};
                if (!finite_number(number)) return invalid("enum number must be finite");
                if ((schema.minimum && numeric_less(number, *schema.minimum)) ||
                    (schema.maximum && numeric_less(*schema.maximum, number))) {
                    return invalid("enum value contradicts numeric bounds");
                }
            }
            return {};
        }, value);
        if (!checked) return checked;
        for (std::size_t j = 0; j < i; ++j) {
            if (enum_values_equal(value, schema.enum_values[j])) return invalid("duplicate schema enum value");
        }
    }
    parents.push_back(&schema);
    ApiResult<void> status;
    for (const auto& [name, property] : schema.properties) {
        if (auto checked = text_metadata(name, ApiErrorCode::kInvalidSchema); !checked) {
            status = std::unexpected(std::move(checked.error()));
            break;
        }
        if (auto checked = check_schema(property, parents); !checked) {
            status = std::unexpected(std::move(checked.error()));
            break;
        }
    }
    if (status && schema.items) status = check_schema(*schema.items, parents);
    if (status && schema.additional_properties) status = check_schema(*schema.additional_properties, parents);
    parents.pop_back();
    return status;
}

ApiResult<void> check_schema(const Schema& schema) {
    std::vector<const Schema*> parents;
    return check_schema(schema, parents);
}

template<class T>
json::result<void> member(Writer& writer, std::string_view name, const T& value) {
    if (auto written = writer.key(name); !written) return written;
    return writer.value(value);
}

json::result<void> write_number(Writer& writer, const SchemaNumber& number) {
    return std::visit([&](auto value) { return writer.number(value); }, number);
}

json::result<void> write_schema(Writer& writer, const Schema& schema) {
    if (auto written = writer.start_object(); !written) return written;
    if (schema.any_value) {
        if (!schema.nullable) {
            if (auto written = writer.key("type"); !written) return written;
            if (auto written = writer.start_array(); !written) return written;
            for (const std::string_view kind : {"boolean", "integer", "number", "string", "array", "object"}) {
                if (auto written = writer.string(kind); !written) return written;
            }
            if (auto written = writer.end_array(); !written) return written;
        }
        if (!schema.description.empty()) {
            if (auto written = member(writer, "description", schema.description); !written) return written;
        }
        return writer.end_object();
    }
    if (schema.nullable && schema.type != "null") {
        if (auto written = writer.key("type"); !written) return written;
        if (auto written = writer.start_array(); !written) return written;
        if (auto written = writer.string(schema.type); !written) return written;
        if (auto written = writer.string("null"); !written) return written;
        if (auto written = writer.end_array(); !written) return written;
    } else if (auto written = member(writer, "type", schema.type); !written) return written;
    if (!schema.format.empty()) {
        if (auto written = member(writer, "format", schema.format); !written) return written;
    }
    if (!schema.description.empty()) {
        if (auto written = member(writer, "description", schema.description); !written) return written;
    }
    if (schema.minimum) {
        if (auto written = writer.key("minimum"); !written) return written;
        if (auto written = write_number(writer, *schema.minimum); !written) return written;
    }
    if (schema.maximum) {
        if (auto written = writer.key("maximum"); !written) return written;
        if (auto written = write_number(writer, *schema.maximum); !written) return written;
    }
    const std::pair<std::string_view, const std::optional<std::size_t>*> counts[]{
        {"minLength", &schema.min_length}, {"maxLength", &schema.max_length},
        {"minItems", &schema.min_items}, {"maxItems", &schema.max_items},
        {"minProperties", &schema.min_properties}, {"maxProperties", &schema.max_properties}};
    for (const auto& [name, value] : counts) {
        if (*value) {
            if (auto written = member(writer, name, **value); !written) return written;
        }
    }
    if (!schema.enum_values.empty()) {
        if (auto written = writer.key("enum"); !written) return written;
        if (auto written = writer.start_array(); !written) return written;
        for (const auto& value : schema.enum_values) {
            if (auto written = std::visit([&](const auto& item) { return writer.value(item); }, value); !written) return written;
        }
        if (schema.nullable) {
            if (auto written = writer.null_value(); !written) return written;
        }
        if (auto written = writer.end_array(); !written) return written;
    }
    if (schema.type == "object") {
        if (!schema.properties.empty()) {
            if (auto written = writer.key("properties"); !written) return written;
            if (auto written = writer.start_object(); !written) return written;
            for (const auto& [name, property] : schema.properties) {
                if (auto written = writer.key(name); !written) return written;
                if (auto written = write_schema(writer, property); !written) return written;
            }
            if (auto written = writer.end_object(); !written) return written;
        }
        if (!schema.required.empty()) {
            auto required = schema.required;
            std::sort(required.begin(), required.end());
            if (auto written = member(writer, "required", required); !written) return written;
        }
        if (auto written = writer.key("additionalProperties"); !written) return written;
        if (schema.additional_properties) {
            if (auto written = write_schema(writer, *schema.additional_properties); !written) return written;
        } else if (auto written = writer.boolean(schema.allow_additional_properties); !written) return written;
    }
    if (schema.items) {
        if (auto written = writer.key("items"); !written) return written;
        if (auto written = write_schema(writer, *schema.items); !written) return written;
    }
    return writer.end_object();
}

std::string_view parameter_source_name(ParameterSource source) noexcept {
    switch (source) {
    case ParameterSource::path: return "path";
    case ParameterSource::query: return "query";
    case ParameterSource::header: return "header";
    case ParameterSource::cookie: return "cookie";
    default: return {};
    }
}

bool is_http_tchar(unsigned char ch) noexcept {
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
        return true;
    }
    switch (ch) {
    case '!': case '#': case '$': case '%': case '&': case '\'': case '*':
    case '+': case '-': case '.': case '^': case '_': case '`': case '|': case '~':
        return true;
    default:
        return false;
    }
}

bool valid_http_token(std::string_view name) noexcept {
    return !name.empty() &&
        std::all_of(name.begin(), name.end(), [](unsigned char ch) { return is_http_tchar(ch); });
}

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
    }
    return out;
}

std::string_view method_name(http::HttpMethod method) {
    switch (method) {
    case http::HttpMethod::GET: return "get";
    case http::HttpMethod::POST: return "post";
    case http::HttpMethod::HEAD: return "head";
    case http::HttpMethod::PUT: return "put";
    case http::HttpMethod::DELETE: return "delete";
    case http::HttpMethod::TRACE: return "trace";
    case http::HttpMethod::OPTIONS: return "options";
    case http::HttpMethod::PATCH: return "patch";
    default: return {};
    }
}

bool letter(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

bool digit(char ch) { return ch >= '0' && ch <= '9'; }

bool valid_parameter(std::string_view name) {
    if (name.empty() || (!letter(name.front()) && name.front() != '_')) return false;
    return std::all_of(name.begin(), name.end(), [](char ch) { return letter(ch) || digit(ch) || ch == '_'; });
}

bool next_path_segment(std::string_view path, std::size_t& begin, std::string_view& segment) noexcept {
    if (begin >= path.size()) return false;
    const auto end = path.find('/', begin);
    if (end == std::string_view::npos) {
        segment = path.substr(begin);
        begin = path.size();
    } else {
        segment = path.substr(begin, end - begin);
        begin = end + 1;
    }
    return true;
}

bool ambiguous_paths(std::string_view left, std::string_view right) noexcept {
    std::size_t left_pos = 1;
    std::size_t right_pos = 1;
    bool left_specific = false;
    bool right_specific = false;
    while (true) {
        std::string_view a;
        std::string_view b;
        const bool has_a = next_path_segment(left, left_pos, a);
        const bool has_b = next_path_segment(right, right_pos, b);
        if (has_a != has_b) return false;
        if (!has_a) return left_specific && right_specific;
        const bool a_param = a.starts_with(':');
        const bool b_param = b.starts_with(':');
        if (!a_param && !b_param && a != b) return false;
        left_specific |= !a_param && b_param;
        right_specific |= a_param && !b_param;
    }
}

Schema error_schema() {
    Schema schema;
    schema.type = "object";
    Schema text;
    text.type = "string";
    const auto [code, code_inserted] = schema.properties.emplace("code", text);
    const auto [message, message_inserted] = schema.properties.emplace("message", std::move(text));
    if (code_inserted && message_inserted) schema.required = {code->first, message->first};
    return schema;
}

json::result<void> write_content(Writer& writer, const Schema& schema) {
    if (auto written = writer.key("content"); !written) return written;
    if (auto written = writer.start_object(); !written) return written;
    if (auto written = writer.key("application/json"); !written) return written;
    if (auto written = writer.start_object(); !written) return written;
    if (auto written = writer.key("schema"); !written) return written;
    if (auto written = write_schema(writer, schema); !written) return written;
    if (auto written = writer.end_object(); !written) return written;
    return writer.end_object();
}

json::result<void> write_operation(Writer& writer, const EndpointSpec& endpoint) {
    const auto& operation = endpoint.operation;
    if (auto written = writer.start_object(); !written) return written;
    if (auto written = member(writer, "operationId", operation.id); !written) return written;
    if (!operation.summary.empty()) {
        if (auto written = member(writer, "summary", operation.summary); !written) return written;
    }
    if (!operation.description.empty()) {
        if (auto written = member(writer, "description", operation.description); !written) return written;
    }
    if (!operation.tags.empty()) {
        if (auto written = member(writer, "tags", operation.tags); !written) return written;
    }
    if (!endpoint.parameters.empty()) {
        std::vector<const Parameter*> parameters;
        for (const auto& parameter : endpoint.parameters) parameters.push_back(&parameter);
        std::sort(parameters.begin(), parameters.end(), [](const Parameter* left, const Parameter* right) {
            return std::tie(left->source, left->name) < std::tie(right->source, right->name);
        });
        if (auto written = writer.key("parameters"); !written) return written;
        if (auto written = writer.start_array(); !written) return written;
        for (const auto* parameter : parameters) {
            if (auto written = writer.start_object(); !written) return written;
            if (auto written = member(writer, "name", parameter->name); !written) return written;
            const std::string_view source = parameter_source_name(parameter->source);
            if (auto written = member(writer, "in", source); !written) return written;
            if (auto written = member(writer, "required", parameter->required); !written) return written;
            if (!parameter->description.empty()) {
                if (auto written = member(writer, "description", parameter->description); !written) return written;
            }
            if (auto written = writer.key("schema"); !written) return written;
            if (auto written = write_schema(writer, parameter->schema); !written) return written;
            if (auto written = writer.end_object(); !written) return written;
        }
        if (auto written = writer.end_array(); !written) return written;
    }
    if (endpoint.request_body) {
        if (auto written = writer.key("requestBody"); !written) return written;
        if (auto written = writer.start_object(); !written) return written;
        if (auto written = member(writer, "required", endpoint.body_required); !written) return written;
        if (auto written = write_content(writer, *endpoint.request_body); !written) return written;
        if (auto written = writer.end_object(); !written) return written;
    }
    std::map<int, std::string> responses;
    responses[500] = "Internal Server Error";
    responses[400] = "Bad Request";
    if (endpoint.request_body) responses[415] = "Unsupported Media Type";
    for (const auto& response : operation.errors) responses[response.status] = response.description;
    responses[operation.success_status] = operation.success_description;
    const auto error_body = error_schema();
    if (auto written = writer.key("responses"); !written) return written;
    if (auto written = writer.start_object(); !written) return written;
    for (const auto& [status, description] : responses) {
        if (auto written = writer.key(std::to_string(status)); !written) return written;
        if (auto written = writer.start_object(); !written) return written;
        if (auto written = member(writer, "description", description); !written) return written;
        if (endpoint.method != http::HttpMethod::HEAD) {
            if (status == operation.success_status) {
                if (endpoint.response_body && status != 204 && status != 205) {
                    if (auto written = write_content(writer, *endpoint.response_body); !written) return written;
                }
            } else if (auto written = write_content(writer, error_body); !written) return written;
        }
        if (auto written = writer.end_object(); !written) return written;
    }
    if (auto written = writer.end_object(); !written) return written;
    return writer.end_object();
}

json::result<void> write_document(Writer& writer, const ApiInfo& info,
                                const std::map<std::string, std::map<std::string, const EndpointSpec*>>& paths) {
    if (auto written = writer.start_object(); !written) return written;
    if (auto written = member(writer, "openapi", std::string_view("3.1.0")); !written) return written;
    if (auto written = writer.key("info"); !written) return written;
    if (auto written = writer.start_object(); !written) return written;
    if (auto written = member(writer, "title", info.title); !written) return written;
    if (auto written = member(writer, "version", info.version); !written) return written;
    if (!info.description.empty()) {
        if (auto written = member(writer, "description", info.description); !written) return written;
    }
    if (auto written = writer.end_object(); !written) return written;
    if (auto written = writer.key("paths"); !written) return written;
    if (auto written = writer.start_object(); !written) return written;
    for (const auto& [path, methods] : paths) {
        if (auto written = writer.key(path); !written) return written;
        if (auto written = writer.start_object(); !written) return written;
        for (const auto& [method, endpoint] : methods) {
            if (auto written = writer.key(method); !written) return written;
            if (auto written = write_operation(writer, *endpoint); !written) return written;
        }
        if (auto written = writer.end_object(); !written) return written;
    }
    if (auto written = writer.end_object(); !written) return written;
    if (auto written = writer.end_object(); !written) return written;
    return writer.finish();
}

} // namespace

ApiResult<std::string> schema_json(const Schema& schema) {
    if (auto checked = check_schema(schema); !checked) return std::unexpected(std::move(checked.error()));
    std::string output;
    Writer writer{[&](std::string_view fragment) -> json::result<void> {
        // append 没有独立的错误返回值；此处只需追加片段，显式忽略其引用返回值。
        (void)output.append(fragment);
        return {};
    }};
    if (auto written = write_schema(writer, schema); !written) {
        return std::unexpected(failure(ApiErrorCode::kEncodingError, std::move(written.error())));
    }
    if (auto written = writer.finish(); !written) {
        return std::unexpected(failure(ApiErrorCode::kEncodingError, std::move(written.error())));
    }
    return output;
}

ApiResult<PathInfo> inspect_path(std::string_view path) {
    if (path.empty() || path.front() != '/' || path.size() > 2048) {
        return std::unexpected(failure(ApiErrorCode::kInvalidPath, "path must start with '/' and contain at most 2048 bytes"));
    }
    if (path.size() > 1 && path.back() == '/') {
        return std::unexpected(failure(ApiErrorCode::kInvalidPath, "path contains a trailing empty segment"));
    }
    PathInfo result;
    if (path == "/") {
        result.openapi_path = result.shape = "/";
        return result;
    }
    std::size_t segment_pos = 1;
    std::string_view segment;
    while (next_path_segment(path, segment_pos, segment)) {
        if (segment.empty()) return std::unexpected(failure(ApiErrorCode::kInvalidPath, "path contains an empty segment"));
        result.openapi_path.push_back('/');
        result.shape.push_back('/');
        if (segment.front() == ':') {
            const auto name = segment.substr(1);
            if (!valid_parameter(name)) return std::unexpected(failure(ApiErrorCode::kInvalidPath, "invalid path parameter name: " + std::string(name)));
            if (std::find(result.parameters.begin(), result.parameters.end(), name) != result.parameters.end()) {
                return std::unexpected(failure(ApiErrorCode::kInvalidPath, "duplicate path parameter name: " + std::string(name)));
            }
            result.parameters.push_back(std::string(name));
            result.openapi_path.push_back('{');
            // 此处只需追加路径参数，显式忽略 append 返回的目标字符串引用。
            (void)result.openapi_path.append(name);
            result.openapi_path.push_back('}');
            (void)result.shape.append("{}");
        } else {
            if (segment == "." || segment == "..") {
                return std::unexpected(failure(ApiErrorCode::kInvalidPath, "path contains a URI dot segment"));
            }
            for (const auto ch : segment) {
                if (!letter(ch) && !digit(ch) && ch != '-' && ch != '_' && ch != '.' && ch != '~') {
                    return std::unexpected(failure(ApiErrorCode::kInvalidPath, "path literal segments must use unreserved ASCII characters"));
                }
            }
            // 此处只需追加字面路径段，显式忽略 append 返回的目标字符串引用。
            (void)result.openapi_path.append(segment);
            (void)result.shape.append(segment);
        }
    }
    return result;
}

namespace {

ApiResult<PathInfo> validate_single_endpoint(const EndpointSpec& endpoint) {
    if (method_name(endpoint.method).empty()) {
        return std::unexpected(failure(ApiErrorCode::kInvalidMetadata, "unsupported HTTP/1 REST method"));
    }
    auto path = inspect_path(endpoint.path);
    if (!path) return std::unexpected(std::move(path.error()));
    const auto& operation = endpoint.operation;
    if (operation.id.empty()) return std::unexpected(failure(ApiErrorCode::kInvalidMetadata, "operationId must not be empty"));
    for (const auto* value : {&operation.id, &operation.summary, &operation.description, &operation.success_description}) {
        if (auto checked = text_metadata(*value); !checked) return std::unexpected(std::move(checked.error()));
    }
    for (const auto& tag : operation.tags) {
        if (tag.empty()) return std::unexpected(failure(ApiErrorCode::kInvalidMetadata, "operation tag must not be empty"));
        if (auto checked = text_metadata(tag); !checked) return std::unexpected(std::move(checked.error()));
    }
    if (operation.success_status < 200 || operation.success_status > 299) {
        return std::unexpected(failure(ApiErrorCode::kInvalidMetadata, "success status must be a 2xx response"));
    }
    if ((operation.success_status == 204 || operation.success_status == 205) && endpoint.response_body) {
        return std::unexpected(failure(ApiErrorCode::kInvalidMetadata, "204 and 205 responses cannot declare a body"));
    }
    std::set<int> error_statuses;
    for (const auto& response : operation.errors) {
        if (response.status < 400 || response.status > 599) {
            return std::unexpected(failure(ApiErrorCode::kInvalidMetadata, "business error status must be 4xx or 5xx"));
        }
        const auto [position, inserted] = error_statuses.insert(response.status);
        if (!inserted) return std::unexpected(failure(ApiErrorCode::kInvalidMetadata, "duplicate business error status: " + std::to_string(*position)));
        if (auto checked = text_metadata(response.description); !checked) return std::unexpected(std::move(checked.error()));
    }
    std::set<std::pair<ParameterSource, std::string>> sources;
    std::set<std::string> fields;
    std::set<std::string> bound_paths;
    for (const auto& parameter : endpoint.parameters) {
        if (parameter_source_name(parameter.source).empty()) {
            return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "unknown parameter source"));
        }
        if (parameter.name.empty() || parameter.field_name.empty()) {
            return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "parameter and DTO field names must not be empty"));
        }
        if ((parameter.source == ParameterSource::header || parameter.source == ParameterSource::cookie) &&
            !valid_http_token(parameter.name)) {
            return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "header and cookie parameter names must be valid HTTP tokens"));
        }
        if (std::any_of(parameter.name.begin(), parameter.name.end(), [](unsigned char ch) {
                return ch < 0x20 || ch == 0x7f;
            })) {
            return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "parameter source names must not contain control characters"));
        }
        for (const auto* value : {&parameter.name, &parameter.field_name, &parameter.description}) {
            if (auto checked = text_metadata(*value); !checked) return std::unexpected(std::move(checked.error()));
        }
        const std::string source_key = parameter.source == ParameterSource::header
            ? ascii_lower(parameter.name)
            : parameter.name;
        const auto [source_position, source_inserted] = sources.emplace(parameter.source, source_key);
        if (!source_inserted) return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "duplicate parameter source: " + source_position->second));
        const auto [field_position, field_inserted] = fields.insert(parameter.field_name);
        if (!field_inserted) return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "DTO field has multiple parameter sources: " + *field_position));
        if (parameter.schema.type != "string" && parameter.schema.type != "boolean" &&
            parameter.schema.type != "integer" && parameter.schema.type != "number") {
            return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "path and query parameters must have scalar schemas"));
        }
        if (auto checked = check_schema(parameter.schema); !checked) return std::unexpected(std::move(checked.error()));
        if (parameter.source == ParameterSource::path) {
            if (!parameter.required || parameter.schema.nullable ||
                std::find(path->parameters.begin(), path->parameters.end(), parameter.name) == path->parameters.end()) {
                return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "path parameter must match the path and be required and non-nullable"));
            }
            const auto [position, inserted] = bound_paths.insert(parameter.name);
            if (!inserted) return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "duplicate path parameter: " + *position));
        }
    }
    if (bound_paths.size() != path->parameters.size()) {
        return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "every path parameter requires one binding"));
    }
    if (endpoint.body_required && !endpoint.request_body) {
        return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "body_required requires a request body schema"));
    }
    if (endpoint.request_body) {
        if (endpoint.method == http::HttpMethod::GET || endpoint.method == http::HttpMethod::HEAD) {
            return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "GET and HEAD request bodies are unsupported"));
        }
        if (endpoint.request_body->type != "object" || endpoint.request_body->nullable) {
            return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "request body must describe a non-nullable DTO object"));
        }
        if (auto checked = check_schema(*endpoint.request_body); !checked) return std::unexpected(std::move(checked.error()));
        for (const auto& field : fields) {
            if (endpoint.request_body->properties.contains(field)) {
                return std::unexpected(failure(ApiErrorCode::kInvalidBinding, "DTO field is bound both as a parameter and body property: " + field));
            }
        }
    }
    if (endpoint.response_body) {
        if (auto checked = check_schema(*endpoint.response_body); !checked) return std::unexpected(std::move(checked.error()));
    }
    return path;
}

ApiResult<void> check_endpoint_conflict(const EndpointSpec& endpoint,
                                        const PathInfo& path,
                                        const EndpointSpec& other,
                                        const PathInfo& other_path) {
    if (other_path.shape == path.shape && other.path != endpoint.path) {
        return std::unexpected(failure(ApiErrorCode::kRouteConflict, "same-shaped routes must use identical parameter names across all methods"));
    }
    if (other.path == endpoint.path && other.method == endpoint.method) {
        return std::unexpected(failure(ApiErrorCode::kRouteConflict, "HTTP method and path are already registered"));
    }
    if (!path.parameters.empty() && !other_path.parameters.empty() && ambiguous_paths(other.path, endpoint.path)) {
        return std::unexpected(failure(ApiErrorCode::kRouteConflict, "overlapping routes have incomparable literal segments"));
    }
    if (other.operation.id == endpoint.operation.id) {
        return std::unexpected(failure(ApiErrorCode::kDuplicateOperation, "operationId is already registered: " + endpoint.operation.id));
    }
    return {};
}

} // namespace

ApiResult<void> validate_endpoint(const EndpointSpec& endpoint, std::span<const EndpointSpec> existing) {
    auto path = validate_single_endpoint(endpoint);
    if (!path) return std::unexpected(std::move(path.error()));
    for (const auto& other : existing) {
        auto other_path = inspect_path(other.path);
        if (!other_path) return std::unexpected(std::move(other_path.error()));
        if (auto checked = check_endpoint_conflict(endpoint, *path, other, *other_path); !checked) {
            return checked;
        }
    }
    return {};
}

ApiResult<std::string> render_openapi(const ApiInfo& info, std::span<const EndpointSpec> endpoints) {
    if (info.title.empty() || info.version.empty()) {
        return std::unexpected(failure(ApiErrorCode::kInvalidMetadata, "API title and version must not be empty"));
    }
    for (const auto* value : {&info.title, &info.version, &info.description}) {
        if (auto checked = text_metadata(*value); !checked) return std::unexpected(std::move(checked.error()));
    }
    std::map<std::string, std::map<std::string, const EndpointSpec*>> paths;
    std::vector<PathInfo> inspected_paths;
    inspected_paths.reserve(endpoints.size());
    for (std::size_t i = 0; i < endpoints.size(); ++i) {
        const auto& endpoint = endpoints[i];
        auto path = validate_single_endpoint(endpoint);
        if (!path) return std::unexpected(std::move(path.error()));
        for (std::size_t j = 0; j < i; ++j) {
            if (auto checked = check_endpoint_conflict(endpoint, *path, endpoints[j], inspected_paths[j]); !checked) {
                return std::unexpected(std::move(checked.error()));
            }
        }
        const auto [position, inserted] = paths[path->openapi_path].emplace(std::string(method_name(endpoint.method)), &endpoint);
        if (!inserted) return std::unexpected(failure(ApiErrorCode::kRouteConflict, "duplicate document operation: " + position->first));
        inspected_paths.push_back(std::move(*path));
    }
    std::string output;
    Writer writer{[&](std::string_view fragment) -> json::result<void> {
        // append 没有独立的错误返回值；此处只需追加片段，显式忽略其引用返回值。
        (void)output.append(fragment);
        return {};
    }};
    if (auto written = write_document(writer, info, paths); !written) {
        return std::unexpected(failure(ApiErrorCode::kEncodingError, std::move(written.error())));
    }
    return output;
}

} // namespace galay::api
