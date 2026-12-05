file(GLOB_RECURSE GALAY_WS_SOURCES CONFIGURE_DEPENDS "*.cc")

add_library(galay-ws ${GALAY_WS_SOURCES})
add_library(galay::ws ALIAS galay-ws)

target_compile_features(galay-ws PUBLIC cxx_std_23)
target_include_directories(galay-ws
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(galay-ws
    PUBLIC
        galay::http
        galay::kernel
        galay::utils
)

if(GALAY_SSL_FEATURE_ENABLED)
    target_link_libraries(galay-ws PUBLIC galay::ssl)
    galay_apply_cpp_module_macros(galay-ws)
endif()

set_target_properties(galay-ws PROPERTIES EXPORT_NAME ws)

set(_galay_ws_module_links galay::http galay::kernel galay::utils)
set(_galay_ws_module_defs)
if(GALAY_SSL_FEATURE_ENABLED)
    list(APPEND _galay_ws_module_links galay::ssl)
    list(APPEND _galay_ws_module_defs GALAY_SSL_FEATURE_ENABLED)
endif()
galay_configure_cpp23_module(galay-ws GALAY_WS_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_websocket.cppm
    LINK_LIBRARIES ${_galay_ws_module_links}
    COMPILE_DEFINITIONS ${_galay_ws_module_defs}
)
set(GALAY_WS_CPP23_MODULES_EFFECTIVE "${GALAY_WS_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
