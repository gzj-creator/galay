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
