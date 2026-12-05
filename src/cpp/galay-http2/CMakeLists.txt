file(GLOB_RECURSE GALAY_HTTP2_SOURCES CONFIGURE_DEPENDS "*.cc")

add_library(galay-http2 ${GALAY_HTTP2_SOURCES})
add_library(galay::http2 ALIAS galay-http2)

target_compile_features(galay-http2 PUBLIC cxx_std_23)
target_compile_definitions(galay-http2 PUBLIC GALAY_HTTP2_FEATURE_ENABLED)
target_include_directories(galay-http2
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(galay-http2
    PUBLIC
        galay::http
        galay::kernel
        galay::utils
)

if(GALAY_SSL_FEATURE_ENABLED)
    target_link_libraries(galay-http2 PUBLIC galay::ssl)
    galay_apply_cpp_module_macros(galay-http2)
endif()

set_target_properties(galay-http2 PROPERTIES EXPORT_NAME http2)

set(_galay_http2_module_links galay::http galay::kernel galay::utils)
set(_galay_http2_module_defs GALAY_HTTP2_FEATURE_ENABLED)
if(GALAY_SSL_FEATURE_ENABLED)
    list(APPEND _galay_http2_module_links galay::ssl)
    list(APPEND _galay_http2_module_defs GALAY_SSL_FEATURE_ENABLED)
endif()
galay_configure_cpp23_module(galay-http2 GALAY_HTTP2_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_http2.cppm
    LINK_LIBRARIES ${_galay_http2_module_links}
    COMPILE_DEFINITIONS ${_galay_http2_module_defs}
)
set(GALAY_HTTP2_CPP23_MODULES_EFFECTIVE "${GALAY_HTTP2_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
