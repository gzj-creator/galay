/**
 * @file binding.h
 * @brief 实现输入 DTO 的 path/query 绑定和 JSON 请求体解码。
 * @details 绑定使用 serde 反射描述符，同时生成运行时解码计划与 OpenAPI 参数 Schema；
 *          成员约束和静态描述符契约在注册及请求处理阶段分别校验。
 */

#ifndef GALAY_DOC_BINDING_H
#define GALAY_DOC_BINDING_H

#include <galay/cpp/galay-http/server/api_binding.h>
#if defined(__APPLE__) && defined(__MACH__)
#include <galay/thirdparty/fast_float/include/fast_float/fast_float.h>
#endif
#include "schema.h"
#include <serde/json/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <tuple>
#include <type_traits>

namespace galay::api {
namespace binding_detail {

inline ApiError invalid(std::string message) {
    return {ApiErrorCode::kInvalidBinding, std::move(message), 500};
}

inline ApiError bad_request(std::string message) {
    return {ApiErrorCode::kBadRequest, std::move(message), 400};
}

inline bool valid_name(std::string_view name) {
    return !name.empty() && simdjson::validate_utf8(name) &&
        std::none_of(name.begin(), name.end(), [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
}

inline bool is_valid_source(ParameterSource source) noexcept {
    return source == ParameterSource::path || source == ParameterSource::query ||
           source == ParameterSource::header || source == ParameterSource::cookie;
}

inline bool is_http_tchar(unsigned char ch) noexcept {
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

inline bool valid_http_token(std::string_view name) noexcept {
    return !name.empty() &&
        std::all_of(name.begin(), name.end(), [](unsigned char ch) { return is_http_tchar(ch); });
}

inline bool ascii_equals_ignore_case(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        const auto a = static_cast<unsigned char>(left[i]);
        const auto b = static_cast<unsigned char>(right[i]);
        const auto la = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a + ('a' - 'A')) : a;
        const auto lb = (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b + ('a' - 'A')) : b;
        if (la != lb) return false;
    }
    return true;
}

inline std::optional<std::string_view> find_cookie_value(std::string_view cookie_header,
                                                         std::string_view name) noexcept {
    std::size_t pos = 0;
    while (pos < cookie_header.size()) {
        const std::size_t semi = cookie_header.find(';', pos);
        std::string_view pair = (semi == std::string_view::npos)
            ? cookie_header.substr(pos)
            : cookie_header.substr(pos, semi - pos);
        pos = (semi == std::string_view::npos) ? cookie_header.size() : semi + 1;

        while (!pair.empty() && (pair.front() == ' ' || pair.front() == '\t')) pair.remove_prefix(1);
        while (!pair.empty() && (pair.back() == ' ' || pair.back() == '\t')) pair.remove_suffix(1);
        const std::size_t eq = pair.find('=');
        if (eq == std::string_view::npos) continue;

        std::string_view key = pair.substr(0, eq);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.remove_suffix(1);
        if (key != name) continue;

        std::string_view value = pair.substr(eq + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            value = value.substr(1, value.size() - 2);
        }
        return value;
    }
    return std::nullopt;
}

template<class T>
constexpr bool scalar() {
    using U = std::remove_cvref_t<T>;
    if constexpr (reflect::is_optional_v<U>) return scalar<typename reflect::is_optional<U>::value_type>();
    else return std::same_as<U, std::string> || std::is_integral_v<U> ||
        std::same_as<U, float> || std::same_as<U, double> || std::is_enum_v<U> ||
        std::same_as<U, common::date> || std::same_as<U, common::time> ||
        std::same_as<U, common::local_date_time> || std::same_as<U, common::offset_date_time>;
}

template<class Descriptor>
constexpr bool has_optional_wire_policy(const Descriptor& descriptor) noexcept {
    if constexpr (requires { descriptor.wire_policy; }) {
        return descriptor.wire_policy.optional;
    }
    return false;
}

template<class T>
ApiResult<T> decode_scalar(std::string_view text) {
    if (!simdjson::validate_utf8(text)) {
        return std::unexpected(bad_request("parameter is not valid UTF-8"));
    }
    if constexpr (reflect::is_optional_v<T>) {
        auto value = decode_scalar<typename reflect::is_optional<T>::value_type>(text);
        if (!value) return std::unexpected(std::move(value.error()));
        return T{std::move(*value)};
    } else if constexpr (std::same_as<T, std::string>) {
        return std::string(text);
    } else if constexpr (std::same_as<T, common::date>) {
        auto parsed = json::detail::parse_date_text(text);
        if (!parsed) return std::unexpected(bad_request(std::move(parsed.error())));
        return *parsed;
    } else if constexpr (std::same_as<T, common::time>) {
        auto parsed = json::detail::parse_time_prefix(text);
        if (!parsed || parsed->second != text.size()) {
            return std::unexpected(bad_request(parsed ? std::string("invalid JSON time") : std::move(parsed.error())));
        }
        return std::move(parsed->first);
    } else if constexpr (std::same_as<T, common::local_date_time>) {
        auto parsed = json::detail::parse_local_date_time_text(text);
        if (!parsed) return std::unexpected(bad_request(std::move(parsed.error())));
        return std::move(*parsed);
    } else if constexpr (std::same_as<T, common::offset_date_time>) {
        auto parsed = json::detail::parse_offset_date_time_text(text);
        if (!parsed) return std::unexpected(bad_request(std::move(parsed.error())));
        return std::move(*parsed);
    } else if constexpr (std::same_as<T, bool>) {
        if (text == "true") return true;
        if (text == "false") return false;
        return std::unexpected(bad_request("boolean parameter must be 'true' or 'false'"));
    } else if constexpr (std::is_enum_v<T>) {
        if constexpr (reflect::EnumReflectable<T>) {
            const auto descriptor = reflect::enum_descriptor_for<T>();
            if (descriptor.encoding == reflect::enum_encoding::string) {
                auto value = reflect::enum_from_string<T>(text);
                if (!value) return std::unexpected(bad_request(std::move(value.error())));
                return *value;
            }
        }
        auto underlying = decode_scalar<std::underlying_type_t<T>>(text);
        if (!underlying) return std::unexpected(std::move(underlying.error()));
        const auto value = static_cast<T>(*underlying);
        if (auto checked = reflect::validate_enum(value); !checked) {
            return std::unexpected(bad_request(std::move(checked.error())));
        }
        return value;
    } else if constexpr (std::is_integral_v<T> || std::same_as<T, float> || std::same_as<T, double>) {
        if (text.empty()) return std::unexpected(bad_request("numeric parameter is empty"));
        using Parsed = std::conditional_t<std::is_integral_v<T>,
            std::conditional_t<std::is_signed_v<T>, std::int64_t, std::uint64_t>, T>;
        Parsed value{};
        const std::from_chars_result converted = [&] {
#if defined(__APPLE__) && defined(__MACH__)
            if constexpr (std::is_floating_point_v<T>) {
                const auto result = fast_float::from_chars(text.data(), text.data() + text.size(), value);
                return std::from_chars_result{result.ptr, result.ec};
            } else {
                return std::from_chars(text.data(), text.data() + text.size(), value);
            }
#else
            return std::from_chars(text.data(), text.data() + text.size(), value);
#endif
        }();
        if (converted.ec == std::errc::result_out_of_range) {
            return std::unexpected(bad_request("numeric parameter is outside the field's range"));
        }
        if (converted.ec != std::errc{} || converted.ptr != text.data() + text.size()) {
            return std::unexpected(bad_request("numeric parameter must be consumed completely"));
        }
        if constexpr (std::is_floating_point_v<T>) {
            if (!std::isfinite(value)) return std::unexpected(bad_request("numeric parameter must be finite"));
        } else {
            if (value < static_cast<Parsed>(std::numeric_limits<T>::min()) ||
                value > static_cast<Parsed>(std::numeric_limits<T>::max())) {
                return std::unexpected(bad_request("numeric parameter is outside the field's range"));
            }
        }
        return static_cast<T>(value);
    } else {
        return std::unexpected(invalid("path/query field is not a supported scalar"));
    }
}

inline ApiResult<void> validate_raw_text(std::string_view field_name,
                                         std::string_view raw_text,
                                         const json::FieldPolicy& policy) {
    const std::string_view effective = (raw_text.empty() && policy.empty_object) ? std::string_view{"{}"} : raw_text;
    auto parsed = json::parse_borrowed(effective, json::ParseOptions{});
    if (!parsed) {
        return std::unexpected(bad_request("default for field '" + std::string(field_name) + "': " + parsed.error()));
    }
    if (policy.reject_null && parsed->is_null()) {
        return std::unexpected(bad_request("default for field '" + std::string(field_name) + "': null is not allowed"));
    }
    if (policy.object_only && !parsed->is_object()) {
        return std::unexpected(bad_request("default for field '" + std::string(field_name) + "': expected JSON object"));
    }
    if (policy.array_only && !parsed->is_array()) {
        return std::unexpected(bad_request("default for field '" + std::string(field_name) + "': expected JSON array"));
    }
    return {};
}

template<class Value>
ApiResult<void> validate_raw_default(std::string_view field_name,
                                     const Value& value,
                                     const json::FieldPolicy& policy) {
    using T = std::remove_cvref_t<Value>;
    if constexpr (reflect::is_optional_v<T>) {
        if (!value.has_value()) {
            return {};
        }
        return validate_raw_default(field_name, *value, policy);
    } else if constexpr (std::same_as<T, std::string>) {
        return validate_raw_text(field_name, value, policy);
    } else if constexpr (std::same_as<T, json::RawValue>) {
        return validate_raw_text(field_name, value.text, policy);
    } else if constexpr (requires(const T& v) { typename T::value_type; v.begin(); v.end(); }) {
        for (const auto& element : value) {
            if (auto checked = validate_raw_default(field_name, element, policy); !checked) {
                return checked;
            }
        }
        return {};
    } else {
        return {};
    }
}

template<class Descriptor, class Value>
ApiResult<void> validate_member(const Descriptor& descriptor, const Value& value, bool retained_default) {
    if (auto checked = reflect::validate_field(descriptor, value); !checked) {
        return std::unexpected(bad_request("field '" + std::string(descriptor.name) + "': " + checked.error()));
    }
    if (retained_default) {
        if constexpr (requires { descriptor.wire_policy; }) {
            if (descriptor.wire_policy.raw) {
                return validate_raw_default(descriptor.name, value, descriptor.wire_policy);
            }
        }
        // 默认值仍可能含有嵌套枚举、非有限数值或无效 UTF-8，因此也必须验证 JSON 编码。
        const auto encoded = json::serialize(value);
        if (!encoded) {
            return std::unexpected(bad_request("default for field '" + std::string(descriptor.name) + "': " + encoded.error()));
        }
    }
    return {};
}

inline bool json_media_type(std::string_view type) {
    // HeaderPair 会把重复的普通请求头合并为逗号分隔值；多个 Content-Type 无法
    // 唯一确定请求体的媒体类型，因此不能按 JSON 处理。
    if (type.find(',') != std::string_view::npos) return false;
    type = type.substr(0, type.find(';'));
    while (!type.empty() && (type.front() == ' ' || type.front() == '\t')) type.remove_prefix(1);
    while (!type.empty() && (type.back() == ' ' || type.back() == '\t')) type.remove_suffix(1);
    constexpr std::string_view expected = "application/json";
    if (type.size() != expected.size()) return false;
    for (std::size_t i = 0; i < type.size(); ++i) {
        const auto ch = static_cast<unsigned char>(type[i]);
        const auto lower = ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
        if (lower != static_cast<unsigned char>(expected[i])) return false;
    }
    return true;
}

inline Schema strict_body(Schema schema) {
    if (schema.type == "object" && !schema.additional_properties && !schema.preserve_additional_properties) {
        schema.allow_additional_properties = false;
    }
    for (auto& [name, property] : schema.properties) property = strict_body(std::move(property));
    if (schema.items) schema.items = std::make_shared<Schema>(strict_body(*schema.items));
    if (schema.additional_properties) {
        schema.additional_properties = std::make_shared<Schema>(strict_body(*schema.additional_properties));
    }
    return schema;
}

template<class Input>
ApiResult<void> stable_descriptors(const Input& input) {
    if (auto checked = validate_contract(input); !checked) {
        return std::unexpected(invalid(std::move(checked.error().message)));
    }
    return {};
}

template<class Input>
ApiResult<void> unique_members() {
    const auto descriptors = reflect::static_fields<Input>();
    ApiResult<void> status;
    std::size_t first_index = 0;
    const auto compare_one = [&](const auto& first) {
        std::size_t second_index = 0;
        std::apply([&](const auto&... second) {
            ([&] {
                if constexpr (requires { first.pointer == second.pointer; }) {
                    if (status && second_index < first_index && first.pointer == second.pointer) {
                        status = std::unexpected(invalid("a DTO member is reflected more than once"));
                    }
                }
                ++second_index;
            }(), ...);
        }, descriptors);
        ++first_index;
    };
    std::apply([&](const auto&... first) { (compare_one(first), ...); }, descriptors);
    return status;
}

} // namespace binding_detail

template<class Input>
template<auto Member>
InputBinding<Input>& InputBinding<Input>::path(std::string name) {
    return add<Member>(ParameterSource::path, std::move(name));
}

template<class Input>
template<auto Member>
InputBinding<Input>& InputBinding<Input>::query(std::string name) {
    return add<Member>(ParameterSource::query, std::move(name));
}

template<class Input>
template<auto Member>
InputBinding<Input>& InputBinding<Input>::header(std::string name) {
    return add<Member>(ParameterSource::header, std::move(name));
}

template<class Input>
template<auto Member>
InputBinding<Input>& InputBinding<Input>::cookie(std::string name) {
    return add<Member>(ParameterSource::cookie, std::move(name));
}

template<class Input>
template<auto Member>
InputBinding<Input>& InputBinding<Input>::add(ParameterSource source, std::string name) {
    if (error_) return *this;
    try {
        if (!binding_detail::is_valid_source(source)) {
            error_ = binding_detail::invalid("unknown parameter source");
        } else if (!binding_detail::valid_name(name)) {
            error_ = binding_detail::invalid("parameter name must be nonempty UTF-8 without control characters");
        } else if ((source == ParameterSource::header || source == ParameterSource::cookie) &&
                   !binding_detail::valid_http_token(name)) {
            error_ = binding_detail::invalid("header and cookie parameter names must be valid HTTP tokens");
        } else if constexpr (!reflect::StaticReflectable<Input> ||
                             !std::is_member_object_pointer_v<decltype(Member)> ||
                             !requires(Input& input) { input.*Member; }) {
            error_ = binding_detail::invalid("parameter must refer to a static input DTO member");
        } else {
            bool found = false;
            const auto descriptors = reflect::static_fields<Input>();
            std::apply([&](const auto&... descriptor) {
                ([&] {
                    if constexpr (requires { descriptor.pointer == Member; }) {
                        if (descriptor.pointer != Member) return;
                        if (found) {
                            error_ = binding_detail::invalid("a DTO member is reflected more than once");
                            return;
                        }
                        found = true;
                        using Value = std::remove_cvref_t<decltype(descriptor.get(std::declval<Input&>()))>;
                        if constexpr (!binding_detail::scalar<Value>() ||
                                      !std::is_assignable_v<decltype(descriptor.get(std::declval<Input&>())), Value>) {
                            error_ = binding_detail::invalid("path/query member must be an assignable scalar");
                        } else {
                            const std::string field_name(descriptor.name);
                            for (const auto& previous : members_) {
                                const bool same_source = previous.source == source &&
                                    (source == ParameterSource::header
                                         ? binding_detail::ascii_equals_ignore_case(previous.name, name)
                                         : previous.name == name);
                                if (previous.field_name == field_name || same_source) {
                                    error_ = binding_detail::invalid("duplicate DTO member or parameter source");
                                    return;
                                }
                            }
                            const bool optional_param =
                                reflect::is_optional_v<Value> || binding_detail::has_optional_wire_policy(descriptor);
                            if (source == ParameterSource::path && optional_param) {
                                error_ = binding_detail::invalid("path parameters cannot be optional");
                                return;
                            }
                            if constexpr (requires { descriptor.wire_policy; }) {
                                if (descriptor.wire_policy.raw || descriptor.wire_policy.presence_object ||
                                    descriptor.wire_policy.object_only || descriptor.wire_policy.array_only) {
                                    error_ = binding_detail::invalid("textual parameters cannot use JSON container/raw wire_policy");
                                    return;
                                }
                            }
                            members_.push_back(MemberBinding{
                                source, name, field_name,
                                [descriptor, source, name, field_name, optional_param]() -> ApiResult<Parameter> {
                                    auto schema = schema_for_field(descriptor, SchemaUse::input);
                                    if (!schema) return std::unexpected(std::move(schema.error()));
                                    // 文本参数没有 null token；optional 表示参数可以缺省，而不是可传 null。
                                    schema->nullable = false;
                                    return Parameter{source, name, field_name, schema->description,
                                        source == ParameterSource::path || !optional_param, std::move(*schema)};
                                },
                                [descriptor, name, optional_param](
                                    Input& input, std::optional<std::string_view> text) -> ApiResult<void> {
                                    if (!text) {
                                        if (optional_param) {
                                            return binding_detail::validate_member(descriptor, descriptor.get(input), true);
                                        }
                                        return std::unexpected(binding_detail::bad_request("missing parameter '" + name + "'"));
                                    }
                                    auto value = binding_detail::decode_scalar<Value>(*text);
                                    if (!value) {
                                        value.error().message = "parameter '" + name + "': " + value.error().message;
                                        return std::unexpected(std::move(value.error()));
                                    }
                                    if (auto checked = binding_detail::validate_member(descriptor, *value, false); !checked) return checked;
                                    descriptor.get(input) = std::move(*value);
                                    return {};
                                }});
                        }
                    }
                }(), ...);
            }, descriptors);
            if (!found) error_ = binding_detail::invalid("parameter member is absent from the static serde contract");
        }
    } catch (const std::exception& e) {
        error_ = binding_detail::invalid(e.what());
    } catch (...) {
        error_ = binding_detail::invalid("unknown exception while adding parameter binding");
    }
    return *this;
}

template<class Input>
ApiResult<BindingPlan<Input>> InputBinding<Input>::prepare(http::HttpMethod method, std::string_view path) const {
    if (error_) return std::unexpected(*error_);
    try {
        switch (method) {
        case http::HttpMethod::GET: case http::HttpMethod::POST: case http::HttpMethod::HEAD:
        case http::HttpMethod::PUT: case http::HttpMethod::DELETE: case http::HttpMethod::PATCH:
        case http::HttpMethod::OPTIONS: case http::HttpMethod::TRACE: break;
        default: return std::unexpected(binding_detail::invalid("unsupported HTTP method for input binding"));
        }
        const auto inspected = inspect_path(path);
        if (!inspected) return std::unexpected(inspected.error());
        if constexpr (!std::is_default_constructible_v<Input> ||
                      (!std::same_as<Input, NoInput> && !reflect::StaticReflectable<Input>)) {
            return std::unexpected(binding_detail::invalid("input must be a default-constructible static DTO or NoInput"));
        } else {
            BindingPlan<Input> plan;
            std::vector<std::string> path_names;
            for (const auto& member : members_) {
                if (!binding_detail::is_valid_source(member.source)) {
                    return std::unexpected(binding_detail::invalid("unknown parameter source"));
                }
                auto parameter = member.describe();
                if (!parameter) return std::unexpected(std::move(parameter.error()));
                if (member.source == ParameterSource::path) path_names.push_back(member.name);
                plan.parameters.push_back(std::move(*parameter));
            }
            auto expected_names = inspected->parameters;
            std::sort(expected_names.begin(), expected_names.end());
            std::sort(path_names.begin(), path_names.end());
            if (expected_names != path_names) return std::unexpected(binding_detail::invalid("path parameters must each have exactly one matching member source"));

            if constexpr (reflect::StaticReflectable<Input>) {
                const Input probe{};
                if (auto checked = binding_detail::stable_descriptors(probe); !checked) {
                    return std::unexpected(std::move(checked.error()));
                }
                if (auto checked = binding_detail::unique_members<Input>(); !checked) {
                    return std::unexpected(std::move(checked.error()));
                }
                auto schema = schema_for<Input>(SchemaUse::input);
                if (!schema) return std::unexpected(std::move(schema.error()));
                for (const auto& member : members_) {
                    if (schema->properties.erase(member.field_name) != 1) {
                        return std::unexpected(binding_detail::invalid("bound member is missing from the input schema"));
                    }
                    const auto removed = std::erase(schema->required, member.field_name);
                    if (removed > 1) return std::unexpected(binding_detail::invalid("duplicate required member in the input schema"));
                }
                if (!schema->properties.empty()) {
                    if (method == http::HttpMethod::GET || method == http::HttpMethod::HEAD) {
                        return std::unexpected(binding_detail::invalid("GET/HEAD do not support remaining JSON body fields"));
                    }
                    plan.body_required = !schema->required.empty();
                    plan.body_schema = binding_detail::strict_body(std::move(*schema));
                }
            }

            auto runtime_members = members_;
            for (auto& member : runtime_members) member.describe = {};
            plan.decode = [members = std::move(runtime_members),
                           has_body = plan.body_schema.has_value(),
                           required = plan.body_required](http::HttpRequest& request) -> ApiResult<Input> {
                try {
                    ApiResult<Input> result(std::in_place);
                    auto status = [&](Input& input) -> ApiResult<void> {
                        if constexpr (reflect::StaticReflectable<Input>) {
                            if (auto checked = binding_detail::stable_descriptors(input); !checked) {
                                return std::unexpected(std::move(checked.error()));
                            }
                        }
                        if (!has_body && !request.body_str().empty()) {
                            return std::unexpected(binding_detail::bad_request("this endpoint does not accept a request body"));
                        }
                        for (const auto& member : members) {
                            std::optional<std::string_view> text;
                            if (member.source == ParameterSource::path) {
                                const auto& parameters = request.route_params();
                                if (const auto* found = parameters.find(member.name); found != nullptr) {
                                    text = *found;
                                }
                            } else if (member.source == ParameterSource::query) {
                                const auto& parameters = request.header().args();
                                if (const auto* found = parameters.find(member.name); found != nullptr) {
                                    text = *found;
                                }
                            } else if (member.source == ParameterSource::header) {
                                if (const auto* found = request.header().header_pairs().get_value_ptr(member.name);
                                    found != nullptr) {
                                    text = *found;
                                }
                            } else if (member.source == ParameterSource::cookie) {
                                if (const auto* cookie_hdr = request.header().header_pairs().get_value_ptr("Cookie");
                                    cookie_hdr != nullptr) {
                                    text = binding_detail::find_cookie_value(*cookie_hdr, member.name);
                                }
                            } else return std::unexpected(binding_detail::invalid("unknown parameter source"));
                            if (auto decoded = member.decode(input, text); !decoded) return std::unexpected(std::move(decoded.error()));
                        }
                        if constexpr (reflect::StaticReflectable<Input>) {
                            if (has_body) {
                                const bool absent = request.body_str().empty();
                                if (absent && required) return std::unexpected(binding_detail::bad_request("required JSON body is missing"));
                                if (!absent) {
                                    const auto* type = request.header().header_pairs().get_value_ptr("Content-Type");
                                    if (!type || !binding_detail::json_media_type(*type)) {
                                        return std::unexpected(ApiError{ApiErrorCode::kUnsupportedMediaType,
                                            "request body requires Content-Type application/json", 415});
                                    }
                                }
                                const json::ParseOptions options{.unknown_fields = json::UnknownFieldPolicy::reject};
                                std::optional<json::Json> parsed_body;
                                if (!absent) {
                                    auto body = json::parse_borrowed(std::string_view(request.body_str()), options);
                                    if (!body) return std::unexpected(binding_detail::bad_request(std::move(body.error())));
                                    parsed_body.emplace(std::move(*body));
                                }
                                const json::Json& body_ref = absent ? json::empty_object() : *parsed_body;
                                // 复用 serde 的静态字段索引，先排除文本参数，再标记 JSON 中出现的字段。
                                constexpr auto& names = json::detail::staticFieldNames<Input>;
                                std::array<bool, names.size()> bound{};
                                const auto slot_for = [&](std::string_view key) {
                                    return json::detail::staticFieldLookup<Input>.find(key, names);
                                };
                                for (const auto& member : members) {
                                    const auto slot = slot_for(member.field_name);
                                    if (slot == names.size()) {
                                        return std::unexpected(binding_detail::invalid("bound member is absent from the static serde contract"));
                                    }
                                    bound[slot] = true;
                                }
                                const auto unbound = [&](const auto& descriptor) {
                                    const auto slot = slot_for(descriptor.name);
                                    return slot < names.size() && !bound[slot];
                                };
                                constexpr auto fields = reflect::static_fields<Input>();
                                if (members.empty()) {
                                    if (auto decoded = json::decode_fields_into(body_ref, input, json::detail::AllFields{}, options); !decoded) {
                                        return std::unexpected(binding_detail::bad_request(std::move(decoded.error())));
                                    }
                                } else {
                                    // 文本参数已写入 input，serde 解码请求体前会重新读取实例描述符。
                                    if constexpr (schema_detail::HasInstanceReflectFields<Input>) {
                                        if (!schema_detail::same_fields(fields, reflect::fields(input))) {
                                            return std::unexpected(binding_detail::invalid(
                                                "text parameters changed the input DTO's field descriptors"));
                                        }
                                    }
                                    if (auto decoded = json::decode_fields_into(body_ref, input, unbound, options); !decoded) {
                                        return std::unexpected(binding_detail::bad_request(std::move(decoded.error())));
                                    }
                                }
                                // 解码已拒绝重复键、未知字段和缺失的必填字段，只有部分请求体会保留默认值。
                                if (body_ref.size() + members.size() < names.size()) {
                                    auto marked = body_ref.for_each_member([&](std::string_view key, const json::Json&) -> json::result<void> {
                                        const auto slot = slot_for(key);
                                        if (slot == names.size()) return std::unexpected("unknown JSON field '" + std::string(key) + "'");
                                        bound[slot] = true;
                                        return {};
                                    });
                                    if (!marked) return std::unexpected(binding_detail::bad_request(std::move(marked.error())));
                                    ApiResult<void> defaults;
                                    // 请求值可能改变实例描述符，校验默认值只使用注册时的静态契约。
                                    const auto validate_default = [&](const auto& descriptor) {
                                        if (defaults && unbound(descriptor)) {
                                            defaults = binding_detail::validate_member(descriptor, descriptor.get(input), true);
                                        }
                                    };
                                    std::apply([&](const auto&... field) { (validate_default(field), ...); }, fields);
                                    if (!defaults) return std::unexpected(std::move(defaults.error()));
                                }
                            }
                            if (auto checked = binding_detail::stable_descriptors(input); !checked) {
                                return std::unexpected(std::move(checked.error()));
                            }
                        }
                        return {};
                    }(*result);
                    if (!status) {
                        result = std::unexpected(std::move(status.error()));
                    }
                    return result;
                } catch (const std::exception& e) {
                    return std::unexpected(ApiError{ApiErrorCode::kServerError, e.what(), 500});
                } catch (...) {
                    return std::unexpected(ApiError{ApiErrorCode::kServerError,
                        "unknown exception while decoding request", 500});
                }
            };
            return plan;
        }
    } catch (const std::exception& e) {
        return std::unexpected(binding_detail::invalid(e.what()));
    } catch (...) {
        return std::unexpected(binding_detail::invalid("unknown exception while preparing input binding"));
    }
}

} // namespace galay::api

#endif
