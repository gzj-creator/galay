add_executable(benchmark_dpdk_parse_throughput b1_parse_throughput.cc)
target_link_libraries(benchmark_dpdk_parse_throughput PRIVATE galay::dpdk)

if(GALAY_DPDK_ENABLE_IO)
    add_executable(benchmark_dpdk_ring_throughput b2_ring_throughput.cc)
    target_link_libraries(benchmark_dpdk_ring_throughput PRIVATE galay_dpdk_ring_fixture)
endif()
