galay_ensure_dpdk()
add_library(galay-dpdk
    common/error.cc
    core/app.cc
    core/eal.cc
    core/mempool.cc
    core/port.cc
    core/queue_context.cc
    core/poll_thread.cc
    stack/arp_resolver.cc
    stack/ipv4_router.cc
    tcp/endpoint.cc
    tcp/rss.cc
)
add_library(galay::dpdk ALIAS galay-dpdk)
target_compile_features(galay-dpdk PUBLIC cxx_std_23)
target_compile_options(galay-dpdk PRIVATE -Wall -Wextra)
set(_galay_dpdk_links
    galay::utils galay::net galay::tcp galay::udp galay::arp PkgConfig::GALAY_LIBDPDK
)
if(TARGET galay-kernel)
    list(APPEND _galay_dpdk_links galay::kernel)
endif()
target_link_libraries(galay-dpdk PUBLIC ${_galay_dpdk_links})
target_include_directories(galay-dpdk PUBLIC
    $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
set_target_properties(galay-dpdk PROPERTIES EXPORT_NAME dpdk)

galay_configure_cpp23_module(galay-dpdk GALAY_DPDK_CPP23_MODULES_EFFECTIVE
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module/galay_dpdk.cppm
    LINK_LIBRARIES ${_galay_dpdk_links}
)
set(GALAY_DPDK_CPP23_MODULES_EFFECTIVE "${GALAY_DPDK_CPP23_MODULES_EFFECTIVE}" PARENT_SCOPE)

install(DIRECTORY common core stack tcp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp/galay-dpdk
    FILES_MATCHING PATTERN "*.h"
)

if(BUILD_TESTING OR GALAY_BUILD_EXAMPLES OR GALAY_BUILD_BENCHMARKS)
    get_target_property(dpdk_link_libraries PkgConfig::GALAY_LIBDPDK INTERFACE_LINK_LIBRARIES)
    foreach(library IN LISTS dpdk_link_libraries)
        if(IS_ABSOLUTE "${library}")
            get_filename_component(directory "${library}" DIRECTORY)
            list(APPEND dpdk_library_dirs "${directory}")
        endif()
    endforeach()
    find_library(GALAY_DPDK_NET_RING_LIBRARY NAMES rte_net_ring HINTS ${dpdk_library_dirs} REQUIRED)
    find_library(GALAY_DPDK_MEMPOOL_RING_LIBRARY NAMES rte_mempool_ring HINTS ${dpdk_library_dirs} REQUIRED)
    add_library(galay_dpdk_ring_fixture INTERFACE)
    target_include_directories(galay_dpdk_ring_fixture INTERFACE ${PROJECT_SOURCE_DIR}/examples/cpp/dpdk)
    target_link_libraries(galay_dpdk_ring_fixture INTERFACE galay::dpdk
        "-Wl,--push-state,--no-as-needed"
        ${GALAY_DPDK_NET_RING_LIBRARY} ${GALAY_DPDK_MEMPOOL_RING_LIBRARY} "-Wl,--pop-state")
endif()
