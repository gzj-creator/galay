file(GLOB_RECURSE GALAY_HTTP_SOURCES CONFIGURE_DEPENDS "*.cc")

add_library(galay-http ${GALAY_HTTP_SOURCES})
add_library(galay::http ALIAS galay-http)

target_compile_features(galay-http PUBLIC cxx_std_23)
target_include_directories(galay-http
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(galay-http
    PUBLIC
        galay::kernel
        galay::utils
)

if(GALAY_SSL_FEATURE_ENABLED)
    target_link_libraries(galay-http PUBLIC galay::ssl)
    galay_apply_cpp_module_macros(galay-http)
endif()

set_target_properties(galay-http PROPERTIES EXPORT_NAME http)

set(_galay_http_module_links galay::kernel galay::utils)
set(_galay_http_module_defs)
if(GALAY_SSL_FEATURE_ENABLED)
    list(APPEND _galay_http_module_links galay::ssl)
    list(APPEND _galay_http_module_defs GALAY_SSL_FEATURE_ENABLED)
endif()
galay_configure_cpp23_module(galay-http GALAY_HTTP_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_http.cppm
    LINK_LIBRARIES ${_galay_http_module_links}
    COMPILE_DEFINITIONS ${_galay_http_module_defs}
)
set(GALAY_HTTP_CPP23_MODULES_EFFECTIVE "${GALAY_HTTP_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
