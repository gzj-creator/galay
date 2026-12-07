function(add_network_test module scenario)
    set(target_name test_${module}_${scenario})
    add_executable(${target_name} ${scenario}.cc)
    target_link_libraries(${target_name} PRIVATE galay::${module} ${ARGN})
    target_compile_options(${target_name} PRIVATE -Wall -Wextra)
    string(REPLACE "_" "." scenario_name "${scenario}")
    add_test(NAME ${module}.${scenario_name} COMMAND ${target_name})
    set_tests_properties(${module}.${scenario_name} PROPERTIES LABELS "${module};unit")
endfunction()

if(TARGET galay-net)
    foreach(scenario IN ITEMS t1_ethernet_parse t2_ipv4_parse t6_checksum)
        add_network_test(net ${scenario})
    endforeach()
endif()
if(TARGET galay-udp)
    add_network_test(udp t3_udp_parse)
endif()
if(TARGET galay-tcp)
    find_package(Threads REQUIRED)
    foreach(scenario IN ITEMS t4_tcp_parse t5_tcp_options t16_tcp_lifecycle t17_tcp_recovery t22_tcp_sack_tlp_syn_cookie)
        add_network_test(tcp ${scenario})
    endforeach()
    add_network_test(tcp t27_tcp_security_protocol_regressions Threads::Threads)
endif()
if(TARGET galay-tcp AND TARGET galay-udp)
    add_network_test(net t7_write_roundtrip galay::tcp galay::udp)
    add_network_test(net t8_truncation_fuzz galay::tcp galay::udp)
endif()
if(TARGET galay-arp)
    add_network_test(arp t14_arp_icmp)
    add_network_test(arp t23_arp_gateway_refresh)
endif()

if(TARGET galay-dpdk)
    find_package(Threads REQUIRED)
    if(NOT CMAKE_CROSSCOMPILING)
        add_test(NAME dpdk.installed.protocol.consumer
            COMMAND ${CMAKE_COMMAND}
                -D GALAY_BINARY_DIR=${CMAKE_BINARY_DIR}
                -D GALAY_INSTALL_LIBDIR=${CMAKE_INSTALL_LIBDIR}
                -D GALAY_CONFIG=$<CONFIG>
                -D GALAY_GENERATOR=${CMAKE_GENERATOR}
                -D GALAY_CXX_COMPILER=${CMAKE_CXX_COMPILER}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/install_protocol_consumer.cmake
        )
        set_tests_properties(dpdk.installed.protocol.consumer PROPERTIES
            LABELS "dpdk;integration" RESOURCE_LOCK galay_build_install TIMEOUT 90)
    endif()
    foreach(scenario IN ITEMS t9_eal_lifecycle t10_mbuf_ownership t11_poll_loop_ring
                              t12_handler_dispatch t13_port_rss_config t15_ipv4_router t18_tcp_ring
                              t21_poll_thread t24_resource_move_backpressure t25_udp_app t26_tcp_neighbor_cache)
        add_network_test(dpdk ${scenario} galay_dpdk_ring_fixture Threads::Threads)
    endforeach()
    if(TARGET galay-kernel)
        add_network_test(dpdk t20_async_byte_stream galay_dpdk_ring_fixture galay::kernel Threads::Threads)
        add_network_test(dpdk t28_dpdk_arp_jumbo_stream_regressions galay_dpdk_ring_fixture galay::kernel Threads::Threads)
    endif()
    foreach(scenario IN ITEMS exact-filter tx-pending startup-error retained-mbuf)
        add_test(NAME dpdk.t25.udp.app.${scenario} COMMAND test_dpdk_t25_udp_app ${scenario})
        set_tests_properties(dpdk.t25.udp.app.${scenario} PROPERTIES LABELS "dpdk;unit")
    endforeach()

    add_executable(test_dpdk_t19_tcp_tap t19_tcp_tap.cc)
    target_link_libraries(test_dpdk_t19_tcp_tap PRIVATE galay_dpdk_ring_fixture)
    target_compile_options(test_dpdk_t19_tcp_tap PRIVATE -Wall -Wextra)
    option(GALAY_DPDK_TEST_TAP "Register privileged DPDK net_tap interoperability tests" OFF)
    if(GALAY_DPDK_TEST_TAP)
        find_package(Python3 3.12 REQUIRED COMPONENTS Interpreter)
        add_test(NAME dpdk.t19.tcp.tap COMMAND ${Python3_EXECUTABLE}
            ${PROJECT_SOURCE_DIR}/scripts/dpdk/001_validate_tap.py $<TARGET_FILE:test_dpdk_t19_tcp_tap>)
        set_tests_properties(dpdk.t19.tcp.tap PROPERTIES LABELS "dpdk;hardware" TIMEOUT 120 RUN_SERIAL TRUE)
    endif()
endif()
