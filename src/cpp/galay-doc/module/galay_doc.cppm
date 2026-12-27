module;

#include "module_prelude.hpp"

export module galay.doc;

// Keep the exported declarations ABI-compatible with the regular galay-doc
// library when consumed through C++23 modules.
export extern "C++" {
#include "../schema.h"
#include "../openapi.h"
#include "../binding.h"
#include "../api_router.h"
#include "../ui_assets.h"
}

export namespace galay::api {
using ::galay::api::ApiContext;
using ::galay::api::ApiError;
using ::galay::api::ApiErrorCode;
using ::galay::api::ApiInfo;
using ::galay::api::ApiResult;
using ::galay::api::BindingPlan;
using ::galay::api::DocsConfig;
using ::galay::api::EndpointSpec;
using ::galay::api::ErrorResponse;
using ::galay::api::InputBinding;
using ::galay::api::NoContent;
using ::galay::api::NoInput;
using ::galay::api::Operation;
using ::galay::api::Parameter;
using ::galay::api::ParameterSource;
using ::galay::api::PathInfo;
using ::galay::api::Schema;
using ::galay::api::SchemaNumber;
using ::galay::api::SchemaUse;
using ::galay::api::SchemaValue;
using ::galay::api::api_error_name;
using ::galay::api::inspect_path;
using ::galay::api::render_openapi;
using ::galay::api::schema_json;
using ::galay::api::validate_endpoint;
}
