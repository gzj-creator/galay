#include <galay/cpp/galay-doc/binding.h>
#include <serde/reflect/reflect_macros.hpp>

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace fixture {

enum class Mode : std::uint8_t { active = 1, disabled = 2 };
constexpr auto reflect_enum(std::type_identity<Mode>) {
    return reflect::enum_descriptor<Mode, 2>{reflect::enum_encoding::string,
        {{{Mode::active, "active"}, {Mode::disabled, "disabled"}}}};
}
enum class Code : std::uint64_t { one = 1, maximum = UINT64_MAX };
constexpr auto reflect_enum(std::type_identity<Code>) {
    return reflect::enum_descriptor<Code, 2>{reflect::enum_encoding::underlying,
        {{{Code::one, "one"}, {Code::maximum, "maximum"}}}};
}
enum class Flag : bool { off = false, on = true };
constexpr auto reflect_enum(std::type_identity<Flag>) {
    return reflect::enum_descriptor<Flag, 2>{reflect::enum_encoding::underlying,
        {{{Flag::off, "off"}, {Flag::on, "on"}}}};
}

struct Scalars {
    std::uint64_t id{};
    std::int8_t small{};
    double ratio{};
    bool enabled{};
    std::string text;
    Mode mode = Mode::active;
    Code code = Code::one;
    Flag flag = Flag::off;
    std::optional<int> retries = 3;
};
#define SCALAR_FIELDS(X) \
    X(id, "external-id") X(small) X(ratio) X(enabled) \
    X(text, "text", (reflect::field_options<std::string>{.min_length = 1, .max_length = 3})) \
    X(mode) X(code) X(flag) \
    X(retries, "retries", (reflect::field_options<std::optional<int>>{.minimum = 0, .maximum = 5}))
REFLECT_FIELDS(Scalars, SCALAR_FIELDS)
#undef SCALAR_FIELDS

struct Nested { std::string name; };
#define NESTED_FIELDS(X) X(name)
REFLECT_FIELDS(Nested, NESTED_FIELDS)
#undef NESTED_FIELDS
struct Mixed {
    int id{};
    std::optional<bool> verbose = true;
    std::string title;
    Nested nested;
    std::optional<int> retries = 3;
    int hidden{};
};
#define MIXED_FIELDS(X) \
    X(id, "user-id") X(verbose) \
    X(title, "display-title", (reflect::field_options<std::string>{.min_length = 1})) \
    X(nested) X(retries, "retries", (reflect::field_options<std::optional<int>>{.minimum = 0, .maximum = 5}))
REFLECT_FIELDS(Mixed, MIXED_FIELDS)
#undef MIXED_FIELDS
struct OptionalOnly { std::optional<int> count = 3; };
#define OPTIONAL_FIELDS(X) X(count, "count", (reflect::field_options<std::optional<int>>{.minimum = 0, .maximum = 5}))
REFLECT_FIELDS(OptionalOnly, OPTIONAL_FIELDS)
#undef OPTIONAL_FIELDS
struct DynamicDefault {
    static inline int initial_count = 9;
    std::optional<int> count = initial_count;
};
#define DYNAMIC_DEFAULT_FIELDS(X) X(count, "count", (reflect::field_options<std::optional<int>>{.maximum = 5}))
REFLECT_FIELDS(DynamicDefault, DYNAMIC_DEFAULT_FIELDS)
#undef DYNAMIC_DEFAULT_FIELDS
struct PartialDefaults {
    std::optional<std::string> label = "default";
    std::optional<int> page = 1;
    double ratio = std::numeric_limits<double>::infinity();
    std::optional<std::vector<Mode>> modes = std::vector{static_cast<Mode>(0)};
};
constexpr auto reflect_fields(std::type_identity<PartialDefaults>) {
    return std::make_tuple(
        json::make_field("title", &PartialDefaults::label),
        json::make_field("page", &PartialDefaults::page),
        json::make_field("ratio", &PartialDefaults::ratio, json::FieldPolicy{.optional = true}),
        json::make_field("modes", &PartialDefaults::modes));
}
struct Complex { std::vector<int> values; };
#define COMPLEX_FIELDS(X) X(values)
REFLECT_FIELDS(Complex, COMPLEX_FIELDS)
#undef COMPLEX_FIELDS
struct Other { int id{}; };
struct BadMetadata { int value{}; };
#define BAD_METADATA_FIELDS(X) X(value, "value", (reflect::field_options<int>{.minimum = 5, .maximum = 1}))
REFLECT_FIELDS(BadMetadata, BAD_METADATA_FIELDS)
#undef BAD_METADATA_FIELDS
struct Empty {};
REFLECT_EMPTY(Empty)
struct AliasMembers { int value{}; };
#define ALIAS_FIELDS(X) X(value, "first") X(value, "second")
REFLECT_FIELDS(AliasMembers, ALIAS_FIELDS)
#undef ALIAS_FIELDS
struct Character { char32_t value{}; };
struct HeaderAndCookie {
    std::string request_id;
    std::optional<int> tenant_id;
    std::string session_token;
    std::optional<std::string> theme;
};
#define HEADER_COOKIE_FIELDS(X) X(request_id) X(tenant_id) X(session_token) X(theme)
REFLECT_FIELDS(HeaderAndCookie, HEADER_COOKIE_FIELDS)
#undef HEADER_COOKIE_FIELDS
#define CHARACTER_FIELDS(X) X(value)
REFLECT_FIELDS(Character, CHARACTER_FIELDS)
#undef CHARACTER_FIELDS
struct Unstable {
    int value{};
    int other{};
    std::optional<int> count = 1;
};
inline int descriptor_change = 0;
constexpr auto reflect_fields(std::type_identity<Unstable>) {
    return std::tuple{reflect::make_field("value", &Unstable::value,
        reflect::field_options<int>{.minimum = 0}),
        reflect::make_field("count", &Unstable::count,
            reflect::field_options<std::optional<int>>{.maximum = 5})};
}
inline auto reflect_fields(const Unstable& input) {
    return std::tuple{reflect::make_field(descriptor_change == 1 ? "other-name" : "value",
        descriptor_change == 2 ? &Unstable::other : &Unstable::value,
        reflect::field_options<int>{.minimum = descriptor_change == 3 ? 5 : 0}),
        reflect::make_field("count", &Unstable::count,
            reflect::field_options<std::optional<int>>{.maximum = input.value == 8 ? 0 : 5})};
}

struct RawDisengagedOptionalDto {
    std::optional<std::string> opt_obj;
    std::optional<std::string> opt_arr;
    std::optional<std::string> opt_non_null;
    std::optional<std::vector<std::string>> opt_vec_obj;
    std::optional<std::vector<std::string>> opt_vec_non_null;
};
constexpr auto reflect_fields(std::type_identity<RawDisengagedOptionalDto>) {
    return std::make_tuple(
        json::make_field("opt_obj", &RawDisengagedOptionalDto::opt_obj,
            json::FieldPolicy{.raw = true, .object_only = true, .reject_null = true}),
        json::make_field("opt_arr", &RawDisengagedOptionalDto::opt_arr,
            json::FieldPolicy{.raw = true, .array_only = true, .reject_null = true}),
        json::make_field("opt_non_null", &RawDisengagedOptionalDto::opt_non_null,
            json::FieldPolicy{.raw = true, .reject_null = true}),
        json::make_field("opt_vec_obj", &RawDisengagedOptionalDto::opt_vec_obj,
            json::FieldPolicy{.raw = true, .object_only = true, .reject_null = true}),
        json::make_field("opt_vec_non_null", &RawDisengagedOptionalDto::opt_vec_non_null,
            json::FieldPolicy{.raw = true, .reject_null = true}));
}

struct RawStringObjDefault {
    static inline std::string initial = "not-json";
    std::string payload = initial;
};
constexpr auto reflect_fields(std::type_identity<RawStringObjDefault>) {
    return std::make_tuple(json::make_field("payload", &RawStringObjDefault::payload,
        json::FieldPolicy{.raw = true, .optional = true, .object_only = true}));
}

struct RawValueArrDefault {
    static inline std::string initial = "{}";
    json::RawValue payload{initial};
};
constexpr auto reflect_fields(std::type_identity<RawValueArrDefault>) {
    return std::make_tuple(json::make_field("payload", &RawValueArrDefault::payload,
        json::FieldPolicy{.raw = true, .optional = true, .array_only = true}));
}

struct RawOptRejectNullDefault {
    static inline std::optional<std::string> initial = std::string("null");
    std::optional<std::string> payload = initial;
};
constexpr auto reflect_fields(std::type_identity<RawOptRejectNullDefault>) {
    return std::make_tuple(json::make_field("payload", &RawOptRejectNullDefault::payload,
        json::FieldPolicy{.raw = true, .reject_null = true}));
}

struct RawEmptyObjectOk {
    std::string payload;
    json::RawValue raw_val{""};
};
constexpr auto reflect_fields(std::type_identity<RawEmptyObjectOk>) {
    return std::make_tuple(
        json::make_field("payload", &RawEmptyObjectOk::payload,
            json::FieldPolicy{.raw = true, .optional = true, .object_only = true, .empty_object = true}),
        json::make_field("raw_val", &RawEmptyObjectOk::raw_val,
            json::FieldPolicy{.raw = true, .optional = true, .object_only = true, .empty_object = true}));
}

struct RawEmptyObjectArrConflict {
    std::string payload;
};
constexpr auto reflect_fields(std::type_identity<RawEmptyObjectArrConflict>) {
    return std::make_tuple(json::make_field("payload", &RawEmptyObjectArrConflict::payload,
        json::FieldPolicy{.raw = true, .optional = true, .array_only = true, .empty_object = true}));
}

struct RawVectorDefaults {
    static inline std::vector<std::string> initial_strs = {"{}", "not-json"};
    static inline std::vector<json::RawValue> initial_raws = {json::RawValue{"{}"}};
    std::vector<std::string> strs = initial_strs;
    std::vector<json::RawValue> raws = initial_raws;
};
constexpr auto reflect_fields(std::type_identity<RawVectorDefaults>) {
    return std::make_tuple(
        json::make_field("strs", &RawVectorDefaults::strs,
            json::FieldPolicy{.raw = true, .optional = true, .object_only = true}),
        json::make_field("raws", &RawVectorDefaults::raws,
            json::FieldPolicy{.raw = true, .optional = true, .object_only = true}));
}

struct ThrowingInputDto {
    static inline bool throw_on_construct = false;
    int value = 1;
    ThrowingInputDto() {
        if (throw_on_construct) {
            throw std::runtime_error("input ctor failed");
        }
    }
};
constexpr auto reflect_fields(std::type_identity<ThrowingInputDto>) {
    return std::make_tuple(reflect::make_field("value", &ThrowingInputDto::value));
}
inline auto reflect_fields(const ThrowingInputDto&) {
    return std::make_tuple(reflect::make_field("value", &ThrowingInputDto::value));
}

inline bool g_throw_add_fields = false;
struct ThrowingAddDto {
    int value = 1;
};
constexpr auto reflect_fields(std::type_identity<ThrowingAddDto>) {
    if consteval {
        return std::make_tuple(reflect::make_field("value", &ThrowingAddDto::value));
    } else {
        if (g_throw_add_fields) {
            throw std::runtime_error("add static_fields failed");
        }
        return std::make_tuple(reflect::make_field("value", &ThrowingAddDto::value));
    }
}

} // namespace fixture

namespace {

using namespace galay::api;
using namespace galay::http;

void require(bool condition, std::string_view message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

template<class T>
void rejected(const ApiResult<T>& result, ApiErrorCode code, std::string_view message) {
    if (result || result.error().code != code) {
        std::cerr << "expected " << api_error_name(code) << ", actual "
                  << (result ? "success" : api_error_name(result.error().code)) << '\n';
        if (!result) std::cerr << result.error().message << '\n';
    }
    require(!result && result.error().code == code, message);
}

HttpRequest request(std::string body = {}, std::string content_type = "application/json") {
    HttpRequest result;
    result.header().method() = HttpMethod::POST;
    result.header().version() = HttpVersion::HttpVersion_1_1;
    if (!content_type.empty()) {
        require(result.header().header_pairs().add_header_pair("Content-Type", content_type) == kNoError,
                "set content type");
    }
    result.set_body_str(std::move(body));
    return result;
}

void test_scalars() {
    using fixture::Scalars;
    auto binding = InputBinding<Scalars>{};
    binding.path<&Scalars::id>("id").query<&Scalars::small>("small")
        .query<&Scalars::ratio>("ratio").query<&Scalars::enabled>("enabled")
        .query<&Scalars::text>("text").query<&Scalars::mode>("mode")
        .query<&Scalars::code>("code").query<&Scalars::flag>("flag")
        .query<&Scalars::retries>("retries");
    auto plan = binding.prepare(HttpMethod::GET, "/items/:id");
    require(plan.has_value(), "prepare all scalar inputs");
    require(!plan->body_schema && plan->parameters.size() == 9, "no scalar body");
    require(plan->parameters[0].field_name == "external-id", "member pointer finds renamed field");
    require(plan->parameters[0].required && !plan->parameters[8].required, "parameter required rules");
    require(plan->parameters[7].schema.type == "boolean", "bool enum schema");

    auto req = request({}, {});
    req.set_route_params(galay::http::RouteParams{{"id", "18446744073709551615"}});
    req.header().args() = {{"small", "-128"}, {"ratio", "1.25"}, {"enabled", "true"},
        {"text", "\xE4\xBD\xA0\xE5\xA5\xBD"}, {"mode", "disabled"},
        {"code", "18446744073709551615"}, {"flag", "false"}};
    const auto decoded = plan->decode(req);
    require(decoded && decoded->id == UINT64_MAX && decoded->small == -128 && decoded->ratio == 1.25,
            "full uint64 and signed boundaries");
    require(decoded->mode == fixture::Mode::disabled && decoded->code == fixture::Code::maximum &&
            decoded->flag == fixture::Flag::off && decoded->retries == 3, "enum codec and optional default");

    for (const auto& [key, value] : std::vector<std::pair<std::string, std::string>>{
            {"small", "128"}, {"small", "-129"}, {"small", "3tail"}, {"small", " 3"},
            {"ratio", "1.2tail"}, {"ratio", "1e999"}, {"ratio", "1e-999"},
            {"ratio", " 1.25"}, {"ratio", "+1.25"}, {"ratio", "0x1.2p3"},
            {"ratio", "nan"}, {"ratio", "inf"},
            {"enabled", "TRUE"}, {"enabled", "1"}, {"enabled", ""},
            {"text", ""}, {"text", "four"}, {"text", "\xFF"}, {"text", "\xED\xA0\x80"},
            {"mode", "1"}, {"mode", "unknown"}, {"code", "2"}, {"code", "-1"},
            {"flag", "0"}, {"retries", "6"}, {"retries", "null"}, {"retries", ""}}) {
        auto invalid = req.clone();
        invalid.header().args()[key] = value;
        rejected(plan->decode(invalid), ApiErrorCode::kBadRequest, "bad scalar must fail");
    }
    for (const auto value : {"18446744073709551616", "-1", "1x", "", "+1"}) {
        auto invalid = req.clone();
        invalid.set_route_params(galay::http::RouteParams{{"id", value}});
        rejected(plan->decode(invalid), ApiErrorCode::kBadRequest, "invalid path integer");
    }
    auto missing = req.clone();
    missing.set_route_params(galay::http::RouteParams{});
    rejected(plan->decode(missing), ApiErrorCode::kBadRequest, "missing path parameter");
    missing = req.clone();
    require(missing.header().args().erase("small") == 1, "erase mandatory query");
    rejected(plan->decode(missing), ApiErrorCode::kBadRequest, "missing mandatory query");
    auto unexpected_body = req.clone();
    unexpected_body.set_body_str(std::string("{}"));
    rejected(plan->decode(unexpected_body), ApiErrorCode::kBadRequest, "body rejected when no body schema");
}

void test_mixed_body() {
    using fixture::Mixed;
    auto binding = InputBinding<Mixed>{};
    binding.path<&Mixed::id>("id").query<&Mixed::verbose>("verbose");
    auto plan = binding.prepare(HttpMethod::POST, "/items/:id");
    require(plan && plan->body_schema && plan->body_required, "mixed required body");
    require(!plan->body_schema->properties.contains("user-id") &&
            !plan->body_schema->properties.contains("verbose") &&
            plan->body_schema->properties.contains("display-title"), "only remaining fields in schema");
    auto req = request(R"({"display-title":"Ada","nested":{"name":"inner"}})",
                       "Application/JSON; charset=utf-8");
    req.set_route_params(galay::http::RouteParams{{"id", "7"}});
    auto decoded = plan->decode(req);
    require(decoded && decoded->id == 7 && decoded->verbose == true && decoded->title == "Ada" &&
            decoded->nested.name == "inner" && decoded->retries == 3, "mixed body does not repeat query/path");
    req.set_body_str(std::string(R"({"display-title":"Ada","nested":{"name":"inner"},"retries":null})"));
    decoded = plan->decode(req);
    require(decoded && !decoded->retries, "explicit optional null clears default");

    for (const auto body : {"", "{", "null", "[]", "{}",
            R"({"display-title":null,"nested":{"name":"inner"}})",
            R"({"display-title":"","nested":{"name":"inner"}})",
            R"({"display-title":"Ada","nested":{"name":"inner"},"user-id":7})",
            R"({"display-title":"Ada","nested":{"name":"inner"},"verbose":true})",
            R"({"display-title":"Ada","nested":{"name":"inner","unknown":1}})",
            R"({"display-title":"Ada","nested":{"name":"inner"},"unknown":1})",
            R"({"display-title":"Ada","display-title":"Bob","nested":{"name":"inner"}})",
            R"({"display-title":"Ada","nested":{"name":"inner"},"retries":6})"}) {
        auto invalid = req.clone();
        invalid.set_body_str(std::string(body));
        rejected(plan->decode(invalid), ApiErrorCode::kBadRequest, "invalid/unknown body rejected");
    }
    for (const auto type : {"", "text/plain", "application/jsonp", "application/problem+json"}) {
        auto invalid = req.clone();
        require(invalid.header().header_pairs().remove_header_pair("Content-Type") == kNoError, "remove type");
        if (!std::string_view(type).empty()) {
            require(invalid.header().header_pairs().add_header_pair("Content-Type", type) == kNoError, "set type");
        }
        rejected(plan->decode(invalid), ApiErrorCode::kUnsupportedMediaType, "JSON content type required");
    }
    auto repeated_type = req.clone();
    require(repeated_type.header().header_pairs().add_header_pair("Content-Type", "text/plain") == kNoError,
            "append repeated content type");
    rejected(plan->decode(repeated_type), ApiErrorCode::kUnsupportedMediaType,
             "repeated content type is rejected rather than partially accepted");
}

void test_optional_defaults() {
    auto query = InputBinding<fixture::OptionalOnly>{};
    query.query<&fixture::OptionalOnly::count>("count");
    auto query_plan = query.prepare(HttpMethod::GET, "/optional");
    require(query_plan.has_value(), "prepare optional query");
    auto absent = request({}, {});
    auto decoded = query_plan->decode(absent);
    require(decoded && decoded->count == 3, "missing query retains default");
    auto body_plan = InputBinding<fixture::OptionalOnly>{}.prepare(HttpMethod::POST, "/optional");
    require(body_plan && !body_plan->body_required, "all optional body is not required");
    decoded = body_plan->decode(absent);
    require(decoded && decoded->count == 3, "missing optional body retains default");

    using fixture::DynamicDefault;
    auto dynamic = InputBinding<DynamicDefault>{};
    dynamic.query<&DynamicDefault::count>("count");
    auto dynamic_query = dynamic.prepare(HttpMethod::GET, "/dynamic");
    auto dynamic_body = InputBinding<DynamicDefault>{}.prepare(HttpMethod::POST, "/dynamic");
    require(dynamic_query && dynamic_body, "prepare optional fields with invalid default");
    rejected(dynamic_query->decode(absent), ApiErrorCode::kBadRequest, "invalid missing-query default rejected");
    rejected(dynamic_body->decode(absent), ApiErrorCode::kBadRequest, "invalid missing-body default rejected");
    DynamicDefault::initial_count = 4;
    const auto from_query = dynamic_query->decode(absent);
    const auto from_body = dynamic_body->decode(absent);
    require(from_query && from_query->count == 4, "query validates the current default");
    require(from_body && from_body->count == 4, "body validates the current default");

    auto valid = InputBinding<DynamicDefault>{};
    valid.query<&DynamicDefault::count>("count");
    auto valid_plan = valid.prepare(HttpMethod::GET, "/dynamic");
    require(valid_plan.has_value(), "prepare query with valid default");
    DynamicDefault::initial_count = 9;
    rejected(valid_plan->decode(absent), ApiErrorCode::kBadRequest, "query rejects newly invalid default");
    auto explicit_value = request({}, {});
    explicit_value.header().args() = {{"count", "2"}};
    const auto supplied = valid_plan->decode(explicit_value);
    require(supplied && supplied->count == 2, "explicit query replaces invalid default");

    using fixture::PartialDefaults;
    auto mixed = InputBinding<PartialDefaults>{};
    mixed.query<&PartialDefaults::page>("p");
    const auto partial = mixed.prepare(HttpMethod::POST, "/partial");
    require(partial && !partial->body_required, "prepare optional mixed fields");
    auto missing_ratio = request(R"({"modes":null,"title":"new"})");
    rejected(partial->decode(missing_ratio), ApiErrorCode::kBadRequest, "invalid wire-optional default rejected");
    auto missing_modes = request(R"({"ratio":0.5})");
    rejected(partial->decode(missing_modes), ApiErrorCode::kBadRequest, "invalid nested enum default rejected");
    auto some_fields = request(R"({"modes":null,"ratio":0.5})");
    some_fields.header().args() = {{"p", "2"}};
    const auto some = partial->decode(some_fields);
    require(some && !some->modes && some->ratio == 0.5 && some->page == 2 && some->label == "default",
            "out-of-order body values replace invalid defaults and preserve omitted fields");
    auto all_fields = request(R"({"modes":["active"],"title":"new","ratio":1})");
    const auto all = partial->decode(all_fields);
    require(all && all->modes && *all->modes == std::vector{fixture::Mode::active} &&
            all->label == "new" && all->page == 1 && all->ratio == 1, "complete body with omitted query");
}

void test_prepare_errors() {
    using fixture::Mixed;
    auto duplicate = InputBinding<Mixed>{};
    duplicate.path<&Mixed::id>("id").query<&Mixed::id>("id-query");
    rejected(duplicate.prepare(HttpMethod::POST, "/:id"), ApiErrorCode::kInvalidBinding, "duplicate member source");
    auto duplicate_query = InputBinding<Mixed>{};
    duplicate_query.query<&Mixed::id>("q").query<&Mixed::verbose>("q");
    rejected(duplicate_query.prepare(HttpMethod::POST, "/"), ApiErrorCode::kInvalidBinding, "duplicate query key");
    auto missing = InputBinding<Mixed>{};
    rejected(missing.prepare(HttpMethod::POST, "/:id"), ApiErrorCode::kInvalidBinding, "unmapped path");
    missing.path<&Mixed::id>("other");
    rejected(missing.prepare(HttpMethod::POST, "/:id"), ApiErrorCode::kInvalidBinding, "wrong path mapping");
    auto hidden = InputBinding<Mixed>{};
    hidden.query<&Mixed::hidden>("hidden");
    rejected(hidden.prepare(HttpMethod::POST, "/"), ApiErrorCode::kInvalidBinding, "unregistered member");
    auto wrong_owner = InputBinding<Mixed>{};
    wrong_owner.query<&fixture::Other::id>("id");
    rejected(wrong_owner.prepare(HttpMethod::POST, "/"), ApiErrorCode::kInvalidBinding, "member from wrong DTO");
    auto complex = InputBinding<fixture::Complex>{};
    complex.query<&fixture::Complex::values>("values");
    rejected(complex.prepare(HttpMethod::GET, "/"), ApiErrorCode::kInvalidBinding, "query container unsupported");
    auto optional_path = InputBinding<fixture::OptionalOnly>{};
    optional_path.path<&fixture::OptionalOnly::count>("count");
    rejected(optional_path.prepare(HttpMethod::GET, "/:count"), ApiErrorCode::kInvalidBinding, "optional path unsupported");
    for (const auto name : {"", "bad\nname", "\xFF"}) {
        auto bad = InputBinding<Mixed>{};
        bad.query<&Mixed::id>(name);
        rejected(bad.prepare(HttpMethod::POST, "/"), ApiErrorCode::kInvalidBinding, "invalid source name");
    }
    for (const auto method : {HttpMethod::GET, HttpMethod::HEAD}) {
        auto body = InputBinding<fixture::OptionalOnly>{}.prepare(method, "/");
        rejected(body, ApiErrorCode::kInvalidBinding, "GET/HEAD cannot have remaining body fields");
    }
    auto bad_metadata = InputBinding<fixture::BadMetadata>{}.prepare(HttpMethod::POST, "/");
    require(!bad_metadata, "invalid field metadata rejected in prepare");
    rejected(InputBinding<fixture::AliasMembers>{}.prepare(HttpMethod::POST, "/"),
             ApiErrorCode::kInvalidBinding, "same member reflected under distinct body names");
    auto scalar_input = InputBinding<int>{}.prepare(HttpMethod::POST, "/");
    require(!scalar_input, "input must be a static DTO or NoInput");
    auto no_input = InputBinding<NoInput>{}.prepare(HttpMethod::GET, "/health");
    auto empty = InputBinding<fixture::Empty>{}.prepare(HttpMethod::GET, "/empty");
    require(no_input && empty && !no_input->body_schema && !empty->body_schema, "empty inputs have no body");
    auto unexpected = request("{}", {});
    rejected(no_input->decode(unexpected), ApiErrorCode::kBadRequest, "NoInput rejects unexpected body");
    rejected(empty->decode(unexpected), ApiErrorCode::kBadRequest, "empty DTO rejects unexpected body");
}

void test_descriptor_stability() {
    static_assert(reflect::StaticReflectable<fixture::Unstable>);
    fixture::descriptor_change = 0;
    const auto stable = InputBinding<fixture::Unstable>{}.prepare(HttpMethod::POST, "/stable");
    require(stable.has_value(), "matching public static/runtime field descriptors accepted");
    auto req = request(R"({"value":7})");
    require(stable->decode(req).has_value(), "stable descriptor body decoded");
    auto changed = request(R"({"value":8})");
    rejected(stable->decode(changed), ApiErrorCode::kInvalidBinding,
             "decoded values must not change the descriptor used for omitted defaults");
    auto mixed = InputBinding<fixture::Unstable>{};
    mixed.query<&fixture::Unstable::value>("value");
    auto mixed_plan = mixed.prepare(HttpMethod::POST, "/mixed");
    require(mixed_plan.has_value(), "prepare mixed descriptor contract");
    auto changed_query = request("{}");
    changed_query.header().args() = {{"value", "8"}};
    rejected(mixed_plan->decode(changed_query), ApiErrorCode::kInvalidBinding,
             "query values must not change the descriptor used during body decoding");
    for (int change = 1; change <= 3; ++change) {
        fixture::descriptor_change = change;
        rejected(InputBinding<fixture::Unstable>{}.prepare(HttpMethod::POST, "/stable"),
                 ApiErrorCode::kInvalidBinding, "runtime name/pointer/options divergence rejected at prepare");
        rejected(stable->decode(req), ApiErrorCode::kInvalidBinding,
                 "contract changing after prepare rejected before binding");
    }
    fixture::descriptor_change = 0;
}

void test_character_integer_codec() {
    auto binding = InputBinding<fixture::Character>{};
    binding.query<&fixture::Character::value>("value");
    const auto plan = binding.prepare(HttpMethod::GET, "/character");
    require(plan.has_value(), "character integer uses serde numeric codec");
    auto req = request({}, {});
    req.header().args() = {{"value", "4294967295"}};
    const auto decoded = plan->decode(req);
    require(decoded && decoded->value == std::numeric_limits<char32_t>::max(), "character integer full range");
    req.header().args()["value"] = "4294967296";
    rejected(plan->decode(req), ApiErrorCode::kBadRequest, "character integer overflow rejected");
}

void test_header_and_cookie_binding() {
    auto binding = InputBinding<fixture::HeaderAndCookie>{};
    binding.header<&fixture::HeaderAndCookie::request_id>("X-Request-Id")
        .header<&fixture::HeaderAndCookie::tenant_id>("X-Tenant-Id")
        .cookie<&fixture::HeaderAndCookie::session_token>("session")
        .cookie<&fixture::HeaderAndCookie::theme>("theme");
    const auto plan = binding.prepare(HttpMethod::GET, "/whoami");
    require(plan.has_value() && plan->parameters.size() == 4, "header and cookie parameters prepared");
    require(plan->parameters[0].source == ParameterSource::header && plan->parameters[0].required,
            "required header parameter metadata");
    require(plan->parameters[1].source == ParameterSource::header && !plan->parameters[1].required,
            "optional header parameter metadata");
    require(plan->parameters[2].source == ParameterSource::cookie && plan->parameters[2].required,
            "required cookie parameter metadata");
    require(plan->parameters[3].source == ParameterSource::cookie && !plan->parameters[3].required,
            "optional cookie parameter metadata");

    auto req = request({}, {});
    req.header().header_pairs().add_header_pair("x-request-id", "req-99");
    req.header().header_pairs().add_header_pair("X-Tenant-Id", "42");
    req.header().header_pairs().add_header_pair("Cookie", "other=1; session=\"tok-77\"; theme=dark");
    const auto decoded = plan->decode(req);
    require(decoded && decoded->request_id == "req-99" &&
            decoded->tenant_id == 42 &&
            decoded->session_token == "tok-77" &&
            decoded->theme == "dark",
            "case-insensitive header and RFC 6265 cookie decoding");

    auto missing_opt = request({}, {});
    missing_opt.header().header_pairs().add_header_pair("X-Request-Id", "req-100");
    missing_opt.header().header_pairs().add_header_pair("cookie", "session=plain-tok");
    const auto decoded_opt = plan->decode(missing_opt);
    require(decoded_opt && decoded_opt->request_id == "req-100" &&
            !decoded_opt->tenant_id.has_value() &&
            decoded_opt->session_token == "plain-tok" &&
            !decoded_opt->theme.has_value(),
            "optional header and cookie may be omitted");

    auto missing_cookie = request({}, {});
    missing_cookie.header().header_pairs().add_header_pair("X-Request-Id", "req-101");
    missing_cookie.header().header_pairs().add_header_pair("Cookie", "other=1");
    rejected(plan->decode(missing_cookie), ApiErrorCode::kBadRequest, "missing required cookie rejected");

    auto missing_header = request({}, {});
    missing_header.header().header_pairs().add_header_pair("Cookie", "session=ok");
    rejected(plan->decode(missing_header), ApiErrorCode::kBadRequest, "missing required header rejected");

    auto dup_hdr = InputBinding<fixture::HeaderAndCookie>{};
    dup_hdr.header<&fixture::HeaderAndCookie::request_id>("X-Request-Id")
        .header<&fixture::HeaderAndCookie::session_token>("x-request-id");
    rejected(dup_hdr.prepare(HttpMethod::GET, "/dup"), ApiErrorCode::kInvalidBinding,
             "case-insensitive duplicate header name rejected");

    auto bad_hdr = InputBinding<fixture::HeaderAndCookie>{};
    bad_hdr.header<&fixture::HeaderAndCookie::request_id>("Bad:Header");
    rejected(bad_hdr.prepare(HttpMethod::GET, "/bad-hdr"), ApiErrorCode::kInvalidBinding,
             "invalid header token rejected");

    auto bad_cookie = InputBinding<fixture::HeaderAndCookie>{};
    bad_cookie.cookie<&fixture::HeaderAndCookie::session_token>("bad;cookie");
    rejected(bad_cookie.prepare(HttpMethod::GET, "/bad-cookie"), ApiErrorCode::kInvalidBinding,
             "invalid cookie token rejected");
}

void test_raw_wire_policy_defaults() {
    auto absent = request({}, {});

    // (a) Disengaged std::optional raw fields are valid omitted defaults regardless of object_only/array_only/reject_null
    const auto disengaged_plan = InputBinding<fixture::RawDisengagedOptionalDto>{}.prepare(HttpMethod::POST, "/raw-opt");
    require(disengaged_plan && !disengaged_plan->body_required, "prepare disengaged optional raw DTO");
    const auto disengaged = disengaged_plan->decode(absent);
    require(disengaged && !disengaged->opt_obj && !disengaged->opt_arr && !disengaged->opt_non_null &&
            !disengaged->opt_vec_obj && !disengaged->opt_vec_non_null,
            "DOC-008 disengaged optional raw fields decode cleanly when omitted");

    // (b) Invalid JSON or policy-violating defaults fail on omission and succeed when explicitly provided
    const auto obj_plan = InputBinding<fixture::RawStringObjDefault>{}.prepare(HttpMethod::POST, "/raw-obj");
    require(obj_plan.has_value(), "prepare raw string object_only DTO");
    fixture::RawStringObjDefault::initial = "not-json";
    rejected(obj_plan->decode(absent), ApiErrorCode::kBadRequest, "DOC-008 invalid raw JSON default rejected");
    fixture::RawStringObjDefault::initial = "[1,2]";
    rejected(obj_plan->decode(absent), ApiErrorCode::kBadRequest, "DOC-008 array default violating object_only rejected");
    auto explicit_obj = request(R"({"payload":{"ok":true}})");
    const auto provided_obj = obj_plan->decode(explicit_obj);
    require(provided_obj && provided_obj->payload == R"({"ok":true})",
            "DOC-008 explicit valid object body overrides invalid raw default");
    fixture::RawStringObjDefault::initial = R"({"default":1})";
    const auto valid_obj = obj_plan->decode(absent);
    require(valid_obj && valid_obj->payload == R"({"default":1})", "DOC-008 valid raw object default accepted");

    const auto arr_plan = InputBinding<fixture::RawValueArrDefault>{}.prepare(HttpMethod::POST, "/raw-arr");
    require(arr_plan.has_value(), "prepare RawValue array_only DTO");
    fixture::RawValueArrDefault::initial = "{}";
    rejected(arr_plan->decode(absent), ApiErrorCode::kBadRequest, "DOC-008 object default violating array_only rejected");
    fixture::RawValueArrDefault::initial = "{unclosed";
    rejected(arr_plan->decode(absent), ApiErrorCode::kBadRequest, "DOC-008 malformed RawValue default rejected");
    auto explicit_arr = request(R"({"payload":[1,2]})");
    const auto provided_arr = arr_plan->decode(explicit_arr);
    require(provided_arr && provided_arr->payload.text == "[1,2]",
            "DOC-008 explicit valid array body overrides invalid RawValue default");
    fixture::RawValueArrDefault::initial = "[7]";
    require(arr_plan->decode(absent).has_value(), "DOC-008 valid RawValue array default accepted");

    const auto rn_plan = InputBinding<fixture::RawOptRejectNullDefault>{}.prepare(HttpMethod::POST, "/raw-rn");
    require(rn_plan.has_value(), "prepare engaged optional raw reject_null DTO");
    fixture::RawOptRejectNullDefault::initial = std::string("null");
    rejected(rn_plan->decode(absent), ApiErrorCode::kBadRequest, "DOC-008 engaged optional 'null' violating reject_null rejected");
    fixture::RawOptRejectNullDefault::initial = std::string("bad");
    rejected(rn_plan->decode(absent), ApiErrorCode::kBadRequest, "DOC-008 engaged optional invalid JSON rejected");
    auto explicit_rn = request(R"({"payload":42})");
    const auto provided_rn = rn_plan->decode(explicit_rn);
    require(provided_rn && provided_rn->payload == "42", "DOC-008 explicit non-null raw value overrides invalid default");
    fixture::RawOptRejectNullDefault::initial = std::nullopt;
    require(rn_plan->decode(absent).has_value(), "DOC-008 disengaged optional with reject_null accepted");

    // (c) empty_object semantics on empty string / RawValue
    const auto empty_ok_plan = InputBinding<fixture::RawEmptyObjectOk>{}.prepare(HttpMethod::POST, "/raw-empty-ok");
    require(empty_ok_plan.has_value() && empty_ok_plan->decode(absent).has_value(),
            "DOC-008 empty string with empty_object + object_only validates as {}");
    const auto empty_arr_plan = InputBinding<fixture::RawEmptyObjectArrConflict>{}.prepare(HttpMethod::POST, "/raw-empty-arr");
    require(empty_arr_plan.has_value(), "prepare empty_object + array_only DTO");
    rejected(empty_arr_plan->decode(absent), ApiErrorCode::kBadRequest,
             "DOC-008 empty string with empty_object + array_only fails array check");

    // (d) std::vector<std::string> and std::vector<json::RawValue> element raw / object_only validation
    const auto vec_plan = InputBinding<fixture::RawVectorDefaults>{}.prepare(HttpMethod::POST, "/raw-vec");
    require(vec_plan.has_value(), "prepare raw vector defaults DTO");
    fixture::RawVectorDefaults::initial_strs = {"{}", "not-json"};
    fixture::RawVectorDefaults::initial_raws = {json::RawValue{"{}"}};
    rejected(vec_plan->decode(absent), ApiErrorCode::kBadRequest, "DOC-008 raw vector with malformed element rejected");
    fixture::RawVectorDefaults::initial_strs = {"{}", "123"};
    rejected(vec_plan->decode(absent), ApiErrorCode::kBadRequest, "DOC-008 raw vector string element violating object_only rejected");
    fixture::RawVectorDefaults::initial_strs = {"{}"};
    fixture::RawVectorDefaults::initial_raws = {json::RawValue{"123"}};
    rejected(vec_plan->decode(absent), ApiErrorCode::kBadRequest, "DOC-008 raw vector RawValue element violating object_only rejected");
    fixture::RawVectorDefaults::initial_strs = {"{}", R"({"a":1})"};
    fixture::RawVectorDefaults::initial_raws = {json::RawValue{R"({"b":2})"}};
    require(vec_plan->decode(absent).has_value(), "DOC-008 raw vector with all valid object elements accepted");
}

void test_exception_boundaries() {
    fixture::g_throw_add_fields = true;
    auto add_binding = InputBinding<fixture::ThrowingAddDto>{};
    add_binding.query<&fixture::ThrowingAddDto::value>("v");
    fixture::g_throw_add_fields = false;
    const auto add_res = add_binding.prepare(HttpMethod::GET, "/throw-add");
    rejected(add_res, ApiErrorCode::kInvalidBinding, "DOC-004 InputBinding::add catches exception and stores error_");
    require(add_res.error().status == 500, "DOC-004 add exception status is 500");

    fixture::ThrowingInputDto::throw_on_construct = true;
    const auto prep_err = InputBinding<fixture::ThrowingInputDto>{}.prepare(HttpMethod::POST, "/throw");
    fixture::ThrowingInputDto::throw_on_construct = false;
    rejected(prep_err, ApiErrorCode::kInvalidBinding, "DOC-004 InputBinding::prepare catches probe ctor exception");
    require(prep_err.error().status == 500, "DOC-004 prepare exception status is 500");

    const auto plan = InputBinding<fixture::ThrowingInputDto>{}.prepare(HttpMethod::POST, "/throw");
    require(plan.has_value(), "prepare ThrowingInputDto when ctor succeeds");
    auto req = request(R"({"value":5})");
    fixture::ThrowingInputDto::throw_on_construct = true;
    const auto decode_err = plan->decode(req);
    fixture::ThrowingInputDto::throw_on_construct = false;
    rejected(decode_err, ApiErrorCode::kServerError, "DOC-004 BindingPlan::decode catches runtime ctor exception");
    require(decode_err.error().status == 500, "DOC-004 decode exception status is 500");
}

} // namespace

int main() {
    test_scalars();
    test_mixed_body();
    test_optional_defaults();
    test_prepare_errors();
    test_descriptor_stability();
    test_character_integer_codec();
    test_header_and_cookie_binding();
    test_raw_wire_policy_defaults();
    test_exception_boundaries();
    std::cout << "P2 binding behavior PASS\n";
}
