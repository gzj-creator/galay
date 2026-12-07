galay_ensure_serde()

file(GLOB_RECURSE GALAY_MCP_SOURCES CONFIGURE_DEPENDS
    "common/*.cc"
    "v2/common/*.cc"
    "v2/client/*.cc"
    "v2/server/*.cc"
)

add_library(galay-mcp ${GALAY_MCP_SOURCES})
add_library(galay::mcp ALIAS galay-mcp)

target_compile_features(galay-mcp PUBLIC cxx_std_23)
target_include_directories(galay-mcp
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(galay-mcp
    PUBLIC
        galay::kernel
        galay::http
        serde::serde
)

if(GALAY_SSL_FEATURE_ENABLED)
    target_link_libraries(galay-mcp PUBLIC galay::ssl)
    galay_apply_cpp_module_macros(galay-mcp)
endif()

set_target_properties(galay-mcp PROPERTIES EXPORT_NAME mcp)

set(_galay_mcp_module_links galay::kernel galay::http serde::serde)
set(_galay_mcp_module_defs)
if(GALAY_SSL_FEATURE_ENABLED)
    list(APPEND _galay_mcp_module_links galay::ssl)
    list(APPEND _galay_mcp_module_defs GALAY_SSL_FEATURE_ENABLED)
endif()

galay_configure_cpp23_module(galay-mcp GALAY_MCP_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_mcp.cppm
    LINK_LIBRARIES ${_galay_mcp_module_links}
    COMPILE_DEFINITIONS ${_galay_mcp_module_defs}
)
set(GALAY_MCP_CPP23_MODULES_EFFECTIVE "${GALAY_MCP_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
