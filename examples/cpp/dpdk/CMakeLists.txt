add_executable(example_dpdk_udp_echo include/e1_udp_echo.cc)
target_link_libraries(example_dpdk_udp_echo PRIVATE galay_dpdk_ring_fixture)

if(GALAY_ENABLE_CPP23_MODULES)
    add_library(galay_dpdk_example_module STATIC)
    target_sources(galay_dpdk_example_module PUBLIC FILE_SET CXX_MODULES FILES
        ${PROJECT_SOURCE_DIR}/src/cpp/galay-dpdk/module/galay_dpdk.cppm)
    target_link_libraries(galay_dpdk_example_module PUBLIC galay_dpdk_ring_fixture)
    add_executable(example_dpdk_udp_echo_import mcpp/e1_udp_echo.cc)
    target_link_libraries(example_dpdk_udp_echo_import PRIVATE galay_dpdk_example_module)
endif()
