add_executable(example_dpdk_udp_echo include/e1_udp_echo.cc)
target_link_libraries(example_dpdk_udp_echo PRIVATE galay_dpdk_ring_fixture)
add_executable(example_dpdk_udp_server include/e2_udp_server.cc)
target_link_libraries(example_dpdk_udp_server PRIVATE galay_dpdk_ring_fixture)
add_executable(example_dpdk_udp_receive include/e3_udp_receive.cc)
target_link_libraries(example_dpdk_udp_receive PRIVATE galay::dpdk)

if(GALAY_ENABLE_CPP23_MODULES)
    add_library(galay_dpdk_example_module STATIC)
    target_sources(galay_dpdk_example_module PUBLIC FILE_SET CXX_MODULES
        BASE_DIRS ${PROJECT_SOURCE_DIR}/src/cpp
        FILES
            ${PROJECT_SOURCE_DIR}/src/cpp/galay-dpdk/module/galay_dpdk.cppm
            ${PROJECT_SOURCE_DIR}/src/cpp/galay-net/module/galay_net.cppm
            ${PROJECT_SOURCE_DIR}/src/cpp/galay-tcp/module/galay_tcp.cppm
            ${PROJECT_SOURCE_DIR}/src/cpp/galay-udp/module/galay_udp.cppm
            ${PROJECT_SOURCE_DIR}/src/cpp/galay-arp/module/galay_arp.cppm
    )
    target_link_libraries(galay_dpdk_example_module PUBLIC galay::dpdk)
    add_executable(example_dpdk_udp_echo_import mcpp/e1_udp_echo.cc)
    target_link_libraries(example_dpdk_udp_echo_import PRIVATE galay_dpdk_example_module galay_dpdk_ring_fixture)
    add_executable(example_dpdk_udp_server_import mcpp/e2_udp_server.cc)
    target_link_libraries(example_dpdk_udp_server_import PRIVATE galay_dpdk_example_module galay_dpdk_ring_fixture)
    add_executable(example_dpdk_udp_receive_import mcpp/e3_udp_receive.cc)
    target_link_libraries(example_dpdk_udp_receive_import PRIVATE galay_dpdk_example_module)
    if(BUILD_TESTING)
        add_executable(test_dpdk_import ${PROJECT_SOURCE_DIR}/test/cpp/dpdk/t20_import_smoke.cc)
        target_link_libraries(test_dpdk_import PRIVATE galay_dpdk_example_module)
        add_test(NAME dpdk.import COMMAND test_dpdk_import)
        set_tests_properties(dpdk.import PROPERTIES LABELS "dpdk;unit")
    endif()
endif()
