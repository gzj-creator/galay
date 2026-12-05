file(GLOB_RECURSE GALAY_MYSQL_SOURCES CONFIGURE_DEPENDS "*.cc")

add_library(galay-mysql ${GALAY_MYSQL_SOURCES})
add_library(galay::mysql ALIAS galay-mysql)

target_compile_features(galay-mysql PUBLIC cxx_std_23)
target_include_directories(galay-mysql
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(galay-mysql
    PUBLIC
        galay::kernel
        galay::utils
)

if(GALAY_SSL_FEATURE_ENABLED)
    target_link_libraries(galay-mysql PUBLIC galay::ssl)
    galay_apply_cpp_module_macros(galay-mysql)
endif()

set_target_properties(galay-mysql PROPERTIES EXPORT_NAME mysql)

set(_galay_mysql_module_links galay::kernel galay::utils)
set(_galay_mysql_module_defs)
if(GALAY_SSL_FEATURE_ENABLED)
    list(APPEND _galay_mysql_module_links galay::ssl)
    list(APPEND _galay_mysql_module_defs GALAY_SSL_FEATURE_ENABLED)
endif()
galay_configure_cpp23_module(galay-mysql GALAY_MYSQL_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_mysql.cppm
    LINK_LIBRARIES ${_galay_mysql_module_links}
    COMPILE_DEFINITIONS ${_galay_mysql_module_defs}
)
set(GALAY_MYSQL_CPP23_MODULES_EFFECTIVE "${GALAY_MYSQL_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
