cmake_minimum_required(VERSION 3.28)

set(work_dir "${GALAY_BINARY_DIR}/test/dpdk-installed-consumer")
set(prefix "${work_dir}/prefix")
set(consumer "${work_dir}/consumer")
file(REMOVE_RECURSE "${work_dir}")
file(MAKE_DIRECTORY "${consumer}")

execute_process(COMMAND "${CMAKE_COMMAND}" --install "${GALAY_BINARY_DIR}"
    --config "${GALAY_CONFIG}" --prefix "${prefix}" COMMAND_ERROR_IS_FATAL ANY)

file(WRITE "${consumer}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.28)
project(galay_installed_protocol_consumer LANGUAGES CXX)

if(REQUEST_DPDK)
    find_package(galay CONFIG REQUIRED COMPONENTS dpdk)
    return()
endif()

find_package(galay CONFIG REQUIRED COMPONENTS tcp)
if(TARGET galay::dpdk)
    message(FATAL_ERROR "A protocol consumer must load only the base export set")
endif()
add_executable(consumer main.cc)
target_link_libraries(consumer PRIVATE galay::tcp)
enable_testing()
add_test(NAME consumer COMMAND consumer)
]=])
file(WRITE "${consumer}/main.cc" [=[
#include <galay/cpp/galay-tcp/stack/stack.h>

int main() {
    auto stack = galay::tcp::TcpStack::create({.address = {192, 0, 2, 1}, .isn_secret = {1, 2}});
    return stack && stack->listen({.port = 9000}) ? 0 : 1;
}
]=])

set(configure "${CMAKE_COMMAND}" -S "${consumer}" -G "${GALAY_GENERATOR}"
    "-DCMAKE_CXX_COMPILER=${GALAY_CXX_COMPILER}"
    "-Dgalay_DIR=${prefix}/${GALAY_INSTALL_LIBDIR}/cmake/galay"
    -DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=TRUE)
execute_process(COMMAND ${configure} -B "${work_dir}/pure" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${work_dir}/pure" --config "${GALAY_CONFIG}"
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${work_dir}/pure" -C "${GALAY_CONFIG}"
    --output-on-failure COMMAND_ERROR_IS_FATAL ANY)

execute_process(COMMAND ${configure} -B "${work_dir}/unavailable" -DREQUEST_DPDK=TRUE
    RESULT_VARIABLE rejected OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(rejected EQUAL 0 OR NOT error MATCHES "galay::dpdk requires DPDK >= 23.11")
    message(FATAL_ERROR "Required DPDK should diagnose the unavailable dependency.\n${output}\n${error}")
endif()
