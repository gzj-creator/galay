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
endif()
