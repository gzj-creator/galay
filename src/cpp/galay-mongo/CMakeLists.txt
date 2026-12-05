file(GLOB_RECURSE GALAY_MONGO_SOURCES CONFIGURE_DEPENDS "*.cc")

add_library(galay-mongo ${GALAY_MONGO_SOURCES})
add_library(galay::mongo ALIAS galay-mongo)

target_compile_features(galay-mongo PUBLIC cxx_std_23)
target_include_directories(galay-mongo
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(galay-mongo
    PUBLIC
        galay::kernel
        galay::utils
)

if(GALAY_SSL_FEATURE_ENABLED)
    target_link_libraries(galay-mongo PUBLIC galay::ssl)
    galay_apply_cpp_module_macros(galay-mongo)
endif()

set_target_properties(galay-mongo PROPERTIES EXPORT_NAME mongo)

set(_galay_mongo_module_links galay::kernel galay::utils)
set(_galay_mongo_module_defs)
if(GALAY_SSL_FEATURE_ENABLED)
    list(APPEND _galay_mongo_module_links galay::ssl)
    list(APPEND _galay_mongo_module_defs GALAY_SSL_FEATURE_ENABLED)
endif()
galay_configure_cpp23_module(galay-mongo GALAY_MONGO_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_mongo.cppm
    LINK_LIBRARIES ${_galay_mongo_module_links}
    COMPILE_DEFINITIONS ${_galay_mongo_module_defs}
)
set(GALAY_MONGO_CPP23_MODULES_EFFECTIVE "${GALAY_MONGO_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
