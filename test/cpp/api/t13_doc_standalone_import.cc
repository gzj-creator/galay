#include <array>
#include <cassert>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

import galay.doc;

int main()
{
    using namespace galay::api;

    // Verify all 25 core galay::api contract symbols + galay-doc template helpers
    // are exported by standalone `import galay.doc;` without `import galay.http;`.
    static_assert(sizeof(ApiContext) > 0);
    static_assert(sizeof(ApiError) > 0);
    static_assert(sizeof(ApiInfo) > 0);
    static_assert(sizeof(DocsConfig) > 0);
    static_assert(sizeof(EndpointSpec) > 0);
    static_assert(sizeof(ErrorResponse) > 0);
    static_assert(sizeof(NoContent) > 0);
    static_assert(sizeof(NoInput) > 0);
    static_assert(sizeof(Operation) > 0);
    static_assert(sizeof(Parameter) > 0);
    static_assert(sizeof(PathInfo) > 0);
    static_assert(sizeof(Schema) > 0);
    static_assert(sizeof(BindingPlan<NoInput>) > 0);
    static_assert(sizeof(InputBinding<NoInput>) > 0);
    static_assert(std::is_same_v<ApiResult<int>, std::expected<int, ApiError>>);

    const SchemaNumber min_bound{std::int64_t{1}};
    const SchemaValue enum_val{std::string{"active"}};
    assert(std::holds_alternative<std::int64_t>(min_bound));
    assert(std::holds_alternative<std::string>(enum_val));
    assert(api_error_name(ApiErrorCode::kBadRequest) == "bad_request");

    const auto inspected = inspect_path("/items/:item_id");
    assert(inspected.has_value());
    assert(inspected->openapi_path == "/items/{item_id}");
    assert(inspected->shape == "/items/{}");
    assert(inspected->parameters.size() == 1 && inspected->parameters[0] == "item_id");

    const auto int_schema = schema_for<int>(SchemaUse::output);
    assert(int_schema.has_value() && int_schema->type == "integer");
    const int sample = 7;
    assert(validate_contract(sample).has_value());
    const auto int_json = schema_json(*int_schema);
    assert(int_json.has_value() && int_json->find("\"integer\"") != std::string::npos);

    InputBinding<NoInput> binding;
    EndpointSpec spec;
    spec.path = "/items/:item_id";
    spec.operation = Operation{
        .id = "getItem",
        .summary = "Fetch item",
        .errors = {ErrorResponse{.status = 404, .description = "Not found"}},
    };
    spec.parameters.push_back(Parameter{
        .source = ParameterSource::path,
        .name = "item_id",
        .field_name = "item_id",
        .required = true,
        .schema = *int_schema,
    });
    spec.response_body = *int_schema;

    assert(validate_endpoint(spec, {}).has_value());
    const std::array<EndpointSpec, 1> endpoints{spec};
    const ApiInfo info{.title = "Standalone Doc Import", .version = "1.0.0"};
    const auto rendered = render_openapi(info, endpoints);
    assert(rendered.has_value());
    assert(rendered->find("\"/items/{item_id}\"") != std::string::npos);
    (void)binding;
    return 0;
}
