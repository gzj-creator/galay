#ifndef GALAY_DPDK_TEST_CHECK_H
#define GALAY_DPDK_TEST_CHECK_H

#include <cstdio>

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
        return 1; \
    } \
} while (false)

#endif
