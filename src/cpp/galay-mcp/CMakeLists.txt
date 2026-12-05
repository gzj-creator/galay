galay_ensure_serde()

file(GLOB_RECURSE GALAY_MCP_SOURCES CONFIGURE_DEPENDS
    "common/*.cc"
    "v1/client/*.cc"
    "v1/server/*.cc"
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

set_target_properties(galay-mcp PROPERTIES EXPORT_NAME mcp)

galay_configure_cpp23_module(galay-mcp GALAY_MCP_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_mcp.cppm
    LINK_LIBRARIES galay::kernel galay::http serde::serde
)
set(GALAY_MCP_CPP23_MODULES_EFFECTIVE "${GALAY_MCP_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
