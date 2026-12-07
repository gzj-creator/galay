#ifndef GALAY_HTTP_REQUEST_INL
#define GALAY_HTTP_REQUEST_INL 

#include "http_request.h"

namespace galay::http
{
    template <HttpBodyType T>
    inline T HttpRequest::get_body()
    {
        T body;
        if (!body.from_string(std::move(m_body))) {
            return T{};
        }
        return body;
    }

    template <HttpBodyType T>
    inline void HttpRequest::set_body(T &&body)
    {
        m_body = body.to_string();
        const HttpErrorCode cl_err =
            m_header.header_pairs().set_header_pair("Content-Length", std::to_string(m_body.size()));
        if (cl_err != kNoError) {
            return;
        }
        const HttpErrorCode ct_err =
            m_header.header_pairs().set_header_pair("Content-Type", body.content_type());
        (void)ct_err; // set_header_pair updates or inserts in-place
    }
}

#endif
