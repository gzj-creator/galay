#include "http_helper.h"
#include "../builder/http_builder.h"

namespace galay::http
{
namespace {

HttpResponse build_html_response(HttpStatusCode code, std::string body)
{
    return Http1_1ResponseBuilder()
        .status(code)
        .header("Server", GALAY_SERVER)
        .header("Content-Type", "text/html")
        .body(std::move(body))
        .build_move();
}

HttpResponse build_bodiless_response(HttpStatusCode code, bool with_zero_content_length = false)
{
    Http1_1ResponseBuilder builder;
    builder.status(code).header("Server", GALAY_SERVER);
    if (with_zero_content_length) {
        builder.header("Content-Length", "0");
    }
    return builder.build_move();
}

HttpResponse build_default_status_response(HttpStatusCode code)
{
    const int numeric = static_cast<int>(code);
    if ((numeric >= 100 && numeric < 200) ||
        code == HttpStatusCode::NoContent_204 ||
        code == HttpStatusCode::NotModified_304) {
        return build_bodiless_response(code);
    }
    if (code == HttpStatusCode::ResetContent_205) {
        return build_bodiless_response(code, true);
    }
    std::string_view reason = http_status_code_to_string_view(code);
    if (reason.empty()) {
        code = HttpStatusCode::InternalServerError_500;
        reason = http_status_code_to_string_view(code);
    }
    std::string body;
    body.reserve(32 + reason.size());
    body.append("<html><body><h1>");
    body.append(std::to_string(static_cast<int>(code)));
    body.push_back(' ');
    body.append(reason);
    body.append("</h1></body></html>");
    return build_html_response(code, std::move(body));
}

HttpRequest build_body_request(Http1_1RequestBuilder builder, std::string&& body)
{
    builder.user_agent(SERVER_NAME).header("Accept", "*/*");
    if (!body.empty()) {
        builder.content_type("application/x-www-form-urlencoded").body(std::move(body));
    }
    return builder.build_move();
}

} // namespace

    HttpRequest HttpHelper::default_get(std::string_view uri)
    {
        return Http1_1RequestBuilder::get(uri)
            .user_agent(SERVER_NAME)
            .header("Accept", "*/*")
            .build_move();
    }

    HttpRequest HttpHelper::default_post(std::string_view uri, std::string&& body)
    {
        return build_body_request(Http1_1RequestBuilder::post(uri), std::move(body));
    }

    HttpRequest HttpHelper::default_put(std::string_view uri, std::string&& body)
    {
        return build_body_request(Http1_1RequestBuilder::put(uri), std::move(body));
    }

    HttpRequest HttpHelper::default_delete(std::string_view uri)
    {
        return Http1_1RequestBuilder::del(uri)
            .user_agent(SERVER_NAME)
            .header("Accept", "*/*")
            .build_move();
    }

    HttpRequest HttpHelper::default_patch(std::string_view uri, std::string&& body)
    {
        return build_body_request(Http1_1RequestBuilder::patch(uri), std::move(body));
    }

    HttpRequest HttpHelper::default_head(std::string_view uri)
    {
        return Http1_1RequestBuilder::head(uri)
            .user_agent(SERVER_NAME)
            .header("Accept", "*/*")
            .build_move();
    }

    HttpRequest HttpHelper::default_options(std::string_view uri)
    {
        return Http1_1RequestBuilder::options(uri)
            .user_agent(SERVER_NAME)
            .header("Accept", "*/*")
            .build_move();
    }

    HttpResponse HttpHelper::default_continue()
    {
        return build_default_status_response(HttpStatusCode::Continue_100);
    }

    HttpResponse HttpHelper::default_switching_protocol()
    {
        return build_default_status_response(HttpStatusCode::SwitchingProtocol_101);
    }

    HttpResponse HttpHelper::default_processing()
    {
        return build_default_status_response(HttpStatusCode::Processing_102);
    }

    HttpResponse HttpHelper::default_early_hints()
    {
        return build_default_status_response(HttpStatusCode::EarlyHints_103);
    }

    HttpResponse HttpHelper::default_created()
    {
        return build_default_status_response(HttpStatusCode::Created_201);
    }

    HttpResponse HttpHelper::default_accepted()
    {
        return build_default_status_response(HttpStatusCode::Accepted_202);
    }

    HttpResponse HttpHelper::default_non_authoritative_information()
    {
        return build_default_status_response(HttpStatusCode::NonAuthoritativeInformation_203);
    }

    HttpResponse HttpHelper::default_no_content()
    {
        return build_default_status_response(HttpStatusCode::NoContent_204);
    }

    HttpResponse HttpHelper::default_reset_content()
    {
        return build_default_status_response(HttpStatusCode::ResetContent_205);
    }

    HttpResponse HttpHelper::default_partial_content()
    {
        return build_default_status_response(HttpStatusCode::PartialContent_206);
    }

    HttpResponse HttpHelper::default_multi_status()
    {
        return build_default_status_response(HttpStatusCode::MultiStatus_207);
    }

    HttpResponse HttpHelper::default_already_reported()
    {
        return build_default_status_response(HttpStatusCode::AlreadyReported_208);
    }

    HttpResponse HttpHelper::default_im_used()
    {
        return build_default_status_response(HttpStatusCode::IMUsed_226);
    }

    HttpResponse HttpHelper::default_multiple_choices()
    {
        return build_default_status_response(HttpStatusCode::MultipleChoices_300);
    }

    HttpResponse HttpHelper::default_moved_permanently()
    {
        return build_default_status_response(HttpStatusCode::MovedPermanently_301);
    }

    HttpResponse HttpHelper::default_found()
    {
        return build_default_status_response(HttpStatusCode::Found_302);
    }

    HttpResponse HttpHelper::default_see_other()
    {
        return build_default_status_response(HttpStatusCode::SeeOther_303);
    }

    HttpResponse HttpHelper::default_not_modified()
    {
        return build_default_status_response(HttpStatusCode::NotModified_304);
    }

    HttpResponse HttpHelper::default_use_proxy()
    {
        return build_default_status_response(HttpStatusCode::UseProxy_305);
    }

    HttpResponse HttpHelper::default_unused()
    {
        return build_default_status_response(HttpStatusCode::Unused_306);
    }

    HttpResponse HttpHelper::default_temporary_redirect()
    {
        return build_default_status_response(HttpStatusCode::TemporaryRedirect_307);
    }

    HttpResponse HttpHelper::default_permanent_redirect()
    {
        return build_default_status_response(HttpStatusCode::PermanentRedirect_308);
    }

    HttpResponse HttpHelper::default_bad_request()
    {
        return build_default_status_response(HttpStatusCode::BadRequest_400);
    }

    HttpResponse HttpHelper::default_unauthorized()
    {
        return build_default_status_response(HttpStatusCode::Unauthorized_401);
    }

    HttpResponse HttpHelper::default_payment_required()
    {
        return build_default_status_response(HttpStatusCode::PaymentRequired_402);
    }

    HttpResponse HttpHelper::default_forbidden()
    {
        return build_default_status_response(HttpStatusCode::Forbidden_403);
    }

    HttpResponse HttpHelper::default_not_found()
    {
        return build_default_status_response(HttpStatusCode::NotFound_404);
    }

    HttpResponse HttpHelper::default_method_not_allowed()
    {
        return build_default_status_response(HttpStatusCode::MethodNotAllowed_405);
    }

    HttpResponse HttpHelper::default_not_acceptable()
    {
        return build_default_status_response(HttpStatusCode::NotAcceptable_406);
    }

    HttpResponse HttpHelper::default_proxy_authentication_required()
    {
        return build_default_status_response(HttpStatusCode::ProxyAuthenticationRequired_407);
    }

    HttpResponse HttpHelper::default_request_timeout()
    {
        return build_default_status_response(HttpStatusCode::RequestTimeout_408);
    }

    HttpResponse HttpHelper::default_conflict()
    {
        return build_default_status_response(HttpStatusCode::Conflict_409);
    }

    HttpResponse HttpHelper::default_gone()
    {
        return build_default_status_response(HttpStatusCode::Gone_410);
    }

    HttpResponse HttpHelper::default_length_required()
    {
        return build_default_status_response(HttpStatusCode::LengthRequired_411);
    }

    HttpResponse HttpHelper::default_precondition_failed()
    {
        return build_default_status_response(HttpStatusCode::PreconditionFailed_412);
    }

    HttpResponse HttpHelper::default_payload_too_large()
    {
        return build_default_status_response(HttpStatusCode::PayloadTooLarge_413);
    }

    HttpResponse HttpHelper::default_uri_too_long()
    {
        return build_default_status_response(HttpStatusCode::UriTooLong_414);
    }

    HttpResponse HttpHelper::default_unsupported_media_type()
    {
        return build_default_status_response(HttpStatusCode::UnsupportedMediaType_415);
    }

    HttpResponse HttpHelper::default_range_not_satisfiable()
    {
        return build_default_status_response(HttpStatusCode::RangeNotSatisfiable_416);
    }

    HttpResponse HttpHelper::default_expectation_failed()
    {
        return build_default_status_response(HttpStatusCode::ExpectationFailed_417);
    }

    HttpResponse HttpHelper::default_im_a_teapot()
    {
        return build_default_status_response(HttpStatusCode::ImATeapot_418);
    }

    HttpResponse HttpHelper::default_misdirected_request()
    {
        return build_default_status_response(HttpStatusCode::MisdirectedRequest_421);
    }

    HttpResponse HttpHelper::default_unprocessable_content()
    {
        return build_default_status_response(HttpStatusCode::UnprocessableContent_422);
    }

    HttpResponse HttpHelper::default_locked()
    {
        return build_default_status_response(HttpStatusCode::Locked_423);
    }

    HttpResponse HttpHelper::default_failed_dependency()
    {
        return build_default_status_response(HttpStatusCode::FailedDependency_424);
    }

    HttpResponse HttpHelper::default_too_early()
    {
        return build_default_status_response(HttpStatusCode::TooEarly_425);
    }

    HttpResponse HttpHelper::default_upgrade_required()
    {
        return build_default_status_response(HttpStatusCode::UpgradeRequired_426);
    }

    HttpResponse HttpHelper::default_precondition_required()
    {
        return build_default_status_response(HttpStatusCode::PreconditionRequired_428);
    }

    HttpResponse HttpHelper::default_too_many_requests()
    {
        return build_default_status_response(HttpStatusCode::TooManyRequests_429);
    }

    HttpResponse HttpHelper::default_request_header_fields_too_large()
    {
        return build_default_status_response(HttpStatusCode::RequestHeaderFieldsTooLarge_431);
    }

    HttpResponse HttpHelper::default_unavailable_for_legal_reasons()
    {
        return build_default_status_response(HttpStatusCode::UnavailableForLegalReasons_451);
    }

    HttpResponse HttpHelper::default_internal_server_error()
    {
        return build_default_status_response(HttpStatusCode::InternalServerError_500);
    }

    HttpResponse HttpHelper::default_not_implemented()
    {
        return build_default_status_response(HttpStatusCode::NotImplemented_501);
    }

    HttpResponse HttpHelper::default_bad_gateway()
    {
        return build_default_status_response(HttpStatusCode::BadGateway_502);
    }

    HttpResponse HttpHelper::default_service_unavailable()
    {
        return build_default_status_response(HttpStatusCode::ServiceUnavailable_503);
    }

    HttpResponse HttpHelper::default_gateway_timeout()
    {
        return build_default_status_response(HttpStatusCode::GatewayTimeout_504);
    }

    HttpResponse HttpHelper::default_http_version_not_supported()
    {
        return build_default_status_response(HttpStatusCode::HttpVersionNotSupported_505);
    }

    HttpResponse HttpHelper::default_variant_also_negotiates()
    {
        return build_default_status_response(HttpStatusCode::VariantAlsoNegotiates_506);
    }

    HttpResponse HttpHelper::default_insufficient_storage()
    {
        return build_default_status_response(HttpStatusCode::InsufficientStorage_507);
    }

    HttpResponse HttpHelper::default_loop_detected()
    {
        return build_default_status_response(HttpStatusCode::LoopDetected_508);
    }

    HttpResponse HttpHelper::default_not_extended()
    {
        return build_default_status_response(HttpStatusCode::NotExtended_510);
    }

    HttpResponse HttpHelper::default_network_authentication_required()
    {
        return build_default_status_response(HttpStatusCode::NetworkAuthenticationRequired_511);
    }

    // 成功响应
    HttpResponse HttpHelper::default_ok(const std::string& type, std::string&& body)
    {
        Http1_1ResponseBuilder builder;
        builder
            .status(HttpStatusCode::OK_200)
            .header("Server", GALAY_SERVER)
            .header("Content-Type", MimeType::convert_to_mime_type(type));
        if (!body.empty()) {
            builder.body(std::move(body));
        }
        return builder.build_move();
    }

    HttpResponse HttpHelper::default_http_response(HttpStatusCode code)
    {
        return build_default_status_response(code);
    }

} // namespace galay::http
