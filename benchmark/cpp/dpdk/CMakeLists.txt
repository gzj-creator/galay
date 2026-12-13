if(TARGET galay-udp)
    add_executable(benchmark_dpdk_parse_throughput b1_parse_throughput.cc)
    target_link_libraries(benchmark_dpdk_parse_throughput PRIVATE galay::udp)
endif()

if(TARGET galay-dpdk)
    add_executable(benchmark_dpdk_ring_throughput b2_ring_throughput.cc)
    target_link_libraries(benchmark_dpdk_ring_throughput PRIVATE galay_dpdk_ring_fixture)

    add_executable(benchmark_dpdk_tcp_throughput b3_tcp_throughput.cc)
    target_link_libraries(benchmark_dpdk_tcp_throughput PRIVATE galay_dpdk_ring_fixture)

    add_executable(benchmark_dpdk_tcp_cps b4_tcp_cps.cc)
    target_link_libraries(benchmark_dpdk_tcp_cps PRIVATE galay_dpdk_ring_fixture)

    find_package(Threads REQUIRED)
    add_executable(benchmark_dpdk_app_latency b5_app_latency.cc)
    target_link_libraries(benchmark_dpdk_app_latency PRIVATE galay::dpdk Threads::Threads)

    add_executable(benchmark_dpdk_echo_roundtrip b6_echo_roundtrip.cc)
    target_link_libraries(benchmark_dpdk_echo_roundtrip PRIVATE galay_dpdk_ring_fixture)
    if(BUILD_TESTING)
        foreach(protocol IN ITEMS tcp udp)
            foreach(mode IN ITEMS throughput latency)
                add_test(NAME dpdk.echo.${protocol}.${mode}
                    COMMAND benchmark_dpdk_echo_roundtrip ${protocol} ${mode})
                set_tests_properties(dpdk.echo.${protocol}.${mode} PROPERTIES
                    LABELS "dpdk;benchmark" TIMEOUT 20)
            endforeach()
        endforeach()
    endif()
endif()
