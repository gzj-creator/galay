module;

#include "module_prelude.hpp"
#include <serde/json/json.hpp>

export module galay.mcp;

// Match the ABI of the regular galay-mcp shared library when this
// transitional interface is consumed by GCC modules.
export extern "C++" {
#include "../common/mcp_error.h"
#include "../common/mcp_log.h"
#include "../common/mcp_policy.h"
#include "../v2/common/protocol.h"
#include "../v2/common/http_headers.h"
#include "../v2/server/stdio_server.h"
#include "../v2/server/http_server.h"
#include "../v2/client/client.h"
}
