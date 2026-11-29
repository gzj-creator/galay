include_guard(GLOBAL)

# Resolve the repository-owned third-party tree once so the project never
# falls back to a different third-party installation on the host.
get_filename_component(GALAY_PROJECT_SOURCE_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(GALAY_CONCURRENTQUEUE_SOURCE_DIR
    "${GALAY_PROJECT_SOURCE_ROOT}/thirdparty/concurrentqueue"
    CACHE PATH "Galay's vendored concurrentqueue source directory" FORCE)
set(GALAY_CONCURRENTQUEUE_INCLUDE_DIR
    "${GALAY_PROJECT_SOURCE_ROOT}/thirdparty"
    CACHE PATH "Include root for Galay's vendored third-party headers" FORCE)
set(GALAY_SERDE_SOURCE_DIR
    "${GALAY_PROJECT_SOURCE_ROOT}/thirdparty/serde"
    CACHE PATH "Galay's serde submodule source directory" FORCE)

function(galay_apply_cpp_module_macros target)
    if(GALAY_SSL_FEATURE_ENABLED)
        target_compile_definitions(${target} PUBLIC GALAY_SSL_FEATURE_ENABLED)
    endif()

    if("${target}" STREQUAL "galay-rpc" AND GALAY_RPC_ENABLE_ETCD)
        target_compile_definitions(${target} PUBLIC GALAY_RPC_HAS_ETCD=1)
    endif()

    if("${target}" STREQUAL "galay-tracing" AND
       GALAY_TRACING_ENABLE_GALAY_HTTP_OTLP_TRANSPORT)
        target_compile_definitions(${target} PUBLIC GALAY_TRACING_ENABLE_OTLP_HTTP=1)
    endif()
endfunction()

function(galay_configure_io_backend out_backend out_platform_libs)
    set(_backend "")
    set(_platform_libs "")

    find_package(Threads REQUIRED)
    list(APPEND _platform_libs Threads::Threads)

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        if(NOT GALAY_DISABLE_IOURING)
            find_path(GALAY_LIBURING_INCLUDE_DIR
                NAMES liburing.h
                HINTS
                    /opt/homebrew/include
                    /usr/local/include
                    /usr/include
            )
            find_library(GALAY_LIBURING_LIBRARY
                NAMES uring
                HINTS
                    /opt/homebrew/lib
                    /usr/local/lib
                    /usr/lib
                    /usr/lib64
            )
        endif()

        if(NOT GALAY_DISABLE_IOURING AND GALAY_LIBURING_INCLUDE_DIR AND GALAY_LIBURING_LIBRARY)
            set(_backend "io_uring")
            list(APPEND _platform_libs "${GALAY_LIBURING_LIBRARY}")
        else()
            set(_backend "epoll")
            find_path(GALAY_LIBAIO_INCLUDE_DIR
                NAMES libaio.h
                HINTS
                    /usr/local/include
                    /usr/include
            )
            find_library(GALAY_LIBAIO_LIBRARY
                NAMES aio
                HINTS
                    /opt/homebrew/lib
                    /usr/local/lib
                    /usr/lib
                    /usr/lib64
            )
            # epoll 后端的文件 IO 无条件依赖 <libaio.h>，缺失时在配置期报错。
            if(NOT GALAY_LIBAIO_INCLUDE_DIR OR NOT GALAY_LIBAIO_LIBRARY)
                message(FATAL_ERROR
                    "Galay epoll backend requires libaio (libaio.h and libaio); "
                    "install libaio-dev (Debian/Ubuntu) or libaio-devel (RHEL/Fedora)")
            endif()
            list(APPEND _platform_libs "${GALAY_LIBAIO_LIBRARY}")
            # epoll 后端用 epoll_pwait2 做纳秒级超时（glibc ≥ 2.35；运行时还要求 Linux ≥ 5.11）。
            include(CheckSymbolExists)
            check_symbol_exists(epoll_pwait2 "sys/epoll.h" GALAY_HAVE_EPOLL_PWAIT2)
            if(NOT GALAY_HAVE_EPOLL_PWAIT2)
                message(FATAL_ERROR
                    "Galay epoll backend requires epoll_pwait2 (glibc 2.35 or newer)")
            endif()
        endif()
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR CMAKE_SYSTEM_NAME MATCHES ".*BSD")
        set(_backend "kqueue")
    else()
        message(FATAL_ERROR "Unsupported Galay I/O platform: ${CMAKE_SYSTEM_NAME}")
    endif()

    set(${out_backend} "${_backend}" PARENT_SCOPE)
    set(${out_platform_libs} "${_platform_libs}" PARENT_SCOPE)
    set(GALAY_KERNEL_BACKEND "${_backend}" PARENT_SCOPE)
    set(PLATFORM_LIBS "${_platform_libs}" PARENT_SCOPE)
endfunction()

function(galay_ensure_concurrentqueue)
    if(TARGET concurrentqueue::concurrentqueue)
        return()
    endif()

    set(_galay_concurrentqueue_header
        "${GALAY_CONCURRENTQUEUE_SOURCE_DIR}/moodycamel/concurrentqueue.h")
    if(NOT EXISTS "${_galay_concurrentqueue_header}")
        message(FATAL_ERROR
            "Galay's vendored concurrentqueue headers are missing: "
            "${_galay_concurrentqueue_header}")
    endif()

    set(MOODYCAMEL_CONCURRENTQUEUE_INCLUDE_DIR
        "${GALAY_CONCURRENTQUEUE_SOURCE_DIR}/moodycamel"
        CACHE PATH "Directory containing Galay's vendored concurrentqueue headers" FORCE)

    add_library(concurrentqueue::concurrentqueue INTERFACE IMPORTED GLOBAL)
    set_target_properties(concurrentqueue::concurrentqueue PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${GALAY_CONCURRENTQUEUE_INCLUDE_DIR}"
    )

    set(MOODYCAMEL_CONCURRENTQUEUE_INCLUDE_DIR "${MOODYCAMEL_CONCURRENTQUEUE_INCLUDE_DIR}" PARENT_SCOPE)
endfunction()

function(galay_ensure_openssl)
    if(TARGET OpenSSL::SSL AND TARGET OpenSSL::Crypto)
        return()
    endif()

    set(_galay_openssl_cache_stale OFF)
    if(OPENSSL_INCLUDE_DIR AND NOT EXISTS "${OPENSSL_INCLUDE_DIR}/openssl/err.h")
        set(_galay_openssl_cache_stale ON)
    endif()
    if(OPENSSL_SSL_LIBRARY AND NOT EXISTS "${OPENSSL_SSL_LIBRARY}")
        set(_galay_openssl_cache_stale ON)
    endif()
    if(OPENSSL_CRYPTO_LIBRARY AND NOT EXISTS "${OPENSSL_CRYPTO_LIBRARY}")
        set(_galay_openssl_cache_stale ON)
    endif()

    if(_galay_openssl_cache_stale)
        message(STATUS "Discarding stale cached OpenSSL paths")
        unset(OPENSSL_INCLUDE_DIR CACHE)
        unset(OPENSSL_SSL_LIBRARY CACHE)
        unset(OPENSSL_CRYPTO_LIBRARY CACHE)
    endif()

    if(OPENSSL_ROOT_DIR AND NOT EXISTS "${OPENSSL_ROOT_DIR}/include/openssl/err.h")
        message(STATUS "Discarding stale cached OPENSSL_ROOT_DIR")
        unset(OPENSSL_ROOT_DIR CACHE)
    endif()

    if(APPLE AND NOT OPENSSL_ROOT_DIR)
        foreach(_galay_openssl_prefix IN ITEMS
            /opt/homebrew/opt/openssl@3
            /usr/local/opt/openssl@3
            /opt/homebrew/opt/openssl
            /usr/local/opt/openssl
        )
            if(EXISTS "${_galay_openssl_prefix}/include/openssl/err.h")
                set(OPENSSL_ROOT_DIR "${_galay_openssl_prefix}" CACHE PATH
                    "OpenSSL installation root" FORCE)
                break()
            endif()
        endforeach()
    endif()

    find_package(OpenSSL REQUIRED)

    if(NOT TARGET OpenSSL::SSL OR NOT TARGET OpenSSL::Crypto)
        message(FATAL_ERROR "OpenSSL targets OpenSSL::SSL and OpenSSL::Crypto were not found")
    endif()
endfunction()

function(galay_ensure_dpdk)
    if(TARGET PkgConfig::GALAY_LIBDPDK)
        return()
    endif()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(GALAY_LIBDPDK QUIET IMPORTED_TARGET GLOBAL "libdpdk>=23.11")
    if(NOT TARGET PkgConfig::GALAY_LIBDPDK)
        message(FATAL_ERROR
            "galay-dpdk IO requires DPDK >= 23.11 (pkg-config libdpdk). "
            "Install libdpdk-dev, set PKG_CONFIG_PATH, or use -DGALAY_DPDK_ENABLE_IO=OFF for protocol-only builds.")
    endif()
endfunction()

function(galay_ensure_serde)
    if(TARGET serde::serde)
        return()
    endif()
    if(NOT EXISTS "${GALAY_SERDE_SOURCE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR
            "Galay serde submodule is missing: ${GALAY_SERDE_SOURCE_DIR}. "
            "Initialize it with `git submodule update --init thirdparty/serde`.")
    endif()
    set(BUILD_TESTING OFF)
    set(SERDE_BUILD_CPP23_MODULES OFF)
    if(GALAY_BUILD_SERDE AND GALAY_ENABLE_CPP23_MODULES)
        set(SERDE_BUILD_CPP23_MODULES ON)
    endif()
    set(SERDE_INSTALL_CPP23_MODULE_INTERFACES "${GALAY_INSTALL_CPP23_MODULE_INTERFACES}")
    set(SERDE_BUILD_SHARED_LIBS OFF)
    # 不使用 EXCLUDE_FROM_ALL：CMake 会连带排除子目录的默认安装规则，
    # 导致安装前缀缺少 serde 包，外部工程 find_package(galay) 失败。
    add_subdirectory("${GALAY_SERDE_SOURCE_DIR}"
        "${CMAKE_BINARY_DIR}/serde-build")
endfunction()

function(galay_ensure_spdlog)
    if(TARGET spdlog::spdlog)
        return()
    endif()

    find_package(spdlog CONFIG QUIET)
    if(TARGET spdlog::spdlog)
        return()
    endif()

    if(TARGET spdlog::spdlog_header_only)
        add_library(spdlog::spdlog INTERFACE IMPORTED GLOBAL)
        set_target_properties(spdlog::spdlog PROPERTIES
            INTERFACE_LINK_LIBRARIES spdlog::spdlog_header_only
        )
        return()
    endif()

    find_path(GALAY_SPDLOG_INCLUDE_DIR
        NAMES spdlog/spdlog.h
        HINTS
            "$ENV{SPDLOG_ROOT}/include"
            /opt/homebrew/include
            /usr/local/include
            /usr/include
    )
    find_library(GALAY_SPDLOG_LIBRARY
        NAMES spdlog
        HINTS
            "$ENV{SPDLOG_ROOT}/lib"
            /opt/homebrew/lib
            /usr/local/lib
            /usr/lib
            /usr/lib64
    )

    if(NOT GALAY_SPDLOG_INCLUDE_DIR)
        message(FATAL_ERROR "spdlog not found. Install spdlog or set SPDLOG_ROOT.")
    endif()

    if(GALAY_SPDLOG_LIBRARY)
        add_library(spdlog::spdlog UNKNOWN IMPORTED GLOBAL)
        set_target_properties(spdlog::spdlog PROPERTIES
            IMPORTED_LOCATION "${GALAY_SPDLOG_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${GALAY_SPDLOG_INCLUDE_DIR}"
        )
    else()
        add_library(spdlog::spdlog INTERFACE IMPORTED GLOBAL)
        set_target_properties(spdlog::spdlog PROPERTIES
            INTERFACE_INCLUDE_DIRECTORIES "${GALAY_SPDLOG_INCLUDE_DIR}"
            INTERFACE_COMPILE_DEFINITIONS SPDLOG_HEADER_ONLY=1
        )
    endif()
endfunction()
