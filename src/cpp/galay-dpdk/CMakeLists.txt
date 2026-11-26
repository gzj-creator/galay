add_library(galay-dpdk
    protocol/ethernet.cc
    protocol/ipv4.cc
    protocol/udp.cc
    protocol/tcp.cc
    stack/arp.cc
    stack/icmp.cc
    tcp/segment.cc
    tcp/stack.cc
    tcp/stack_receive.cc
    tcp/stack_timers.cc
    tcp/timer_wheel.cc
)
add_library(galay::dpdk ALIAS galay-dpdk)
target_compile_features(galay-dpdk PUBLIC cxx_std_23)
target_compile_options(galay-dpdk PRIVATE -Wall -Wextra)
target_link_libraries(galay-dpdk PUBLIC galay::utils)
target_include_directories(galay-dpdk PUBLIC
    $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
set_target_properties(galay-dpdk PROPERTIES EXPORT_NAME dpdk)

install(DIRECTORY common protocol tcp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp/galay-dpdk
    FILES_MATCHING PATTERN "*.h"
    PATTERN "common/error.h" EXCLUDE
    PATTERN "tcp/endpoint.h" EXCLUDE
    PATTERN "tcp/rss.h" EXCLUDE
)
install(FILES stack/arp.h stack/icmp.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp/galay-dpdk/stack)

if(GALAY_DPDK_ENABLE_IO)
    galay_ensure_dpdk()
    target_sources(galay-dpdk PRIVATE
        common/error.cc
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
    target_compile_definitions(galay-dpdk PUBLIC GALAY_DPDK_HAS_IO=1)
    target_link_libraries(galay-dpdk PUBLIC PkgConfig::GALAY_LIBDPDK)
    install(FILES common/error.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp/galay-dpdk/common)
    install(DIRECTORY core DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp/galay-dpdk
        FILES_MATCHING PATTERN "*.h")
    install(FILES stack/arp_resolver.h stack/ipv4_router.h stack/udp_endpoint.h
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp/galay-dpdk/stack)
    install(FILES tcp/endpoint.h tcp/rss.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp/galay-dpdk/tcp)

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
            ${GALAY_DPDK_NET_RING_LIBRARY}
            "-Wl,--no-as-needed" ${GALAY_DPDK_MEMPOOL_RING_LIBRARY} "-Wl,--as-needed")
    endif()
endif()
