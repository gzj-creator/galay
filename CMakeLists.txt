cmake_minimum_required(VERSION 3.28)

project(galay VERSION 9.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(cmake/option.cmake)
include(cmake/dependencies.cmake)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# Keep an unbounded test from stalling a normal ctest run.  Individual tests
# with a legitimate longer budget set their own TIMEOUT property.
set(DART_TESTING_TIMEOUT "${GALAY_CTEST_DEFAULT_TIMEOUT}" CACHE STRING
    "Maximum time allowed before CTest kills a test" FORCE)
include(CTest)

file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/include/galay)
file(REMOVE_RECURSE ${CMAKE_BINARY_DIR}/include/galay/cpp)
file(CREATE_LINK
    ${PROJECT_SOURCE_DIR}/src/cpp
    ${CMAKE_BINARY_DIR}/include/galay/cpp
    SYMBOLIC
    COPY_ON_ERROR
)
file(REMOVE_RECURSE ${CMAKE_BINARY_DIR}/include/galay/thirdparty)
file(CREATE_LINK
    ${GALAY_PROJECT_SOURCE_ROOT}/thirdparty
    ${CMAKE_BINARY_DIR}/include/galay/thirdparty
    SYMBOLIC
    COPY_ON_ERROR
)

if(GALAY_BUILD_UTILS)
    add_subdirectory(src/cpp/galay-utils)
endif()

if(GALAY_BUILD_SERDE)
    add_subdirectory(src/cpp/galay-serde)
endif()

if(GALAY_BUILD_KERNEL)
    add_subdirectory(src/cpp/galay-kernel)
endif()
if(GALAY_BUILD_SSL)
    add_subdirectory(src/cpp/galay-ssl)
endif()
if(GALAY_BUILD_HTTP)
    add_subdirectory(src/cpp/galay-http)
endif()
if(GALAY_BUILD_WS)
    add_subdirectory(src/cpp/galay-ws)
endif()
if(GALAY_BUILD_HTTP2)
    add_subdirectory(src/cpp/galay-http2)
endif()
if(GALAY_BUILD_DOC)
    add_subdirectory(src/cpp/galay-doc)
endif()
if(GALAY_BUILD_REDIS)
    add_subdirectory(src/cpp/galay-redis)
endif()
if(GALAY_BUILD_ETCD)
    add_subdirectory(src/cpp/galay-etcd)
endif()
if(GALAY_BUILD_MYSQL)
    add_subdirectory(src/cpp/galay-mysql)
endif()
if(GALAY_BUILD_POSTGRES)
    add_subdirectory(src/cpp/galay-postgres)
endif()
if(GALAY_BUILD_MONGO)
    add_subdirectory(src/cpp/galay-mongo)
endif()
if(GALAY_BUILD_RPC)
    add_subdirectory(src/cpp/galay-rpc)
endif()
if(GALAY_BUILD_MCP)
    add_subdirectory(src/cpp/galay-mcp)
endif()
if(GALAY_BUILD_TRACING)
    add_subdirectory(src/cpp/galay-tracing)
endif()
if(GALAY_BUILD_DPDK)
    add_subdirectory(src/cpp/galay-dpdk)
endif()

set(GALAY_INSTALL_TARGETS)
foreach(_galay_target IN ITEMS
    galay-utils galay-serde galay-kernel galay-ssl galay-http galay-doc galay-ws galay-http2
    galay-redis galay-rpc galay-mysql galay-postgres galay-mongo galay-etcd galay-mcp
    galay-tracing galay-dpdk
    galay-tracing-spdlog galay-tracing-kernel
)
    if(TARGET ${_galay_target})
        list(APPEND GALAY_INSTALL_TARGETS ${_galay_target})
    endif()
endforeach()

if(GALAY_KERNEL_CPP23_MODULES_EFFECTIVE)
    list(REMOVE_ITEM GALAY_INSTALL_TARGETS galay-kernel)
endif()
if(GALAY_RPC_CPP23_MODULES_EFFECTIVE)
    list(REMOVE_ITEM GALAY_INSTALL_TARGETS galay-rpc)
endif()
if(GALAY_POSTGRES_CPP23_MODULES_EFFECTIVE)
    list(REMOVE_ITEM GALAY_INSTALL_TARGETS galay-postgres)
endif()
set(GALAY_CONFIG_SERDE_MODULE_ALIAS OFF)
if(GALAY_SERDE_CPP23_MODULES_EFFECTIVE AND GALAY_INSTALL_CPP23_MODULE_INTERFACES)
    list(REMOVE_ITEM GALAY_INSTALL_TARGETS galay-serde)
    set(GALAY_CONFIG_SERDE_MODULE_ALIAS ON)
endif()

if(GALAY_INSTALL_TARGETS)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # 已安装的 Galay 共享库位于同一 libdir 且互相依赖；DT_RUNPATH 不沿依赖链
        # 传递，每个共享库都需要自带 $ORIGIN 才能找到同目录的依赖。
        foreach(_galay_target IN LISTS GALAY_INSTALL_TARGETS)
            get_target_property(_galay_target_type ${_galay_target} TYPE)
            if(_galay_target_type STREQUAL "SHARED_LIBRARY")
                set_property(TARGET ${_galay_target} APPEND PROPERTY INSTALL_RPATH "$ORIGIN")
            endif()
        endforeach()
    endif()
    install(TARGETS ${GALAY_INSTALL_TARGETS}
        EXPORT galayTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif()

# Keep the native module target installation in one place.  Build-only module
# targets are not exported when interface installation is disabled, so this
# branch needs no FILE_SET argument.
function(galay_install_native_cpp23_module_target target module_dir)
    # Imported BMI compilation needs the backend definition directly on each target.
    if(NOT target STREQUAL "galay-kernel")
        get_target_property(kernel_definitions galay-kernel INTERFACE_COMPILE_DEFINITIONS)
        target_compile_definitions(${target} PUBLIC ${kernel_definitions})
    endif()
    if(GALAY_INSTALL_CPP23_MODULE_INTERFACES)
        install(TARGETS ${target}
            EXPORT galayTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            FILE_SET CXX_MODULES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp/${module_dir}/module
            CXX_MODULES_BMI DESTINATION ${CMAKE_INSTALL_LIBDIR}/galay/cpp/modules
        )
        install(FILES ${PROJECT_SOURCE_DIR}/src/cpp/${module_dir}/module/module_prelude.hpp
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp/${module_dir}/module
        )
    else()
        install(TARGETS ${target}
            EXPORT galayTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        )
    endif()
endfunction()

if(TARGET galay-kernel AND GALAY_KERNEL_CPP23_MODULES_EFFECTIVE)
    galay_install_native_cpp23_module_target(galay-kernel galay-kernel)
endif()

if(TARGET galay-rpc AND GALAY_RPC_CPP23_MODULES_EFFECTIVE)
    galay_install_native_cpp23_module_target(galay-rpc galay-rpc)
endif()

if(TARGET galay-postgres AND GALAY_POSTGRES_CPP23_MODULES_EFFECTIVE)
    galay_install_native_cpp23_module_target(galay-postgres galay-postgres)
endif()

# A CMake generator may be unable to build C++ module file sets while mcpp can
# still consume the source interfaces directly.  Keep interface installation
# independent from the native CMake module dependency-scanning capability.
function(galay_install_cpp23_module_interface build_option module_dir module_file effective)
    if("${${build_option}}" AND NOT "${effective}")
        install(FILES
            ${PROJECT_SOURCE_DIR}/src/cpp/${module_dir}/module/${module_file}
            ${PROJECT_SOURCE_DIR}/src/cpp/${module_dir}/module/module_prelude.hpp
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp/${module_dir}/module
        )
    endif()
endfunction()

if(GALAY_INSTALL_CPP23_MODULE_INTERFACES)
    # 只有 galay-kernel/galay-rpc/galay-postgres 会创建原生 C++23 模块文件集，
    # 需按 EFFECTIVE 结果分流；其余模块没有原生文件集，固定安装 .cppm 接口。
    galay_install_cpp23_module_interface(
        GALAY_BUILD_UTILS galay-utils galay_utils.cppm OFF)
    galay_install_cpp23_module_interface(
        GALAY_BUILD_KERNEL galay-kernel galay_kernel.cppm "${GALAY_KERNEL_CPP23_MODULES_EFFECTIVE}")
    galay_install_cpp23_module_interface(
        GALAY_BUILD_SSL galay-ssl galay_ssl.cppm OFF)
    galay_install_cpp23_module_interface(
        GALAY_BUILD_HTTP galay-http galay_http.cppm OFF)
    galay_install_cpp23_module_interface(
        GALAY_BUILD_WS galay-ws galay_websocket.cppm OFF)
    galay_install_cpp23_module_interface(
        GALAY_BUILD_HTTP2 galay-http2 galay_http2.cppm OFF)
    galay_install_cpp23_module_interface(
        GALAY_BUILD_REDIS galay-redis galay_redis.cppm OFF)
    galay_install_cpp23_module_interface(
        GALAY_BUILD_ETCD galay-etcd galay_etcd.cppm OFF)
    galay_install_cpp23_module_interface(
        GALAY_BUILD_MYSQL galay-mysql galay_mysql.cppm OFF)
    galay_install_cpp23_module_interface(
        GALAY_BUILD_POSTGRES galay-postgres galay_postgres.cppm "${GALAY_POSTGRES_CPP23_MODULES_EFFECTIVE}")
    galay_install_cpp23_module_interface(
        GALAY_BUILD_MONGO galay-mongo galay_mongo.cppm OFF)
    galay_install_cpp23_module_interface(
        GALAY_BUILD_RPC galay-rpc galay_rpc.cppm "${GALAY_RPC_CPP23_MODULES_EFFECTIVE}")
    galay_install_cpp23_module_interface(
        GALAY_BUILD_MCP galay-mcp galay_mcp.cppm OFF)
    galay_install_cpp23_module_interface(
        GALAY_BUILD_TRACING galay-tracing galay_tracing.cppm OFF)
    galay_install_cpp23_module_interface(
        GALAY_BUILD_DPDK galay-dpdk galay_dpdk.cppm OFF)
    if(GALAY_BUILD_RPC AND GALAY_RPC_ENABLE_ETCD AND NOT GALAY_RPC_CPP23_MODULES_EFFECTIVE)
        install(FILES
            ${PROJECT_SOURCE_DIR}/src/cpp/galay-rpc/module/galay_rpc_etcd.cppm
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp/galay-rpc/module
        )
    endif()
endif()

# 目录安装是合并语义，从不删除：源码里已删除的头、以及被禁用模块（如非
# SSL 构建的 galay-ssl）的 .cppm/module_prelude.hpp 会残留在安装树里，继续
# 被 consumer 拾取。安装清理在 galay-utils 子目录的 install 脚本中执行，
# 因为子目录脚本先于本文件的模块接口安装脚本运行；这样清理后仍会保留
# 本次安装的 .cppm 和 module_prelude.hpp。仅清理本工程独占的目录。
install(DIRECTORY ${PROJECT_SOURCE_DIR}/src/cpp/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp
    FILES_MATCHING
        PATTERN "module" EXCLUDE
        PATTERN "galay-dpdk" EXCLUDE
        PATTERN "*.h"
        PATTERN "*.hpp"
        PATTERN "*.inl"
)
install(DIRECTORY ${GALAY_CONCURRENTQUEUE_SOURCE_DIR}/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/thirdparty/concurrentqueue
    FILES_MATCHING
        PATTERN "*.h"
        PATTERN "*.hpp"
        PATTERN "*.inl"
)
install(FILES
    ${GALAY_CONCURRENTQUEUE_SOURCE_DIR}/LICENSE.md
    ${GALAY_CONCURRENTQUEUE_SOURCE_DIR}/README.md
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/thirdparty/concurrentqueue
)
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    install(DIRECTORY ${GALAY_PROJECT_SOURCE_ROOT}/thirdparty/fast_float/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/thirdparty/fast_float
        FILES_MATCHING PATTERN "*.h" PATTERN "LICENSE-*" PATTERN "README.md"
    )
endif()

set(GALAY_CONFIG_NEEDS_SERDE OFF)
set(GALAY_CONFIG_NATIVE_MODULES OFF)
if(GALAY_INSTALL_CPP23_MODULE_INTERFACES AND
   (GALAY_KERNEL_CPP23_MODULES_EFFECTIVE OR GALAY_RPC_CPP23_MODULES_EFFECTIVE OR
    GALAY_POSTGRES_CPP23_MODULES_EFFECTIVE OR GALAY_CONFIG_SERDE_MODULE_ALIAS))
    set(GALAY_CONFIG_NATIVE_MODULES ON)
endif()
if(TARGET serde::serde)
    set(GALAY_CONFIG_NEEDS_SERDE ON)
    get_directory_property(GALAY_CONFIG_SERDE_VERSION
        DIRECTORY "${GALAY_SERDE_SOURCE_DIR}" DEFINITION PROJECT_VERSION)
endif()
set(GALAY_CONFIG_NEEDS_THREADS ON)
set(GALAY_CONFIG_NEEDS_OPENSSL OFF)
if(TARGET galay-ssl OR TARGET galay-tracing)
    set(GALAY_CONFIG_NEEDS_OPENSSL ON)
endif()
set(GALAY_CONFIG_NEEDS_SPDLOG OFF)
if(TARGET galay-tracing-spdlog)
    set(GALAY_CONFIG_NEEDS_SPDLOG ON)
endif()
set(GALAY_CONFIG_NEEDS_DPDK OFF)
if(TARGET galay-dpdk AND GALAY_DPDK_ENABLE_IO)
    set(GALAY_CONFIG_NEEDS_DPDK ON)
endif()

configure_package_config_file(
    ${PROJECT_SOURCE_DIR}/cmake/galayConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/galayConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/galay
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/galayConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

if(GALAY_INSTALL_CPP23_MODULE_INTERFACES AND
   (GALAY_KERNEL_CPP23_MODULES_EFFECTIVE OR
    GALAY_RPC_CPP23_MODULES_EFFECTIVE OR
    GALAY_POSTGRES_CPP23_MODULES_EFFECTIVE))
    install(EXPORT galayTargets
        NAMESPACE galay::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/galay
        FILE galayTargets.cmake
        CXX_MODULES_DIRECTORY cxx-modules
    )
else()
    install(EXPORT galayTargets
        NAMESPACE galay::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/galay
        FILE galayTargets.cmake
    )
endif()
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/galayConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/galayConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/galay
)

if(BUILD_TESTING)
    add_subdirectory(test)
endif()
if(GALAY_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()
if(GALAY_BUILD_BENCHMARKS)
    add_subdirectory(benchmark)
endif()
