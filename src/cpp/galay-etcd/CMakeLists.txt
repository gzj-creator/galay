galay_ensure_serde()

file(GLOB GALAY_ETCD_SOURCES CONFIGURE_DEPENDS
    "base/*.cc"
    "async/*.cc"
    "cluster/*.cc"
    "sync/*.cc"
)

add_library(galay-etcd ${GALAY_ETCD_SOURCES})
add_library(galay::etcd ALIAS galay-etcd)

target_compile_features(galay-etcd PUBLIC cxx_std_23)
target_include_directories(galay-etcd
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(galay-etcd
    PUBLIC
        galay::kernel
        galay::utils
        galay::http
        serde::serde
)

set_target_properties(galay-etcd PROPERTIES EXPORT_NAME etcd)

galay_configure_cpp23_module(galay-etcd GALAY_ETCD_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_etcd.cppm
    LINK_LIBRARIES galay::kernel galay::utils galay::http serde::serde
)
set(GALAY_ETCD_CPP23_MODULES_EFFECTIVE "${GALAY_ETCD_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)
