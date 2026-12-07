#ifndef GALAY_HTTP_RESPONSE_INL
#define GALAY_HTTP_RESPONSE_INL 

#include "http_response.h"

namespace galay::http
{
    template <HttpBodyType T>
    inline T HttpResponse::get_body()
    {
        T body;
        if (!body.from_string(std::move(m_body))) {
            return T{};
        }
        return body;
    }

    template <HttpBodyType T>
    inline void HttpResponse::set_body(T &&body)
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
