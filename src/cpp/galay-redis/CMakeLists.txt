file(GLOB GALAY_REDIS_BASE_SOURCES CONFIGURE_DEPENDS "base/*.cc")
file(GLOB GALAY_REDIS_ASYNC_SOURCES CONFIGURE_DEPENDS "async/*.cc")
file(GLOB GALAY_REDIS_PROTOCOL_SOURCES CONFIGURE_DEPENDS "protoc/*.cc")
file(GLOB GALAY_REDIS_SYNC_SOURCES CONFIGURE_DEPENDS "sync/*.cc")

set(GALAY_REDIS_SOURCES
    ${GALAY_REDIS_BASE_SOURCES}
    ${GALAY_REDIS_ASYNC_SOURCES}
    ${GALAY_REDIS_PROTOCOL_SOURCES}
    ${GALAY_REDIS_SYNC_SOURCES}
)

add_library(galay-redis ${GALAY_REDIS_SOURCES})
add_library(galay::redis ALIAS galay-redis)

target_compile_features(galay-redis PUBLIC cxx_std_23)
target_include_directories(galay-redis
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(galay-redis
    PUBLIC
        galay::kernel
        galay::utils
)

if(GALAY_SSL_FEATURE_ENABLED)
    target_link_libraries(galay-redis PUBLIC galay::ssl)
    galay_apply_cpp_module_macros(galay-redis)
endif()

set_target_properties(galay-redis PROPERTIES EXPORT_NAME redis)

set(_galay_redis_module_links galay::kernel galay::utils)
set(_galay_redis_module_defs)
if(GALAY_SSL_FEATURE_ENABLED)
    list(APPEND _galay_redis_module_links galay::ssl)
    list(APPEND _galay_redis_module_defs GALAY_SSL_FEATURE_ENABLED)
endif()
galay_configure_cpp23_module(galay-redis GALAY_REDIS_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_redis.cppm
    LINK_LIBRARIES ${_galay_redis_module_links}
    COMPILE_DEFINITIONS ${_galay_redis_module_defs}
)
set(GALAY_REDIS_CPP23_MODULES_EFFECTIVE "${GALAY_REDIS_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
