#include "api_router.h"

#include <tuple>
#include <type_traits>

namespace galay::api {
namespace router_detail {
namespace {

struct ErrorEnvelope {
    std::string_view code;
    std::string_view message;
};

constexpr auto reflect_fields(std::type_identity<ErrorEnvelope>) {
    return std::make_tuple(
        reflect::make_field("code", &ErrorEnvelope::code),
        reflect::make_field("message", &ErrorEnvelope::message));
}

constexpr auto reflect_fields(const ErrorEnvelope&) {
    return reflect_fields(std::type_identity<ErrorEnvelope>{});
}

} // namespace

ApiResult<std::string> encode_error(const ApiError& error) {
    auto encoded = json::serialize(ErrorEnvelope{
        .code = api_error_name(error.code),
        .message = error.message,
    });
    if (!encoded) return std::unexpected(ApiError{ApiErrorCode::kEncodingError, std::move(encoded.error()), 500});
    return std::move(*encoded);
}

http::HttpResponseResult make_response(int status, std::string body, bool json_body, bool head) {
    http::HttpResponse response;
    response.header().version() = http::HttpVersion::HttpVersion_1_1;
    response.header().code() = static_cast<http::HttpStatusCode>(status);
    auto& headers = response.header().header_pairs();
    const bool bodiless_status = (status >= 100 && status < 200) || status == 204 || status == 205 || status == 304;
    if (json_body && !bodiless_status) {
        const auto content_type = headers.add_header_pair("Content-Type", "application/json; charset=utf-8");
        if (content_type != http::kNoError) {
            return std::unexpected(http::HttpError{content_type, "cannot create Content-Type header"});
        }
        if (head) {
            const auto cl = headers.set_header_pair("Content-Length", std::to_string(body.size()));
            if (cl != http::kNoError) {
                return std::unexpected(http::HttpError{cl, "cannot create Content-Length header"});
            }
        } else {
            response.set_body_str(std::move(body));
        }
    } else if (head && status != 204 && status != 304 && !(status >= 100 && status < 200)) {
        const auto cl = headers.set_header_pair("Content-Length", "0");
        if (cl != http::kNoError) {
            return std::unexpected(http::HttpError{cl, "cannot create Content-Length header"});
        }
    }
    return response;
}

} // namespace router_detail

} // namespace galay::api
