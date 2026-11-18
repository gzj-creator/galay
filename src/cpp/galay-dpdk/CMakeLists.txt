add_library(galay-dpdk
    protocol/ethernet.cc
    protocol/ipv4.cc
    protocol/udp.cc
    protocol/tcp.cc
)
add_library(galay::dpdk ALIAS galay-dpdk)
target_compile_features(galay-dpdk PUBLIC cxx_std_23)
target_compile_options(galay-dpdk PRIVATE -Wall -Wextra)
target_include_directories(galay-dpdk PUBLIC
    $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
set_target_properties(galay-dpdk PROPERTIES EXPORT_NAME dpdk)

install(DIRECTORY common protocol
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp/galay-dpdk
    FILES_MATCHING PATTERN "*.h"
)
